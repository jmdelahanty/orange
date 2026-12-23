#include "recording_ingress.h"
#include "external_recorder_endpoint_overrides.h"
#include "timing/clock.h"
#include "recording_startup_audit.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <thread>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <fstream>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unordered_map>
#include <unistd.h>
#include <utility>

#include "encoder_preprocess_worker.h"
#include "timing/log_writer.h"
#include "external_recorder_ipc_protocol.h"
#include "threadworker.h"
#include "worker_entry_release.h"

namespace {
constexpr uint8_t kRouteModePrimary = 0;
constexpr uint8_t kRouteModeHelper = 1;

uint64_t recording_ingress_now_ns()
{
    return orange::timing::monotonic_now_ns();
}

void append_unique_gpu_id(std::vector<int>* gpu_ids, int gpu_id)
{
    if (!gpu_ids || gpu_id < 0) {
        return;
    }
    if (std::find(gpu_ids->begin(), gpu_ids->end(), gpu_id) == gpu_ids->end()) {
        gpu_ids->push_back(gpu_id);
    }
}

void release_recording_entry_to_recycle(
    SafeQueue<WORKER_ENTRY*>* recycle_queue,
    WORKER_ENTRY* entry,
    const WorkerEntryReleaseContext& context = WorkerEntryReleaseContext{})
{
    release_worker_entry_to_recycle(recycle_queue, entry, context);
}

bool recording_ingress_env_flag_enabled(const char* name, bool default_value = false)
{
    const char* value = std::getenv(name);
    if (!value || !*value) {
        return default_value;
    }
    std::string normalized = value;
    std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return normalized == "1" ||
           normalized == "true" ||
           normalized == "yes" ||
           normalized == "on";
}
} // namespace

std::string normalize_recording_sink_mode(const std::string& value)
{
    std::string normalized = value;
    std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (normalized.empty()) {
        return "real";
    }
    if (normalized == "real" ||
        normalized == "preprocess_only" ||
        normalized == "immediate_recycle" ||
        normalized == "threaded_handoff_only" ||
        normalized == "external_ipc") {
        return normalized;
    }
    return {};
}

bool is_real_recording_sink_mode(const std::string& value)
{
    return normalize_recording_sink_mode(value) == "real";
}

class RecordingIngress::ThreadedHandoffWorker : public CThreadWorker<WORKER_ENTRY> {
public:
    explicit ThreadedHandoffWorker(SafeQueue<WORKER_ENTRY*>* recycle_queue)
        : CThreadWorker<WORKER_ENTRY>("RecordingSinkHandoff"),
          recycle_queue_(recycle_queue) {}

    double fps() const { return current_fps_.load(std::memory_order_relaxed); }
    bool IsDrained() const {
        return in_flight_.load(std::memory_order_relaxed) == 0 &&
               GetCountQueueIn() == 0;
    }

protected:
    void OnFlushTick() override {}  // no flush-time housekeeping

    bool WorkerFunction(WORKER_ENTRY* entry) override
    {
        if (!entry) {
            return false;  // defensive; flush ticks arrive via OnFlushTick()
        }
        in_flight_.fetch_add(1, std::memory_order_relaxed);
        release_recording_entry_to_recycle(
            recycle_queue_,
            entry,
            WorkerEntryReleaseContext{nullptr, threadName});

        const auto now = std::chrono::steady_clock::now();
        frame_counter_++;
        const std::chrono::duration<double> elapsed = now - last_fps_update_time_;
        if (elapsed.count() >= 1.0) {
            current_fps_.store(frame_counter_ / elapsed.count(), std::memory_order_relaxed);
            frame_counter_ = 0;
            last_fps_update_time_ = now;
        }
        in_flight_.fetch_sub(1, std::memory_order_relaxed);
        return false;
    }

private:
    SafeQueue<WORKER_ENTRY*>* recycle_queue_ = nullptr;
    std::chrono::steady_clock::time_point last_fps_update_time_ = std::chrono::steady_clock::now();
    std::atomic<int> frame_counter_{0};
    std::atomic<double> current_fps_{0.0};
    std::atomic<int> in_flight_{0};
};

class RecordingIngress::ExternalIpcHandoffWorker : public CThreadWorker<WORKER_ENTRY> {
    // An imported owner-push staging slot on the peer die (declared ahead of
    // the member functions that take it by reference).
    struct OwnerSlot {
        int gpu = -1;
        size_t index = 0;
        void* ptr = nullptr;
        size_t bytes = 0;
    };

public:
    ExternalIpcHandoffWorker(SafeQueue<WORKER_ENTRY*>* recycle_queue,
                             std::string camera_serial,
                             int source_gpu_id,
                             int route_hint_gpu_id,
                             uint32_t recording_gop_length,
                             uint32_t recording_frame_rate,
                             int frame_width = 0,
                             int frame_height = 0)
        : CThreadWorker<WORKER_ENTRY>(("ExternalIpcRecorder_Cam_" + camera_serial).c_str()),
          frame_width_(frame_width),
          frame_height_(frame_height),
          recycle_queue_(recycle_queue),
          camera_serial_(std::move(camera_serial)),
          source_gpu_id_(source_gpu_id),
          route_hint_gpu_id_(route_hint_gpu_id),
          recording_gop_length_(std::max<uint32_t>(1u, recording_gop_length)),
          recording_frame_rate_(std::max<uint32_t>(1u, recording_frame_rate)),
          session_id_("external_ipc_" + camera_serial_),
          stream_id_(camera_serial_),
          socket_path_("/tmp/orange_external_recorder_" + camera_serial_ + ".sock"),
          ack_timeout_ms_(resolve_ack_timeout_ms()),
          deferred_release_(recording_ingress_env_flag_enabled(
              "ORANGE_EXTERNAL_RECORDER_DEFERRED_RELEASE", false)),
          owner_push_(recording_ingress_env_flag_enabled(
              "ORANGE_EXTERNAL_RECORDER_OWNER_PUSH", false)),
          owner_push_max_age_ms_([]() {
              const char* env = std::getenv("ORANGE_EXTERNAL_RECORDER_OWNER_PUSH_MAX_AGE_MS");
              return (env && *env) ? std::atof(env) : 8.0;
          }()),
          owner_push_deadline_ms_([]() {
              const char* env = std::getenv("ORANGE_EXTERNAL_RECORDER_OWNER_PUSH_DEADLINE_MS");
              return (env && *env) ? std::atof(env) : 10.0;
          }()),
          owner_push_transfer_allowance_ms_([]() {
              const char* env = std::getenv("ORANGE_EXTERNAL_RECORDER_OWNER_PUSH_TRANSFER_ALLOWANCE_MS");
              return (env && *env) ? std::atof(env) : 3.6;
          }()),
          owner_push_chunk_bytes_([]() {
              const char* env = std::getenv("ORANGE_EXTERNAL_RECORDER_OWNER_PUSH_CHUNK_BYTES");
              const long long value = (env && *env) ? std::atoll(env) : 0;
              return value > 0 ? static_cast<size_t>(value) : static_cast<size_t>(2u * 1024u * 1024u);
          }()),
          detect_priority_gate_(recording_ingress_env_flag_enabled(
              "ORANGE_EXTERNAL_RECORDER_DETECT_PRIORITY", true)),
          max_deferred_pending_(resolve_max_deferred_pending()),
          hard_max_deferred_pending_(resolve_hard_max_deferred_pending(max_deferred_pending_))
    {
        std::cout << "[ExternalIpcRecorder] camera=" << camera_serial_
                  << " deferred-release cap=" << max_deferred_pending_
                  << " pool entries (ORANGE_EXTERNAL_RECORDER_MAX_DEFERRED): frames above"
                  << " it are sent copy_release; hard cap=" << hard_max_deferred_pending_
                  << " (ORANGE_EXTERNAL_RECORDER_HARD_MAX_DEFERRED) skips" << std::endl;
        if (detect_priority_gate_) {
            std::cout << "[ExternalIpcRecorder] camera=" << camera_serial_
                      << " detect-priority gate enabled: frames are handed to the"
                      << " recorder after YOLO completes (timeout_ns="
                      << kExternalDetectPriorityWaitTimeoutNs << ")" << std::endl;
        }
        if (deferred_release_) {
            std::cout << "[ExternalIpcRecorder] camera=" << camera_serial_
                      << " forcing deferred source release protocol" << std::endl;
        }
    }

    ~ExternalIpcHandoffWorker() override
    {
        release_all_pending("worker shutdown");
        close_socket();
        if (owner_warm_src_) {
            if (source_gpu_id_ >= 0) {
                cudaSetDevice(source_gpu_id_);
            }
            (void)cudaFree(owner_warm_src_);
            owner_warm_src_ = nullptr;
            (void)cudaGetLastError();
        }
    }

    double fps() const { return current_fps_.load(std::memory_order_relaxed); }
    // Called from the main and acquisition threads: reads counters only. The
    // socket and receive_buffer_ belong to the worker thread, whose loop polls
    // for RELEASE lines every pass while any entry is pending. The terms are
    // read in the order a frame moves through them (queue, in hand, held by the
    // recorder), so a frame cannot slip past between two reads.
    bool IsDrained() const
    {
        return GetCountQueueIn() == 0 &&
               in_flight_.load(std::memory_order_acquire) == 0 &&
               pending_release_count() == 0;
    }
    uint64_t frames_acked() const { return frames_acked_.load(std::memory_order_relaxed); }
    uint64_t failures() const { return failures_.load(std::memory_order_relaxed); }
    uint64_t ack_timeouts() const { return ack_timeouts_.load(std::memory_order_relaxed); }
    uint64_t drain_ack_timeouts() const { return drain_ack_timeouts_.load(std::memory_order_relaxed); }
    bool owner_push_enabled() const { return owner_push_; }
    void SetPoolBuffers(const std::vector<std::pair<unsigned char*, size_t>>& buffers)
    {
        std::lock_guard<std::mutex> lock(pool_buffers_mutex_);
        pool_buffers_ = buffers;
    }
    uint64_t prepare_expected() const { return prepare_expected_.load(std::memory_order_relaxed); }
    uint64_t prepared_count() const { return prepared_count_.load(std::memory_order_relaxed); }
    uint64_t prepare_failed() const { return prepare_failed_.load(std::memory_order_relaxed); }
    bool prepared() const { return prepared_.load(std::memory_order_acquire); }
    uint64_t owner_push_slots_imported() const { return owner_slots_imported_.load(std::memory_order_relaxed); }
    // Slots the peer shard will export (the recorder reads the same env,
    // default 8); the GUI readiness gate waits for all of them (2026-09-21).
    uint64_t owner_push_slots_expected() const
    {
        if (!owner_push_) {
            return 0;
        }
        static const uint64_t expected = [] {
            const char* env = std::getenv("ORANGE_EXTERNAL_RECORDER_OWNER_PUSH_SLOTS");
            const long parsed = (env && *env) ? std::atol(env) : 8;
            return static_cast<uint64_t>(parsed > 0 ? parsed : 8);
        }();
        return expected;
    }
    uint64_t deferred_release_cap_skips() const { return deferred_cap_skips_.load(std::memory_order_relaxed); }
    uint64_t deferred_release_copy_fallbacks() const { return deferred_copy_fallbacks_.load(std::memory_order_relaxed); }
    uint64_t deferred_release_pending_max() const { return deferred_pending_max_.load(std::memory_order_relaxed); }
    uint64_t owner_pushes() const { return owner_pushes_.load(std::memory_order_relaxed); }
    uint64_t owner_push_fallbacks() const { return owner_push_fallbacks_.load(std::memory_order_relaxed); }
    double owner_push_wait_mean_ms() const { const uint64_t n = owner_pushes(); return n ? owner_push_wait_total_ns_.load(std::memory_order_relaxed) / 1e6 / n : 0.0; }
    double owner_push_wait_max_ms() const { return owner_push_wait_max_ns_.load(std::memory_order_relaxed) / 1e6; }
    double owner_push_done_after_capture_mean_ms() const { const uint64_t n = owner_pushes(); return n ? owner_push_done_after_capture_total_ns_.load(std::memory_order_relaxed) / 1e6 / n : 0.0; }
    double owner_push_done_after_capture_max_ms() const { return owner_push_done_after_capture_max_ns_.load(std::memory_order_relaxed) / 1e6; }
    uint64_t deferred_release_pending() const { return static_cast<uint64_t>(pending_release_count()); }
    // The terms IsDrained() reads, for the GUI's stop-drain diagnostics (read
    // on the GUI thread; never polls the socket).
    std::string drain_state_summary() const
    {
        std::ostringstream out;
        out << "in_flight=" << in_flight_.load(std::memory_order_relaxed)
            << " queue_in=" << GetCountQueueIn()
            << " pending_release=" << pending_release_count()
            << " drain_requested=" << (drain_requested_.load() ? 1 : 0)
            << " frames_acked=" << frames_acked();
        return out.str();
    }
    void RequestRecordingDrain(const char* reason)
    {
        {
            std::lock_guard<std::mutex> lock(drain_request_mutex_);
            drain_requested_ = true;
            drain_reason_ = reason && *reason ? reason : "recording_draining";
        }
        (void)EnqueueFlushTick();
    }
    // Called from the GUI thread at a stop and at a record start, while the
    // worker thread keeps running between recordings. The socket belongs to the
    // worker, so the worker does the reset at the top of its next pass and this
    // waits for it: on return the old connection is closed and its entries are
    // released. Without a worker thread the caller does it. Must not run
    // concurrently with StartThread()/StopThread() (all are GUI-thread calls).
    //
    // No flush tick is queued to wake the worker: its loop never sleeps longer
    // than 1 ms, and a tick could block this thread on a full queue.
    void ResetConnection()
    {
        const uint64_t request = reset_requested_.fetch_add(1, std::memory_order_acq_rel) + 1;
        // One blocked socket call (SO_RCVTIMEO/SO_SNDTIMEO) plus slack for the
        // rest of the pass; capped because the timeout is configurable to 60 s.
        const auto limit = std::chrono::milliseconds(std::min(ack_timeout_ms_, 1750) + 250);
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (reset_done_.load(std::memory_order_acquire) < request) {
            if (!IsMachineOn()) {
                reset_connection_now();
                reset_done_.store(request, std::memory_order_release);
                return;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                std::cerr << "[ExternalIpcRecorder] camera=" << camera_serial_
                          << " connection reset not done after " << limit.count()
                          << " ms (handoff worker busy); it will reset at its next pass" << std::endl;
                return;
            }
            usleep(200);
        }
    }

protected:
    void ThreadRunning() override
    {
        std::cout << "Child Thread Start 0 (ExternalIpcRecorder_Cam_"
                  << camera_serial_ << ")" << std::endl;
        std::chrono::steady_clock::time_point pending_drain_deadline{};
        while (IsMachineOn() || GetCountQueueIn() > 0 || pending_release_count() > 0) {
            // Between passes no frame is in hand and no protocol line is half
            // read; a drain/finalize the last pass owed has been sent.
            const uint64_t reset_request = reset_requested_.load(std::memory_order_acquire);
            if (reset_request != reset_done_.load(std::memory_order_relaxed)) {
                reset_connection_now();
                reset_done_.store(reset_request, std::memory_order_release);
            }
            // Connect and exchange hellos before the first frame, so the
            // recorder creates its encoder now (frame geometry rides in the
            // hello) instead of behind the first FRAME with the next 30 to 50
            // frames backing up behind it. Retried every 250 ms until the
            // recorder's socket is up.
            if (IsMachineOn() && socket_fd_ < 0 && frame_width_ > 0) {
                const auto now = std::chrono::steady_clock::now();
                if (now - last_eager_connect_attempt_ > std::chrono::milliseconds(250)) {
                    last_eager_connect_attempt_ = now;
                    // The session and stream ids come from the supervisor's
                    // environment; read them before the hello, as
                    // detach_frame() does, or the recorder rejects the
                    // identity and exits.
                    refresh_session_from_environment();
                    (void)ensure_connected();
                }
            }
            if (!IsMachineOn()) {
                send_client_drain_control("worker_draining");
            }
            // Also drain while idle with owner push on: the peer shard's
            // STAGE lines arrive after its hello prewarm, before any frame,
            // and the GUI's push-ready gate waits for them (2026-09-21).
            if (deferred_release_ || pending_release_count() > 0 || owner_push_ ||
                (prepare_sent_ && !prepared_.load(std::memory_order_acquire))) {
                poll_protocol_lines(false);
            }
            // in_flight_ is raised before the pop, so IsDrained() never finds
            // the frame in neither place. An empty queue skips both.
            if (GetCountQueueIn() > 0) {
                in_flight_.fetch_add(1, std::memory_order_relaxed);
                WORKER_ENTRY* entry = GetObjectFromQueueIn();
                if (entry) {
                    WorkerFunction(entry);
                }
                in_flight_.fetch_sub(1, std::memory_order_release);
                if (entry) {
                    continue;
                }
            }
            // Shutdown must not wait forever on a recorder that will never
            // send its RELEASE lines (crashed, or a protocol bug). Give it a
            // bounded grace period after the machine is stopped and the queue
            // is empty, then return the held entries to the pool ourselves.
            if (!IsMachineOn() && pending_release_count() > 0) {
                // Every frame has been handed over; the entries still held
                // are in the recorder's NVENC pipeline (registered-source
                // mode). The recorder flushes NVENC only on finalize, and it
                // releases those entries as the flush returns their packets,
                // so send drain+finalize now and keep polling for the RELEASE
                // lines instead of waiting for a release that cannot come.
                if (in_flight_.load(std::memory_order_relaxed) == 0) {
                    send_client_drain_control("worker_drained");
                    send_client_finalize_control("worker_drained");
                }
                const auto now = std::chrono::steady_clock::now();
                if (pending_drain_deadline == std::chrono::steady_clock::time_point{}) {
                    pending_drain_deadline = now + std::chrono::seconds(5);
                } else if (now >= pending_drain_deadline) {
                    log_limited("recorder still holds " +
                                std::to_string(pending_release_count()) +
                                " entries at shutdown; releasing them locally");
                    release_all_pending("shutdown timeout");
                    break;
                }
            }
            if (drain_requested_) {
                OnFlushTick();
                continue;
            }
            usleep(1000);
        }
        if (owner_push_csv_) {
            const uint64_t dropped = owner_push_csv_->counters().dropped_queue_full;
            if (dropped > 0) {
                std::cerr << "[ExternalIpcRecorder] camera=" << camera_serial_ << " owner push csv dropped "
                          << dropped << " rows" << std::endl;
            }
            owner_push_csv_->Retire();
            owner_push_csv_.reset();
            owner_push_csv_folder_.clear();
        }
        if (owner_push_) {
            std::cout << "[ExternalIpcRecorder] camera=" << camera_serial_
                      << " owner push summary: pushes=" << owner_pushes()
                      << " fallbacks=" << owner_push_fallbacks()
                      << " age_fallbacks=" << owner_push_age_fallbacks_.load(std::memory_order_relaxed)
                      << " card_wait_mean_ms=" << (owner_pushes() ? owner_push_card_wait_total_ns_.load(std::memory_order_relaxed) / 1e6 / owner_pushes() : 0.0)
                      << " card_wait_max_ms=" << owner_push_card_wait_max_ns_.load(std::memory_order_relaxed) / 1e6
                      << " slots=" << owner_slots_.size()
                      << " push_wait_mean_ms=" << owner_push_wait_mean_ms()
                      << " push_wait_max_ms=" << owner_push_wait_max_ms()
                      << " done_after_capture_mean_ms=" << owner_push_done_after_capture_mean_ms()
                      << " done_after_capture_max_ms=" << owner_push_done_after_capture_max_ms()
                      << std::endl;
        }
        std::cout << "Child Thread DONE 0 (ExternalIpcRecorder_Cam_"
                  << camera_serial_ << ")" << std::endl;
        send_client_drain_control("worker_drained");
        send_client_finalize_control("worker_drained");
        close_socket();
    }

    void OnFlushTick() override
    {
        if (deferred_release_ || pending_release_count() > 0) {
            poll_protocol_lines(false);
        }
        if (drain_requested_) {
            const bool frames_done =
                in_flight_.load(std::memory_order_relaxed) == 0 &&
                GetCountQueueIn() == 0;
            if (frames_done && pending_release_count() > 0) {
                // Every frame is handed over; what the recorder still holds
                // is its NVENC tail (registered-source mode). It flushes and
                // releases that tail only on finalize, so tell it now
                // instead of waiting for releases that cannot arrive first.
                std::string reason;
                {
                    std::lock_guard<std::mutex> lock(drain_request_mutex_);
                    reason = drain_reason_.empty() ? "recording_drained" : drain_reason_;
                }
                send_client_drain_control(reason.c_str());
                send_client_finalize_control(reason.c_str());
            }
            if (pending_release_count() > 0 || !frames_done) {
                usleep(1000);
                (void)EnqueueFlushTick();
                return;
            }

            std::string reason;
            {
                std::lock_guard<std::mutex> lock(drain_request_mutex_);
                reason = drain_reason_.empty()
                    ? "recording_drained"
                    : drain_reason_;
                drain_requested_ = false;
            }
            send_client_drain_control(reason.c_str());
            send_client_finalize_control(reason.c_str());
        }
    }

    bool WorkerFunction(WORKER_ENTRY* entry) override
    {
        if (!entry) {
            return false;  // defensive; flush ticks arrive via OnFlushTick()
        }
        if (!audit_first_frame_) {
            audit_first_frame_ = true;
            orange::RecordingStartupAudit::Instance().Mark(camera_serial_, "first_frame_submitted",
                "queue_in=" + std::to_string(GetCountQueueIn()), entry->recording_frame_id);
        }
        if (deferred_release_) {
            poll_protocol_lines(false);
        }
        const auto detect_wait_start = std::chrono::steady_clock::now();
        wait_for_detect_priority(entry);
        const double detect_wait_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - detect_wait_start).count();
        bool release_entry_now = true;
        const auto detach_start = std::chrono::steady_clock::now();
        const bool ok = detach_frame(entry, &release_entry_now);
        if (orange::RecordingStartupAudit::Instance().InWindow()) {
            orange::RecordingStartupAudit::Instance().Mark(camera_serial_, "ingress_frame",
                std::string("ok=") + (ok ? "1" : "0") + " queue_in=" + std::to_string(GetCountQueueIn()) +
                " detect_priority_wait_ms=" + std::to_string(detect_wait_ms) +
                " detach_ms=" + std::to_string(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - detach_start).count()) +
                " ready_sync_ms=" + std::to_string(audit_phase_ready_sync_ms_) +
                " export_ms=" + std::to_string(audit_phase_export_ms_) + (audit_phase_export_new_handle_ ? " new_handle=1" : " new_handle=0") +
                " push_ms=" + std::to_string(audit_phase_push_ms_) +
                " send_ms=" + std::to_string(audit_phase_send_ms_) +
                " ack_wait_ms=" + std::to_string(audit_phase_ack_ms_) +
                " pending_release=" + std::to_string(pending_release_count()),
                entry->recording_frame_id);
            audit_phase_export_new_handle_ = false;
        }
        if (ok) {
            if (frames_acked_.fetch_add(1, std::memory_order_relaxed) == 0) {
                orange::RecordingStartupAudit::Instance().Mark(camera_serial_, "first_frame_acked", "", entry->recording_frame_id);
            }
        } else {
            failures_.fetch_add(1, std::memory_order_relaxed);
        }
        if (release_entry_now) {
            release_recording_entry_to_recycle(
                recycle_queue_,
                entry,
                WorkerEntryReleaseContext{camera_serial_.c_str(), threadName});
        }
        if (deferred_release_) {
            poll_protocol_lines(false);
        }
        update_fps();
        return false;
    }

public:
    uint64_t detect_priority_gated_frames() const { return detect_priority_gated_frames_.load(std::memory_order_relaxed); }
    uint64_t detect_priority_waited_frames() const { return detect_priority_waited_frames_.load(std::memory_order_relaxed); }
    uint64_t detect_priority_wait_timeouts() const { return detect_priority_wait_timeouts_.load(std::memory_order_relaxed); }
    uint64_t detect_priority_wait_total_ns() const { return detect_priority_wait_total_ns_.load(std::memory_order_relaxed); }
    uint64_t detect_priority_wait_max_ns() const { return detect_priority_wait_max_ns_.load(std::memory_order_relaxed); }

private:
    // Detect-priority gate for the external recorder path (lever 2b in
    // docs/detect_latency_review_2026_09_03.md). The recorder's detach copy
    // and NVENC input copy otherwise land on the detect die while YOLO is
    // running on the same frame; holding the handoff until YOLO's completion
    // event fires moves those copies into the idle part of the frame period.
    // Mirrors EncoderPreprocessWorker's ORANGE_RECORDING_DETECT_PRIORITY gate
    // but waits on completion rather than input-ready, because the copies
    // contend with inference, not just preprocess. Frames never dispatched to
    // YOLO pass through untouched; a wait longer than the timeout is counted
    // and released so recording never stalls behind a stuck detector.
    void wait_for_detect_priority(WORKER_ENTRY* entry)
    {
        if (!detect_priority_gate_ || !entry || !entry->yolo_dispatched) {
            return;
        }
        detect_priority_gated_frames_.fetch_add(1, std::memory_order_relaxed);
        auto yolo_done = [&]() {
            if (entry->detections_ready.load(std::memory_order_acquire)) {
                return true;
            }
            if (!entry->yolo_completion_event ||
                !entry->yolo_completion_event_recorded.load(std::memory_order_acquire)) {
                return false;
            }
            const cudaError_t status = cudaEventQuery(*entry->yolo_completion_event);
            if (status == cudaSuccess) {
                return true;
            }
            if (status == cudaErrorNotReady) {
                return false;
            }
            cudaGetLastError();
            log_limited(std::string("detect-priority completion event query failed: ") +
                        cudaGetErrorString(status));
            return true;
        };
        if (yolo_done()) {
            return;
        }
        const auto wait_start = std::chrono::steady_clock::now();
        bool timed_out = false;
        while (!yolo_done()) {
            const uint64_t elapsed_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - wait_start).count());
            if (elapsed_ns >= kExternalDetectPriorityWaitTimeoutNs) {
                timed_out = true;
                break;
            }
            std::this_thread::sleep_for(kExternalDetectPriorityWaitPollInterval);
        }
        const uint64_t wait_ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - wait_start).count());
        detect_priority_waited_frames_.fetch_add(1, std::memory_order_relaxed);
        detect_priority_wait_total_ns_.fetch_add(wait_ns, std::memory_order_relaxed);
        uint64_t observed_max = detect_priority_wait_max_ns_.load(std::memory_order_relaxed);
        while (wait_ns > observed_max &&
               !detect_priority_wait_max_ns_.compare_exchange_weak(
                   observed_max, wait_ns, std::memory_order_relaxed)) {
        }
        if (timed_out) {
            detect_priority_wait_timeouts_.fetch_add(1, std::memory_order_relaxed);
            log_limited("detect-priority wait timed out for recording_frame " +
                        std::to_string(entry->recording_frame_id) +
                        " wait_ns=" + std::to_string(wait_ns));
        }
    }

    static constexpr uint64_t kExternalDetectPriorityWaitTimeoutNs = 50ULL * 1000ULL * 1000ULL;
    static constexpr auto kExternalDetectPriorityWaitPollInterval = std::chrono::microseconds(50);

    static std::string handle_to_hex(const cudaIpcMemHandle_t& handle)
    {
        const auto* bytes = reinterpret_cast<const unsigned char*>(&handle);
        std::ostringstream out;
        out << std::hex << std::setfill('0');
        for (size_t i = 0; i < sizeof(cudaIpcMemHandle_t); ++i) {
            out << std::setw(2) << static_cast<unsigned int>(bytes[i]);
        }
        return out.str();
    }

    static int resolve_ack_timeout_ms()
    {
        const char* env = std::getenv("ORANGE_EXTERNAL_RECORDER_ACK_TIMEOUT_MS");
        if (!env || !*env) {
            return 1000;
        }
        char* end = nullptr;
        const long parsed = std::strtol(env, &end, 10);
        if (end == env || *end != '\0' || parsed < 1 || parsed > 60000) {
            std::cerr << "[ExternalIpcRecorder] Ignoring invalid "
                      << "ORANGE_EXTERNAL_RECORDER_ACK_TIMEOUT_MS='" << env
                      << "', using 1000" << std::endl;
            return 1000;
        }
        return static_cast<int>(parsed);
    }

    std::string resolve_session_id() const
    {
        const std::string per_camera_env =
            "ORANGE_EXTERNAL_RECORDER_SESSION_ID_CAM_" + camera_serial_;
        if (std::string value = ::orange::external_recorder::LookupEndpointSetting(per_camera_env); !value.empty()) {
            return value;
        }
        if (std::string value = ::orange::external_recorder::LookupEndpointSetting("ORANGE_EXTERNAL_RECORDER_SESSION_ID"); !value.empty()) {
            return value;
        }
        return "external_ipc_" + camera_serial_;
    }

    std::string resolve_socket_path() const
    {
        const std::string per_camera_env =
            "ORANGE_EXTERNAL_RECORDER_SOCKET_CAM_" + camera_serial_;
        if (std::string path = ::orange::external_recorder::LookupEndpointSetting(per_camera_env); !path.empty()) {
            return path;
        }
        if (std::string path = ::orange::external_recorder::LookupEndpointSetting("ORANGE_EXTERNAL_RECORDER_SOCKET"); !path.empty()) {
            return path;
        }
        return "/tmp/orange_external_recorder_" + camera_serial_ + ".sock";
    }

    void close_socket()
    {
        if (socket_fd_ >= 0) {
            close(socket_fd_);
            socket_fd_ = -1;
        }
        receive_buffer_.clear();
        client_hello_sent_ = false;
        client_drain_sent_ = false;
        client_finalize_sent_ = false;
        prepare_sent_ = false;
        prepared_.store(false, std::memory_order_release);
    }

    bool ensure_connected()
    {
        if (socket_fd_ >= 0) {
            return true;
        }

        socket_fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
        if (socket_fd_ < 0) {
            log_limited("socket() failed: " + std::string(std::strerror(errno)));
            return false;
        }

        timeval timeout{};
        timeout.tv_sec = ack_timeout_ms_ / 1000;
        timeout.tv_usec = (ack_timeout_ms_ % 1000) * 1000;
        setsockopt(socket_fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(socket_fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (socket_path_.size() >= sizeof(addr.sun_path)) {
            log_limited("Socket path too long: " + socket_path_);
            close_socket();
            return false;
        }
        std::strncpy(addr.sun_path, socket_path_.c_str(), sizeof(addr.sun_path) - 1);
        if (connect(socket_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            log_limited("connect(" + socket_path_ + ") failed: " +
                        std::string(std::strerror(errno)));
            close_socket();
            return false;
        }
        std::cout << "[ExternalIpcRecorder] Connected camera " << camera_serial_
                  << " to " << socket_path_ << std::endl;
        orange::RecordingStartupAudit::Instance().Mark(camera_serial_, "full_frame_recorder_connected", "socket=" + socket_path_);
        if (!read_recorder_hello()) {
            close_socket();
            return false;
        }
        orange::RecordingStartupAudit::Instance().Mark(camera_serial_, "full_frame_recorder_hello_done");
        if (!send_prepare_manifest()) {
            close_socket();
            return false;
        }
        return true;
    }

    // PREPARE handshake: export every pool buffer's CUDA IPC handle now (this
    // also fills handle_cache_, the cache detach_frame() uses) and send one
    // PREPARE line per buffer. The recorder imports them and answers PREPARED;
    // the GUI readiness gate waits for that before enabling recording.
    void reset_owner_slots_for_new_session()
    {
        std::lock_guard<std::mutex> lock(owner_mutex_);
        size_t closed = 0;
        if (!owner_slots_.empty() && source_gpu_id_ >= 0) {
            cudaSetDevice(source_gpu_id_);
        }
        for (auto& slot : owner_slots_) {
            if (slot.ptr) {
                if (cudaIpcCloseMemHandle(slot.ptr) == cudaSuccess) {
                    ++closed;
                }
                slot.ptr = nullptr;
            }
        }
        (void)cudaGetLastError();
        if (!owner_slots_.empty()) {
            std::cout << "[ExternalIpcRecorder] camera=" << camera_serial_
                      << " owner push: released " << closed << "/" << owner_slots_.size()
                      << " staging slots from the previous recorder session" << std::endl;
        }
        owner_slots_.clear();
        owner_free_.clear();
        owner_peer_shard_id_ = -1;
        owner_shard_count_ = 0;
        owner_slots_imported_.store(0, std::memory_order_relaxed);
    }

    bool send_prepare_manifest()
    {
        std::vector<std::pair<unsigned char*, size_t>> buffers;
        {
            std::lock_guard<std::mutex> lock(pool_buffers_mutex_);
            buffers = pool_buffers_;
        }
        prepared_.store(false, std::memory_order_release);
        prepared_count_.store(0, std::memory_order_relaxed);
        prepare_failed_.store(0, std::memory_order_relaxed);
        prepare_expected_.store(buffers.size(), std::memory_order_relaxed);
        prepare_sent_ = false;
        // A new recorder process stages its slots from scratch. Drop the
        // previous session's imported slots (they point into a process that
        // has exited), so the free list holds each index once and the GUI
        // full-slot gate counts only this recorder's imports.
        reset_owner_slots_for_new_session();
        if (buffers.empty()) {
            return true;  // nothing announced (e.g. no pool): the gate does not wait
        }
        ++prepare_generation_;
        const auto start = std::chrono::steady_clock::now();
        if (source_gpu_id_ >= 0) {
            cudaSetDevice(source_gpu_id_);
        }
        size_t exported_now = 0;
        const std::string session = orange::external_recorder::ipc::token_value(session_id_);
        const std::string stream = orange::external_recorder::ipc::token_value(stream_id_);
        for (size_t i = 0; i < buffers.size(); ++i) {
            unsigned char* ptr = buffers[i].first;
            std::string hex;
            auto it = handle_cache_.find(ptr);
            if (it == handle_cache_.end()) {
                cudaIpcMemHandle_t handle{};
                const cudaError_t status = cudaIpcGetMemHandle(&handle, static_cast<void*>(ptr));
                if (status != cudaSuccess) {
                    log_limited(std::string("PREPARE: cudaIpcGetMemHandle failed: ") + cudaGetErrorString(status));
                    prepare_failed_.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                hex = handle_to_hex(handle);
                handle_cache_.emplace(ptr, hex);
                ++exported_now;
            } else {
                hex = it->second;
            }
            // TEST ONLY (ORANGE_EXTERNAL_RECORDER_PREPARE_FAULT_INJECT=1, from the
            // app config key recording.external_ipc.prepare_fault_inject): corrupt
            // the first buffer's handle so the recorder reports one failed import
            // and the strict GUI readiness gate has to refuse the start.
            static const bool fault_inject =
                recording_ingress_env_flag_enabled("ORANGE_EXTERNAL_RECORDER_PREPARE_FAULT_INJECT", false);
            if (fault_inject && i == 0) {
                hex = std::string("zz") + hex.substr(2);
                orange::RecordingStartupAudit::Instance().Mark(camera_serial_, "prepare_fault_injected", "buffer=0");
            }
            const std::string line =
                std::string(orange::external_recorder::ipc::kPrepareKind) + " " + session + " " + stream + " " +
                std::to_string(prepare_generation_) + " " + std::to_string(i) + " " +
                std::to_string(buffers.size()) + " " + std::to_string(buffers[i].second) + " " +
                std::to_string(source_gpu_id_) + " " + hex + "\n";
            if (!send_all(line)) {
                log_limited("PREPARE: send failed: " + std::string(std::strerror(errno)));
                return false;
            }
        }
        prepare_sent_ = true;
        orange::RecordingStartupAudit::Instance().Mark(camera_serial_, "prepare_manifest_sent",
            "buffers=" + std::to_string(buffers.size()) + " exported_now=" + std::to_string(exported_now) +
            " generation=" + std::to_string(prepare_generation_) + " ms=" +
            std::to_string(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count()));
        return true;
    }

    bool send_all(const std::string& data)
    {
        const char* cursor = data.data();
        size_t remaining = data.size();
        while (remaining > 0) {
            const ssize_t written = send(socket_fd_, cursor, remaining, MSG_NOSIGNAL);
            if (written <= 0) {
                return false;
            }
            cursor += written;
            remaining -= static_cast<size_t>(written);
        }
        return true;
    }

    bool read_protocol_line(std::string* line, bool blocking, bool* timed_out)
    {
        if (timed_out) {
            *timed_out = false;
        }
        if (!line) {
            return false;
        }
        while (receive_buffer_.find('\n') == std::string::npos) {
            char ch = '\0';
            const int flags = blocking ? 0 : MSG_DONTWAIT;
            const ssize_t n = recv(socket_fd_, &ch, 1, flags);
            if (n == 0) {
                return false;
            }
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    if (blocking) {
                        // A wait that times out after the drain was requested
                        // is the recorder finalizing (NVENC flush, MP4
                        // trailer of an hour-long file takes more than the
                        // 1 s ACK budget) and the ACK still arrives; count it
                        // apart from the in-recording ACK timeouts the
                        // validator gates on (2026-09-23: 1-hour soak, all
                        // 360005 frames acked, one drain-phase timeout per camera).
                        bool draining = false;
                        {
                            std::lock_guard<std::mutex> lock(drain_request_mutex_);
                            draining = drain_requested_;
                        }
                        if (draining) {
                            drain_ack_timeouts_.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            ack_timeouts_.fetch_add(1, std::memory_order_relaxed);
                        }
                        if (timed_out) {
                            *timed_out = true;
                        }
                    }
                }
                return false;
            }
            receive_buffer_.push_back(ch);
            if (receive_buffer_.size() > 4096) {
                log_limited("external IPC protocol line exceeded 4096 bytes");
                return false;
            }
        }

        const size_t newline = receive_buffer_.find('\n');
        *line = receive_buffer_.substr(0, newline);
        receive_buffer_.erase(0, newline + 1);
        return true;
    }

    bool handle_release_line(uint64_t recording_frame_id)
    {
        WORKER_ENTRY* released_entry = nullptr;
        {
            std::lock_guard<std::mutex> lock(pending_release_mutex_);
            auto it = pending_release_entries_.find(recording_frame_id);
            if (it == pending_release_entries_.end()) {
                return false;
            }
            released_entry = it->second;
            pending_release_entries_.erase(it);
        }
        release_recording_entry_to_recycle(
            recycle_queue_,
            released_entry,
            WorkerEntryReleaseContext{camera_serial_.c_str(), "external_ipc_release"});
        if (frames_released_.fetch_add(1, std::memory_order_relaxed) == 0) {
            std::cout << "[ExternalIpcRecorder] camera=" << camera_serial_
                      << " first deferred RELEASE received for recording_frame "
                      << recording_frame_id << std::endl;
        }
        return true;
    }

    // STAGE <shard_id> <shard_count> <gpu> <index> <handle_hex> <bytes>:
    // import the recorder's slot on the source GPU (the push is issued from
    // there) with peer access to the slot's GPU.
    bool handle_stage_line(const std::string& line)
    {
        std::istringstream in(line);
        std::string kind;
        int shard_id = -1;
        size_t shard_count = 0;
        int gpu = -1;
        size_t index = 0;
        std::string handle_hex;
        size_t bytes = 0;
        uint64_t gop_route_offset = 0;
        in >> kind >> shard_id >> shard_count >> gpu >> index >> handle_hex >> bytes;
        if (!in || handle_hex.size() != sizeof(cudaIpcMemHandle_t) * 2 || gpu < 0 || shard_count == 0) {
            log_limited("malformed STAGE line: " + line);
            return false;
        }
        if (!owner_push_) {
            log_limited("recorder exported owner-push slots but ORANGE_EXTERNAL_RECORDER_OWNER_PUSH is off; ignoring");
            return true;
        }
        cudaIpcMemHandle_t handle{};
        auto* raw = reinterpret_cast<unsigned char*>(&handle);
        for (size_t i = 0; i < sizeof(cudaIpcMemHandle_t); ++i) {
            raw[i] = static_cast<unsigned char>(std::strtoul(handle_hex.substr(i * 2, 2).c_str(), nullptr, 16));
        }
        if (source_gpu_id_ >= 0) {
            cudaSetDevice(source_gpu_id_);
        }
        const cudaError_t peer_status = cudaDeviceEnablePeerAccess(gpu, 0);
        if (peer_status != cudaSuccess && peer_status != cudaErrorPeerAccessAlreadyEnabled) {
            log_limited(std::string("owner push: cudaDeviceEnablePeerAccess failed: ") + cudaGetErrorString(peer_status));
            return false;
        }
        (void)cudaGetLastError();
        void* ptr = nullptr;
        const auto ipc_open_start = std::chrono::steady_clock::now();
        const cudaError_t open_status = cudaIpcOpenMemHandle(&ptr, handle, cudaIpcMemLazyEnablePeerAccess);
        const double ipc_open_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ipc_open_start).count();
        if (open_status != cudaSuccess) {
            log_limited(std::string("owner push: cudaIpcOpenMemHandle failed: ") + cudaGetErrorString(open_status));
            return false;
        }
        if (!(in >> gop_route_offset)) {
            gop_route_offset = 0;  // older recorder: no offset token
        }
        // Warm the push path into this slot now, while no frame is flowing
        // (STAGE lines arrive during preparation, before the readiness gate
        // lets recording start). Without this the session's first pushed GOP
        // performs the first-touch writes into freshly imported peer memory,
        // creates the push stream and event, and on card A that first push
        // coincided with NIC packet loss on camera frame 28 in 2 of 5 runs on
        // 2026-10-07 (one lost frame per run, always at the first push).
        // The warm copy runs under the same per-card lock and chunking as a
        // real push; a failure leaves the slot usable and only logs.
        const OwnerSlot imported{gpu, index, ptr, bytes};
        if (owner_push_warm_) {
            warm_owner_push_slot(imported, shard_id);
        }
        std::lock_guard<std::mutex> lock(owner_mutex_);
        owner_gop_route_offset_ = gop_route_offset;
        if (owner_slots_.size() <= index) {
            owner_slots_.resize(index + 1);
        }
        owner_slots_[index] = imported;
        owner_free_.push_back(index);
        owner_slots_imported_.fetch_add(1, std::memory_order_relaxed);
        orange::RecordingStartupAudit::Instance().Mark(camera_serial_, "staging_slot_imported",
            "slot=" + std::to_string(index) + " gpu=" + std::to_string(gpu) + " shard=" + std::to_string(shard_id) +
            " imported=" + std::to_string(owner_slots_imported_.load(std::memory_order_relaxed)) +
            " ipc_open_ms=" + std::to_string(ipc_open_ms) + " peer_access_ms_included=0");
        owner_peer_shard_id_ = shard_id;
        owner_shard_count_ = shard_count;
        if (owner_free_.size() == 1) {
            std::cout << "[ExternalIpcRecorder] camera=" << camera_serial_
                      << " owner push: first staging slot imported (shard " << shard_id
                      << " of " << shard_count << ", gpu " << gpu << ", " << bytes << " bytes)" << std::endl;
        }
        return true;
    }

    // Per-card push serialization (2026-09-20): two dies of the same A16
    // pushing at the same instant (which the PTP gate produces on every peer
    // frame) drove hundreds of thousands of NIC rx discards and ~1 % camera
    // frame gaps; one push at a time per card at the same duty was clean. The
    // card is identified from the die's PCI bus number (dies of one card sit
    // behind one switch: buses 0x2f-0x32 and 0x45-0x48 on pancake0).
    static std::mutex* card_push_mutex_for(int gpu)
    {
        static std::mutex registry_mutex;
        // The dies of one A16 sit behind one PCIe switch: key the lock on the
        // switch's upstream port, three levels above the die in sysfs
        // (pancake0: 2f..32 -> 2d:00.0, 45..48 -> 43:00.0). Fall back to the
        // die's own address when sysfs is unavailable.
        // Fail closed: a die whose card cannot be established gets no lock,
        // and the caller then uses the validated pull path instead of
        // pushing unserialized (review, 2026-09-20).
        char bus_id[32] = {0};
        if (cudaDeviceGetPCIBusId(bus_id, sizeof(bus_id), gpu) != cudaSuccess) {
            (void)cudaGetLastError();
            return nullptr;
        }
        // CUDA prints hex upper-case ("0000:2F:00.0"); sysfs names are lower-case.
        for (char* c = bus_id; *c; ++c) {
            *c = static_cast<char>(std::tolower(static_cast<unsigned char>(*c)));
        }
        std::error_code ec;
        std::filesystem::path dev = std::filesystem::canonical(
            std::filesystem::path("/sys/bus/pci/devices") / bus_id, ec);
        if (ec) {
            return nullptr;
        }
        std::filesystem::path up = dev.parent_path().parent_path().parent_path();
        const std::string key = up.filename().string();
        if (key.empty() || key.rfind("0000:", 0) != 0) {
            return nullptr;  // not a PCI bridge address: topology not understood
        }
        static std::map<std::string, std::unique_ptr<std::mutex>> registry_by_key;
        std::lock_guard<std::mutex> lock(registry_mutex);
        auto& entry = registry_by_key[key];
        if (!entry) {
            entry = std::make_unique<std::mutex>();
        }
        return entry.get();
    }
    std::atomic<uint64_t> owner_push_card_wait_total_ns_{0};
    std::atomic<uint64_t> owner_push_card_wait_max_ns_{0};

    // Owner push for one frame: returns the slot index used, or -1 when the
    // frame is not routed to the peer shard, no slot is free, or pushing is
    // off. The source buffer is ready (the caller synchronized its ready
    // event) and stays owned by this process until the push has completed.
    // The push stream and completion event, created once on the source GPU
    // (the caller has set the device). Audited with the frame that triggered
    // the creation (0 during preparation).
    bool ensure_owner_push_stream(uint64_t recording_frame_id)
    {
        if (owner_push_stream_) {
            return true;
        }
        orange::RecordingStartupAudit::Instance().Mark(camera_serial_, "owner_push_stream_create_start", "", recording_frame_id);
        int lowest = 0, highest = 0;
        cudaDeviceGetStreamPriorityRange(&lowest, &highest);
        const bool stream_ok =
            cudaStreamCreateWithPriority(&owner_push_stream_, cudaStreamNonBlocking, lowest) == cudaSuccess &&
            cudaEventCreateWithFlags(&owner_push_done_, cudaEventDisableTiming | cudaEventBlockingSync) == cudaSuccess;
        orange::RecordingStartupAudit::Instance().Mark(camera_serial_, "owner_push_stream_create_done", stream_ok ? "ok" : "failed", recording_frame_id);
        if (!stream_ok) {
            (void)cudaGetLastError();
            owner_push_stream_ = nullptr;
            owner_push_done_ = nullptr;
        }
        return stream_ok;
    }

    // One full-size, chunked peer copy from a scratch buffer on the source
    // GPU into a freshly imported slot, serialized per card like a real push
    // and waited on with the push event. Runs on the handoff thread during
    // preparation (same thread that pushes), so no stream races.
    void warm_owner_push_slot(const OwnerSlot& slot, int shard_id)
    {
        if (source_gpu_id_ < 0 || !slot.ptr || slot.bytes == 0) {
            return;
        }
        const auto warm_start = std::chrono::steady_clock::now();
        cudaSetDevice(source_gpu_id_);
        if (!ensure_owner_push_stream(0)) {
            log_limited("owner push warm-up: stream/event creation failed; slot " +
                        std::to_string(slot.index) + " left cold");
            return;
        }
        if (!owner_warm_src_ || owner_warm_src_bytes_ < slot.bytes) {
            if (owner_warm_src_) {
                (void)cudaFree(owner_warm_src_);
                owner_warm_src_ = nullptr;
                owner_warm_src_bytes_ = 0;
            }
            // The warm-up copy covers the whole NV12 slot, chroma included,
            // and per-frame pushes only rewrite luma: fill with 128 so the
            // slot's chroma stays neutral grey (0 encodes as green).
            void* scratch = nullptr;
            if (cudaMalloc(&scratch, slot.bytes) != cudaSuccess ||
                cudaMemset(scratch, 128, slot.bytes) != cudaSuccess) {
                (void)cudaGetLastError();
                if (scratch) {
                    (void)cudaFree(scratch);
                }
                log_limited("owner push warm-up: scratch allocation failed; slots left cold");
                return;
            }
            owner_warm_src_ = scratch;
            owner_warm_src_bytes_ = slot.bytes;
        }
        std::mutex* card_mutex = card_push_mutex_for(source_gpu_id_);
        std::unique_lock<std::mutex> card_lock;
        if (card_mutex) {
            card_lock = std::unique_lock<std::mutex>(*card_mutex);
        }
        cudaError_t copy_status = cudaSuccess;
        const size_t total = slot.bytes;
        const size_t chunk = owner_push_chunk_bytes_ > 0 ? owner_push_chunk_bytes_ : total;
        for (size_t offset = 0; offset < total && copy_status == cudaSuccess; offset += chunk) {
            const size_t n = std::min(chunk, total - offset);
            copy_status = cudaMemcpyPeerAsync(
                static_cast<unsigned char*>(slot.ptr) + offset, slot.gpu,
                static_cast<unsigned char*>(owner_warm_src_) + offset, source_gpu_id_, n, owner_push_stream_);
        }
        cudaError_t sync_status = copy_status;
        if (copy_status == cudaSuccess) {
            sync_status = cudaEventRecord(owner_push_done_, owner_push_stream_);
            if (sync_status == cudaSuccess) {
                sync_status = cudaEventSynchronize(owner_push_done_);
            }
        }
        if (sync_status != cudaSuccess) {
            (void)cudaStreamSynchronize(owner_push_stream_);
            (void)cudaGetLastError();
            log_limited(std::string("owner push warm-up: copy into slot ") + std::to_string(slot.index) +
                        " failed: " + cudaGetErrorString(sync_status) + " (slot left cold)");
            return;
        }
        const double warm_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - warm_start).count();
        const uint64_t warmed = owner_slots_warmed_.fetch_add(1, std::memory_order_relaxed) + 1;
        orange::RecordingStartupAudit::Instance().Mark(camera_serial_, "staging_slot_warmed",
            "slot=" + std::to_string(slot.index) + " gpu=" + std::to_string(slot.gpu) + " shard=" + std::to_string(shard_id) +
            " bytes=" + std::to_string(slot.bytes) + " warm_ms=" + std::to_string(warm_ms) +
            " warmed=" + std::to_string(warmed));
        if (warmed == 1) {
            std::cout << "[ExternalIpcRecorder] camera=" << camera_serial_
                      << " owner push: first staging slot warmed (slot " << slot.index
                      << ", gpu " << slot.gpu << ", " << slot.bytes << " bytes, "
                      << warm_ms << " ms incl. stream creation)" << std::endl;
        }
    }

    int owner_push_frame(WORKER_ENTRY* entry, unsigned char* source_ptr, uint64_t gop_index)
    {
        if (!owner_push_ || !entry->pool_nv12_layout || source_gpu_id_ < 0) {
            return -1;
        }
        if (owner_push_max_age_ms_ > 0.0 && entry->timestamp_sys > 0) {
            timespec now{};
            clock_gettime(CLOCK_REALTIME, &now);
            const uint64_t now_ns = static_cast<uint64_t>(now.tv_sec) * 1000000000ull + static_cast<uint64_t>(now.tv_nsec);
            const double age_ms = now_ns > entry->timestamp_sys ? static_cast<double>(now_ns - entry->timestamp_sys) / 1e6 : 0.0;
            if (age_ms > owner_push_max_age_ms_ ||
                (owner_push_deadline_ms_ > 0.0 && age_ms + owner_push_transfer_allowance_ms_ > owner_push_deadline_ms_)) {
                owner_push_age_fallbacks_.fetch_add(1, std::memory_order_relaxed);
                owner_push_csv_row("too_old", entry, 0, 0, age_ms, -1, -1);
                return -1;
            }
        }
        OwnerSlot slot;
        {
            std::lock_guard<std::mutex> lock(owner_mutex_);
            if (owner_slots_.empty() || owner_shard_count_ == 0 || owner_peer_shard_id_ < 0) {
                return -1;
            }
            // Mirror the recorder's routing: shard = (gop_index + offset) % shard_count.
            if (static_cast<int>((gop_index + owner_gop_route_offset_) % owner_shard_count_) != owner_peer_shard_id_) {
                return -1;
            }
            if (owner_free_.empty()) {
                owner_push_fallbacks_.fetch_add(1, std::memory_order_relaxed);
                owner_push_csv_row("no_slot", entry, 0, 0, 0.0, -1, -1);
                return -1;
            }
            slot = owner_slots_[owner_free_.back()];
            owner_free_.pop_back();
        }
        if (slot.bytes < entry->source_buffer_bytes) {
            log_limited("owner push: slot smaller than the frame; falling back");
            std::lock_guard<std::mutex> lock(owner_mutex_);
            owner_free_.push_back(slot.index);
            return -1;
        }
        cudaSetDevice(source_gpu_id_);
        if (!ensure_owner_push_stream(entry->recording_frame_id)) {
            log_limited("owner push: stream/event creation failed; falling back");
            std::lock_guard<std::mutex> lock(owner_mutex_);
            owner_free_.push_back(slot.index);
            return -1;
        }
        // One push at a time per card; re-check freshness after the wait.
        const auto card_wait_start = std::chrono::steady_clock::now();
        std::mutex* card_mutex = card_push_mutex_for(source_gpu_id_);
        if (!card_mutex) {
            log_limited("owner push: cannot establish which card gpu " + std::to_string(source_gpu_id_) +
                        " belongs to; owner push disabled for this camera (pull path)");
            owner_push_ = false;
            std::lock_guard<std::mutex> lock(owner_mutex_);
            owner_free_.push_back(slot.index);
            return -1;
        }
        std::unique_lock<std::mutex> card_lock(*card_mutex);
        {
            const uint64_t card_wait_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - card_wait_start).count());
            owner_push_card_wait_total_ns_.fetch_add(card_wait_ns, std::memory_order_relaxed);
            uint64_t seen_w = owner_push_card_wait_max_ns_.load(std::memory_order_relaxed);
            while (card_wait_ns > seen_w && !owner_push_card_wait_max_ns_.compare_exchange_weak(seen_w, card_wait_ns, std::memory_order_relaxed)) {}
        }
        if (owner_push_max_age_ms_ > 0.0 && entry->timestamp_sys > 0) {
            timespec now{};
            clock_gettime(CLOCK_REALTIME, &now);
            const uint64_t now_ns = static_cast<uint64_t>(now.tv_sec) * 1000000000ull + static_cast<uint64_t>(now.tv_nsec);
            const double age_ms = now_ns > entry->timestamp_sys ? static_cast<double>(now_ns - entry->timestamp_sys) / 1e6 : 0.0;
            if (age_ms > owner_push_max_age_ms_ ||
                (owner_push_deadline_ms_ > 0.0 && age_ms + owner_push_transfer_allowance_ms_ > owner_push_deadline_ms_)) {
                card_lock.unlock();
                owner_push_age_fallbacks_.fetch_add(1, std::memory_order_relaxed);
                owner_push_csv_row("too_old_after_card_wait", entry, 0, 0, static_cast<double>(now_ns - entry->timestamp_sys) / 1e6, -1, -1);
                std::lock_guard<std::mutex> lock(owner_mutex_);
                owner_free_.push_back(slot.index);
                return -1;
            }
        }
        const auto push_start = std::chrono::steady_clock::now();
        cudaError_t copy_status = cudaSuccess;
        const size_t total = static_cast<size_t>(entry->source_buffer_bytes);
        const size_t chunk = owner_push_chunk_bytes_ > 0 ? owner_push_chunk_bytes_ : total;
        for (size_t offset = 0; offset < total && copy_status == cudaSuccess; offset += chunk) {
            const size_t n = std::min(chunk, total - offset);
            copy_status = cudaMemcpyPeerAsync(
                static_cast<unsigned char*>(slot.ptr) + offset, slot.gpu,
                source_ptr + offset, source_gpu_id_, n, owner_push_stream_);
        }
        if (copy_status != cudaSuccess) {
            log_limited(std::string("owner push: cudaMemcpyPeerAsync failed: ") + cudaGetErrorString(copy_status));
            // Earlier chunks of this frame may still be in flight on the
            // stream: drain them before the slot or the source buffer can be
            // reused. If the drain itself fails, quarantine the slot (never
            // return it) rather than risk a write into a reused buffer.
            if (cudaStreamSynchronize(owner_push_stream_) == cudaSuccess) {
                std::lock_guard<std::mutex> lock(owner_mutex_);
                owner_free_.push_back(slot.index);
            } else {
                (void)cudaGetLastError();
                log_limited("owner push: stream drain failed after a chunk error; slot " +
                            std::to_string(slot.index) + " quarantined");
            }
            return -1;
        }
        const cudaError_t record_status = cudaEventRecord(owner_push_done_, owner_push_stream_);
        const cudaError_t sync_status = record_status == cudaSuccess
            ? cudaEventSynchronize(owner_push_done_) : record_status;
        if (sync_status != cudaSuccess) {
            log_limited(std::string("owner push: completion wait failed: ") + cudaGetErrorString(sync_status));
            (void)cudaGetLastError();
            // The copy's state is unknown: the slot stays out of circulation.
            // The source may still be read: drain the stream before anyone
            // reuses it, and if even that fails, retain the source entry
            // (never recycle it) and stop pushing.
            if (cudaStreamSynchronize(owner_push_stream_) == cudaSuccess) {
                log_limited("owner push: slot " + std::to_string(slot.index) + " quarantined; stream drained, source safe");
                return -1;
            }
            (void)cudaGetLastError();
            owner_push_ = false;
            log_limited("owner push: stream drain failed; slot " + std::to_string(slot.index) +
                        " quarantined, source entry retained, owner push disabled for this camera");
            return -2;  // caller: send the frame unstaged and never recycle this entry
        }
        const auto push_done = std::chrono::steady_clock::now();
        const uint64_t wait_ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(push_done - push_start).count());
        {
            timespec rt{};
            clock_gettime(CLOCK_REALTIME, &rt);
            const uint64_t rt_ns = static_cast<uint64_t>(rt.tv_sec) * 1000000000ull + static_cast<uint64_t>(rt.tv_nsec);
            const double age_ms = (entry->timestamp_sys > 0 && rt_ns > entry->timestamp_sys)
                ? static_cast<double>(rt_ns - entry->timestamp_sys) / 1e6 : 0.0;
            owner_push_csv_row("push", entry,
                               static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(push_start.time_since_epoch()).count()),
                               static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(push_done.time_since_epoch()).count()),
                               age_ms, static_cast<int>(slot.index), slot.gpu);
        }
        owner_push_wait_total_ns_.fetch_add(wait_ns, std::memory_order_relaxed);
        uint64_t seen = owner_push_wait_max_ns_.load(std::memory_order_relaxed);
        while (wait_ns > seen && !owner_push_wait_max_ns_.compare_exchange_weak(seen, wait_ns, std::memory_order_relaxed)) {}
        if (entry->timestamp_sys > 0) {
            timespec now{};
            clock_gettime(CLOCK_REALTIME, &now);
            const uint64_t now_ns = static_cast<uint64_t>(now.tv_sec) * 1000000000ull + static_cast<uint64_t>(now.tv_nsec);
            const uint64_t after_ns = now_ns > entry->timestamp_sys ? now_ns - entry->timestamp_sys : 0;
            owner_push_done_after_capture_total_ns_.fetch_add(after_ns, std::memory_order_relaxed);
            uint64_t seen_after = owner_push_done_after_capture_max_ns_.load(std::memory_order_relaxed);
            while (after_ns > seen_after && !owner_push_done_after_capture_max_ns_.compare_exchange_weak(seen_after, after_ns, std::memory_order_relaxed)) {}
        }
        if (owner_pushes_.fetch_add(1, std::memory_order_relaxed) == 0) {
            orange::RecordingStartupAudit::Instance().Mark(camera_serial_, "first_owner_push_done",
                "gpu=" + std::to_string(slot.gpu) + " slot=" + std::to_string(slot.index) + " push_ms=" + std::to_string(wait_ns / 1e6),
                entry->recording_frame_id);
            std::cout << "[ExternalIpcRecorder] camera=" << camera_serial_
                      << " owner push: first frame pushed to gpu " << slot.gpu << " slot " << slot.index
                      << " in " << (wait_ns / 1e6) << " ms" << std::endl;
        }
        return static_cast<int>(slot.index);
    }

    bool handle_protocol_line(const std::string& line,
                              uint64_t expected_ack_frame_id,
                              bool* matched_expected_ack,
                              bool* ack_deferred_release)
    {
        if (matched_expected_ack) {
            *matched_expected_ack = false;
        }
        if (ack_deferred_release) {
            *ack_deferred_release = false;
        }
        if (orange::external_recorder::ipc::starts_with_kind(
                line,
                orange::external_recorder::ipc::kRecorderStatusKind)) {
            orange::external_recorder::ipc::RecorderStatusFields status;
            if (!orange::external_recorder::ipc::parse_recorder_status_line(
                    line,
                    &status)) {
                log_limited("invalid external recorder status protocol line: " +
                            status.error + " line='" + line + "'");
                return false;
            }
            recorder_status_messages_received_.fetch_add(
                1,
                std::memory_order_relaxed);
            return true;
        }
        if (line.rfind("STAGE ", 0) == 0) {
            return handle_stage_line(line);
        }
        if (line.rfind("PREPARED ", 0) == 0) {
            std::istringstream pin(line);
            std::string kind, session, stream;
            uint64_t generation = 0, imported = 0, failed = 0;
            pin >> kind >> session >> stream >> generation >> imported >> failed;
            if (!pin) {
                log_limited("malformed PREPARED line: " + line);
                return false;
            }
            if (generation != prepare_generation_) {
                log_limited("ignoring stale PREPARED (generation " + std::to_string(generation) + ")");
                return true;
            }
            prepared_count_.store(imported, std::memory_order_relaxed);
            prepare_failed_.store(failed, std::memory_order_relaxed);
            const bool ok = failed == 0 && imported == prepare_expected_.load(std::memory_order_relaxed);
            prepared_.store(ok, std::memory_order_release);
            orange::RecordingStartupAudit::Instance().Mark(camera_serial_, "recorder_prepared",
                "imported=" + std::to_string(imported) + " failed=" + std::to_string(failed) +
                " expected=" + std::to_string(prepare_expected_.load(std::memory_order_relaxed)) +
                (ok ? " ok=1" : " ok=0"));
            if (!ok) {
                log_limited("recorder PREPARED reports failures: imported=" + std::to_string(imported) +
                            " failed=" + std::to_string(failed));
            }
            return true;
        }
        if (line.rfind("STAGEFREE ", 0) == 0) {
            size_t index = 0;
            {
                std::istringstream sin(line);
                std::string sk;
                sin >> sk >> index;
                if (!sin) {
                    log_limited("malformed STAGEFREE line: " + line);
                    return false;
                }
            }
            std::lock_guard<std::mutex> lock(owner_mutex_);
            if (index >= owner_slots_.size()) {
                log_limited("STAGEFREE for unknown slot " + std::to_string(index));
                return false;
            }
            owner_free_.push_back(index);
            return true;
        }
        std::istringstream in(line);
        std::string kind;
        uint64_t frame_id = 0;
        in >> kind >> frame_id;
        if (kind == "RELEASE") {
            if (!handle_release_line(frame_id)) {
                log_limited("unexpected external IPC RELEASE for frame " +
                            std::to_string(frame_id));
            }
            return true;
        }
        if (kind == "ACK") {
            if (frame_id == expected_ack_frame_id) {
                std::string token;
                while (in >> token) {
                    if (token == "deferred_release" ||
                        token == "deferred_source_release") {
                        if (ack_deferred_release) {
                            *ack_deferred_release = true;
                        }
                    }
                }
                if (matched_expected_ack) {
                    *matched_expected_ack = true;
                }
                return true;
            }
            log_limited("unexpected external IPC ACK for frame " +
                        std::to_string(frame_id) +
                        " while waiting for " +
                        std::to_string(expected_ack_frame_id));
            return false;
        }
        log_limited("unexpected external IPC protocol line: " + line);
        return false;
    }

    void poll_protocol_lines(bool blocking)
    {
        if (socket_fd_ < 0) {
            return;
        }
        while (true) {
            std::string line;
            bool timed_out = false;
            if (!read_protocol_line(&line, blocking, &timed_out)) {
                return;
            }
            bool matched_ack = false;
            if (!handle_protocol_line(line, 0, &matched_ack, nullptr)) {
                return;
            }
            if (blocking) {
                return;
            }
        }
    }

    bool read_ack(uint64_t recording_frame_id, bool* ack_deferred_release)
    {
        if (ack_deferred_release) {
            *ack_deferred_release = false;
        }
        while (true) {
            std::string line;
            bool timed_out = false;
            if (!read_protocol_line(&line, true, &timed_out)) {
                return false;
            }
            bool matched_ack = false;
            bool line_deferred_release = false;
            if (!handle_protocol_line(
                    line,
                    recording_frame_id,
                    &matched_ack,
                    &line_deferred_release)) {
                return false;
            }
            if (matched_ack) {
                if (ack_deferred_release) {
                    *ack_deferred_release = line_deferred_release;
                }
                return true;
            }
        }
    }

    bool read_recorder_hello()
    {
        std::string line;
        bool timed_out = false;
        if (!read_protocol_line(&line, true, &timed_out)) {
            log_limited(
                timed_out
                    ? "timed out waiting for external recorder protocol hello"
                    : "failed waiting for external recorder protocol hello");
            return false;
        }
        orange::external_recorder::ipc::HelloFields hello;
        if (!orange::external_recorder::ipc::parse_recorder_hello_line(line, &hello)) {
            log_limited("invalid external recorder protocol hello: " +
                        hello.error + " line='" + line + "'");
            return false;
        }
        if (hello.session_id != orange::external_recorder::ipc::token_value(session_id_) ||
            hello.stream_id != orange::external_recorder::ipc::token_value(stream_id_)) {
            log_limited("external recorder protocol identity mismatch: peer session=" +
                        hello.session_id + " stream=" + hello.stream_id +
                        " expected session=" + session_id_ + " stream=" + stream_id_);
            return false;
        }
        std::string identity_error;
        if (!orange::external_recorder::ipc::validate_recording_config_identity(
                hello,
                static_cast<int>(recording_frame_rate_),
                static_cast<int>(recording_gop_length_),
                &identity_error)) {
            log_limited("external recorder recording-config identity rejected: " +
                        identity_error);
            return false;
        }
        if (!send_all(orange::external_recorder::ipc::build_client_hello_line(
                camera_serial_,
                session_id_,
                stream_id_,
                "orange_full_frame",
                static_cast<int>(recording_frame_rate_),
                static_cast<int>(recording_gop_length_),
                frame_width_,
                frame_height_,
                source_gpu_id_,
                // Same rule as the pool allocation (video_capture.h): on
                // unless ORANGE_POOL_NV12_LAYOUT says off.
                recording_ingress_env_flag_enabled("ORANGE_POOL_NV12_LAYOUT", true)))) {
            log_limited("send client protocol hello failed: " +
                        std::string(std::strerror(errno)));
            return false;
        }
        client_hello_sent_ = true;
        return true;
    }

    bool send_client_control(const char* command, const char* reason)
    {
        if (socket_fd_ < 0 || !client_hello_sent_) {
            return false;
        }
        if (!send_all(orange::external_recorder::ipc::build_client_control_line(
                camera_serial_,
                session_id_,
                stream_id_,
                "orange_full_frame",
                command ? command : "",
                reason ? reason : "drained"))) {
            failures_.fetch_add(1, std::memory_order_relaxed);
            log_limited("send client control failed: " +
                        std::string(std::strerror(errno)));
            return false;
        }
        return true;
    }

    void send_client_drain_control(const char* reason)
    {
        if (client_drain_sent_) {
            return;
        }
        if (send_client_control(
                orange::external_recorder::ipc::kClientControlDrain,
                reason)) {
            client_drain_sent_ = true;
        }
    }

    void send_client_finalize_control(const char* reason)
    {
        if (client_finalize_sent_) {
            return;
        }
        if (!client_drain_sent_) {
            send_client_drain_control(reason);
        }
        if (!send_client_control(
                orange::external_recorder::ipc::kClientControlFinalize,
                reason)) {
            return;
        }
        client_finalize_sent_ = true;
    }

    // Cap on pool entries the recorder may hold under deferred release. The
    // acquisition pool is what keeps the camera from ever waiting on the
    // encoder; a stalled recorder must therefore lose frames from the
    // recording, never stall acquisition. Default 32 of the 62-entry pool:
    // in registered-source mode NVENC's backlog during a GOP burst lives in
    // held pool entries (the copy path's encode queue reached a high water
    // of 24 in the August run), and the other consumers were observed to
    // keep the pool at 40 free or better. (docs/detect_latency_review_2026_09_03.md,
    // follow-up 4b.)
    static size_t resolve_max_deferred_pending()
    {
        const char* env = std::getenv("ORANGE_EXTERNAL_RECORDER_MAX_DEFERRED");
        if (env && *env) {
            char* end = nullptr;
            const long parsed = std::strtol(env, &end, 10);
            if (end != env && *end == '\0' && parsed >= 1 && parsed <= 4096) {
                return static_cast<size_t>(parsed);
            }
            std::cerr << "[ExternalIpcRecorder] Ignoring invalid ORANGE_EXTERNAL_RECORDER_MAX_DEFERRED='"
                      << env << "', using 32" << std::endl;
        }
        return 32;
    }

    // Above the hard cap the recorder is not returning entries at all (dead
    // or wedged): skip on the recording side so acquisition never starves.
    // Between the two caps frames are still recorded, via the copy fallback.
    // While the recorder is alive, pending is bounded by its encode queue
    // depth (32) plus NVENC's input buffers (4), so 48 is never reached
    // (measured 2026-09-04: a cold encoder backs the queue up past 20 in the
    // first GOP, then settles at 3 to 4).
    static size_t resolve_hard_max_deferred_pending(const size_t soft_cap)
    {
        const char* env = std::getenv("ORANGE_EXTERNAL_RECORDER_HARD_MAX_DEFERRED");
        if (env && *env) {
            char* end = nullptr;
            const long parsed = std::strtol(env, &end, 10);
            if (end != env && *end == '\0' && parsed >= 1 && parsed <= 4096) {
                return std::max(static_cast<size_t>(parsed), soft_cap);
            }
            std::cerr << "[ExternalIpcRecorder] Ignoring invalid ORANGE_EXTERNAL_RECORDER_HARD_MAX_DEFERRED='"
                      << env << "'" << std::endl;
        }
        return std::max(soft_cap + 16, static_cast<size_t>(48));
    }

    bool detach_frame(WORKER_ENTRY* entry, bool* release_entry_now)
    {
        if (release_entry_now) {
            *release_entry_now = true;
        }
        refresh_session_from_environment();

        // Deferred-release cap: if the recorder already holds the soft cap
        // of pool entries, give it one chance to return some, then ask it to
        // copy this frame into its own staging buffer and RELEASE the entry
        // at once (copy_release). The frame is still recorded. Only above
        // the hard cap, where the recorder is clearly not returning entries,
        // is the frame skipped on the recording side; the verifier fails
        // any run with a nonzero skip count.
        bool copy_release = false;
        if (pending_release_count() >= max_deferred_pending_) {
            poll_protocol_lines(false);
            const size_t pending = pending_release_count();
            if (pending >= hard_max_deferred_pending_) {
                deferred_cap_skips_.fetch_add(1, std::memory_order_relaxed);
                log_limited("deferred-release hard cap reached (" +
                            std::to_string(hard_max_deferred_pending_) +
                            " entries held by the recorder); skipping recording_frame " +
                            std::to_string(entry->recording_frame_id));
                return false;
            }
            if (pending >= max_deferred_pending_) {
                copy_release = true;
                if (deferred_copy_fallbacks_.fetch_add(1, std::memory_order_relaxed) == 0) {
                    std::cout << "[ExternalIpcRecorder] camera=" << camera_serial_
                              << " deferred-release cap reached (" << max_deferred_pending_
                              << " entries held); first copy_release for recording_frame "
                              << entry->recording_frame_id << std::endl;
                }
            }
        }

        if (source_gpu_id_ >= 0) {
            cudaSetDevice(source_gpu_id_);
        }

        // delayed_consumer_event() blocks until the owned copy's ready
        // event has been recorded for this frame (video_capture.h).
        cudaEvent_t* ready_event = entry->delayed_consumer_event();
        audit_phase_ready_sync_ms_ = audit_phase_export_ms_ = audit_phase_push_ms_ = audit_phase_send_ms_ = audit_phase_ack_ms_ = 0.0;
        const auto phase_ready_start = std::chrono::steady_clock::now();
        if (ready_event) {
            const cudaError_t wait_status = cudaEventSynchronize(*ready_event);
            if (wait_status != cudaSuccess) {
                log_limited(std::string("cudaEventSynchronize failed: ") +
                            cudaGetErrorString(wait_status));
                return false;
            }
        }

        unsigned char* source_ptr = entry->delayed_consumer_image();
        if (!source_ptr || entry->source_buffer_bytes == 0) {
            log_limited("Frame has no exportable source buffer");
            return false;
        }
        if (!entry->owns_memory && !entry->has_analytics_owned_source()) {
            log_limited("Frame source is not owned cudaMalloc memory; enable owned/ring source");
            return false;
        }

        std::string handle_hex;
        audit_phase_ready_sync_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - phase_ready_start).count();
        const auto phase_export_start = std::chrono::steady_clock::now();
        auto handle_it = handle_cache_.find(source_ptr);
        if (handle_it == handle_cache_.end()) {
            audit_phase_export_new_handle_ = true;
            cudaIpcMemHandle_t handle{};
            const cudaError_t handle_status = cudaIpcGetMemHandle(
                &handle,
                static_cast<void*>(source_ptr));
            if (handle_status != cudaSuccess) {
                log_limited(std::string("cudaIpcGetMemHandle failed: ") +
                            cudaGetErrorString(handle_status));
                return false;
            }
            handle_hex = handle_to_hex(handle);
            handle_cache_.emplace(source_ptr, handle_hex);
        } else {
            handle_hex = handle_it->second;
        }

        if (!ensure_connected()) {
            return false;
        }

        std::ostringstream msg;
        const uint64_t zero_based_frame =
            entry->recording_frame_id > 0 ? entry->recording_frame_id - 1 : 0;
        const uint64_t gop_index =
            zero_based_frame / static_cast<uint64_t>(recording_gop_length_);
        const uint32_t frame_index_within_gop = static_cast<uint32_t>(
            zero_based_frame % static_cast<uint64_t>(recording_gop_length_));
        // Owner push: frames for the peer shard are copied into the
        // recorder's slot from here; the recorder then never reads the pool
        // buffer, so no deferred release is needed for them.
        audit_phase_export_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - phase_export_start).count();
        const auto phase_push_start = std::chrono::steady_clock::now();
        const int push_result = copy_release ? -1 : owner_push_frame(entry, source_ptr, gop_index);
        audit_phase_push_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - phase_push_start).count();
        const bool retain_source = push_result == -2;  // uncertain push: this entry is never recycled
        const int staged_index = push_result >= 0 ? push_result : -1;

        msg << "FRAME "
            << camera_serial_ << " "
            << entry->recording_frame_id << " "
            << entry->frame_id << " "
            << source_gpu_id_ << " "
            << entry->width << " "
            << entry->height << " "
            << entry->pixelFormat << " "
            << entry->source_buffer_bytes << " "
            << entry->timestamp << " "
            << entry->timestamp_sys << " "
            << handle_hex << " "
            << session_id_ << " "
            << stream_id_ << " "
            << gop_index << " "
            << frame_index_within_gop << " "
            << route_hint_gpu_id_ << " "
            << 0 << " "
            << "single_shard"
            << (entry->pool_nv12_layout ? " nv12_pool" : "")
            << (entry->pool_nv12_layout && entry->pool_buffer_bytes > 0
                    ? " pool_bytes=" + std::to_string(entry->pool_buffer_bytes) : "")
            << (copy_release ? " copy_release" : "")
            << (staged_index >= 0 ? " staged=" + std::to_string(staged_index) : "")
            << "\n";

        const auto phase_send_start = std::chrono::steady_clock::now();
        const bool sent = send_all(msg.str());
        audit_phase_send_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - phase_send_start).count();
        if (!sent) {
            log_limited("send frame descriptor failed: " + std::string(std::strerror(errno)));
            close_socket();
            return false;
        }
        const bool force_deferred_release = deferred_release_ && staged_index < 0;
        if (force_deferred_release) {
            {
                std::lock_guard<std::mutex> lock(pending_release_mutex_);
                pending_release_entries_[entry->recording_frame_id] = entry;
                note_pending_max_locked();
            }
            if (release_entry_now) {
                *release_entry_now = false;
            }
        }
        bool ack_deferred_release = false;
        const auto phase_ack_start = std::chrono::steady_clock::now();
        const bool acked = read_ack(entry->recording_frame_id, &ack_deferred_release);
        audit_phase_ack_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - phase_ack_start).count();
        if (!acked) {
            log_limited("detach ack failed for frame " +
                        std::to_string(entry->recording_frame_id));
            bool still_pending = false;
            if (force_deferred_release) {
                std::lock_guard<std::mutex> lock(pending_release_mutex_);
                auto it = pending_release_entries_.find(entry->recording_frame_id);
                if (it != pending_release_entries_.end()) {
                    pending_release_entries_.erase(it);
                    still_pending = true;
                }
            }
            if (release_entry_now) {
                *release_entry_now = still_pending || !force_deferred_release;
            }
            close_socket();
            return false;
        }
        if (ack_deferred_release && !force_deferred_release && staged_index < 0) {
            {
                std::lock_guard<std::mutex> lock(pending_release_mutex_);
                pending_release_entries_[entry->recording_frame_id] = entry;
                note_pending_max_locked();
            }
            if (release_entry_now) {
                *release_entry_now = false;
            }
        }
        if (force_deferred_release || ack_deferred_release) {
            poll_protocol_lines(false);
        }
        if (retain_source) {
            // Drop any deferred-release bookkeeping for this entry and keep it
            // out of the pool for good: an outstanding read may still target it.
            {
                std::lock_guard<std::mutex> lock(pending_release_mutex_);
                pending_release_entries_.erase(entry->recording_frame_id);
            }
            if (release_entry_now) {
                *release_entry_now = false;
            }
            log_limited("owner push: pool entry for recording_frame " + std::to_string(entry->recording_frame_id) +
                        " retained permanently after an uncertain push");
        }
        return true;
    }

    void note_pending_max_locked()
    {
        const uint64_t now = static_cast<uint64_t>(pending_release_entries_.size());
        uint64_t seen = deferred_pending_max_.load(std::memory_order_relaxed);
        while (now > seen &&
               !deferred_pending_max_.compare_exchange_weak(seen, now, std::memory_order_relaxed)) {
        }
    }

    size_t pending_release_count() const
    {
        std::lock_guard<std::mutex> lock(pending_release_mutex_);
        return pending_release_entries_.size();
    }

    void release_all_pending(const char* reason)
    {
        std::unordered_map<uint64_t, WORKER_ENTRY*> pending;
        {
            std::lock_guard<std::mutex> lock(pending_release_mutex_);
            pending.swap(pending_release_entries_);
        }
        if (pending.empty()) {
            return;
        }
        std::cerr << "[ExternalIpcRecorder] camera=" << camera_serial_
                  << " releasing " << pending.size()
                  << " pending external IPC frames during "
                  << (reason ? reason : "cleanup") << std::endl;
        for (auto& [frame_id, entry] : pending) {
            (void)frame_id;
            release_recording_entry_to_recycle(
                recycle_queue_,
                entry,
                WorkerEntryReleaseContext{camera_serial_.c_str(), "external_ipc_cleanup"});
        }
    }

    void update_fps()
    {
        const auto now = std::chrono::steady_clock::now();
        frame_counter_++;
        const std::chrono::duration<double> elapsed = now - last_fps_update_time_;
        if (elapsed.count() >= 1.0) {
            current_fps_.store(frame_counter_ / elapsed.count(), std::memory_order_relaxed);
            frame_counter_ = 0;
            last_fps_update_time_ = now;
        }
    }

    void log_limited(const std::string& message)
    {
        const uint64_t count = failures_logged_.fetch_add(1, std::memory_order_relaxed);
        if (count < 10 || (count % 100) == 0) {
            std::cerr << "[ExternalIpcRecorder] camera=" << camera_serial_
                      << " " << message << std::endl;
        }
    }

    // Worker thread, or the caller of ResetConnection() when there is none.
    void reset_connection_now()
    {
        release_all_pending("connection reset");
        close_socket();
        session_id_ = "external_ipc_" + camera_serial_;
        socket_path_ = "/tmp/orange_external_recorder_" + camera_serial_ + ".sock";
    }

    void refresh_session_from_environment()
    {
        const std::string next_session_id = resolve_session_id();
        const std::string next_socket_path = resolve_socket_path();
        if (next_session_id == session_id_ && next_socket_path == socket_path_) {
            return;
        }
        release_all_pending("session refresh");
        close_socket();
        session_id_ = next_session_id;
        socket_path_ = next_socket_path;
    }

    SafeQueue<WORKER_ENTRY*>* recycle_queue_ = nullptr;
    std::string camera_serial_;
    int source_gpu_id_ = -1;
    int route_hint_gpu_id_ = -1;
    uint32_t recording_gop_length_ = 1;
    uint32_t recording_frame_rate_ = 1;
    std::string session_id_;
    std::string stream_id_;
    std::string socket_path_;
    int ack_timeout_ms_ = 1000;
    int socket_fd_ = -1;
    int frame_width_ = 0;
    int frame_height_ = 0;
    std::chrono::steady_clock::time_point last_eager_connect_attempt_{};
    bool deferred_release_ = false;
    // Owner push (2026-09-19, ORANGE_EXTERNAL_RECORDER_OWNER_PUSH): the
    // recorder's peer-GPU shard exports staging slots (STAGE lines); frames
    // routed to that shard are pushed into a slot from this process, on the
    // source GPU, after the pool copy, and sent as FRAME ... staged=<index>.
    // The recorder returns slots with STAGEFREE. A push from the source die
    // holds 6 GB/s under load where the recorder's pull collapses to 3.
    bool owner_push_ = false;
    bool audit_first_frame_ = false;
    // PREPARE handshake state (handoff thread only, except the atomics read by GetStats()).
    std::vector<std::pair<unsigned char*, size_t>> pool_buffers_;
    std::mutex pool_buffers_mutex_;
    uint64_t prepare_generation_ = 0;
    bool prepare_sent_ = false;
    std::atomic<uint64_t> prepare_expected_{0};
    std::atomic<uint64_t> prepared_count_{0};
    std::atomic<uint64_t> prepare_failed_{0};
    std::atomic<bool> prepared_{false};
    double audit_phase_ready_sync_ms_ = 0.0;   // wait for the owned copy (analytics-ready event)
    double audit_phase_export_ms_ = 0.0;       // cudaIpcGetMemHandle (cache miss) + descriptor build
    double audit_phase_push_ms_ = 0.0;         // owner_push_frame incl. card wait and the peer copy
    double audit_phase_send_ms_ = 0.0;         // descriptor transmission
    double audit_phase_ack_ms_ = 0.0;          // recorder-side import/registration + encode enqueue until ACK
    bool audit_phase_export_new_handle_ = false;
    std::mutex owner_mutex_;
    std::atomic<uint64_t> owner_slots_imported_{0};  // STAGE lines applied (readable without owner_mutex_)
    std::vector<OwnerSlot> owner_slots_;
    std::vector<size_t> owner_free_;
    int owner_peer_shard_id_ = -1;
    size_t owner_shard_count_ = 0;
    uint64_t owner_gop_route_offset_ = 0;  // from the STAGE line; mirrors the recorder's routing
    cudaStream_t owner_push_stream_ = nullptr;
    cudaEvent_t owner_push_done_ = nullptr;
    // Warm each imported slot with one full-size push during preparation
    // (ORANGE_EXTERNAL_RECORDER_OWNER_PUSH_WARM, default on; 2026-10-08).
    const bool owner_push_warm_ = recording_ingress_env_flag_enabled("ORANGE_EXTERNAL_RECORDER_OWNER_PUSH_WARM", true);
    void* owner_warm_src_ = nullptr;           // scratch source on the source GPU, slot-sized
    size_t owner_warm_src_bytes_ = 0;
    std::atomic<uint64_t> owner_slots_warmed_{0};
    // The push is issued as a sequence of chunk copies so that this process's
    // other copy-engine work (the copies that free camera ring slots) waits
    // behind at most one chunk instead of a whole 5 ms frame transfer. A
    // single 20 MB push cost 88 camera frame gaps in 60 s on 2026-09-19.
    // Only push frames that are still fresh: a push that starts more than
    // this long after capture cannot finish before the next frame's
    // preprocess anyway, and back-to-back pushes of a backlog (startup, or
    // any stall) starve the camera's RDMA into the same die. Older frames
    // take the recorder's pull path. 0 disables the gate.
    double owner_push_max_age_ms_ = 8.0;
    // Deadline form of the gate (review, 2026-09-20): push only if the
    // transfer can finish before the next frame arrives, i.e. age at push
    // start + a conservative transfer allowance <= period. Defaults: 10 ms
    // period, 3.6 ms allowance (measured 3.2 mean, 3.9 max), so a push may
    // start no later than 6.4 ms after capture.
    double owner_push_deadline_ms_ = 10.0;
    double owner_push_transfer_allowance_ms_ = 3.6;
    std::atomic<uint64_t> owner_push_age_fallbacks_{0};
    // Cam<serial>_owner_push.csv in the recording folder (diagnostic). The
    // handoff thread copies a row into the channel's ring; the process log
    // writer formats and writes it.
    struct OwnerPushRow {
        const char* kind = "";  // string literal
        uint64_t recording_frame_id = 0;
        uint64_t local_frame_id = 0;
        uint64_t capture_sys_ns = 0;
        uint64_t start_ns = 0;
        uint64_t done_ns = 0;
        double age_ms = 0.0;
        size_t queue_in = 0;
        size_t pending_release = 0;
        int slot = -1;
        int gpu = -1;
    };
    static void format_owner_push_row(const OwnerPushRow& r, std::string& out)
    {
        std::ostringstream line;
        line << r.kind << "," << r.recording_frame_id << "," << r.local_frame_id << ","
             << r.capture_sys_ns << "," << r.start_ns << "," << r.done_ns << ","
             << (r.done_ns > r.start_ns ? (r.done_ns - r.start_ns) / 1e6 : 0.0) << "," << r.age_ms << ","
             << r.queue_in << "," << r.pending_release << "," << r.slot << "," << r.gpu << "\n";
        out += line.str();
    }
    std::shared_ptr<orange::timing::LogChannel<OwnerPushRow>> owner_push_csv_;
    std::string owner_push_csv_folder_;
    void owner_push_csv_row(const char* kind, WORKER_ENTRY* entry, uint64_t start_ns, uint64_t done_ns,
                            double age_ms, int slot, int gpu)
    {
        if (!entry || entry->recording_folder.empty()) {
            return;
        }
        if (!owner_push_csv_) {
            orange::timing::LogChannelOptions options;
            options.name = "owner_push";
            options.capacity = 8192;
            owner_push_csv_ = orange::timing::LogChannel<OwnerPushRow>::Create(options, &format_owner_push_row);
        }
        if (owner_push_csv_folder_ != entry->recording_folder) {
            owner_push_csv_folder_ = entry->recording_folder;
            owner_push_csv_->Open(
                entry->recording_folder + "/Cam" + camera_serial_ + "_owner_push.csv",
                "kind,recording_frame_id,stream_frame_id,capture_sys_ns,push_start_steady_ns,"
                "push_done_steady_ns,wait_ms,age_at_push_ms,queue_in,pending_release,slot,gpu\n");
        }
        if (orange::RecordingStartupAudit::Instance().InWindow()) {
            orange::RecordingStartupAudit::Instance().Mark(camera_serial_, "owner_push_decision",
                std::string("kind=") + kind + " age_ms=" + std::to_string(age_ms) +
                " push_ms=" + std::to_string(done_ns > start_ns ? (done_ns - start_ns) / 1e6 : 0.0) +
                " slot=" + std::to_string(slot) + " gpu=" + std::to_string(gpu),
                entry->recording_frame_id);
        }
        owner_push_csv_->Emit(OwnerPushRow{kind, entry->recording_frame_id, entry->frame_id,
                                           entry->timestamp_sys, start_ns, done_ns, age_ms,
                                           static_cast<size_t>(GetCountQueueIn()),
                                           static_cast<size_t>(pending_release_count()), slot, gpu});
    }
    size_t owner_push_chunk_bytes_ = 2u * 1024u * 1024u;
    std::atomic<uint64_t> owner_pushes_{0};
    std::atomic<uint64_t> owner_push_fallbacks_{0};
    std::atomic<uint64_t> owner_push_wait_total_ns_{0};
    std::atomic<uint64_t> owner_push_wait_max_ns_{0};
    std::atomic<uint64_t> owner_push_done_after_capture_max_ns_{0};
    std::atomic<uint64_t> owner_push_done_after_capture_total_ns_{0};
    bool detect_priority_gate_ = false;
    size_t max_deferred_pending_ = 32;
    size_t hard_max_deferred_pending_ = 48;
    std::atomic<uint64_t> deferred_cap_skips_{0};
    std::atomic<uint64_t> deferred_copy_fallbacks_{0};
    std::atomic<uint64_t> deferred_pending_max_{0};
    std::atomic<uint64_t> detect_priority_gated_frames_{0};
    std::atomic<uint64_t> detect_priority_waited_frames_{0};
    std::atomic<uint64_t> detect_priority_wait_timeouts_{0};
    std::atomic<uint64_t> detect_priority_wait_total_ns_{0};
    std::atomic<uint64_t> detect_priority_wait_max_ns_{0};
    bool client_hello_sent_ = false;
    bool client_drain_sent_ = false;
    bool client_finalize_sent_ = false;
    // ResetConnection() requests; the worker sets done to the request it served.
    std::atomic<uint64_t> reset_requested_{0};
    std::atomic<uint64_t> reset_done_{0};
    std::atomic<bool> drain_requested_{false};
    std::mutex drain_request_mutex_;
    std::string drain_reason_;
    std::string receive_buffer_;
    mutable std::mutex pending_release_mutex_;
    std::unordered_map<uint64_t, WORKER_ENTRY*> pending_release_entries_;
    std::unordered_map<unsigned char*, std::string> handle_cache_;
    std::chrono::steady_clock::time_point last_fps_update_time_ = std::chrono::steady_clock::now();
    std::atomic<int> frame_counter_{0};
    std::atomic<double> current_fps_{0.0};
    std::atomic<int> in_flight_{0};
    std::atomic<uint64_t> frames_acked_{0};
    std::atomic<uint64_t> frames_released_{0};
    std::atomic<uint64_t> recorder_status_messages_received_{0};
    std::atomic<uint64_t> failures_{0};
    std::atomic<uint64_t> ack_timeouts_{0};
    std::atomic<uint64_t> drain_ack_timeouts_{0};
    std::atomic<uint64_t> failures_logged_{0};
};

RecordingIngress::RecordingIngress(EncoderPreprocessWorker* primary_preprocess_worker,
                                   int source_gpu_id,
                                   int primary_encode_gpu_id,
                                   uint32_t recording_gop_length,
                                   uint32_t recording_frame_rate,
                                   const ResolvedRecordingConfig& resolved_recording_config,
                                   SafeQueue<WORKER_ENTRY*>* recycle_queue,
                                   const std::string& recording_sink_mode,
                                   const std::string& camera_serial,
                                   const int frame_width,
                                   const int frame_height)
    : primary_preprocess_worker_(primary_preprocess_worker),
      frame_width_(frame_width),
      frame_height_(frame_height),
      source_gpu_id_(source_gpu_id),
      primary_encode_gpu_id_(primary_encode_gpu_id),
      recording_gop_length_(std::max<uint32_t>(1u, recording_gop_length)),
      recording_frame_rate_(std::max<uint32_t>(1u, recording_frame_rate)),
      resolved_recording_config_(resolved_recording_config),
      recycle_queue_(recycle_queue),
      recording_sink_mode_(normalize_recording_sink_mode(recording_sink_mode)),
      camera_serial_(camera_serial.empty() ? "unknown" : camera_serial)
{
    if (recording_sink_mode_.empty()) {
        throw std::runtime_error("Unsupported recording sink mode: " + recording_sink_mode);
    }

    if (recording_sink_mode_ == "threaded_handoff_only") {
        if (!recycle_queue_) {
            throw std::runtime_error(
                "threaded_handoff_only recording sink mode requires a recycle queue");
        }
        threaded_handoff_worker_ = std::make_unique<ThreadedHandoffWorker>(recycle_queue_);
    } else if (recording_sink_mode_ == "external_ipc") {
        if (!recycle_queue_) {
            throw std::runtime_error(
                "external_ipc recording sink mode requires a recycle queue");
        }
        const std::string serial = camera_serial.empty() ? "unknown" : camera_serial;
        external_ipc_handoff_worker_ =
            std::make_unique<ExternalIpcHandoffWorker>(
                recycle_queue_,
                serial,
                source_gpu_id_,
                primary_encode_gpu_id_,
                recording_gop_length_,
                recording_frame_rate_,
                frame_width_,
                frame_height_);
        external_ipc_handoff_worker_->SetPoolBuffers(pool_buffers_);
    }

    if (recording_sink_mode_ != "real") {
        route_gpu_ids_.push_back(primary_encode_gpu_id_);
        return;
    }

    if (!resolved_recording_config_.strategy.split_gop_enabled()) {
        route_gpu_ids_.push_back(primary_encode_gpu_id_);
        return;
    }

    const std::string& policy = resolved_recording_config_.strategy.split_gop.source_encoder_policy;
    if (policy == "pure_offload") {
        for (int gpu_id : resolved_recording_config_.strategy.split_gop.encoder_gpu_ids) {
            if (gpu_id != primary_encode_gpu_id_) {
                append_unique_gpu_id(&route_gpu_ids_, gpu_id);
            }
        }
        if (route_gpu_ids_.empty() && !resolved_recording_config_.strategy.split_gop.strict) {
            route_gpu_ids_.push_back(primary_encode_gpu_id_);
        }
        return;
    }

    route_gpu_ids_.push_back(primary_encode_gpu_id_);
    if (policy == "hybrid_split") {
        for (int gpu_id : resolved_recording_config_.strategy.split_gop.encoder_gpu_ids) {
            if (gpu_id != primary_encode_gpu_id_) {
                append_unique_gpu_id(&route_gpu_ids_, gpu_id);
            }
        }
    }
}

RecordingIngress::~RecordingIngress()
{
    shutdown();
}

void RecordingIngress::RegisterHelperPreprocessWorker(int encode_gpu_id,
                                                      EncoderPreprocessWorker* preprocess_worker)
{
    if (encode_gpu_id < 0 || !preprocess_worker) {
        return;
    }
    if (encode_gpu_id == primary_encode_gpu_id_) {
        primary_preprocess_worker_ = preprocess_worker;
        return;
    }
    helper_preprocess_workers_[encode_gpu_id] = preprocess_worker;
    append_unique_gpu_id(&route_gpu_ids_, encode_gpu_id);
}

int RecordingIngress::select_target_gpu_id(uint64_t recording_frame_id, bool* helper_requested) const
{
    if (helper_requested) {
        *helper_requested = false;
    }
    if (route_gpu_ids_.empty()) {
        if (resolved_recording_config_.strategy.split_gop_enabled() &&
            resolved_recording_config_.strategy.split_gop.source_encoder_policy == "pure_offload") {
            if (helper_requested) {
                *helper_requested = true;
            }
            return -1;
        }
        return primary_encode_gpu_id_;
    }
    if (route_gpu_ids_.size() == 1) {
        const int only_gpu = route_gpu_ids_.front();
        if (helper_requested) {
            *helper_requested = only_gpu != primary_encode_gpu_id_;
        }
        return only_gpu;
    }

    const uint64_t zero_based_frame = recording_frame_id > 0 ? recording_frame_id - 1 : 0;
    const uint64_t gop_index = zero_based_frame / static_cast<uint64_t>(recording_gop_length_);
    const int target_gpu_id = route_gpu_ids_[static_cast<size_t>(gop_index % route_gpu_ids_.size())];
    if (helper_requested) {
        *helper_requested = target_gpu_id != primary_encode_gpu_id_;
    }
    return target_gpu_id;
}

EncoderPreprocessWorker* RecordingIngress::resolve_target_worker(int target_gpu_id) const
{
    if (target_gpu_id == primary_encode_gpu_id_) {
        return primary_preprocess_worker_;
    }
    const auto it = helper_preprocess_workers_.find(target_gpu_id);
    if (it == helper_preprocess_workers_.end()) {
        return nullptr;
    }
    return it->second;
}

void RecordingIngress::increment_last_route_mode_primary()
{
    last_route_mode_.store(kRouteModePrimary, std::memory_order_relaxed);
}

void RecordingIngress::increment_last_route_mode_helper()
{
    last_route_mode_.store(kRouteModeHelper, std::memory_order_relaxed);
}

bool RecordingIngress::SubmitFrame(WORKER_ENTRY* entry)
{
    if (entry) {
        entry->recording_submit_host_ns = recording_ingress_now_ns();
        entry->recording_target_gpu_id = -1;
        entry->recording_helper_requested = false;
        entry->recording_route_helper = false;
        entry->helper_enqueue_host_ns = 0;
        entry->helper_enqueue_queue_depth = -1;
        entry->helper_enqueue_available_buffers = -1;
        entry->helper_enqueue_available_events = -1;
    }

    if (recording_sink_mode_ == "immediate_recycle") {
        submitted_frames_.fetch_add(1, std::memory_order_relaxed);
        primary_routed_frames_.fetch_add(1, std::memory_order_relaxed);
        last_target_gpu_id_.store(primary_encode_gpu_id_, std::memory_order_relaxed);
        increment_last_route_mode_primary();
        if (entry) {
            entry->recording_target_gpu_id = primary_encode_gpu_id_;
            entry->recording_route_helper = false;
        }
        release_entry(entry);
        return true;
    }

    if (recording_sink_mode_ == "threaded_handoff_only") {
        if (!threaded_handoff_worker_) {
            throw std::runtime_error("threaded_handoff_only sink mode has no handoff worker");
        }
        submitted_frames_.fetch_add(1, std::memory_order_relaxed);
        primary_routed_frames_.fetch_add(1, std::memory_order_relaxed);
        last_target_gpu_id_.store(primary_encode_gpu_id_, std::memory_order_relaxed);
        increment_last_route_mode_primary();
        if (entry) {
            entry->recording_target_gpu_id = primary_encode_gpu_id_;
            entry->recording_route_helper = false;
        }
        if (!threaded_handoff_worker_->PutObjectToQueueIn(entry)) {
            const uint64_t dropped_total =
                enqueue_rejected_frames_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (should_log_deduplicated_count(dropped_total)) {
                std::cerr << "[RecordingIngress][WARNING] frame dropped:"
                          << " threaded_handoff_only enqueue rejected"
                          << " cam=" << camera_serial_
                          << " frame=" << (entry ? entry->frame_id : 0)
                          << " recording_frame=" << (entry ? entry->recording_frame_id : 0)
                          << " queue_depth=" << threaded_handoff_worker_->GetCountQueueInSize()
                          << " queue_capacity=" << threaded_handoff_worker_->GetMaxQueueSize()
                          << " dropped_total=" << dropped_total
                          << std::endl;
            }
            return false;
        }
        return true;
    }

    if (recording_sink_mode_ == "external_ipc") {
        if (!external_ipc_handoff_worker_) {
            throw std::runtime_error("external_ipc sink mode has no handoff worker");
        }
        submitted_frames_.fetch_add(1, std::memory_order_relaxed);
        primary_routed_frames_.fetch_add(1, std::memory_order_relaxed);
        last_target_gpu_id_.store(primary_encode_gpu_id_, std::memory_order_relaxed);
        increment_last_route_mode_primary();
        if (entry) {
            entry->recording_target_gpu_id = primary_encode_gpu_id_;
            entry->recording_route_helper = false;
        }
        if (!external_ipc_handoff_worker_->PutObjectToQueueIn(entry)) {
            const uint64_t dropped_total =
                enqueue_rejected_frames_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (should_log_deduplicated_count(dropped_total)) {
                std::cerr << "[RecordingIngress][WARNING] frame dropped:"
                          << " external_ipc enqueue rejected"
                          << " cam=" << camera_serial_
                          << " frame=" << (entry ? entry->frame_id : 0)
                          << " recording_frame=" << (entry ? entry->recording_frame_id : 0)
                          << " queue_depth=" << external_ipc_handoff_worker_->GetCountQueueInSize()
                          << " queue_capacity=" << external_ipc_handoff_worker_->GetMaxQueueSize()
                          << " dropped_total=" << dropped_total
                          << std::endl;
            }
            return false;
        }
        return true;
    }

    if (!primary_preprocess_worker_) {
        throw std::runtime_error("RecordingIngress has no primary preprocess worker");
    }

    submitted_frames_.fetch_add(1, std::memory_order_relaxed);

    bool helper_requested = false;
    int target_gpu_id = select_target_gpu_id(entry ? entry->recording_frame_id : 0, &helper_requested);
    if (entry) {
        entry->recording_helper_requested = helper_requested;
    }
    EncoderPreprocessWorker* target_worker = resolve_target_worker(target_gpu_id);
    if (helper_requested) {
        helper_requested_frames_.fetch_add(1, std::memory_order_relaxed);
    }

    if (!target_worker) {
        if (helper_requested && resolved_recording_config_.strategy.split_gop.strict) {
            throw std::runtime_error(
                "Split-GOP helper GPU " + std::to_string(target_gpu_id) +
                " was selected by RecordingIngress but no helper preprocess worker is registered");
        }
        target_gpu_id = primary_encode_gpu_id_;
        target_worker = primary_preprocess_worker_;
        if (helper_requested) {
            helper_fallback_frames_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    if (target_gpu_id == primary_encode_gpu_id_) {
        primary_routed_frames_.fetch_add(1, std::memory_order_relaxed);
        increment_last_route_mode_primary();
        if (entry) {
            entry->recording_route_helper = false;
        }
    } else {
        helper_dispatched_frames_.fetch_add(1, std::memory_order_relaxed);
        increment_last_route_mode_helper();
        if (entry) {
            entry->recording_route_helper = true;
            entry->helper_enqueue_host_ns = entry->recording_submit_host_ns;
            entry->helper_enqueue_queue_depth = target_worker->GetCountQueueInSize();
            entry->helper_enqueue_available_buffers =
                target_worker->available_buffers_.load(std::memory_order_relaxed);
            entry->helper_enqueue_available_events =
                target_worker->available_events_.load(std::memory_order_relaxed);
        }
    }

    last_target_gpu_id_.store(target_gpu_id, std::memory_order_relaxed);
    if (entry) {
        entry->recording_target_gpu_id = target_gpu_id;
    }
    if (!target_worker->PutObjectToQueueIn(entry)) {
        const uint64_t dropped_total =
            enqueue_rejected_frames_.fetch_add(1, std::memory_order_relaxed) + 1;
        if (should_log_deduplicated_count(dropped_total)) {
            std::cerr << "[RecordingIngress][WARNING] frame dropped:"
                      << " preprocess enqueue rejected"
                      << " cam=" << camera_serial_
                      << " frame=" << (entry ? entry->frame_id : 0)
                      << " recording_frame=" << (entry ? entry->recording_frame_id : 0)
                      << " target_gpu=" << target_gpu_id
                      << " queue_depth=" << target_worker->GetCountQueueInSize()
                      << " queue_capacity=" << target_worker->GetMaxQueueSize()
                      << " dropped_total=" << dropped_total
                      << std::endl;
        }
        return false;
    }
    return true;
}

RecordingIngressStats RecordingIngress::GetStats() const
{
    RecordingIngressStats stats;
    auto accumulate_nonnegative = [](int* total, int value) {
        if (!total || value < 0) {
            return;
        }
        if (*total < 0) {
            *total = 0;
        }
        *total += value;
    };

    auto accumulate_worker = [&](EncoderPreprocessWorker* worker, bool is_primary) {
        if (!worker) {
            return;
        }

        const double preprocess_fps = worker->get_fps();
        const double encode_fps = worker->get_hw_fps();
        if (is_primary) {
            stats.preprocess_fps_primary = preprocess_fps;
            stats.encode_fps_primary = encode_fps;
        } else {
            stats.preprocess_fps_helpers += preprocess_fps;
            stats.encode_fps_helpers += encode_fps;
        }

        accumulate_nonnegative(&stats.preprocess_queue_depth, worker->GetCountQueueInSize());
        accumulate_nonnegative(&stats.encode_queue_depth, worker->get_hw_queue_depth());
        accumulate_nonnegative(
            &stats.preprocess_buffers_available,
            worker->available_buffers_.load(std::memory_order_relaxed));
        accumulate_nonnegative(
            &stats.preprocess_events_available,
            worker->available_events_.load(std::memory_order_relaxed));

        stats.preprocess_resource_waits += worker->get_resource_waits();
        stats.preprocess_frames_dropped += worker->get_frames_dropped();
        stats.detect_priority_gated_frames += worker->get_detect_priority_gated_frames();
        stats.detect_priority_waited_frames += worker->get_detect_priority_waited_frames();
        stats.detect_priority_wait_timeouts += worker->get_detect_priority_wait_timeouts();
        stats.detect_priority_wait_total_ns += worker->get_detect_priority_wait_total_ns();
        stats.detect_priority_wait_max_ns = std::max(
            stats.detect_priority_wait_max_ns,
            worker->get_detect_priority_wait_max_ns());
        stats.encode_failures += worker->get_hw_encode_failures();
        stats.encode_slow_frames += worker->get_hw_slow_frames();
    };

    if (recording_sink_mode_ == "threaded_handoff_only") {
        stats.preprocess_fps_primary = threaded_handoff_worker_ ? threaded_handoff_worker_->fps() : 0.0;
        stats.preprocess_fps = stats.preprocess_fps_primary;
        stats.preprocess_queue_depth =
            threaded_handoff_worker_ ? threaded_handoff_worker_->GetCountQueueInSize() : -1;
    } else if (recording_sink_mode_ == "external_ipc") {
        stats.preprocess_fps_primary =
            external_ipc_handoff_worker_ ? external_ipc_handoff_worker_->fps() : 0.0;
        stats.preprocess_fps = stats.preprocess_fps_primary;
        stats.preprocess_queue_depth =
            external_ipc_handoff_worker_ ? external_ipc_handoff_worker_->GetCountQueueInSize() : -1;
        stats.external_ipc_frames_acked =
            external_ipc_handoff_worker_ ? external_ipc_handoff_worker_->frames_acked() : 0;
        stats.external_ipc_failures =
            external_ipc_handoff_worker_ ? external_ipc_handoff_worker_->failures() : 0;
        stats.external_ipc_ack_timeouts =
            external_ipc_handoff_worker_ ? external_ipc_handoff_worker_->ack_timeouts() : 0;
        stats.external_ipc_drain_ack_timeouts =
            external_ipc_handoff_worker_ ? external_ipc_handoff_worker_->drain_ack_timeouts() : 0;
        stats.external_ipc_owner_push_enabled =
            external_ipc_handoff_worker_ ? external_ipc_handoff_worker_->owner_push_enabled() : false;
        stats.external_ipc_owner_push_slots =
            external_ipc_handoff_worker_ ? external_ipc_handoff_worker_->owner_push_slots_imported() : 0;
        stats.external_ipc_owner_push_slots_expected =
            external_ipc_handoff_worker_ ? external_ipc_handoff_worker_->owner_push_slots_expected() : 0;
        stats.external_ipc_prepare_expected =
            external_ipc_handoff_worker_ ? external_ipc_handoff_worker_->prepare_expected() : 0;
        stats.external_ipc_prepared_count =
            external_ipc_handoff_worker_ ? external_ipc_handoff_worker_->prepared_count() : 0;
        stats.external_ipc_prepare_failed =
            external_ipc_handoff_worker_ ? external_ipc_handoff_worker_->prepare_failed() : 0;
        stats.external_ipc_prepared =
            external_ipc_handoff_worker_ ? external_ipc_handoff_worker_->prepared() : false;
        if (external_ipc_handoff_worker_) {
            stats.deferred_release_pending =
                external_ipc_handoff_worker_->deferred_release_pending();
            stats.deferred_release_cap_skips =
                external_ipc_handoff_worker_->deferred_release_cap_skips();
            stats.deferred_release_copy_fallbacks =
                external_ipc_handoff_worker_->deferred_release_copy_fallbacks();
            stats.deferred_release_pending_max =
                external_ipc_handoff_worker_->deferred_release_pending_max();
            stats.detect_priority_gated_frames =
                external_ipc_handoff_worker_->detect_priority_gated_frames();
            stats.detect_priority_waited_frames =
                external_ipc_handoff_worker_->detect_priority_waited_frames();
            stats.detect_priority_wait_timeouts =
                external_ipc_handoff_worker_->detect_priority_wait_timeouts();
            stats.detect_priority_wait_total_ns =
                external_ipc_handoff_worker_->detect_priority_wait_total_ns();
            stats.detect_priority_wait_max_ns =
                external_ipc_handoff_worker_->detect_priority_wait_max_ns();
        }
    } else if (recording_sink_mode_ == "real") {
        accumulate_worker(primary_preprocess_worker_, true);
        for (const auto& [gpu_id, worker] : helper_preprocess_workers_) {
            (void)gpu_id;
            accumulate_worker(worker, false);
        }

        stats.preprocess_fps = stats.preprocess_fps_primary + stats.preprocess_fps_helpers;
        stats.encode_fps = stats.encode_fps_primary + stats.encode_fps_helpers;
    }
    stats.submitted_frames = submitted_frames_.load(std::memory_order_relaxed);
    stats.primary_routed_frames = primary_routed_frames_.load(std::memory_order_relaxed);
    stats.helper_requested_frames = helper_requested_frames_.load(std::memory_order_relaxed);
    stats.helper_fallback_frames = helper_fallback_frames_.load(std::memory_order_relaxed);
    stats.helper_dispatched_frames = helper_dispatched_frames_.load(std::memory_order_relaxed);
    stats.enqueue_rejected_frames = enqueue_rejected_frames_.load(std::memory_order_relaxed);
    stats.last_target_gpu_id = last_target_gpu_id_.load(std::memory_order_relaxed);
    stats.last_route_mode =
        last_route_mode_.load(std::memory_order_relaxed) == kRouteModeHelper ? "helper" : "primary";
    return stats;
}

std::string RecordingIngress::DrainStateSummary() const
{
    if (recording_sink_mode_ == "external_ipc") {
        return external_ipc_handoff_worker_
            ? external_ipc_handoff_worker_->drain_state_summary()
            : std::string("no_handoff_worker");
    }
    return std::string("sink=") + recording_sink_mode_ + (IsDrained() ? " drained" : " not_drained");
}

bool RecordingIngress::IsDrained() const
{
    if (recording_sink_mode_ == "immediate_recycle") {
        return true;
    }
    if (recording_sink_mode_ == "threaded_handoff_only") {
        return !threaded_handoff_worker_ || threaded_handoff_worker_->IsDrained();
    }
    if (recording_sink_mode_ == "external_ipc") {
        return !external_ipc_handoff_worker_ || external_ipc_handoff_worker_->IsDrained();
    }
    if (primary_preprocess_worker_ && !primary_preprocess_worker_->IsDrained()) {
        return false;
    }
    for (const auto& [gpu_id, worker] : helper_preprocess_workers_) {
        (void)gpu_id;
        if (worker && !worker->IsDrained()) {
            return false;
        }
    }
    return true;
}

void RecordingIngress::start()
{
    if (threaded_handoff_worker_) {
        threaded_handoff_worker_->SetMaxQueueSize(240);
        threaded_handoff_worker_->StartThread();
    }
    if (external_ipc_handoff_worker_) {
        external_ipc_handoff_worker_->SetMaxQueueSize(240);
        external_ipc_handoff_worker_->StartThread();
    }
}

bool RecordingIngress::uses_external_ipc() const
{
    return recording_sink_mode_ == "external_ipc";
}

void RecordingIngress::request_recording_drain()
{
    if (external_ipc_handoff_worker_) {
        external_ipc_handoff_worker_->RequestRecordingDrain("recording_draining");
    }
}

void RecordingIngress::request_stop()
{
    if (threaded_handoff_worker_) {
        threaded_handoff_worker_->StopThread();
    }
    if (external_ipc_handoff_worker_) {
        external_ipc_handoff_worker_->StopThread();
    }
}

void RecordingIngress::shutdown()
{
    request_stop();
    threaded_handoff_worker_.reset();
    external_ipc_handoff_worker_.reset();
}

const COffThreadMachine* RecordingIngress::handoff_worker() const
{
    if (external_ipc_handoff_worker_) {
        return external_ipc_handoff_worker_.get();
    }
    return threaded_handoff_worker_.get();
}

void RecordingIngress::reset_external_ipc_connection()
{
    if (external_ipc_handoff_worker_) {
        external_ipc_handoff_worker_->ResetConnection();
    }
}

bool RecordingIngress::requires_owned_cuda_source() const
{
    return recording_sink_mode_ == "external_ipc";
}

void RecordingIngress::release_entry(WORKER_ENTRY* entry)
{
    release_recording_entry_to_recycle(
        recycle_queue_,
        entry,
        WorkerEntryReleaseContext{camera_serial_.c_str(), "recording_ingress"});
}

void RecordingIngress::SetPoolBuffers(const std::vector<std::pair<unsigned char*, size_t>>& buffers)
{
    pool_buffers_ = buffers;
    if (external_ipc_handoff_worker_) {
        external_ipc_handoff_worker_->SetPoolBuffers(pool_buffers_);
    }
}
