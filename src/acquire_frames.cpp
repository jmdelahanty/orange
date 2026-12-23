// src/acquire_frames.cpp

#include "acquire_frames.h"
#include "recording_startup_audit.h"
#include "ptp_readback_evidence.h"
#include "nvtx_profiling.h"
#include "NvEncoder/NvCodecUtils.h"
#include "image_processing.h"
#include "kernel.cuh"
#include <chrono>
#include <deque>
#include <cuda_runtime.h>
#include "global.h"
#include "thread.h"
#include "opengldisplay.h"
#include "yolo_worker.h"
#include "yolo_runtime_flags.h"
#include "late_owned_copy.h"
#include "image_writer_worker.h"
#include "crop_and_encode_worker.h"
#include "display_preview_policy.h"
#include "recording_ingress.h"
#include "spatial_snapshot_worker.h"
#include "empty_background_burst_worker.h"
#include "cuda_context_debug.h"
#include "frame_ipc_manager.h"
#include "shaman_v2_recording_identity.h"
#include "fsuid_guard.h"
#include "gui/startup_timing.h"
#include "latency_stats.h"
#include "project.h"
#include "worker_entry_release.h"
#include "yolo_event_log.h"
#include <atomic>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include "timing/clock.h"
#include "timing/log_writer.h"
#include "camera_stream_event_log.h"
#include <limits>
#include <map>

#ifndef PIPELINE_PROFILE
#if defined(YOLO_PROFILE) && YOLO_PROFILE
#define PIPELINE_PROFILE 1
#else
#define PIPELINE_PROFILE 0
#endif
#endif
#if PIPELINE_PROFILE
static constexpr int kCopyProfileLogEvery = 60;
#endif
static constexpr int64_t kPtpStaleReceiveThresholdNs = 50LL * 1000LL * 1000LL;
static constexpr size_t kPtpReceiveHistoryLimit = 256;
static constexpr size_t kRecordingSubmitHistoryLimit = 256;
static constexpr uint64_t kAcquisitionCadenceProbeFrameMin = 80;
static constexpr uint64_t kAcquisitionCadenceProbeFrameMax = 160;

namespace {
bool env_flag_enabled(const char* name, bool default_value)
{
    const char* value = std::getenv(name);
    if (!value || !*value) {
        return default_value;
    }

    std::string normalized(value);
    std::transform(
        normalized.begin(),
        normalized.end(),
        normalized.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return normalized != "0" &&
           normalized != "false" &&
           normalized != "off" &&
           normalized != "no";
}

int env_positive_int(const char* name, int default_value, int max_value)
{
    const char* value = std::getenv(name);
    if (!value || !*value) {
        return default_value;
    }
    char* end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (end == value || *end != '\0' || parsed < 1 || parsed > max_value) {
        std::cerr << "[ACQ] Ignoring invalid " << name << "='" << value
                  << "', using " << default_value << std::endl;
        return default_value;
    }
    return static_cast<int>(parsed);
}

// ORANGE_PTP_LATCH_AFTER_FANOUT (default on): perform the decimated
// GevTimestampControlLatch register round trips after the frame has been
// fanned out to YOLO/display/recording instead of before. The latch costs
// 1.7-3.8 ms of synchronous control-channel traffic on the acquisition
// thread; before this change every latch frame reached the YOLO queue that
// much late (docs/detect_latency_review_2026_09_03.md, finding 3). Set to 0
// to restore the pre-fanout order.
bool ptp_latch_after_fanout()
{
    static const bool enabled = []() {
        const char* env = std::getenv("ORANGE_PTP_LATCH_AFTER_FANOUT");
        bool on = true;
        if (env && *env) {
            std::string normalized(env);
            std::transform(
                normalized.begin(),
                normalized.end(),
                normalized.begin(),
                [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            on = normalized != "0" &&
                 normalized != "false" &&
                 normalized != "off" &&
                 normalized != "no";
        }
        std::cout << "[PTP] Register latch runs "
                  << (on ? "after" : "before") << " frame fanout" << std::endl;
        return on;
    }();
    return enabled;
}

int ptp_register_read_decimate()
{
    static const int decimate = []() {
        const int value = env_positive_int(
            "ORANGE_PTP_REGISTER_READ_DECIMATE",
            1,
            1000000);
        if (value > 1) {
            std::cout << "[PTP] GevTimestampValue register reads decimated 1/"
                      << value << " frames" << std::endl;
        }
        return value;
    }();
    return decimate;
}

struct RunningInt64Stats {
    int64_t min = std::numeric_limits<int64_t>::max();
    int64_t max = std::numeric_limits<int64_t>::min();
    long double sum = 0.0;
    uint64_t samples = 0;
    int64_t last = 0;

    void add(int64_t value) {
        if (value < min) min = value;
        if (value > max) max = value;
        sum += static_cast<long double>(value);
        last = value;
        ++samples;
    }

    void reset() {
        min = std::numeric_limits<int64_t>::max();
        max = std::numeric_limits<int64_t>::min();
        sum = 0.0;
        samples = 0;
        last = 0;
    }

    nlohmann::json to_json() const {
        nlohmann::json out = nlohmann::json::object();
        out["samples"] = samples;
        if (samples == 0) {
            return out;
        }
        out["min"] = min;
        out["max"] = max;
        out["last"] = last;
        out["mean"] = static_cast<double>(sum / static_cast<long double>(samples));
        return out;
    }
};

struct RunningDoubleStats {
    double min = std::numeric_limits<double>::infinity();
    double max = -std::numeric_limits<double>::infinity();
    long double sum = 0.0;
    uint64_t samples = 0;
    double last = 0.0;

    void add(double value) {
        if (value < min) min = value;
        if (value > max) max = value;
        sum += static_cast<long double>(value);
        last = value;
        ++samples;
    }

    void reset() {
        min = std::numeric_limits<double>::infinity();
        max = -std::numeric_limits<double>::infinity();
        sum = 0.0;
        samples = 0;
        last = 0.0;
    }

    nlohmann::json to_json() const {
        nlohmann::json out = nlohmann::json::object();
        out["samples"] = samples;
        if (samples == 0) {
            return out;
        }
        out["min"] = min;
        out["max"] = max;
        out["last"] = last;
        out["mean"] = static_cast<double>(sum / static_cast<long double>(samples));
        return out;
    }
};

struct PipelinePerfSample {
    // Host realtime at the sample (CLOCK_REALTIME ns); written as the
    // one-second timestamp_utc column by the log writer thread.
    uint64_t timestamp_realtime_ns = 0;
    uint64_t frame_id = 0;
    uint64_t recording_frame_id = 0;
    double acquisition_fps = 0.0;
    double preprocess_fps = 0.0;
    double preprocess_fps_primary = 0.0;
    double preprocess_fps_helpers = 0.0;
    double encode_fps = 0.0;
    double encode_fps_primary = 0.0;
    double encode_fps_helpers = 0.0;
    int display_queue_depth = -1;
    int display_preview_max_fps = -1;
    uint64_t display_preview_eligible_frames = 0;
    uint64_t display_preview_selected_frames = 0;
    uint64_t display_preview_skipped_frames = 0;
    int yolo_queue_depth = -1;
    int preprocess_queue_depth = -1;
    int encode_queue_depth = -1;
    int free_entries_available = -1;
    int free_entries_low_watermark = -1;
    int free_events_available = -1;
    int free_events_low_watermark = -1;
    int yolo_events_available = -1;
    int yolo_events_low_watermark = -1;
    int pending_requeues = -1;
    uint64_t acquisition_resource_starvations = 0;
    uint64_t worker_enqueue_rejections = 0;
    uint64_t worker_entry_release_underflows = 0;
    uint64_t worker_entry_double_releases = 0;
    uint64_t worker_entry_retain_after_release_count = 0;
    uint64_t worker_entry_release_underflows_global = 0;
    uint64_t worker_entry_double_releases_global = 0;
    uint64_t worker_entry_retain_after_release_global = 0;
    uint64_t worker_entry_release_underflows_camera = 0;
    uint64_t worker_entry_double_releases_camera = 0;
    uint64_t worker_entry_retain_after_release_camera = 0;
    int preprocess_buffers_available = -1;
    int preprocess_events_available = -1;
    uint64_t preprocess_resource_waits = 0;
    uint64_t preprocess_frames_dropped = 0;
    uint64_t detect_priority_gated_frames = 0;
    uint64_t detect_priority_waited_frames = 0;
    uint64_t detect_priority_wait_timeouts = 0;
    uint64_t detect_priority_wait_total_ns = 0;
    uint64_t detect_priority_wait_max_ns = 0;
    uint64_t encode_failures = 0;
    uint64_t encode_slow_frames = 0;
    uint64_t external_ipc_frames_acked = 0;
    uint64_t external_ipc_failures = 0;
    uint64_t external_ipc_ack_timeouts = 0;
    uint64_t deferred_release_pending = 0;
    uint64_t deferred_release_cap_skips = 0;
    uint64_t deferred_release_copy_fallbacks = 0;
    uint64_t deferred_release_pending_max = 0;
    uint64_t submitted_frames = 0;
    uint64_t enqueue_rejected_frames = 0;
    uint64_t primary_routed_frames = 0;
    uint64_t helper_requested_frames = 0;
    uint64_t helper_fallback_frames = 0;
    uint64_t helper_dispatched_frames = 0;
    int last_target_gpu_id = -1;
    std::string last_route_mode = "primary";
    uint64_t camera_dropped_frames = 0;
    uint64_t get_frame_errors = 0;
    int last_get_frame_error_code = 0;
    std::map<int, uint64_t> get_frame_errors_by_code;
    uint64_t gpu_direct_frames = 0;
    uint64_t gpu_ring_copy_frames = 0;
    uint64_t gpu_copy_frames = 0;
};

struct PtpReceiveHistoryEntry {
    uint64_t local_frame_id = 0;
    uint64_t camera_frame_id = 0;
    uint64_t frame_timestamp_ns = 0;
    uint64_t timestamp_sys_ns = 0;
    int64_t latch_minus_frame_ns = 0;
    uint64_t frame_delta_ns = 0;
    uint64_t latch_delta_ns = 0;
    uint64_t camera_dropped_frames = 0;
    uint64_t get_frame_errors = 0;
    int last_get_frame_error_code = 0;
    int dispatch_count = 0;
    int free_entries_available = -1;
    int free_events_available = -1;
    int yolo_events_available = -1;
    size_t pending_requeues = 0;
    uint64_t acquisition_resource_starvations = 0;
    bool will_display = false;
    bool will_record = false;
    bool will_yolo = false;
    bool use_direct_pointer = false;
    bool use_ring_copy = false;
};

struct RecordingSubmitHistoryEntry {
    uint64_t local_frame_id = 0;
    uint64_t recording_frame_id = 0;
    uint64_t camera_frame_id = 0;
    int dispatch_count = 0;
    bool use_direct_pointer = false;
    bool use_ring_copy = false;
    RecordingIngressStats ingress_stats;
};

struct AcquisitionCadenceProbeSample {
    // Host realtime at the sample (CLOCK_REALTIME ns); written as the
    // one-second timestamp_utc column by the log writer thread.
    uint64_t timestamp_realtime_ns = 0;
    uint64_t local_frame_id = 0;
    uint64_t recording_frame_id = 0;
    uint64_t camera_frame_id = 0;
    uint64_t camera_timestamp_ns = 0;
    uint64_t camera_timestamp_delta_ns = 0;
    uint64_t receive_host_ns = 0;
    uint64_t receive_delta_ns = 0;
    uint64_t get_frame_wait_ns = 0;
    bool ptp_active = false;
    bool ptp_register_read = false;
    int ptp_register_read_decimate = 1;
    uint64_t ptp_register_read_age_frames = 0;
    uint64_t latched_ptp_time_ns = 0;
    int64_t latch_minus_frame_ns = 0;
    uint64_t latch_delta_ns = 0;
    // Whether the register latch ran after fanout, and how long the latch
    // round trips took on this frame (0 when no latch ran).
    bool ptp_latch_deferred = false;
    uint64_t ptp_latch_ns = 0;
    bool record_active = false;
    int dispatch_count = 0;
    bool will_display = false;
    int display_preview_max_fps = -1;
    uint64_t display_preview_eligible_frames = 0;
    uint64_t display_preview_selected_frames = 0;
    uint64_t display_preview_skipped_frames = 0;
    bool will_record = false;
    bool will_yolo = false;
    bool use_direct_pointer = false;
    bool use_ring_copy = false;
    int free_entries_available = -1;
    int free_entries_low_watermark = -1;
    int free_events_available = -1;
    int free_events_low_watermark = -1;
    int yolo_events_available = -1;
    int yolo_events_low_watermark = -1;
    size_t pending_requeues = 0;
    uint64_t acquisition_resource_starvations = 0;
    uint64_t worker_enqueue_rejections = 0;
    uint64_t camera_dropped_frames = 0;
    uint64_t get_frame_errors = 0;
    int last_get_frame_error_code = 0;
    uint64_t recording_submit_host_ns = 0;
    uint64_t receive_to_submit_ns = 0;
    int recording_target_gpu_id = -1;
    bool recording_helper_requested = false;
    bool recording_route_helper = false;
    int helper_enqueue_queue_depth = -1;
    int helper_enqueue_available_buffers = -1;
    int helper_enqueue_available_events = -1;
    uint64_t helper_enqueue_delay_ns = 0;
    RecordingIngressStats ingress_stats;
};

// Ring release timeline (ORANGE_ACQ_RING_RELEASE_LOG=1, diagnostic): one row
// per camera frame buffer returned to the SDK, with when the frame arrived,
// when its pool copy and consumer were first seen complete by the
// acquisition loop, when the buffer was actually requeued, and how many
// buffers were still held. Aligns with Cam<serial>_owner_push.csv from the
// external handoff worker via local_frame_id (2026-09-19).
class RingReleaseRecorder {
public:
    struct Row {
        uint64_t local_frame_id = 0;
        uint64_t camera_frame_id = 0;
        uint64_t receive_ns = 0;
        uint64_t copy_seen_ns = 0;
        uint64_t consumer_seen_ns = 0;
        uint64_t requeue_ns = 0;
        size_t pending_after = 0;
        uint64_t dropped_total = 0;
        bool forced = false;
    };

    explicit RingReleaseRecorder(const CameraParams* camera_params)
        : camera_params_(camera_params),
          enabled_(orange::yolo_flags::EnvFlag("ORANGE_ACQ_RING_RELEASE_LOG", false)) {
        if (enabled_) {
            orange::timing::LogChannelOptions options;
            options.name = "ring_release";
            options.capacity = 1 << 16;
            channel_ = orange::timing::LogChannel<Row>::Create(options, &FormatRow);
        }
    }
    ~RingReleaseRecorder() {
        Close();
        if (channel_) {
            channel_->Retire();
        }
    }
    // Hot thread: queues the file switch; the writer thread opens the file.
    void Rotate(const std::string& folder) {
        if (!enabled_ || folder == current_folder_) {
            return;
        }
        Close();
        if (folder.empty()) {
            return;
        }
        current_folder_ = folder;
        max_local_frame_id_logged_ = 0;
        const std::string serial = camera_params_ ? camera_params_->camera_serial : "unknown";
        const std::string path = (std::filesystem::path(folder) / ("Cam" + serial + "_ring_release.csv")).string();
        channel_->Open(path,
                       "stream_frame_id,camera_frame_id,receive_host_ns,copy_ready_seen_ns,consumer_done_seen_ns,"
                       "requeue_host_ns,hold_ns,pending_after,camera_dropped_frames_total,forced\n");
        std::cout << "[ACQ_RING] Cam " << serial << " logging ring releases to " << path << std::endl;
    }
    // Hot thread: copies the values into the channel's ring (no formatting,
    // no I/O, no allocation); the writer thread formats and writes them.
    void Record(uint64_t local_frame_id, uint64_t camera_frame_id, uint64_t receive_ns,
                uint64_t copy_seen_ns, uint64_t consumer_seen_ns, uint64_t requeue_ns,
                size_t pending_after, uint64_t dropped_total, bool forced) {
        if (current_folder_.empty()) {
            return;
        }
        channel_->Emit(Row{local_frame_id, camera_frame_id, receive_ns, copy_seen_ns, consumer_seen_ns,
                           requeue_ns, pending_after, dropped_total, forced});
        max_local_frame_id_logged_ = std::max(max_local_frame_id_logged_, local_frame_id);
    }
    // A frame's slot is requeued after the frame (deferred release), so the
    // last recorded frame's row arrives after recording stops.
    bool LoggedThrough(uint64_t local_frame_id) const {
        return !enabled_ || max_local_frame_id_logged_ >= local_frame_id;
    }
    void Close() {
        if (!current_folder_.empty()) {
            channel_->Close();
            const uint64_t dropped = channel_->counters().dropped_queue_full;
            if (dropped > reported_dropped_) {
                std::cerr << "[ACQ_RING] Cam " << (camera_params_ ? camera_params_->camera_serial : "unknown")
                          << " ring release log dropped " << (dropped - reported_dropped_) << " rows" << std::endl;
                reported_dropped_ = dropped;
            }
        }
        current_folder_.clear();
    }
private:
    static void FormatRow(const Row& r, std::string& out) {
        char buf[256];
        const int n = std::snprintf(
            buf, sizeof(buf), "%llu,%llu,%llu,%llu,%llu,%llu,%llu,%zu,%llu,%d\n",
            static_cast<unsigned long long>(r.local_frame_id), static_cast<unsigned long long>(r.camera_frame_id),
            static_cast<unsigned long long>(r.receive_ns), static_cast<unsigned long long>(r.copy_seen_ns),
            static_cast<unsigned long long>(r.consumer_seen_ns), static_cast<unsigned long long>(r.requeue_ns),
            static_cast<unsigned long long>(r.requeue_ns > r.receive_ns ? r.requeue_ns - r.receive_ns : 0),
            r.pending_after, static_cast<unsigned long long>(r.dropped_total), r.forced ? 1 : 0);
        if (n > 0) {
            out.append(buf, static_cast<size_t>(n));
        }
    }
    const CameraParams* camera_params_ = nullptr;
    bool enabled_ = false;
    std::string current_folder_;
    uint64_t max_local_frame_id_logged_ = 0;
    uint64_t reported_dropped_ = 0;
    std::shared_ptr<orange::timing::LogChannel<Row>> channel_;
};

static const char kAcquisitionCadenceProbeHeader[] =
    "timestamp_utc,stream_frame_id,recording_frame_id,camera_frame_id,"
                 "camera_timestamp_ns,camera_timestamp_delta_ns,"
                 "receive_host_ns,receive_delta_ns,get_frame_wait_ns,"
                 "ptp_active,ptp_register_read,ptp_register_read_decimate,ptp_register_read_age_frames,latched_ptp_time_ns,latch_minus_frame_ns,latch_delta_ns,"
                 "record_active,dispatch_count,will_display,"
                 "display_preview_max_fps,display_preview_eligible,"
                 "display_preview_selected,display_preview_skipped,"
                 "will_record,will_yolo,"
                 "direct,ring_copy,"
                 "free_entries,free_entries_low,free_events,free_events_low,"
                 "yolo_events,yolo_events_low,pending_requeues,acq_starve,"
                 "worker_enqueue_rejections,"
                 "camera_dropped_frames,get_frame_errors,last_get_frame_error_code,"
                 "recording_submit_host_ns,receive_to_submit_ns,"
                 "recording_target_gpu_id,recording_helper_requested,recording_route_helper,"
                 "helper_enqueue_q,helper_enqueue_buffers,helper_enqueue_events,helper_enqueue_delay_ns,"
                 "submitted_frames,enqueue_rejected_frames,primary_routed_frames,helper_requested_frames,"
                 "helper_fallback_frames,helper_dispatched_frames,last_target_gpu_id,last_route_mode,"
                 "pre_q,enc_q,pre_buffers,pre_events,pre_waits,pre_drops,enc_fail,enc_slow,"
                 "ptp_latch_deferred,ptp_latch_ns\n";

class AcquisitionCadenceProbeRecorder {
public:
    explicit AcquisitionCadenceProbeRecorder(const CameraParams* camera_params)
        : camera_params_(camera_params),
          record_all_(orange::yolo_flags::EnvFlag("ORANGE_ACQ_CADENCE_PROBE_ALL", false)) {
        orange::timing::LogChannelOptions options;
        options.name = "acquisition_cadence_probe";
        options.capacity = record_all_ ? 8192 : 256;
        channel_ = orange::timing::LogChannel<AcquisitionCadenceProbeSample>::Create(options, &FormatRow);
    }

    ~AcquisitionCadenceProbeRecorder() {
        Close();
        channel_->Retire();
    }

    void Rotate(const std::string& folder) {
        if (folder == current_folder_) {
            return;
        }
        Close();
        if (!folder.empty()) {
            OpenFile(folder);
        }
    }

    // Hot thread: the sample is copied into the channel's ring; the writer
    // thread formats and writes it.
    void Record(const AcquisitionCadenceProbeSample& sample) {
        if (current_folder_.empty() || !ShouldRecord(sample)) {
            return;
        }
        channel_->Emit(sample);
    }

    static void FormatRow(const AcquisitionCadenceProbeSample& sample, std::string& out) {
        std::ostringstream line;
        line << orange::timing::utc_iso8601(orange::timing::RealtimeNs{sample.timestamp_realtime_ns}) << ","
              << sample.local_frame_id << ","
              << sample.recording_frame_id << ","
              << sample.camera_frame_id << ","
              << sample.camera_timestamp_ns << ","
              << sample.camera_timestamp_delta_ns << ","
              << sample.receive_host_ns << ","
              << sample.receive_delta_ns << ","
              << sample.get_frame_wait_ns << ","
              << (sample.ptp_active ? 1 : 0) << ","
              << (sample.ptp_register_read ? 1 : 0) << ","
              << sample.ptp_register_read_decimate << ","
              << sample.ptp_register_read_age_frames << ","
              << sample.latched_ptp_time_ns << ","
              << sample.latch_minus_frame_ns << ","
              << sample.latch_delta_ns << ","
              << (sample.record_active ? 1 : 0) << ","
              << sample.dispatch_count << ","
              << (sample.will_display ? 1 : 0) << ","
              << sample.display_preview_max_fps << ","
              << sample.display_preview_eligible_frames << ","
              << sample.display_preview_selected_frames << ","
              << sample.display_preview_skipped_frames << ","
              << (sample.will_record ? 1 : 0) << ","
              << (sample.will_yolo ? 1 : 0) << ","
              << (sample.use_direct_pointer ? 1 : 0) << ","
              << (sample.use_ring_copy ? 1 : 0) << ","
              << sample.free_entries_available << ","
              << sample.free_entries_low_watermark << ","
              << sample.free_events_available << ","
              << sample.free_events_low_watermark << ","
              << sample.yolo_events_available << ","
              << sample.yolo_events_low_watermark << ","
              << sample.pending_requeues << ","
              << sample.acquisition_resource_starvations << ","
              << sample.worker_enqueue_rejections << ","
              << sample.camera_dropped_frames << ","
              << sample.get_frame_errors << ","
              << sample.last_get_frame_error_code << ","
              << sample.recording_submit_host_ns << ","
              << sample.receive_to_submit_ns << ","
              << sample.recording_target_gpu_id << ","
              << (sample.recording_helper_requested ? 1 : 0) << ","
              << (sample.recording_route_helper ? 1 : 0) << ","
              << sample.helper_enqueue_queue_depth << ","
              << sample.helper_enqueue_available_buffers << ","
              << sample.helper_enqueue_available_events << ","
              << sample.helper_enqueue_delay_ns << ","
              << sample.ingress_stats.submitted_frames << ","
              << sample.ingress_stats.enqueue_rejected_frames << ","
              << sample.ingress_stats.primary_routed_frames << ","
              << sample.ingress_stats.helper_requested_frames << ","
              << sample.ingress_stats.helper_fallback_frames << ","
              << sample.ingress_stats.helper_dispatched_frames << ","
              << sample.ingress_stats.last_target_gpu_id << ","
              << sample.ingress_stats.last_route_mode << ","
              << sample.ingress_stats.preprocess_queue_depth << ","
              << sample.ingress_stats.encode_queue_depth << ","
              << sample.ingress_stats.preprocess_buffers_available << ","
              << sample.ingress_stats.preprocess_events_available << ","
              << sample.ingress_stats.preprocess_resource_waits << ","
              << sample.ingress_stats.preprocess_frames_dropped << ","
              << sample.ingress_stats.encode_failures << ","
              << sample.ingress_stats.encode_slow_frames << ","
              << (sample.ptp_latch_deferred ? 1 : 0) << ","
              << sample.ptp_latch_ns << "\n";
        out += line.str();
    }

    void Close() {
        if (!current_folder_.empty()) {
            channel_->Close();
            const uint64_t dropped = channel_->counters().dropped_queue_full;
            if (dropped > reported_dropped_) {
                std::cerr << "[ACQ_CADENCE] " << file_path_ << " dropped " << (dropped - reported_dropped_)
                          << " rows" << std::endl;
                reported_dropped_ = dropped;
            }
        }
        current_folder_.clear();
        file_path_.clear();
    }

    bool RecordsAllFrames() const { return record_all_; }

private:
    bool ShouldRecord(const AcquisitionCadenceProbeSample& sample) const {
        // ORANGE_ACQ_CADENCE_PROBE_ALL=1: every frame instead of the 80-160
        // window (diagnostic; one row per frame, handed to the sink thread). The acquisition
        // loop's outer window gate must also consult RecordsAllFrames(); until
        // 2026-09-20 it did not, which is why the flag produced 82 rows.
        if (record_all_) {
            return true;
        }
        const uint64_t probe_frame =
            sample.recording_frame_id > 0 ? sample.recording_frame_id : sample.local_frame_id;
        return probe_frame >= kAcquisitionCadenceProbeFrameMin &&
               probe_frame <= kAcquisitionCadenceProbeFrameMax;
    }

    // Hot thread: queues the file switch; the writer thread opens the file.
    void OpenFile(const std::string& folder) {
        current_folder_ = folder;
        const std::string serial = camera_params_ ? camera_params_->camera_serial : "unknown";
        file_path_ = (std::filesystem::path(current_folder_) /
                      ("Cam" + serial + "_acquisition_cadence_probe.csv")).string();
        channel_->Open(file_path_, kAcquisitionCadenceProbeHeader);
        if (record_all_) {
            std::cout << "[ACQ_CADENCE] Cam " << serial << " logging EVERY frame to " << file_path_ << std::endl;
        } else {
            std::cout << "[ACQ_CADENCE] Cam " << serial
                      << " logging frames "
                      << kAcquisitionCadenceProbeFrameMin << "-"
                      << kAcquisitionCadenceProbeFrameMax
                      << " to " << file_path_ << std::endl;
        }
    }

    const CameraParams* camera_params_ = nullptr;
    bool record_all_ = false;
    std::string current_folder_;
    std::string file_path_;
    uint64_t reported_dropped_ = 0;
    std::shared_ptr<orange::timing::LogChannel<AcquisitionCadenceProbeSample>> channel_;
};

void append_ptp_receive_history(std::deque<PtpReceiveHistoryEntry>* history,
                                const PtpReceiveHistoryEntry& entry) {
    if (!history) {
        return;
    }
    history->push_back(entry);
    while (history->size() > kPtpReceiveHistoryLimit) {
        history->pop_front();
    }
}

void dump_ptp_receive_history(const CameraParams* camera_params,
                              const CameraControl* camera_control,
                              const std::deque<PtpReceiveHistoryEntry>& history,
                              const PtpReceiveHistoryEntry& trigger_entry) {
    const std::string serial =
        camera_params ? camera_params->camera_serial : std::string("<unknown>");
    std::cout << "[PTP_STALE_DUMP] cam=" << serial
              << " threshold_ns=" << kPtpStaleReceiveThresholdNs
              << " trigger_local_frame=" << trigger_entry.local_frame_id
              << " trigger_camera_frame_id=" << trigger_entry.camera_frame_id
              << " trigger_latch_minus_frame_ns=" << trigger_entry.latch_minus_frame_ns
              << " gate_offset_ns="
              << (camera_params ? camera_params->ptp_gate_offset_ns : 0ULL)
              << " ptp_gate_acquisition_mode="
              << (camera_params ? camera_params->ptp_gate_acquisition_mode : std::string("<unknown>"))
              << " sync_camera="
              << (camera_control && camera_control->sync_camera ? 1 : 0)
              << " history_entries=" << history.size()
              << std::endl;

    size_t index = 0;
    for (const PtpReceiveHistoryEntry& entry : history) {
        std::cout << "  [PTP_STALE_DUMP][" << index << "]"
                  << " local_frame=" << entry.local_frame_id
                  << " camera_frame_id=" << entry.camera_frame_id
                  << " frame_ts_ns=" << entry.frame_timestamp_ns
                  << " timestamp_sys_ns=" << entry.timestamp_sys_ns
                  << " latch_minus_frame_ns=" << entry.latch_minus_frame_ns
                  << " frame_delta_ns=" << entry.frame_delta_ns
                  << " latch_delta_ns=" << entry.latch_delta_ns
                  << " camera_dropped_frames=" << entry.camera_dropped_frames
                  << " get_frame_errors=" << entry.get_frame_errors
                  << " last_get_frame_error_code=" << entry.last_get_frame_error_code
                  << " dispatch_count=" << entry.dispatch_count
                  << " free_entries=" << entry.free_entries_available
                  << " free_events=" << entry.free_events_available
                  << " yolo_events=" << entry.yolo_events_available
                  << " pending_requeues=" << entry.pending_requeues
                  << " acq_starve=" << entry.acquisition_resource_starvations
                  << " will_display=" << (entry.will_display ? 1 : 0)
                  << " will_record=" << (entry.will_record ? 1 : 0)
                  << " will_yolo=" << (entry.will_yolo ? 1 : 0)
                  << " direct=" << (entry.use_direct_pointer ? 1 : 0)
                  << " ring_copy=" << (entry.use_ring_copy ? 1 : 0)
                  << std::endl;
        ++index;
    }
}

void append_recording_submit_history(std::deque<RecordingSubmitHistoryEntry>* history,
                                     const RecordingSubmitHistoryEntry& entry)
{
    if (!history) {
        return;
    }
    history->push_back(entry);
    while (history->size() > kRecordingSubmitHistoryLimit) {
        history->pop_front();
    }
}

void dump_recording_submit_history(const CameraParams* camera_params,
                                   const std::deque<RecordingSubmitHistoryEntry>& history)
{
    const std::string serial =
        camera_params ? camera_params->camera_serial : std::string("<unknown>");
    std::cout << "[PTP_STALE_DUMP][RECORDING] cam=" << serial
              << " history_entries=" << history.size()
              << std::endl;

    size_t index = 0;
    for (const RecordingSubmitHistoryEntry& entry : history) {
        std::cout << "  [PTP_STALE_DUMP][RECORDING][" << index << "]"
                  << " local_frame=" << entry.local_frame_id
                  << " recording_frame=" << entry.recording_frame_id
                  << " camera_frame_id=" << entry.camera_frame_id
                  << " dispatch_count=" << entry.dispatch_count
                  << " direct=" << (entry.use_direct_pointer ? 1 : 0)
                  << " ring_copy=" << (entry.use_ring_copy ? 1 : 0)
                  << " submitted=" << entry.ingress_stats.submitted_frames
                  << " enqueue_rejected=" << entry.ingress_stats.enqueue_rejected_frames
                  << " primary_routed=" << entry.ingress_stats.primary_routed_frames
                  << " helper_requested=" << entry.ingress_stats.helper_requested_frames
                  << " helper_fallback=" << entry.ingress_stats.helper_fallback_frames
                  << " helper_dispatched=" << entry.ingress_stats.helper_dispatched_frames
                  << " pre_q=" << entry.ingress_stats.preprocess_queue_depth
                  << " enc_q=" << entry.ingress_stats.encode_queue_depth
                  << " pre_buf=" << entry.ingress_stats.preprocess_buffers_available
                  << " pre_evt=" << entry.ingress_stats.preprocess_events_available
                  << " pre_waits=" << entry.ingress_stats.preprocess_resource_waits
                  << " pre_drops=" << entry.ingress_stats.preprocess_frames_dropped
                  << " enc_fail=" << entry.ingress_stats.encode_failures
                  << " enc_slow=" << entry.ingress_stats.encode_slow_frames
                  << " last_target_gpu_id=" << entry.ingress_stats.last_target_gpu_id
                  << " last_route_mode=" << entry.ingress_stats.last_route_mode
                  << std::endl;
        ++index;
    }
}

int resolve_display_preview_max_fps(const CameraEachSelect* camera_select)
{
    int configured = camera_select ? camera_select->display_preview_max_fps : 60;
    const char* env = std::getenv("ORANGE_DISPLAY_PREVIEW_MAX_FPS");
    if (!env || !*env) {
        env = std::getenv("ORANGE_DISPLAY_MAX_FPS");
    }
    if (env && *env) {
        char* end = nullptr;
        const long parsed = std::strtol(env, &end, 10);
        if (end != env && *end == '\0' && parsed >= 0 && parsed <= 10000) {
            configured = static_cast<int>(parsed);
        } else {
            std::cerr << "[DISPLAY_PREVIEW] Ignoring invalid preview fps '"
                      << env << "'" << std::endl;
        }
    }
    return configured;
}

class PipelinePerfRecorder {
public:
    // Running statistics for the end-of-recording summary in
    // recording_snapshot.json (pipeline_metrics).
    struct Stats {
    uint64_t samples_ = 0;
    bool have_last_sample_ = false;
    PipelinePerfSample last_sample_;
    RunningDoubleStats acquisition_fps_{};
    RunningDoubleStats preprocess_fps_{};
    RunningDoubleStats preprocess_fps_primary_{};
    RunningDoubleStats preprocess_fps_helpers_{};
    RunningDoubleStats encode_fps_{};
    RunningDoubleStats encode_fps_primary_{};
    RunningDoubleStats encode_fps_helpers_{};
    RunningInt64Stats display_queue_depth_{};
    RunningInt64Stats yolo_queue_depth_{};
    RunningInt64Stats preprocess_queue_depth_{};
    RunningInt64Stats encode_queue_depth_{};
    RunningInt64Stats free_entries_available_{};
    RunningInt64Stats free_entries_low_watermark_{};
    RunningInt64Stats free_events_available_{};
    RunningInt64Stats free_events_low_watermark_{};
    RunningInt64Stats yolo_events_available_{};
    RunningInt64Stats yolo_events_low_watermark_{};
    RunningInt64Stats pending_requeues_{};
    RunningInt64Stats preprocess_buffers_available_{};
    RunningInt64Stats preprocess_events_available_{};
    };

    explicit PipelinePerfRecorder(const CameraParams* camera_params)
        : camera_params_(camera_params) {
        orange::timing::LogChannelOptions options;
        options.name = "pipeline_perf";
        options.capacity = 1024;  // 1 Hz rows
        channel_ = orange::timing::LogChannel<PipelinePerfSample>::Create(options, &FormatRow);
    }

    ~PipelinePerfRecorder() {
        Close();
        channel_->Retire();
    }

    const std::string& current_folder() const {
        return current_folder_;
    }

    void Rotate(const std::string& folder) {
        if (folder == current_folder_) {
            return;
        }
        CloseCurrent();
        if (!folder.empty()) {
            OpenFile(folder);
        }
    }

    // Acquisition thread, 1 Hz: the sample goes to the log writer's queue;
    // the running statistics stay here (cheap) for the end-of-recording
    // summary, which the writer thread persists.
    void Record(const PipelinePerfSample& sample) {
        if (current_folder_.empty()) {
            return;
        }
        channel_->Emit(sample);

        stats.acquisition_fps_.add(sample.acquisition_fps);
        stats.preprocess_fps_.add(sample.preprocess_fps);
        stats.preprocess_fps_primary_.add(sample.preprocess_fps_primary);
        stats.preprocess_fps_helpers_.add(sample.preprocess_fps_helpers);
        stats.encode_fps_.add(sample.encode_fps);
        stats.encode_fps_primary_.add(sample.encode_fps_primary);
        stats.encode_fps_helpers_.add(sample.encode_fps_helpers);
        stats.display_queue_depth_.add(sample.display_queue_depth);
        stats.yolo_queue_depth_.add(sample.yolo_queue_depth);
        stats.preprocess_queue_depth_.add(sample.preprocess_queue_depth);
        stats.encode_queue_depth_.add(sample.encode_queue_depth);
        stats.free_entries_available_.add(sample.free_entries_available);
        stats.free_entries_low_watermark_.add(sample.free_entries_low_watermark);
        stats.free_events_available_.add(sample.free_events_available);
        stats.free_events_low_watermark_.add(sample.free_events_low_watermark);
        stats.yolo_events_available_.add(sample.yolo_events_available);
        stats.yolo_events_low_watermark_.add(sample.yolo_events_low_watermark);
        stats.pending_requeues_.add(sample.pending_requeues);
        stats.preprocess_buffers_available_.add(sample.preprocess_buffers_available);
        stats.preprocess_events_available_.add(sample.preprocess_events_available);
        stats.last_sample_ = sample;
        stats.have_last_sample_ = true;
        ++stats.samples_;
    }

    void Close() {
        CloseCurrent();
    }

private:
    // Writer thread: the row exactly as it was written on the acquisition
    // thread before 2026-10-11 (std::fixed, 6 decimals, set after the header).
    static void FormatRow(const PipelinePerfSample& sample, std::string& out) {
        std::ostringstream file_;
        file_ << std::fixed << std::setprecision(6);
        file_ << orange::timing::utc_iso8601(orange::timing::RealtimeNs{sample.timestamp_realtime_ns}) << ","
              << sample.frame_id << ","
              << sample.recording_frame_id << ","
              << sample.acquisition_fps << ","
              << sample.preprocess_fps << ","
              << sample.preprocess_fps_primary << ","
              << sample.preprocess_fps_helpers << ","
              << sample.encode_fps << ","
              << sample.encode_fps_primary << ","
              << sample.encode_fps_helpers << ","
              << sample.display_queue_depth << ","
              << sample.display_preview_max_fps << ","
              << sample.display_preview_eligible_frames << ","
              << sample.display_preview_selected_frames << ","
              << sample.display_preview_skipped_frames << ","
              << sample.yolo_queue_depth << ","
              << sample.preprocess_queue_depth << ","
              << sample.encode_queue_depth << ","
              << sample.free_entries_available << ","
              << sample.free_entries_low_watermark << ","
              << sample.free_events_available << ","
              << sample.free_events_low_watermark << ","
              << sample.yolo_events_available << ","
              << sample.yolo_events_low_watermark << ","
              << sample.pending_requeues << ","
              << sample.acquisition_resource_starvations << ","
              << sample.worker_enqueue_rejections << ","
              << sample.worker_entry_release_underflows << ","
              << sample.worker_entry_double_releases << ","
              << sample.worker_entry_retain_after_release_count << ","
              << sample.worker_entry_release_underflows_global << ","
              << sample.worker_entry_double_releases_global << ","
              << sample.worker_entry_retain_after_release_global << ","
              << sample.worker_entry_release_underflows_camera << ","
              << sample.worker_entry_double_releases_camera << ","
              << sample.worker_entry_retain_after_release_camera << ","
              << sample.preprocess_buffers_available << ","
              << sample.preprocess_events_available << ","
              << sample.preprocess_resource_waits << ","
              << sample.preprocess_frames_dropped << ","
              << sample.detect_priority_gated_frames << ","
              << sample.detect_priority_waited_frames << ","
              << sample.detect_priority_wait_timeouts << ","
              << sample.detect_priority_wait_total_ns << ","
              << sample.detect_priority_wait_max_ns << ","
              << sample.encode_failures << ","
              << sample.encode_slow_frames << ","
              << sample.external_ipc_frames_acked << ","
              << sample.external_ipc_failures << ","
              << sample.external_ipc_ack_timeouts << ","
              << sample.submitted_frames << ","
              << sample.enqueue_rejected_frames << ","
              << sample.primary_routed_frames << ","
              << sample.helper_requested_frames << ","
              << sample.helper_fallback_frames << ","
              << sample.helper_dispatched_frames << ","
              << sample.last_target_gpu_id << ","
              << sample.last_route_mode << ","
              << sample.camera_dropped_frames << ","
              << sample.get_frame_errors << ","
              << sample.last_get_frame_error_code << ","
              << sample.gpu_direct_frames << ","
              << sample.gpu_ring_copy_frames << ","
              << sample.gpu_copy_frames << ","
              << sample.deferred_release_pending << ","
              << sample.deferred_release_cap_skips << ","
              << sample.deferred_release_copy_fallbacks << ","
              << sample.deferred_release_pending_max << "\n";
        out += file_.str();
    }

    // Acquisition thread: queues the file switch; the writer thread opens it.
    void OpenFile(const std::string& folder) {
        current_folder_ = folder;
        const std::string serial = camera_params_ ? camera_params_->camera_serial : "unknown";
        file_path_ = (std::filesystem::path(current_folder_) /
                      ("Cam" + serial + "_pipeline_perf.csv")).string();
        stats = Stats{};
        static const char kHeader[] =
            "timestamp_utc,stream_frame_id,recording_frame_id,acq_fps,pre_fps,pre_fps_primary,pre_fps_helpers,enc_fps,enc_fps_primary,enc_fps_helpers,"
                 "display_q,display_preview_max_fps,display_preview_eligible,display_preview_selected,display_preview_skipped,"
                 "yolo_q,pre_q,enc_q,"
                 "acq_free_entries,acq_free_entries_low,acq_free_events,acq_free_events_low,"
                 "yolo_events,yolo_events_low,pending_requeues,"
                 "acq_starve,worker_enqueue_rejections,worker_entry_release_underflows,worker_entry_double_releases,"
                 "worker_entry_retain_after_release_count,"
                 "worker_entry_release_underflows_global,worker_entry_double_releases_global,worker_entry_retain_after_release_global,"
                 "worker_entry_release_underflows_camera,worker_entry_double_releases_camera,worker_entry_retain_after_release_camera,"
                 "pre_buffers,pre_events,pre_waits,pre_drops,"
                 "detect_priority_gated_frames,detect_priority_waited_frames,detect_priority_wait_timeouts,"
                 "detect_priority_wait_total_ns,detect_priority_wait_max_ns,"
                 "enc_fail,enc_slow,"
                 "external_ipc_frames_acked,external_ipc_failures,external_ipc_ack_timeouts,"
                 "submitted_frames,enqueue_rejected_frames,primary_routed_frames,helper_requested_frames,helper_fallback_frames,helper_dispatched_frames,last_target_gpu_id,last_route_mode,"
                 "camera_dropped_frames,get_frame_errors,last_get_frame_error_code,"
                 "gpu_direct,gpu_ring,gpu_copy,"
                 "deferred_release_pending,deferred_release_cap_skips,deferred_release_copy_fallbacks,deferred_release_pending_max\n";
        channel_->Open(file_path_, kHeader);
        std::cout << "[PIPELINE] Cam " << serial
                  << " logging to " << file_path_ << std::endl;
    }

    // Acquisition thread: closes the file and hands the summary (a copy of
    // the statistics) to the writer thread, which updates recording_snapshot.json
    // after the file is closed. No file I/O here.
    void CloseCurrent() {
        if (!current_folder_.empty()) {
            channel_->Close();
            channel_->Post([camera_params = camera_params_, folder = current_folder_,
                            path = file_path_, snapshot = stats]() {
                PersistSummary(camera_params, folder, path, snapshot);
            });
        }
        current_folder_.clear();
        file_path_.clear();
        stats = Stats{};
    }

    static void PersistSummary(const CameraParams* camera_params_,
                               const std::string& current_folder_,
                               const std::string& file_path_,
                               const Stats& stats) {
        if (current_folder_.empty()) {
            return;
        }

        nlohmann::json summary = nlohmann::json::object();
        summary["schema_version"] = 1;
        summary["camera_serial"] = camera_params_ ? camera_params_->camera_serial : "";
        summary["camera_id"] = camera_params_ ? camera_params_->camera_id : -1;
        summary["gpu_id"] = camera_params_ ? camera_params_->gpu_id : -1;
        summary["gpu"] = build_gpu_runtime_info(camera_params_ ? camera_params_->gpu_id : -1);
        summary["updated_at_utc"] = get_current_utc_timestamp();
        summary["artifact_path"] = file_path_;
        summary["period_seconds"] = 1;
        summary["samples"] = stats.samples_;
        summary["finalized"] = true;

        if (stats.have_last_sample_) {
            summary["last_sample_at_utc"] = orange::timing::utc_iso8601(
                orange::timing::RealtimeNs{stats.last_sample_.timestamp_realtime_ns});
            summary["last_stream_frame_id"] = stats.last_sample_.frame_id;
            summary["last_recording_frame_id"] = stats.last_sample_.recording_frame_id;
        }

        summary["fps"] = {
            {"acquisition", stats.acquisition_fps_.to_json()},
            {"preprocess", stats.preprocess_fps_.to_json()},
            {"preprocess_primary", stats.preprocess_fps_primary_.to_json()},
            {"preprocess_helpers", stats.preprocess_fps_helpers_.to_json()},
            {"encode", stats.encode_fps_.to_json()},
            {"encode_primary", stats.encode_fps_primary_.to_json()},
            {"encode_helpers", stats.encode_fps_helpers_.to_json()},
        };
        summary["queue_depth"] = {
            {"display", stats.display_queue_depth_.to_json()},
            {"yolo", stats.yolo_queue_depth_.to_json()},
            {"preprocess", stats.preprocess_queue_depth_.to_json()},
            {"encode", stats.encode_queue_depth_.to_json()},
            {"pending_requeues", stats.pending_requeues_.to_json()},
        };
        summary["resource_availability"] = {
            {"acquire_entries", stats.free_entries_available_.to_json()},
            {"acquire_entries_low_watermark", stats.free_entries_low_watermark_.to_json()},
            {"acquire_events", stats.free_events_available_.to_json()},
            {"acquire_events_low_watermark", stats.free_events_low_watermark_.to_json()},
            {"yolo_events", stats.yolo_events_available_.to_json()},
            {"yolo_events_low_watermark", stats.yolo_events_low_watermark_.to_json()},
            {"preprocess_buffers", stats.preprocess_buffers_available_.to_json()},
            {"preprocess_events", stats.preprocess_events_available_.to_json()},
        };

        nlohmann::json totals = nlohmann::json::object();
        if (stats.have_last_sample_) {
            totals["acquisition_resource_starvations"] = stats.last_sample_.acquisition_resource_starvations;
            totals["preprocess_resource_waits"] = stats.last_sample_.preprocess_resource_waits;
            totals["preprocess_frames_dropped"] = stats.last_sample_.preprocess_frames_dropped;
            totals["detect_priority_gated_frames"] = stats.last_sample_.detect_priority_gated_frames;
            totals["detect_priority_waited_frames"] = stats.last_sample_.detect_priority_waited_frames;
            totals["detect_priority_wait_timeouts"] = stats.last_sample_.detect_priority_wait_timeouts;
            totals["detect_priority_wait_total_ns"] = stats.last_sample_.detect_priority_wait_total_ns;
            totals["detect_priority_wait_max_ns"] = stats.last_sample_.detect_priority_wait_max_ns;
            totals["encode_failures"] = stats.last_sample_.encode_failures;
            totals["encode_slow_frames"] = stats.last_sample_.encode_slow_frames;
            totals["external_ipc_frames_acked"] = stats.last_sample_.external_ipc_frames_acked;
            totals["external_ipc_failures"] = stats.last_sample_.external_ipc_failures;
            totals["external_ipc_ack_timeouts"] = stats.last_sample_.external_ipc_ack_timeouts;
            totals["worker_enqueue_rejections"] = stats.last_sample_.worker_enqueue_rejections;
            totals["worker_entry_release_underflows"] =
                stats.last_sample_.worker_entry_release_underflows;
            totals["worker_entry_double_releases"] =
                stats.last_sample_.worker_entry_double_releases;
            totals["worker_entry_retain_after_release_count"] =
                stats.last_sample_.worker_entry_retain_after_release_count;
            totals["worker_entry_release_underflows_global"] =
                stats.last_sample_.worker_entry_release_underflows_global;
            totals["worker_entry_double_releases_global"] =
                stats.last_sample_.worker_entry_double_releases_global;
            totals["worker_entry_retain_after_release_global"] =
                stats.last_sample_.worker_entry_retain_after_release_global;
            totals["worker_entry_release_underflows_camera"] =
                stats.last_sample_.worker_entry_release_underflows_camera;
            totals["worker_entry_double_releases_camera"] =
                stats.last_sample_.worker_entry_double_releases_camera;
            totals["worker_entry_retain_after_release_camera"] =
                stats.last_sample_.worker_entry_retain_after_release_camera;
            totals["submitted_frames"] = stats.last_sample_.submitted_frames;
            totals["enqueue_rejected_frames"] = stats.last_sample_.enqueue_rejected_frames;
            totals["primary_routed_frames"] = stats.last_sample_.primary_routed_frames;
            totals["helper_requested_frames"] = stats.last_sample_.helper_requested_frames;
            totals["helper_fallback_frames"] = stats.last_sample_.helper_fallback_frames;
            totals["helper_dispatched_frames"] = stats.last_sample_.helper_dispatched_frames;
            totals["last_target_gpu_id"] = stats.last_sample_.last_target_gpu_id;
            totals["last_route_mode"] = stats.last_sample_.last_route_mode;
            totals["camera_dropped_frames"] = stats.last_sample_.camera_dropped_frames;
            totals["camera_frame_id_gaps"] = stats.last_sample_.camera_dropped_frames;
            totals["get_frame_errors"] = stats.last_sample_.get_frame_errors;
            totals["last_get_frame_error_code"] = stats.last_sample_.last_get_frame_error_code;
            nlohmann::json get_frame_errors_by_code = nlohmann::json::object();
            for (const auto& [code, count] : stats.last_sample_.get_frame_errors_by_code) {
                get_frame_errors_by_code[std::to_string(code)] = count;
            }
            totals["get_frame_errors_by_code"] = get_frame_errors_by_code;
            totals["display_preview_max_fps"] = stats.last_sample_.display_preview_max_fps;
            totals["display_preview_eligible_frames"] = stats.last_sample_.display_preview_eligible_frames;
            totals["display_preview_selected_frames"] = stats.last_sample_.display_preview_selected_frames;
            totals["display_preview_skipped_frames"] = stats.last_sample_.display_preview_skipped_frames;
            totals["gpu_direct_frames"] = stats.last_sample_.gpu_direct_frames;
            totals["gpu_ring_copy_frames"] = stats.last_sample_.gpu_ring_copy_frames;
            totals["gpu_copy_frames"] = stats.last_sample_.gpu_copy_frames;
        }
        summary["totals"] = totals;
        if (stats.have_last_sample_) {
            summary["routing"] = {
                {"submitted_frames", stats.last_sample_.submitted_frames},
                {"enqueue_rejected_frames", stats.last_sample_.enqueue_rejected_frames},
                {"primary_routed_frames", stats.last_sample_.primary_routed_frames},
                {"helper_requested_frames", stats.last_sample_.helper_requested_frames},
                {"helper_fallback_frames", stats.last_sample_.helper_fallback_frames},
                {"helper_dispatched_frames", stats.last_sample_.helper_dispatched_frames},
                {"last_target_gpu_id", stats.last_sample_.last_target_gpu_id},
                {"last_route_mode", stats.last_sample_.last_route_mode}
            };
        }

        if (!update_recording_snapshot_pipeline_metrics(
                current_folder_,
                camera_params_ ? camera_params_->camera_serial : "",
                summary)) {
            std::cerr << "[PIPELINE] Cam "
                      << (camera_params_ ? camera_params_->camera_serial : "unknown")
                      << " failed to update recording snapshot with pipeline metrics"
                      << std::endl;
        }
    }

    const CameraParams* camera_params_ = nullptr;
    std::string current_folder_;
    std::string file_path_;
    Stats stats;
    std::shared_ptr<orange::timing::LogChannel<PipelinePerfSample>> channel_;
};

std::string current_recording_folder(CameraControl* camera_control) {
    std::lock_guard<std::mutex> lock(camera_control->recording_folder_mutex);
    return camera_control->recording_folder;
}
}

// The expensive half of the PTP check: one GigE Vision command and two
// register reads over the control channel (1.7-3.8 ms observed). Runs either
// inline from PTP_timestamp_checking or, when the latch is deferred, from the
// acquisition loop after fanout. `frame_index` is the 1-based local frame the
// latch is attributed to.
static inline void PTP_register_latch(PTPState *ptp_state,
                                      CameraEmergent *ecam,
                                      CameraParams *camera_params,
                                      uint64_t frame_index){
    NVTX_RANGE("PTP_Register_Latch");
    EVT_CameraExecuteCommand(&ecam->camera, "GevTimestampControlLatch");
    EVT_CameraGetUInt32Param(&ecam->camera, "GevTimestampValueHigh", &ptp_state->ptp_time_high);
    EVT_CameraGetUInt32Param(&ecam->camera, "GevTimestampValueLow", &ptp_state->ptp_time_low);
    const unsigned long long latched_ptp_time =
        (((unsigned long long)(ptp_state->ptp_time_high)) << 32) |
        ((unsigned long long)(ptp_state->ptp_time_low));
    if (ptp_state->ptp_register_read_count != 0 &&
        latched_ptp_time >= ptp_state->ptp_time_prev) {
        ptp_state->ptp_time_delta = latched_ptp_time - ptp_state->ptp_time_prev;
        ptp_state->ptp_time_delta_sum += ptp_state->ptp_time_delta;
        ptp_state->ptp_time_delta_samples++;
    } else {
        ptp_state->ptp_time_delta = 0;
    }
    ptp_state->ptp_time = latched_ptp_time;
    ptp_state->ptp_time_prev = ptp_state->ptp_time;
    ptp_state->ptp_register_read_count++;
    ptp_state->last_ptp_register_read_frame = frame_index;
    ptp_state->ptp_register_read_this_frame = true;
    ptp_state->pending_register_latch = false;

    if (frame_index <= 5) {
        const int64_t latch_minus_frame_ns =
            static_cast<int64_t>(ptp_state->ptp_time) - static_cast<int64_t>(ptp_state->frame_ts);
        std::cout << "[PTP_FIRST_FRAMES]"
                  << " cam=" << (camera_params ? camera_params->camera_serial : std::string("<unknown>"))
                  << " frame=" << frame_index
                  << " frame_ts_ns=" << ptp_state->frame_ts
                  << " latched_ptp_ns=" << ptp_state->ptp_time
                  << " latch_minus_frame_ns=" << latch_minus_frame_ns
                  << " frame_delta_ns=" << ptp_state->frame_ts_delta
                  << " latch_delta_ns=" << ptp_state->ptp_time_delta
                  << " ptp_register_read=1"
                  << std::endl;
    }
}

// The cheap half: per-frame camera timestamp bookkeeping plus the decision
// whether this frame latches the PTP register. With `defer_register_latch`
// the latch itself is left pending for the acquisition loop to run after
// fanout; `ptp_register_read_this_frame` stays false until it does.
static inline void PTP_timestamp_checking(PTPState *ptp_state,
                                          CameraEmergent *ecam,
                                          const Emergent::CEmergentFrame *received_frame,
                                          CameraState *camera_state,
                                          CameraParams *camera_params,
                                          bool defer_register_latch){
    NVTX_RANGE("PTP_Timestamp_Check");
    const uint64_t frame_index = static_cast<uint64_t>(camera_state->frame_count) + 1;
    const int register_read_decimate = ptp_register_read_decimate();
    const bool read_ptp_register =
        register_read_decimate <= 1 ||
        frame_index <= 5 ||
        (frame_index % static_cast<uint64_t>(register_read_decimate)) == 0;

    ptp_state->frame_ts = received_frame ? received_frame->timestamp : 0;
    if (camera_state->frame_count != 0) {
        ptp_state->frame_ts_delta = ptp_state->frame_ts - ptp_state->frame_ts_prev;
        ptp_state->frame_ts_delta_sum += ptp_state->frame_ts_delta;
    }
    ptp_state->frame_ts_prev = ptp_state->frame_ts;

    ptp_state->ptp_register_read_this_frame = false;
    ptp_state->pending_register_latch = false;
    if (!read_ptp_register) {
        return;
    }
    if (defer_register_latch) {
        ptp_state->pending_register_latch = true;
        ptp_state->pending_register_latch_frame_index = frame_index;
        return;
    }
    PTP_register_latch(ptp_state, ecam, camera_params, frame_index);
}

static inline Emergent::CEmergentFrame* resolve_queued_camera_frame(
    CameraEmergent* ecam,
    const Emergent::CEmergentFrame* received_frame)
{
    if (!ecam || !received_frame || !received_frame->imagePtr ||
        !ecam->evt_frame || ecam->evt_frame_count <= 0) {
        return nullptr;
    }

    for (int i = 0; i < ecam->evt_frame_count; ++i) {
        if (ecam->evt_frame[i].imagePtr == received_frame->imagePtr) {
            return &ecam->evt_frame[i];
        }
    }
    return nullptr;
}

void acquire_frames(
    CameraEmergent *ecam,
    CameraParams *camera_params,
    CameraEachSelect* camera_select,
    CameraControl* camera_control,
    PTPParams* ptp_params,
    INDIGOSignalBuilder* /*indigo_signal_builder*/,
    COpenGLDisplay* openGLDisplay,
    RecordingIngress* recording_ingress,
    YoloWorker* yolo_worker,
    ImageWriterWorker* image_writer,
    CameraResources* resources,
    FrameIPCManager* frame_ipc_manager,
    yolo_event_log::SyntheticYoloEventEmitter* synthetic_yolo_event_emitter,
    SpatialSnapshotWorker* spatial_snapshot_worker,
    orange::gui::GuiStartupTimingRecorder* startup_timing,
    EmptyBackgroundBurstWorker* empty_background_burst
){
    const uint64_t acquisition_thread_entered_ns =
        orange::gui::GuiStartupTimingRecorder::NowNs();
    if (startup_timing) {
        startup_timing->MarkCameraInstant(
            camera_params->camera_serial,
            "acquisition_thread_entered",
            acquisition_thread_entered_ns);
    }
    ck(cudaSetDevice(camera_params->gpu_id));
    NVTX_CAMERA("AcquireFrames_Main");
    std::cout << "Starting acquisition loop for camera " << camera_params->camera_serial << std::endl;

    {
        NVTX_RANGE("CUDA_Context_Setup");
        CUDA_CTX_LOG("=== ACQUIRE FRAMES START ===");
        dumpCudaState("Acquire frames startup");
        ck(cudaSetDevice(camera_params->gpu_id));
        CUDA_RT_LOG("Set device to " + std::to_string(camera_params->gpu_id));
    }

    cudaStream_t stream;
    FrameProcess frame_process_save;

    {
        NVTX_RANGE("Stream_and_Buffer_Init");
        // ORANGE_ACQ_STREAM_NONBLOCKING (diagnostic, default off): create the
        // acquisition stream non-blocking so it no longer serializes behind
        // legacy-default-stream work from other code in the process (the
        // Emergent SDK on this thread). Used to locate the 0.23 ms that
        // precedes the ingress event in direct-read mode
        // (docs/detect_latency_review_2026_09_03.md, "What it takes to find
        // it"). Not for production until the SDK's default-stream work is
        // known not to be part of finalizing the frame DMA.
        static const bool acq_stream_nonblocking =
            orange::yolo_flags::EnvFlag("ORANGE_ACQ_STREAM_NONBLOCKING", false);
        if (acq_stream_nonblocking) {
            ck(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking));
            std::cout << "[Acquire] acquisition stream created non-blocking (ORANGE_ACQ_STREAM_NONBLOCKING)" << std::endl;
        } else {
            ck(cudaStreamCreate(&stream));
        }
        CUDA_STREAM_LOG("Created acquisition stream", stream);

        initalize_gpu_frame(&frame_process_save.frame_original, camera_params);
        initialize_gpu_debayer(&frame_process_save.debayer, camera_params);
        initialize_cpu_frame(&frame_process_save.frame_cpu, camera_params);
        ck(cudaMalloc((void **)&frame_process_save.d_convert, (size_t)camera_params->width * camera_params->height * 3));
    }

    FrameIPCManager* ipc_manager = frame_ipc_manager;
    if (ipc_manager && !ipc_manager->isEnabled()) {
        ipc_manager = nullptr;
    }

    CameraState camera_state{};
    // std::cout << "[DEBUG] Camera " << camera_params->camera_serial 
    //       << " - camera_state address: " << &camera_state 
    //       << ", frame_count address: " << &camera_state.frame_count << std::endl;
    PTPState ptp_state{};
    RunningInt64Stats ptp_offset_stats{};
    RunningInt64Stats latch_minus_frame_stats{};
    RunningInt64Stats frame_delta_stats{};
    RunningInt64Stats latch_delta_stats{};
    RunningInt64Stats recording_camera_minus_realtime_stats{};
    std::string ptp_mode_first;
    std::string ptp_mode_last;
    uint64_t ptp_mode_samples = 0;
    uint64_t ptp_mode_changes = 0;
    std::string ptp_status_first;
    std::string ptp_status_last;
    uint64_t ptp_status_samples = 0;
    uint64_t ptp_status_changes = 0;
    orange::PtpReadbackEvidence ptp_readback_evidence;
    std::string ptp_summary_recording_folder;
    StopWatch w;
    auto last_fps_update_time = std::chrono::steady_clock::now();
    int frame_counter_for_fps = 0;
    double current_acquisition_fps = 0.0;
    uint64_t local_recording_frame_count = 0;
    uint64_t last_recording_frame_count = 0;
    uint64_t last_receive_host_ns = 0;
    uint64_t last_camera_timestamp_ns = 0;
    uint64_t acquisition_resource_starvations = 0;
    uint64_t gpu_direct_frames = 0;
    uint64_t gpu_ring_copy_frames = 0;
    uint64_t gpu_copy_frames = 0;
    uint64_t gpu_direct_frames_total = 0;
    uint64_t gpu_ring_copy_frames_total = 0;
    uint64_t gpu_copy_frames_total = 0;
    const int display_preview_max_fps = resolve_display_preview_max_fps(camera_select);
    const unsigned int source_frame_rate =
        (camera_params && camera_params->frame_rate > 0)
            ? camera_params->frame_rate
            : static_cast<unsigned int>(display_preview_max_fps > 0 ? display_preview_max_fps : 1);
    DisplayPreviewCadence display_preview_cadence(display_preview_max_fps, source_frame_rate);
    uint64_t display_preview_eligible_frames = 0;
    uint64_t display_preview_selected_frames = 0;
    uint64_t display_preview_skipped_frames = 0;
    uint64_t gpu_direct_attr_errors = 0;
    uint64_t gpu_direct_non_device = 0;
    uint64_t gpu_direct_wrong_device = 0;
    std::map<int, uint64_t> get_frame_errors_by_code;
    auto last_gpu_direct_log_time = std::chrono::steady_clock::now();
    int free_entries_available = resources ? resources->acquire_work_entries_max : 0;
    int free_events_available = resources ? static_cast<int>(resources->event_pool.size()) : 0;
    int yolo_events_available =
        (resources && resources->yolo_events_queue) ? static_cast<int>(resources->yolo_event_pool.size()) : 0;
    int free_entries_low = free_entries_available;
    int free_events_low = free_events_available;
    int yolo_events_low = yolo_events_available;
    uint64_t worker_enqueue_rejections = 0;
    struct PendingRequeue {
        Emergent::CEmergentCamera* camera;
        Emergent::CEmergentFrame* frame;
        cudaEvent_t* copy_ready_event;
        cudaEvent_t* consumer_done_event;
        std::atomic<bool>* consumer_done_event_recorded;
        // Late-owned copy: the copy-ready event is recorded by the YOLO
        // worker, so a query before that would see the previous frame's
        // completion. nullptr on the early-copy and ring-copy paths.
        std::atomic<bool>* copy_ready_event_recorded = nullptr;
        // Ring release timeline (RingReleaseRecorder).
        uint64_t local_frame_id = 0;
        uint64_t camera_frame_id = 0;
        uint64_t receive_host_ns = 0;
        uint64_t copy_ready_seen_ns = 0;
        uint64_t consumer_done_seen_ns = 0;
    };
    std::deque<PendingRequeue> pending_requeues;
    int yolo_decimate = 1;
    const char* yolo_decimate_env = std::getenv("ORANGE_YOLO_DECIMATE");
    if (yolo_decimate_env && *yolo_decimate_env) {
        char* end = nullptr;
        long parsed = std::strtol(yolo_decimate_env, &end, 10);
        if (end != yolo_decimate_env && parsed > 1 && parsed < 10000) {
            yolo_decimate = static_cast<int>(parsed);
        }
    }
    uint64_t yolo_decimate_counter = 0;
    bool last_yolo_enabled = false;
    PipelinePerfRecorder pipeline_perf_recorder(camera_params);
    // ptp_sync_summary.json is a read-modify-write shared by all cameras
    // under a global mutex; it runs on the process log writer thread, in
    // order per camera, never on this thread. The summary JSON is built here.
    std::shared_ptr<orange::timing::LogChannel<uint8_t>> ptp_summary_jobs =
        orange::timing::LogChannel<uint8_t>::Create(
            {"ptp_sync_summary", 2}, [](const uint8_t&, std::string&) {});
    auto post_ptp_sync_summary = [&](const std::string& folder, nlohmann::json summary) {
        ptp_summary_jobs->Post([folder, serial = camera_params->camera_serial,
                                summary = std::move(summary)]() {
            update_ptp_sync_summary_camera(folder, serial, summary);
        });
    };
    AcquisitionCadenceProbeRecorder acquisition_cadence_probe_recorder(camera_params);
    RingReleaseRecorder ring_release_recorder(camera_params);
    orange::camera_stream::StreamEventLog stream_event_log(
        orange::camera_stream::StreamEventLog::DefaultDirectory(build_default_orange_root_dir()),
        camera_params ? camera_params->camera_serial : std::string("unknown"));
    std::deque<PtpReceiveHistoryEntry> ptp_receive_history;
    std::deque<RecordingSubmitHistoryEntry> recording_submit_history;
    bool ptp_stale_history_dumped = false;
    if (yolo_decimate > 1) {
        std::cout << "[YOLO] Cam " << camera_params->camera_serial
                  << " decimate=1/" << yolo_decimate << std::endl;
    }
    const bool detect_priority_recording =
        env_flag_enabled("ORANGE_RECORDING_DETECT_PRIORITY", false);
    if (detect_priority_recording) {
        std::cout << "[RECORDING_DETECT_PRIORITY] Cam "
                  << camera_params->camera_serial
                  << " enqueues YOLO before full-frame recording" << std::endl;
    }
    const bool yolo_detach_input =
        env_flag_enabled("ORANGE_YOLO_DETACH_INPUT", true);
    if (yolo_detach_input) {
        std::cout << "[YOLO_DETACH_INPUT] Cam "
                  << camera_params->camera_serial
                  << " will release source after YOLO input is ready" << std::endl;
    }

    auto reset_ptp_summary_stats = [&]() {
        ptp_offset_stats.reset();
        latch_minus_frame_stats.reset();
        frame_delta_stats.reset();
        latch_delta_stats.reset();
        recording_camera_minus_realtime_stats.reset();
        ptp_mode_first.clear();
        ptp_mode_last.clear();
        ptp_mode_samples = 0;
        ptp_mode_changes = 0;
        ptp_status_first.clear();
        ptp_status_last.clear();
        ptp_status_samples = 0;
        ptp_status_changes = 0;
        ptp_readback_evidence.reset();
    };

    auto sample_ptp_enum_readback = [](Emergent::CEmergentCamera* camera,
                                       const char* name,
                                       std::string* first,
                                       std::string* last,
                                       uint64_t* samples,
                                       uint64_t* changes) {
        if (!camera || !name || !first || !last || !samples || !changes) {
            return;
        }
        char value[128] = {};
        unsigned long value_size = 0;
        if (EVT_CameraGetEnumParam(camera, name, value, sizeof(value), &value_size) !=
            EVT_SUCCESS) {
            return;
        }
        const std::string observed(value);
        if (*samples == 0) {
            *first = observed;
        } else if (observed != *last) {
            ++(*changes);
        }
        *last = observed;
        ++(*samples);
    };

    auto sample_ptp_readbacks = [&]() {
        if (ptp_readback_evidence.closed()) return;
        const uint64_t mode_samples_before = ptp_mode_samples;
        const uint64_t status_samples_before = ptp_status_samples;
        sample_ptp_enum_readback(
            &ecam->camera,
            "PtpMode",
            &ptp_mode_first,
            &ptp_mode_last,
            &ptp_mode_samples,
            &ptp_mode_changes);
        sample_ptp_enum_readback(
            &ecam->camera,
            "PtpStatus",
            &ptp_status_first,
            &ptp_status_last,
            &ptp_status_samples,
            &ptp_status_changes);
        // A failed read is unknown for this observation, not the previous
        // successful value. No additional SDK calls or per-frame polling.
        ptp_readback_evidence.observe(
            ptp_mode_samples != mode_samples_before
                ? std::optional<std::string>(ptp_mode_last) : std::nullopt,
            ptp_status_samples != status_samples_before
                ? std::optional<std::string>(ptp_status_last) : std::nullopt,
            camera_state.frame_count, get_current_utc_timestamp(), steady_clock_now_ns());
    };

    auto build_ptp_camera_summary_json = [&](bool finalized) {
        nlohmann::json summary = nlohmann::json::object();
        const uint64_t acquisition_frames = camera_state.frame_count;
        const uint64_t recording_frames_assigned = ptp_readback_evidence.last_recording_frame_id();
        const RecordingIngressStats recording_stats =
            recording_ingress ? recording_ingress->GetStats() : RecordingIngressStats{};
        summary["camera_serial"] = camera_params->camera_serial;
        summary["camera_id"] = camera_params->camera_id;
        summary["gpu_id"] = camera_params->gpu_id;
        summary["sync_camera_enabled"] = camera_control->sync_camera;
        summary["finalized"] = finalized;
        summary["updated_at_utc"] = get_current_utc_timestamp();
        summary["acquisition_frames_received_total"] = acquisition_frames;
        summary["sync_observed_frames_total"] =
            camera_control->sync_camera ? acquisition_frames : 0ULL;
        summary["sync_observed_frame_count_source"] = "successful_EVT_CameraGetFrame";
        summary["recording_frames_assigned_total"] = recording_frames_assigned;
        summary["last_recording_frame_id"] = recording_frames_assigned;
        summary["worker_enqueue_rejections"] = worker_enqueue_rejections;
        summary["worker_entry_release_underflows"] =
            worker_entry_release_underflow_count().load(std::memory_order_relaxed);
        summary["worker_entry_double_releases"] =
            worker_entry_release_double_release_count().load(std::memory_order_relaxed);
        summary["worker_entry_retain_after_release_count"] =
            worker_entry_retain_after_release_count().load(std::memory_order_relaxed);
        summary["worker_entry_release_underflows_global"] =
            worker_entry_release_underflow_count().load(std::memory_order_relaxed);
        summary["worker_entry_double_releases_global"] =
            worker_entry_release_double_release_count().load(std::memory_order_relaxed);
        summary["worker_entry_retain_after_release_global"] =
            worker_entry_retain_after_release_count().load(std::memory_order_relaxed);
        const WorkerEntryRefCountDiagnosticCounts camera_ref_count_counts =
            worker_entry_ref_count_diagnostic_counts_for_camera(camera_params->camera_serial);
        summary["worker_entry_release_underflows_camera"] =
            camera_ref_count_counts.release_underflows;
        summary["worker_entry_double_releases_camera"] =
            camera_ref_count_counts.double_releases;
        summary["worker_entry_retain_after_release_camera"] =
            camera_ref_count_counts.retain_after_release;
        summary["recording_ingress_submitted_frames"] = recording_stats.submitted_frames;
        summary["recording_ingress_enqueue_rejected_frames"] =
            recording_stats.enqueue_rejected_frames;
        summary["encoded_frames_total"] = nullptr;
        summary["encoded_frame_count_source"] = "not_available_in_ptp_sync_summary";
        summary["encoded_frame_count_authoritative_artifacts"] = {
            {"metadata_csv", "Cam" + camera_params->camera_serial + "_meta.csv"},
            {"keyframe_json", "Cam" + camera_params->camera_serial + "_keyframe.json"},
            {"recording_session_json", "recording_session.json"}
        };
        summary["frames_received"] = camera_state.frames_recd;
        summary["dropped_frames"] = camera_state.dropped_frames;
        summary["camera_frame_id_gaps"] = camera_state.dropped_frames;
        summary["get_frame_errors"] = camera_state.get_frame_errors;
        summary["last_get_frame_error_code"] = camera_state.last_get_frame_error_code;
        nlohmann::json get_frame_errors_by_code_json = nlohmann::json::object();
        for (const auto& [code, count] : get_frame_errors_by_code) {
            get_frame_errors_by_code_json[std::to_string(code)] = count;
        }
        summary["get_frame_errors_by_code"] = get_frame_errors_by_code_json;
        summary["last_frame_timestamp_ns"] = ptp_state.frame_ts;
        summary["last_latched_ptp_time_ns"] = ptp_state.ptp_time;
        summary["ptp_register_read_decimate"] = ptp_register_read_decimate();
        summary["ptp_register_reads"] = ptp_state.ptp_register_read_count;
        summary["last_ptp_register_read_frame"] = ptp_state.last_ptp_register_read_frame;
        summary["ptp_offset_ns"] = ptp_offset_stats.to_json();
        summary["latch_minus_frame_ns"] = latch_minus_frame_stats.to_json();
        summary["frame_delta_ns"] = frame_delta_stats.to_json();
        summary["latch_delta_ns"] = latch_delta_stats.to_json();
        summary["recording_camera_minus_realtime_ns"] =
            recording_camera_minus_realtime_stats.to_json();
        summary["recording_timestamp_pair_source"] = {
            {"camera", "Emergent::CEmergentFrame.timestamp"},
            {"host", "clock_gettime(CLOCK_REALTIME)"},
            {"population", "frames_with_recording_frame_id"}
        };
        summary["ptp_mode_readback"] = {
            {"samples", ptp_mode_samples},
            {"first", ptp_mode_samples > 0 ? nlohmann::json(ptp_mode_first) : nlohmann::json(nullptr)},
            {"last", ptp_mode_samples > 0 ? nlohmann::json(ptp_mode_last) : nlohmann::json(nullptr)},
            {"changes", ptp_mode_changes}
        };
        summary["ptp_status_readback"] = {
            {"samples", ptp_status_samples},
            {"first", ptp_status_samples > 0 ? nlohmann::json(ptp_status_first) : nlohmann::json(nullptr)},
            {"last", ptp_status_samples > 0 ? nlohmann::json(ptp_status_last) : nlohmann::json(nullptr)},
            {"changes", ptp_status_changes}
        };
        summary["ptp_readback_observations"] = ptp_readback_evidence.observations();
        summary["ptp_readback_coverage"] = ptp_readback_evidence.coverage();
        const uint64_t delta_samples = (camera_state.frame_count > 1) ? (camera_state.frame_count - 1) : 0;
        summary["delta_samples"] = delta_samples;
        summary["latch_delta_samples"] = ptp_state.ptp_time_delta_samples;
        if (delta_samples > 0) {
            summary["avg_frame_delta_ns_running"] = ptp_state.frame_ts_delta_sum / delta_samples;
        }
        if (ptp_state.ptp_time_delta_samples > 0) {
            summary["avg_latch_delta_ns_running"] =
                ptp_state.ptp_time_delta_sum / ptp_state.ptp_time_delta_samples;
        }
        return summary;
    };

    auto build_pipeline_perf_sample = [&]() {
        const RecordingIngressStats recording_stats =
            recording_ingress ? recording_ingress->GetStats() : RecordingIngressStats{};
        PipelinePerfSample sample;
        sample.timestamp_realtime_ns = orange::timing::realtime_now_ns();
        sample.frame_id = camera_state.frame_count;
        sample.recording_frame_id = last_recording_frame_count;
        sample.acquisition_fps = current_acquisition_fps;
        sample.preprocess_fps = recording_stats.preprocess_fps;
        sample.preprocess_fps_primary = recording_stats.preprocess_fps_primary;
        sample.preprocess_fps_helpers = recording_stats.preprocess_fps_helpers;
        sample.encode_fps = recording_stats.encode_fps;
        sample.encode_fps_primary = recording_stats.encode_fps_primary;
        sample.encode_fps_helpers = recording_stats.encode_fps_helpers;
        sample.display_queue_depth = openGLDisplay ? openGLDisplay->GetCountQueueInSize() : -1;
        sample.display_preview_max_fps = display_preview_max_fps;
        sample.display_preview_eligible_frames = display_preview_eligible_frames;
        sample.display_preview_selected_frames = display_preview_selected_frames;
        sample.display_preview_skipped_frames = display_preview_skipped_frames;
        sample.yolo_queue_depth = yolo_worker ? yolo_worker->GetCountQueueInSize() : -1;
        sample.preprocess_queue_depth = recording_stats.preprocess_queue_depth;
        sample.encode_queue_depth = recording_stats.encode_queue_depth;
        sample.free_entries_available = free_entries_available;
        sample.free_entries_low_watermark = free_entries_low;
        sample.free_events_available = free_events_available;
        sample.free_events_low_watermark = free_events_low;
        sample.yolo_events_available = yolo_events_available;
        sample.yolo_events_low_watermark = yolo_events_low;
        sample.pending_requeues = static_cast<int>(pending_requeues.size());
        sample.acquisition_resource_starvations = acquisition_resource_starvations;
        sample.worker_enqueue_rejections = worker_enqueue_rejections;
        sample.worker_entry_release_underflows =
            worker_entry_release_underflow_count().load(std::memory_order_relaxed);
        sample.worker_entry_double_releases =
            worker_entry_release_double_release_count().load(std::memory_order_relaxed);
        sample.worker_entry_retain_after_release_count =
            worker_entry_retain_after_release_count().load(std::memory_order_relaxed);
        sample.worker_entry_release_underflows_global =
            sample.worker_entry_release_underflows;
        sample.worker_entry_double_releases_global =
            sample.worker_entry_double_releases;
        sample.worker_entry_retain_after_release_global =
            sample.worker_entry_retain_after_release_count;
        const WorkerEntryRefCountDiagnosticCounts camera_ref_count_counts =
            worker_entry_ref_count_diagnostic_counts_for_camera(camera_params->camera_serial);
        sample.worker_entry_release_underflows_camera =
            camera_ref_count_counts.release_underflows;
        sample.worker_entry_double_releases_camera =
            camera_ref_count_counts.double_releases;
        sample.worker_entry_retain_after_release_camera =
            camera_ref_count_counts.retain_after_release;
        sample.preprocess_buffers_available = recording_stats.preprocess_buffers_available;
        sample.preprocess_events_available = recording_stats.preprocess_events_available;
        sample.preprocess_resource_waits = recording_stats.preprocess_resource_waits;
        sample.preprocess_frames_dropped = recording_stats.preprocess_frames_dropped;
        sample.detect_priority_gated_frames = recording_stats.detect_priority_gated_frames;
        sample.detect_priority_waited_frames = recording_stats.detect_priority_waited_frames;
        sample.detect_priority_wait_timeouts = recording_stats.detect_priority_wait_timeouts;
        sample.detect_priority_wait_total_ns = recording_stats.detect_priority_wait_total_ns;
        sample.detect_priority_wait_max_ns = recording_stats.detect_priority_wait_max_ns;
        sample.encode_failures = recording_stats.encode_failures;
        sample.encode_slow_frames = recording_stats.encode_slow_frames;
        sample.external_ipc_frames_acked = recording_stats.external_ipc_frames_acked;
        sample.external_ipc_failures = recording_stats.external_ipc_failures;
        sample.external_ipc_ack_timeouts = recording_stats.external_ipc_ack_timeouts;
        sample.deferred_release_pending = recording_stats.deferred_release_pending;
        sample.deferred_release_cap_skips = recording_stats.deferred_release_cap_skips;
        sample.deferred_release_copy_fallbacks = recording_stats.deferred_release_copy_fallbacks;
        sample.deferred_release_pending_max = recording_stats.deferred_release_pending_max;
        sample.submitted_frames = recording_stats.submitted_frames;
        sample.enqueue_rejected_frames = recording_stats.enqueue_rejected_frames;
        sample.primary_routed_frames = recording_stats.primary_routed_frames;
        sample.helper_requested_frames = recording_stats.helper_requested_frames;
        sample.helper_fallback_frames = recording_stats.helper_fallback_frames;
        sample.helper_dispatched_frames = recording_stats.helper_dispatched_frames;
        sample.last_target_gpu_id = recording_stats.last_target_gpu_id;
        sample.last_route_mode = recording_stats.last_route_mode;
        sample.camera_dropped_frames = camera_state.dropped_frames;
        sample.get_frame_errors = camera_state.get_frame_errors;
        sample.last_get_frame_error_code = camera_state.last_get_frame_error_code;
        sample.get_frame_errors_by_code = get_frame_errors_by_code;
        sample.gpu_direct_frames = gpu_direct_frames_total;
        sample.gpu_ring_copy_frames = gpu_ring_copy_frames_total;
        sample.gpu_copy_frames = gpu_copy_frames_total;
        return sample;
    };

    // Every per-recording log of this thread (pipeline perf, cadence probe,
    // ring release, ptp_sync_summary.json) ends with the recording, not when
    // the finalizer releases the folder: the GUI releases it only after
    // recording_session.json has digested these files, and samples taken in
    // between changed them after the digest (Palette refused the 2026-10-09
    // snow sessions). Same rule as the PTP readback evidence: finished once a
    // frame was recorded, recording is off and the session is not a preserved
    // (rolling-clip) one; the CSVs also wait for the recording ingress to
    // drain, ptp_sync_summary.json is final when the evidence closes. Headless
    // and GUI then write the same files.
    bool pipeline_perf_saw_recorded_frame = false;
    uint64_t last_recorded_local_frame_id = 0;
    std::string recording_logs_finished_folder;
    bool ptp_summary_final_posted = false;
    bool ptp_evidence_counted = false;
    auto release_ptp_evidence_open = [&]() {
        if (ptp_evidence_counted) {
            camera_control->ptp_evidence_open.fetch_sub(1, std::memory_order_acq_rel);
            ptp_evidence_counted = false;
        }
    };

    auto finalize_pipeline_perf_recorder_if_drained = [&]() -> bool {
        if (pipeline_perf_recorder.current_folder().empty()) {
            return true;
        }
        if (recording_ingress && !recording_ingress->IsDrained()) {
            return false;
        }

        const PipelinePerfSample final_pipeline_sample = build_pipeline_perf_sample();
        pipeline_perf_recorder.Record(final_pipeline_sample);
        pipeline_perf_recorder.Close();
        return true;
    };

    if (startup_timing) {
        startup_timing->RecordCameraInterval(
            camera_params->camera_serial,
            "acquisition_thread_setup",
            acquisition_thread_entered_ns,
            orange::gui::GuiStartupTimingRecorder::NowNs());
    }

    // A failed PTP start leaves this thread idle until the stream stops; it
    // never enters the frame loop and never blocks the join (see
    // show_ptp_offset in video_capture.h).
    bool acquisition_started = false;
    std::string ptp_start_error;
    {
        const uint64_t acquisition_start_setup_ns =
            orange::gui::GuiStartupTimingRecorder::NowNs();
        NVTX_RANGE("Camera_Initialization");
        bool ptp_ready = true;
        if (camera_control->sync_camera) {
            NVTX_RANGE_PUSH("PTP_Sync_Setup");
            ptp_ready =
                show_ptp_offset(&ptp_state, ecam, &camera_control->subscribe, &ptp_start_error) &&
                start_ptp_sync(&ptp_state, ptp_params, camera_params, ecam, 3,
                               &camera_control->subscribe, &ptp_start_error);
            NVTX_RANGE_POP();
        }

        if (ptp_ready) {
            NVTX_CAMERA("Camera_Acquisition_Start");
            check_camera_errors(EVT_CameraExecuteCommand(&ecam->camera, "AcquisitionStart"), camera_params->camera_serial.c_str());
            acquisition_started = true;
            if (startup_timing) {
                startup_timing->MarkCameraInstant(
                    camera_params->camera_serial,
                    "acquisition_start_command_issued");
            }

            if (camera_control->sync_camera) {
                NVTX_RANGE_PUSH("PTP_Countdown");
                ptp_ready = grab_frames_after_countdown(
                    &ptp_state, ecam, &camera_control->subscribe, &ptp_start_error);
                NVTX_RANGE_POP();
            } else {
                try_start_timer();
            }
        }
        if (!ptp_ready) {
            // Only the first failing camera reports: the others fail with
            // "another camera aborted the PTP start".
            const bool first_failure =
                !__atomic_exchange_n(&ptp_params->ptp_start_aborted, true, __ATOMIC_ACQ_REL);
            const std::string message =
                "camera " + camera_params->camera_serial + ": " + ptp_start_error;
            std::cerr << "[PTP] " << message << std::endl;
            if (startup_timing && first_failure) {
                startup_timing->MarkFailed(message);
            }
        } else if (startup_timing) {
            startup_timing->RecordCameraInterval(
                camera_params->camera_serial,
                camera_control->sync_camera
                    ? "ptp_arm_and_gate_wait"
                    : "acquisition_start",
                acquisition_start_setup_ns,
                orange::gui::GuiStartupTimingRecorder::NowNs());
            startup_timing->MarkCameraInstant(
                camera_params->camera_serial,
                "acquisition_loop_ready");
        }
    }

    if (ptp_start_error.empty()) {
        ptp_params->ptp_start_reached = true;
    }
    w.Start();
    while (!ptp_start_error.empty() &&
           __atomic_load_n(&camera_control->subscribe, __ATOMIC_ACQUIRE)) {
        usleep(10000);
    }

#if PIPELINE_PROFILE
    struct CopyProfileEvents {
        cudaEvent_t start{};
        cudaEvent_t end{};
        int device = -1;
        bool initialized = false;

        void Init(int gpu_id) {
            if (initialized) {
                return;
            }
            device = gpu_id;
            ck(cudaSetDevice(device));
            ck(cudaEventCreate(&start));
            ck(cudaEventCreate(&end));
            initialized = true;
        }

        ~CopyProfileEvents() {
            if (!initialized) {
                return;
            }
            if (device >= 0) {
                cudaSetDevice(device);
            }
            cudaEventDestroy(start);
            cudaEventDestroy(end);
        }
    };

    static thread_local CopyProfileEvents copy_prof_events;
    static thread_local bool copy_prof_inflight = false;
    static thread_local int copy_prof_count = 0;
#endif

    // GUI slot membership is immutable until camera thread join. Headless keeps
    // its original pre-thread owner; never read the GUI shared_ptr from here.
    const auto master_slot_it = camera_control->gui_master_sources.find(camera_params->camera_serial);
    auto* master_slot = master_slot_it == camera_control->gui_master_sources.end()
        ? nullptr : master_slot_it->second.get();
    auto* headless_master_journal = !master_slot && camera_control->master_frame_journals
        ? camera_control->master_frame_journals->Find(camera_params->camera_serial) : nullptr;
    bool startup_first_frame_reported = false;
    while (camera_control->subscribe) {
        // Read arm before the slot: observing a newly armed GUI run then also
        // observes its published journal. An iteration begun before arm must
        // not record an unjournaled frame using a later record_video load.
        const bool recording_at_iteration_start = camera_control->record_video.load();
        orange::recording::MasterSourceSlot::Lease master_lease(master_slot);
        auto* master_journal = master_slot ? master_lease.Get() : headless_master_journal;
        orange::recording::MasterAcquisitionJournal::Iteration master_iteration(
            master_journal, recording_at_iteration_start);
        if (master_iteration.FirstRecordingIteration()) {
            // GUI streams need not receive an idle frame between experiments.
            // A fresh parent journal resets numbering even in that case; pause
            // and clip boundaries within the same parent never reset it.
            local_recording_frame_count = 0;
            last_recording_frame_count = 0;
        }
        NVTX_RANGE_PUSH("Frame_Processing_Loop");

#if PIPELINE_PROFILE
        copy_prof_events.Init(camera_params->gpu_id);
        if (copy_prof_inflight) {
            cudaError_t copy_status = cudaEventQuery(copy_prof_events.end);
            if (copy_status == cudaSuccess) {
                float copy_ms = 0.0f;
                ck(cudaEventElapsedTime(&copy_ms, copy_prof_events.start, copy_prof_events.end));
                std::cout << "[COPY_TIME] Cam " << camera_params->camera_serial
                          << " GPU " << camera_params->gpu_id
                          << " ring_ms=" << copy_ms << std::endl;
                copy_prof_inflight = false;
            } else if (copy_status != cudaErrorNotReady) {
                std::cerr << "[COPY_TIME] Cam " << camera_params->camera_serial
                          << " event query failed: " << cudaGetErrorString(copy_status)
                          << std::endl;
                copy_prof_inflight = false;
            }
        }
#endif

        for (auto it = pending_requeues.begin(); it != pending_requeues.end(); ) {
            const auto query_requeue_event =
                [](cudaEvent_t* event,
                   const char* label,
                   const std::atomic<bool>* event_recorded = nullptr) {
                if (!event) {
                    return cudaSuccess;
                }
                if (event_recorded &&
                    !event_recorded->load(std::memory_order_acquire)) {
                    return cudaErrorNotReady;
                }
                cudaError_t status = cudaEventQuery(*event);
                if (status == cudaSuccess || status == cudaErrorNotReady) {
                    return status;
                }
                std::cerr << "[GPU_DIRECT] Requeue " << label << " event query failed: "
                          << cudaGetErrorString(status) << std::endl;
                return status;
            };

            const cudaError_t copy_status =
                query_requeue_event(
                    it->copy_ready_event,
                    "copy-ready",
                    it->copy_ready_event_recorded);
            const cudaError_t consumer_status =
                query_requeue_event(
                    it->consumer_done_event,
                    "consumer-done",
                    it->consumer_done_event_recorded);
            if (copy_status == cudaSuccess && it->copy_ready_seen_ns == 0) {
                it->copy_ready_seen_ns = steady_clock_now_ns();
            }
            if (consumer_status == cudaSuccess && it->consumer_done_seen_ns == 0) {
                it->consumer_done_seen_ns = steady_clock_now_ns();
            }
            if (copy_status == cudaSuccess && consumer_status == cudaSuccess) {
                EVT_CameraQueueFrame(it->camera, it->frame);
                ring_release_recorder.Record(it->local_frame_id, it->camera_frame_id, it->receive_host_ns,
                                             it->copy_ready_seen_ns, it->consumer_done_seen_ns, steady_clock_now_ns(),
                                             pending_requeues.size() - 1, camera_state.dropped_frames, false);
                it = pending_requeues.erase(it);
                continue;
            }
            if (copy_status == cudaErrorNotReady || consumer_status == cudaErrorNotReady) {
                ++it;
                continue;
            }
            EVT_CameraQueueFrame(it->camera, it->frame);
            ring_release_recorder.Record(it->local_frame_id, it->camera_frame_id, it->receive_host_ns,
                                         it->copy_ready_seen_ns, it->consumer_done_seen_ns, steady_clock_now_ns(),
                                         pending_requeues.size() - 1, camera_state.dropped_frames, true);
            it = pending_requeues.erase(it);
        }

        WORKER_ENTRY* recycled_entry = nullptr;
        while(resources->recycle_queue->pop(recycled_entry)) {
            if (recycled_entry) {
                if (recycled_entry->event_ptr) {
                    resources->free_events_queue->push(recycled_entry->event_ptr);
                    free_events_available++;
                }
                if (recycled_entry->yolo_completion_event) {
                    if (resources->yolo_events_queue) {
                        resources->yolo_events_queue->push(recycled_entry->yolo_completion_event);
                        yolo_events_available++;
                    }
                }
                resources->free_entries_queue->push(recycled_entry);
                free_entries_available++;
            }
        }

        WORKER_ENTRY* current_entry = nullptr;
        cudaEvent_t* current_event = nullptr;
        cudaEvent_t* yolo_event = nullptr;

        bool got_entry = resources->free_entries_queue->pop(current_entry);
        if (got_entry) {
            free_entries_available--;
            if (free_entries_available < free_entries_low) free_entries_low = free_entries_available;
        }
        bool got_event = resources->free_events_queue->pop(current_event);
        if (got_event) {
            free_events_available--;
            if (free_events_available < free_events_low) free_events_low = free_events_available;
        }

        if (!got_entry || !got_event) {
            acquisition_resource_starvations++;
            orange::recording::MasterFrameFact fact;
            fact.kind = orange::recording::MasterFactKind::resource_starvation_before_receive;
            fact.reject_reason = !got_entry
                ? orange::recording::MasterRejectReason::worker_entry_unavailable
                : orange::recording::MasterRejectReason::readiness_event_unavailable;
            master_iteration.Submit(fact);
            if (got_entry) {
                resources->free_entries_queue->push(current_entry);
                free_entries_available++;
            }
            if (got_event) {
                resources->free_events_queue->push(current_event);
                free_events_available++;
            }
            NVTX_RANGE_POP();
            usleep(100);
            continue;
        }

        Emergent::CEmergentFrame* received_frame = &current_entry->camera_frame_recv;
        constexpr unsigned int kGetFrameTimeoutMs = 1000;
        const uint64_t get_frame_call_host_ns = steady_clock_now_ns();
        camera_state.camera_return = EVT_CameraGetFrame(&ecam->camera, received_frame, kGetFrameTimeoutMs);

        if (camera_state.camera_return == EVT_SUCCESS) {
            Emergent::CEmergentFrame* frame_to_requeue =
                resolve_queued_camera_frame(ecam, received_frame);
            if (!frame_to_requeue) {
                frame_to_requeue = received_frame;
            }
            const uint64_t receive_host_ns = steady_clock_now_ns();
            if (!startup_first_frame_reported && startup_timing) {
                startup_first_frame_reported = true;
                startup_timing->MarkFirstFrame(
                    camera_params->camera_serial,
                    camera_state.frame_count + 1,
                    received_frame->frame_id,
                    received_frame->timestamp,
                    receive_host_ns);
            }
            const uint64_t get_frame_wait_ns =
                receive_host_ns > get_frame_call_host_ns
                    ? receive_host_ns - get_frame_call_host_ns
                    : 0;
            uint64_t ptp_check_done_host_ns = 0;
            const bool ptp_latch_deferred = ptp_latch_after_fanout();
            if (camera_control->sync_camera) {
                PTP_timestamp_checking(
                    &ptp_state,
                    ecam,
                    received_frame,
                    &camera_state,
                    camera_params,
                    ptp_latch_deferred);
                ptp_check_done_host_ns = steady_clock_now_ns();
            }
            // Runs the register latch left pending by PTP_timestamp_checking.
            // Called once after fanout (before the cadence probe) and again as
            // a fallback at the end of the frame; the second call is a no-op
            // when the first ran. The latch statistics that the pre-fanout
            // block skips (ptp_register_read_this_frame is false there) are
            // added here instead. The stale-receive check keeps its old
            // position and therefore sees a deferred latch one frame late.
            uint64_t ptp_latch_ns = 0;
            auto run_deferred_ptp_latch = [&]() {
                if (!camera_control->sync_camera || !ptp_state.pending_register_latch) {
                    return;
                }
                const uint64_t latch_start_ns = steady_clock_now_ns();
                PTP_register_latch(
                    &ptp_state,
                    ecam,
                    camera_params,
                    ptp_state.pending_register_latch_frame_index);
                const uint64_t latch_end_ns = steady_clock_now_ns();
                ptp_latch_ns = latch_end_ns > latch_start_ns ? latch_end_ns - latch_start_ns : 0;
                if (!ptp_summary_recording_folder.empty() && !ptp_readback_evidence.closed()) {
                    const int64_t latch_minus_frame_ns =
                        static_cast<int64_t>(ptp_state.ptp_time) -
                        static_cast<int64_t>(ptp_state.frame_ts);
                    latch_minus_frame_stats.add(latch_minus_frame_ns);
                    if (ptp_state.ptp_time_delta_samples > 0) {
                        latch_delta_stats.add(static_cast<int64_t>(ptp_state.ptp_time_delta));
                    }
                }
            };

            struct timespec ts_rt1{};
            const bool realtime_present = clock_gettime(CLOCK_REALTIME, &ts_rt1) == 0;
            uint64_t real_time = (ts_rt1.tv_sec * 1000000000LL) + ts_rt1.tv_nsec;
            {
                const uint64_t gap_count = count_camera_frame_id_gaps(
                    camera_state.id_prev,
                    received_frame->frame_id);
                camera_state.dropped_frames += gap_count;
                if (gap_count > 0) {
                    orange::camera_stream::StreamEventLog::Row gap_row;
                    gap_row.event = orange::camera_stream::StreamEventLog::Event::kCameraFrameGap;
                    gap_row.host_realtime_ns = real_time;
                    gap_row.stream_frames_received = camera_state.frame_count;
                    gap_row.previous_camera_frame_id = camera_state.id_prev;
                    gap_row.camera_frame_id = received_frame->frame_id;
                    gap_row.missing_camera_frames = gap_count;
                    gap_row.get_frame_errors_total = camera_state.get_frame_errors;
                    gap_row.camera_dropped_frames_total = camera_state.dropped_frames;
                    gap_row.sdk_dropped_frames = ecam->camera.GetDroppedFrameCount();
                    gap_row.record_active = camera_control->record_video;
                    stream_event_log.Emit(gap_row);
                    // SDK-side accounting at the moment of the gap: frames the
                    // SDK itself discarded as incomplete (the packet counters
                    // are declared inline and not exported by the SDK library).
                    // A gap without an SDK dropped-frame increment means the
                    // SDK never saw that frame at all (2026-09-21).
                    orange::RecordingStartupAudit::Instance().MarkStreamFrame(
                        camera_params->camera_serial, "camera_frame_gap",
                        "missing=" + std::to_string(gap_count) + " next_camera_frame_id=" +
                            std::to_string(received_frame->frame_id) + " receive_realtime_ns=" +
                            std::to_string(real_time) + " dropped_total=" + std::to_string(camera_state.dropped_frames) +
                            " sdk_dropped_frames=" + std::to_string(ecam->camera.GetDroppedFrameCount()),
                        camera_state.frame_count + 1);
                }
            }
            // Keep 65535 as the previous id: the next frame (1 after the wrap) is
            // checked against it like any other.
            if (received_frame->frame_id != 0) {
                camera_state.id_prev = received_frame->frame_id;
            }
            camera_state.frames_recd++;
            camera_state.frame_count++;
            current_entry->frame_id = camera_state.frame_count; // Assign absolute frame ID
            orange::recording::MasterFrameFact master_received;
            master_received.kind = orange::recording::MasterFactKind::received_unassigned;
            master_received.reject_reason = orange::recording::MasterRejectReason::detector_event_unavailable;
            master_received.local_frame_id = current_entry->frame_id;
            master_received.camera_frame_id = received_frame->frame_id;
            master_received.camera_timestamp_ns = received_frame->timestamp;
            master_received.host_receive_steady_ns = receive_host_ns;
            master_received.host_realtime_ns = real_time;
            master_received.local_frame_id_present = master_received.camera_frame_id_present = true;
            master_received.camera_timestamp_present = master_received.host_receive_steady_present = true;
            master_received.host_realtime_present = realtime_present;
            const uint64_t receive_delta_ns =
                (last_receive_host_ns > 0 && receive_host_ns >= last_receive_host_ns)
                    ? receive_host_ns - last_receive_host_ns
                    : 0;
            last_receive_host_ns = receive_host_ns;
            const uint64_t camera_timestamp_ns = received_frame->timestamp;
            if (spatial_snapshot_worker != nullptr) {
                spatial_snapshot_worker->ObserveCameraTimestamp(camera_timestamp_ns);
            }
            const uint64_t camera_timestamp_delta_ns =
                (last_camera_timestamp_ns > 0 && camera_timestamp_ns >= last_camera_timestamp_ns)
                    ? camera_timestamp_ns - last_camera_timestamp_ns
                    : 0;
            last_camera_timestamp_ns = camera_timestamp_ns;

        //     std::cout << "[DEBUG] Camera " << camera_params->camera_serial 
        //   << " incremented to frame_count=" << camera_state.frame_count 
        //   << " (entry->frame_id=" << current_entry->frame_id << ")" << std::endl;

            if (current_entry->d_image_pool) {
                current_entry->d_image = current_entry->d_image_pool;
            }
            current_entry->d_analytics_image = nullptr;
            current_entry->analytics_owned_frame_valid = false;
            current_entry->gpu_direct_mode = false;
            current_entry->owns_memory = true;
            current_entry->camera_buffer_ptr = nullptr;
            current_entry->camera_instance = nullptr;
            current_entry->camera_frame_struct = nullptr;
            current_entry->ingress_event_record_host_ns = 0;
            current_entry->yolo_ptp_done_host_ns = ptp_check_done_host_ns;
            current_entry->yolo_resource_ready_host_ns = 0;
            current_entry->yolo_pointer_attrs_done_host_ns = 0;
            current_entry->yolo_dispatch_ready_host_ns = 0;
            current_entry->yolo_before_recording_submit_host_ns = 0;
            current_entry->yolo_after_recording_submit_host_ns = 0;
            current_entry->yolo_enqueue_host_ns = 0;
            current_entry->yolo_enqueued_host_ns = 0;
            current_entry->yolo_dequeue_host_ns = 0;
            current_entry->yolo_queue_depth_at_enqueue = -1;
            current_entry->yolo_queue_depth_after_enqueue = -1;
            current_entry->yolo_queue_depth_after_dequeue = -1;
            current_entry->yolo_dispatched = false;
            current_entry->yolo_input_detach_requested = false;
            current_entry->yolo_input_ready_host_ns = 0;
            current_entry->yolo_input_ready_event_recorded.store(false);
            current_entry->yolo_completion_event_recorded.store(false);
            current_entry->analytics_ready_event_recorded.store(false);
            current_entry->late_owned_copy_pending = false;

            // Diagnostic (2026-09-21): ORANGE_DISPLAY_PREVIEW_DISABLE=1 removes
            // the full-frame preview fan-out entirely (no frames reach the
            // display worker) while analytics and recording stay at full rate.
            static const bool preview_disabled =
                env_flag_enabled("ORANGE_DISPLAY_PREVIEW_DISABLE", false);
            // Diagnostic (2026-09-22): ORANGE_DISPLAY_SKIP_PUSHED_GOPS=<gop length>
            // keeps the preview off frames whose GOP goes to the peer shard
            // (gop_modulo, two shards, offset 0): the 20 MB display read from
            // the landing die was slowing the next frame's owner push 2.6x on
            // every display frame and the fallback pull that followed read the
            // landing die under load; the soak's three card-A losses sat 3 to
            // 5 frames after a display frame at the end of pushed GOPs.
            static const int skip_pushed_gop_len = []() {
                const char* env = std::getenv("ORANGE_DISPLAY_SKIP_PUSHED_GOPS");
                return (env && *env) ? std::atoi(env) : 0;
            }();
            bool display_eligible = true;
            if (skip_pushed_gop_len > 0 && camera_control->record_video) {
                const uint64_t next_recording_frame_id = local_recording_frame_count + 1;
                const uint64_t gop_index = (next_recording_frame_id - 1) / static_cast<uint64_t>(skip_pushed_gop_len);
                display_eligible = (gop_index % 2) == 0;
            }
            bool will_display = false;
            if (!preview_disabled && display_eligible && camera_select->stream_on && openGLDisplay) {
                display_preview_eligible_frames++;
                will_display = display_preview_cadence.ShouldDisplayNextFrame();
                if (will_display) {
                    display_preview_selected_frames++;
                } else {
                    display_preview_skipped_frames++;
                }
            }
            bool will_record = ((master_journal ? master_iteration.Active() :
                ((!master_slot || recording_at_iteration_start) && camera_control->record_video.load())) && recording_ingress);
            bool yolo_enabled = (camera_select->yolo && yolo_worker);
            if (yolo_enabled && !last_yolo_enabled) {
                yolo_decimate_counter = 0;
            }
            last_yolo_enabled = yolo_enabled;
            bool will_yolo = yolo_enabled;
            if (yolo_enabled && yolo_decimate > 1) {
                if ((yolo_decimate_counter++ % static_cast<uint64_t>(yolo_decimate)) != 0) {
                    will_yolo = false;
                }
            }

            if (will_yolo) {
                if (!resources->yolo_events_queue) {
                    acquisition_resource_starvations++;
                    master_iteration.Submit(master_received);
                    EVT_CameraQueueFrame(&ecam->camera, frame_to_requeue);
                    resources->free_events_queue->push(current_event);
                    resources->free_entries_queue->push(current_entry);
                    free_events_available++;
                    free_entries_available++;
                    NVTX_RANGE_POP();
                    usleep(100);
                    continue;
                }
                const bool got_yolo_event = resources->yolo_events_queue->pop(yolo_event);
                if (!got_yolo_event) {
                    acquisition_resource_starvations++;
                    master_iteration.Submit(master_received);
                    EVT_CameraQueueFrame(&ecam->camera, frame_to_requeue);
                    resources->free_events_queue->push(current_event);
                    resources->free_entries_queue->push(current_entry);
                    free_events_available++;
                    free_entries_available++;
                    NVTX_RANGE_POP();
                    usleep(100);
                    continue;
                }
                yolo_events_available--;
                if (yolo_events_available < yolo_events_low) {
                    yolo_events_low = yolo_events_available;
                }
                current_entry->yolo_resource_ready_host_ns = steady_clock_now_ns();
            }

            // If recording is active, increment and assign the recording-specific frame ID
            if (master_journal ? master_iteration.Active() :
                ((!master_slot || recording_at_iteration_start) && camera_control->record_video.load())) {
                current_entry->recording_frame_id = ++local_recording_frame_count;
                master_received.kind = orange::recording::MasterFactKind::assigned_frame;
                master_received.reject_reason = orange::recording::MasterRejectReason::none;
                master_received.recording_frame_id = current_entry->recording_frame_id;
                master_iteration.Submit(master_received);
                last_recording_frame_count = current_entry->recording_frame_id;
                camera_control->latest_recording_frame_id.store(
                    current_entry->recording_frame_id,
                    std::memory_order_relaxed);
            } else {
                current_entry->recording_frame_id = 0;
                if (!camera_control->preserve_recording_session_state) {
                    local_recording_frame_count = 0;
                    camera_control->latest_recording_frame_id.store(
                        0,
                        std::memory_order_relaxed);
                }
            }

            const std::string live_recording_folder = current_recording_folder(camera_control);
            if (!live_recording_folder.empty()) {
                if (live_recording_folder != pipeline_perf_recorder.current_folder()) {
                    if (!pipeline_perf_recorder.current_folder().empty()) {
                        (void)finalize_pipeline_perf_recorder_if_drained();
                    }
                    if (pipeline_perf_recorder.current_folder().empty() &&
                        live_recording_folder != recording_logs_finished_folder) {
                        pipeline_perf_recorder.Rotate(live_recording_folder);
                        pipeline_perf_saw_recorded_frame = false;
                    }
                } else if (current_entry->recording_frame_id != 0) {
                    pipeline_perf_saw_recorded_frame = true;
                    last_recorded_local_frame_id = camera_state.frame_count;
                } else if (pipeline_perf_saw_recorded_frame &&
                           !camera_control->record_video.load() &&
                           !camera_control->preserve_recording_session_state &&
                           finalize_pipeline_perf_recorder_if_drained()) {
                    recording_logs_finished_folder = live_recording_folder;
                }
            } else {
                (void)finalize_pipeline_perf_recorder_if_drained();
            }
            const bool recording_logs_finished = live_recording_folder == recording_logs_finished_folder;
            acquisition_cadence_probe_recorder.Rotate(
                recording_logs_finished ? std::string() : live_recording_folder);
            // Ring release also waits for the last recorded frame's slot.
            ring_release_recorder.Rotate(
                recording_logs_finished && ring_release_recorder.LoggedThrough(last_recorded_local_frame_id)
                    ? std::string() : live_recording_folder);
            if (live_recording_folder != ptp_summary_recording_folder) {
                if (!ptp_summary_recording_folder.empty() && camera_control->sync_camera &&
                    !ptp_summary_final_posted) {
                    post_ptp_sync_summary(ptp_summary_recording_folder, build_ptp_camera_summary_json(true));
                }
                release_ptp_evidence_open();
                ptp_summary_recording_folder = live_recording_folder;
                ptp_summary_final_posted = false;
                reset_ptp_summary_stats();
                if (!ptp_summary_recording_folder.empty() && camera_control->sync_camera) {
                    camera_control->ptp_evidence_open.fetch_add(1, std::memory_order_acq_rel);
                    ptp_evidence_counted = true;
                    ptp_readback_evidence.recorded_frame(current_entry->recording_frame_id);
                    sample_ptp_readbacks();
                }
            }
            if (!ptp_summary_recording_folder.empty()) {
                ptp_readback_evidence.recorded_frame(current_entry->recording_frame_id);
                // The final summary when the recording stops (the evidence
                // closes); nothing rewrites the file after it. The GUI keeps the
                // session preserved through its manifest and asks for the close
                // with close_ptp_evidence, so the manifest reads final evidence.
                if (ptp_readback_evidence.finish_if_stopped(camera_control->record_video,
                        camera_control->preserve_recording_session_state &&
                            !camera_control->close_ptp_evidence.load(std::memory_order_acquire))) {
                    if (camera_control->sync_camera) {
                        post_ptp_sync_summary(ptp_summary_recording_folder, build_ptp_camera_summary_json(true));
                    }
                    ptp_summary_final_posted = true;
                    release_ptp_evidence_open();
                }
            }

            int dispatch_count = 0;
            if (will_display) dispatch_count++;
            if (will_record) dispatch_count++;
            if (will_yolo) dispatch_count++;
            const bool will_snapshot =
                spatial_snapshot_worker &&
                spatial_snapshot_worker->HasPendingRequest(camera_timestamp_ns);
            if (will_snapshot) dispatch_count++;
            // Empty-dish background burst (empty_background_burst_worker.h): a
            // consumer of the owned copy like the snapshot, only while armed.
            const bool will_burst = empty_background_burst && empty_background_burst->WantsFrame();
            if (will_burst) dispatch_count++;

            cudaPointerAttributes attrs{};
            cudaError_t attr_status = cudaPointerGetAttributes(&attrs, received_frame->imagePtr);
            if (attr_status != cudaSuccess) {
                gpu_direct_attr_errors++;
                cudaGetLastError(); // Clear error so we can continue.
            }
            bool use_direct_pointer = (attr_status == cudaSuccess &&
                                       attrs.type == cudaMemoryTypeDevice &&
                                       attrs.device == camera_params->gpu_id);
            const bool force_ring_copy =
                use_direct_pointer &&
                camera_params &&
                camera_params->acquisition_buffer_mode == "force_ring_copy";
            const bool recording_requires_owned_source =
                will_record &&
                recording_ingress &&
                recording_ingress->requires_owned_cuda_source();
            const bool snapshot_requires_owned_source = (will_snapshot &&
                spatial_snapshot_worker->RequiresOwnedNativeSource()) || will_burst;
            // ORANGE_ANALYTICS_EARLY_OWNED_FRAME=0 is a diagnostic for the
            // engine-only specs (it selects the ring-copy or, with
            // ORANGE_ACQ_FORCE_DIRECT_READ, the direct-read path). With a
            // recorder that needs an owned source it would silently pick the
            // slow ring copy, so it is ignored there.
            static const bool owned_frame_env = env_flag_enabled("ORANGE_ANALYTICS_EARLY_OWNED_FRAME", true);
            static std::atomic<bool> owned_frame_override_logged{false};
            const bool owned_frame_requested = orange::yolo_flags::OwnedCopyRequested(
                owned_frame_env, recording_requires_owned_source);
            if (owned_frame_requested && !owned_frame_env) {
                if (!owned_frame_override_logged.exchange(true)) {
                    std::cerr << "[Acquire] ORANGE_ANALYTICS_EARLY_OWNED_FRAME=0 ignored: the recorder needs"
                              << " an owned source, using the owned-copy path" << std::endl;
                }
            }
            const bool analytics_owned_frame_enabled =
                owned_frame_requested &&
                will_yolo &&
                use_direct_pointer &&
                !force_ring_copy;
            const bool use_analytics_hybrid = analytics_owned_frame_enabled;
            bool use_ring_copy =
                use_direct_pointer &&
                (dispatch_count > 1 || recording_requires_owned_source || snapshot_requires_owned_source) &&
                !use_analytics_hybrid;
            // ORANGE_ACQ_FORCE_DIRECT_READ (diagnostic, default off): skip the
            // ring copy that dispatch_count > 1 would otherwise force, so
            // YOLO reads the camera's GPUDirect buffer with no copy anywhere.
            // Only honoured when no consumer needs an owned source (so never
            // under external_ipc); the immediate_recycle sink never reads
            // the image, which is what the engine-only specs use.
            static const bool force_direct_read =
                orange::yolo_flags::EnvFlag("ORANGE_ACQ_FORCE_DIRECT_READ", false);
            if (force_direct_read && use_ring_copy && !recording_requires_owned_source && !snapshot_requires_owned_source) {
                use_ring_copy = false;
            }
            if (force_ring_copy) {
                use_ring_copy = true;
            }

            if (attr_status == cudaSuccess) {
                if (attrs.type != cudaMemoryTypeDevice) {
                    gpu_direct_non_device++;
                } else if (attrs.device != camera_params->gpu_id) {
                    gpu_direct_wrong_device++;
                }
            }
            if (will_yolo) {
                current_entry->yolo_pointer_attrs_done_host_ns = steady_clock_now_ns();
            }

            current_entry->event_ptr = current_event;
            current_entry->yolo_completion_event = yolo_event;

            if (use_analytics_hybrid) {
                gpu_direct_frames++;
                gpu_direct_frames_total++;
                current_entry->d_image = static_cast<unsigned char*>(received_frame->imagePtr);
                current_entry->d_analytics_image = current_entry->d_image_pool;
                current_entry->analytics_owned_frame_valid = true;
                current_entry->gpu_direct_mode = false;
                current_entry->owns_memory = true;
                current_entry->camera_buffer_ptr = nullptr;
                current_entry->camera_instance = nullptr;
                current_entry->camera_frame_struct = nullptr;

                // Let YOLO consume the ingress lease immediately while the owned
                // analytics copy is produced for delayed consumers.
                ck(cudaEventRecord(*current_entry->event_ptr, stream));
                current_entry->ingress_event_record_host_ns = steady_clock_now_ns();
                static const bool early_copy_timing =
                    orange::yolo_flags::EnvFlag("ORANGE_YOLO_GPU_TIMING", true);
                // Lever 2d: the owned copy is left to the YOLO worker, which
                // issues it after detection completes (late_owned_copy.h).
                // The hybrid path implies will_yolo, so there is always a
                // consumer to issue it; enqueue failure and worker exceptions
                // issue it themselves. There is no copy-at-t=0 path any more.
                (void)early_copy_timing;
                current_entry->analytics_copy_timed = false;
                current_entry->late_owned_copy_stream = stream;
                current_entry->late_owned_copy_bytes = received_frame->bufferSize;
                current_entry->late_owned_copy_pending = true;
            } else if (use_direct_pointer && !use_ring_copy) {
                gpu_direct_frames++;
                gpu_direct_frames_total++;
                current_entry->d_image = static_cast<unsigned char*>(received_frame->imagePtr);
                current_entry->gpu_direct_mode = true;
                current_entry->owns_memory = false;
            } else {
#if PIPELINE_PROFILE
                bool sample_copy = false;
                if (use_ring_copy && !copy_prof_inflight) {
                    copy_prof_count++;
                    if (copy_prof_count % kCopyProfileLogEvery == 0) {
                        sample_copy = true;
                        ck(cudaEventRecord(copy_prof_events.start, stream));
                    }
                }
#endif
                if (use_ring_copy) {
                    gpu_ring_copy_frames++;
                    gpu_ring_copy_frames_total++;
                } else {
                    gpu_copy_frames++;
                    gpu_copy_frames_total++;
                }
                ck(cudaMemcpyAsync(current_entry->d_image, received_frame->imagePtr, received_frame->bufferSize, cudaMemcpyDeviceToDevice, stream));
#if PIPELINE_PROFILE
                if (sample_copy) {
                    ck(cudaEventRecord(copy_prof_events.end, stream));
                    copy_prof_inflight = true;
                }
#endif
                current_entry->gpu_direct_mode = false;
                current_entry->owns_memory = true;
                current_entry->camera_buffer_ptr = nullptr;
                current_entry->camera_instance = nullptr;
                current_entry->camera_frame_struct = nullptr;
                if (!use_direct_pointer) {
                    EVT_CameraQueueFrame(&ecam->camera, frame_to_requeue);
                }
            }

            if (!use_analytics_hybrid) {
                ck(cudaEventRecord(*current_entry->event_ptr, stream));
                current_entry->ingress_event_record_host_ns = steady_clock_now_ns();
                // ORANGE_ACQ_FLUSH_AFTER_EVENT (diagnostic, default off): in
                // direct-read mode the event record is the only CUDA call on
                // this thread per frame. If the driver holds it back until the
                // next call, the YOLO stream sees a late ingress event; a
                // query forces submission. Tests the "unflushed record"
                // explanation of the 0.23 ms direct-read wait.
                static const bool flush_after_event =
                    orange::yolo_flags::EnvFlag("ORANGE_ACQ_FLUSH_AFTER_EVENT", false);
                if (flush_after_event) {
                    // A query alone did not change the wait (2026-09-04), so
                    // follow the record with a 1-byte memset on the stream,
                    // the smallest real work item, then a stream query.
                    static thread_local unsigned char* flush_scratch = nullptr;
                    if (!flush_scratch) {
                        ck(cudaMalloc(&flush_scratch, 256));
                    }
                    ck(cudaMemsetAsync(flush_scratch, 0, 1, stream));
                    const cudaError_t flush_status = cudaStreamQuery(stream);
                    if (flush_status != cudaSuccess && flush_status != cudaErrorNotReady) {
                        ck(flush_status);
                    }
                    cudaGetLastError();
                }
            }
            current_entry->yolo_input_detach_requested = yolo_detach_input && will_yolo;
            if (use_ring_copy) {
                pending_requeues.push_back(
                    {&ecam->camera, frame_to_requeue, current_entry->event_ptr, nullptr, nullptr});
                pending_requeues.back().local_frame_id = camera_state.frame_count;
                pending_requeues.back().camera_frame_id = received_frame->frame_id;
                pending_requeues.back().receive_host_ns = receive_host_ns;
            } else if (use_analytics_hybrid) {
                cudaEvent_t* yolo_source_done_event = current_entry->yolo_completion_event;
                std::atomic<bool>* yolo_source_done_event_recorded =
                    &current_entry->yolo_completion_event_recorded;
                if (current_entry->yolo_input_detach_requested &&
                    current_entry->yolo_input_ready_event) {
                    yolo_source_done_event = &current_entry->yolo_input_ready_event;
                    yolo_source_done_event_recorded =
                        &current_entry->yolo_input_ready_event_recorded;
                }
                pending_requeues.push_back(
                    {&ecam->camera,
                     frame_to_requeue,
                     &current_entry->analytics_ready_event,
                     yolo_source_done_event,
                     yolo_source_done_event_recorded,
                     &current_entry->analytics_ready_event_recorded});
                pending_requeues.back().local_frame_id = camera_state.frame_count;
                pending_requeues.back().camera_frame_id = received_frame->frame_id;
                pending_requeues.back().receive_host_ns = receive_host_ns;
            }

            current_entry->width = received_frame->size_x;
            current_entry->height = received_frame->size_y;
            current_entry->pixelFormat = received_frame->pixel_type;
            current_entry->timestamp = received_frame->timestamp;
            current_entry->timestamp_sys = real_time;
            current_entry->frame_id = camera_state.frame_count;
            current_entry->camera_frame_id = received_frame->frame_id;
            current_entry->recording_folder = live_recording_folder;
            current_entry->source_buffer_bytes = received_frame->bufferSize;
            current_entry->acquisition_receive_host_ns = receive_host_ns;
            current_entry->yolo_detect_done_host_ns = 0;
            current_entry->recording_submit_host_ns = 0;
            current_entry->recording_target_gpu_id = -1;
            current_entry->recording_helper_requested = false;
            current_entry->recording_route_helper = false;
            current_entry->helper_enqueue_host_ns = 0;
            current_entry->helper_enqueue_queue_depth = -1;
            current_entry->helper_enqueue_available_buffers = -1;
            current_entry->helper_enqueue_available_events = -1;
            current_entry->has_detections = will_yolo;
            current_entry->yolo_dispatched = will_yolo;
            current_entry->yolo_input_detach_requested = yolo_detach_input && will_yolo;
            current_entry->detections_ready.store(false);
            current_entry->ipc_frame_id = 0;

            if (!ptp_summary_recording_folder.empty() && camera_control->sync_camera &&
                !ptp_readback_evidence.closed()) {
                if (current_entry->recording_frame_id > 0) {
                    recording_camera_minus_realtime_stats.add(
                        static_cast<int64_t>(current_entry->timestamp) -
                        static_cast<int64_t>(current_entry->timestamp_sys));
                }
                if (camera_state.frame_count > 1) {
                    frame_delta_stats.add(static_cast<int64_t>(ptp_state.frame_ts_delta));
                }
                if (ptp_state.ptp_register_read_this_frame) {
                    const int64_t latch_minus_frame_ns =
                        static_cast<int64_t>(ptp_state.ptp_time) -
                        static_cast<int64_t>(ptp_state.frame_ts);
                    latch_minus_frame_stats.add(latch_minus_frame_ns);
                    if (ptp_state.ptp_time_delta_samples > 0) {
                        latch_delta_stats.add(static_cast<int64_t>(ptp_state.ptp_time_delta));
                    }
                }
            }

            if (camera_control->sync_camera) {
                const int64_t latch_minus_frame_ns =
                    static_cast<int64_t>(ptp_state.ptp_time) -
                    static_cast<int64_t>(ptp_state.frame_ts);
                PtpReceiveHistoryEntry receive_entry;
                receive_entry.local_frame_id = camera_state.frame_count;
                receive_entry.camera_frame_id = received_frame->frame_id;
                receive_entry.frame_timestamp_ns = current_entry->timestamp;
                receive_entry.timestamp_sys_ns = current_entry->timestamp_sys;
                receive_entry.latch_minus_frame_ns = latch_minus_frame_ns;
                receive_entry.frame_delta_ns = ptp_state.frame_ts_delta;
                receive_entry.latch_delta_ns = ptp_state.ptp_time_delta;
                receive_entry.camera_dropped_frames = camera_state.dropped_frames;
                receive_entry.get_frame_errors = camera_state.get_frame_errors;
                receive_entry.last_get_frame_error_code = camera_state.last_get_frame_error_code;
                receive_entry.dispatch_count = dispatch_count;
                receive_entry.free_entries_available = free_entries_available;
                receive_entry.free_events_available = free_events_available;
                receive_entry.yolo_events_available = yolo_events_available;
                receive_entry.pending_requeues = pending_requeues.size();
                receive_entry.acquisition_resource_starvations =
                    acquisition_resource_starvations;
                receive_entry.will_display = will_display;
                receive_entry.will_record = will_record;
                receive_entry.will_yolo = will_yolo;
                receive_entry.use_direct_pointer = use_direct_pointer;
                receive_entry.use_ring_copy = use_ring_copy;
                append_ptp_receive_history(&ptp_receive_history, receive_entry);

                if (!ptp_stale_history_dumped &&
                    latch_minus_frame_ns > kPtpStaleReceiveThresholdNs) {
                    dump_ptp_receive_history(
                        camera_params,
                        camera_control,
                        ptp_receive_history,
                        receive_entry);
                    if (!recording_submit_history.empty()) {
                        dump_recording_submit_history(
                            camera_params,
                            recording_submit_history);
                    }
                    ptp_stale_history_dumped = true;
                }
            }

            // FRAME_IPC: Send frame data immediately after capture
            // This ensures EVERY frame is sent for synchronization
            if (ipc_manager) {
                // ALWAYS use recording_frame_id when it's valid (non-zero or recording active)
                // This ensures consistency - if a frame gets recorded, we use its recording ID
                // Otherwise, fall back to absolute frame_id
                uint64_t frame_id_for_ipc;
                
                if (camera_control->record_video && current_entry->recording_frame_id > 0) {
                    // Recording is active and we have a valid recording frame ID
                    frame_id_for_ipc = current_entry->recording_frame_id;
                } else {
                    // Not recording or recording just stopped - use absolute frame ID
                    // This ensures continuity even when recording toggles
                    frame_id_for_ipc = current_entry->frame_id;
                }
                
                current_entry->ipc_frame_id = frame_id_for_ipc;
                bool yolo_will_process = will_yolo;
                // Running YOLO does not imply a v2 terminal update: the
                // live publication capability is independently gated by the
                // configured publish_live_ipc/send_yolo_via_frame_ipc path.
                const bool v2_detection_terminal_expected =
                    yolo_will_process &&
                    camera_select->send_yolo_via_frame_ipc &&
                    ipc_manager->isV2Enabled();
                
                // Log the frame ID being sent (for debugging)
                static uint64_t last_logged_frame = 0;
                if (frame_id_for_ipc != last_logged_frame + 1 && last_logged_frame != 0) {
                    // IPC logging disabled: non-sequential frame ID warning.
                }
                last_logged_frame = frame_id_for_ipc;
                
                FrameIPCFrameIdentity ipc_identity;
                ipc_identity.legacy_frame_id = frame_id_for_ipc;
                ipc_identity.state_stream_frame_id = current_entry->frame_id;
                ipc_identity.camera_frame_id = current_entry->camera_frame_id;
                ipc_identity.recording_frame_id = current_entry->recording_frame_id;
                ipc_identity.camera_timestamp_ns = current_entry->timestamp;
                ipc_identity.timestamp_sys_ns = current_entry->timestamp_sys;
                if (camera_select->yolo_model) {
                    ipc_identity.detection_model_id_hash = shaman_v2::fnv1a64(
                        build_model_id_from_path(camera_select->yolo_model));
                }
                if (ipc_identity.recording_frame_id > 0 &&
                    !current_entry->recording_folder.empty()) {
                    const std::string recording_id = std::filesystem::path(
                        current_entry->recording_folder).filename().string();
                    ipc_identity.recording_identity_token =
                        orange::shaman_v2_recording_identity::
                            token_for_recording_id(recording_id);
                }
                bool ipc_success = ipc_manager->sendFrame(
                    ipc_identity,
                    yolo_will_process,
                    v2_detection_terminal_expected);
                
                if (!ipc_success) {
                    // IPC logging disabled: queue full warning.
                }
            }
            
            // FRAME_IPC: Store IPC manager pointer in entry for YOLO to use later
            // This allows YOLO to update the frame with detection data
            current_entry->frame_ipc_manager =
                camera_select->send_yolo_via_frame_ipc ? ipc_manager : nullptr;

            if (synthetic_yolo_event_emitter) {
                yolo_event_log::SyntheticYoloFrameInput synthetic_frame;
                synthetic_frame.recording_folder = current_entry->recording_folder;
                synthetic_frame.local_frame_id = current_entry->frame_id;
                synthetic_frame.camera_frame_id = current_entry->camera_frame_id;
                synthetic_frame.recording_frame_id = current_entry->recording_frame_id;
                synthetic_frame.ipc_frame_id = current_entry->ipc_frame_id;
                synthetic_frame.record_active = camera_control->record_video;
                synthetic_frame.camera_timestamp = current_entry->timestamp;
                synthetic_frame.timestamp_sys_ns = current_entry->timestamp_sys;
                synthetic_frame.width = current_entry->width;
                synthetic_frame.height = current_entry->height;
                synthetic_yolo_event_emitter->EmitFrame(synthetic_frame);
            }

            if (camera_select->frame_save_state == State_Write_New_Frame && image_writer) {
                ImageWriter_Entry* save_job = new ImageWriter_Entry();
                save_job->event_ptr = current_event;
                if (!image_writer->PutObjectToQueueIn(save_job)) {
                    delete save_job;
                    std::cerr << "[ACQ] Image writer enqueue rejected"
                              << " cam=" << camera_params->camera_serial
                              << " frame=" << current_entry->frame_id
                              << std::endl;
                }
            }
            
            // Create a dispatch counter to track how many workers will process this frame
            // If the camera is set to stream, record video, or run YOLO detection,
            // we increment the dispatch count for each active worker.
            // If no workers are active, we return the frame to the free queue.
            // This allows us to efficiently manage resources and avoid unnecessary processing.
            if (dispatch_count > 0) {
                current_entry->ref_count.store(1);
                WorkerEntryRefGuard acquisition_base_ref_guard(
                    resources->recycle_queue,
                    current_entry,
                    WorkerEntryReleaseContext{
                        camera_params->camera_serial.c_str(),
                        "acquisition_base_ref"},
                    true);
                if (will_yolo) {
                    current_entry->yolo_dispatch_ready_host_ns = steady_clock_now_ns();
                }

                if (use_direct_pointer && !use_ring_copy && !use_analytics_hybrid) {
                    current_entry->camera_buffer_ptr = received_frame->imagePtr;
                    current_entry->camera_instance = &ecam->camera;
                    current_entry->camera_frame_struct = frame_to_requeue;
                }

                auto log_fanout_enqueue_rejected = [&](const char* worker_name) {
                    worker_enqueue_rejections++;
                    std::cerr << "[ACQ] Worker enqueue rejected"
                              << " cam=" << camera_params->camera_serial
                              << " worker=" << worker_name
                              << " frame=" << current_entry->frame_id
                              << " camera_frame=" << current_entry->camera_frame_id
                              << " recording_frame=" << current_entry->recording_frame_id
                              << " rejections=" << worker_enqueue_rejections
                              << std::endl;
                };

                auto mark_yolo_enqueue_failed = [&]() {
                    current_entry->yolo_dispatched = false;
                    current_entry->has_detections = false;
                    current_entry->detections_ready.store(true, std::memory_order_release);
                    // No YOLO consumer will issue the late copy: do it here.
                    issue_late_owned_copy(current_entry, nullptr, false);
                    // The base v2 slot was explicitly marked pending because
                    // YOLO was scheduled. If the worker queue rejects this
                    // frame, publish a terminal failed state so Citrus never
                    // holds an observation in pending forever. This helper is
                    // v2-only and therefore leaves legacy v1 behavior intact.
                    if (current_entry->frame_ipc_manager &&
                        current_entry->frame_ipc_manager->isV2Enabled()) {
                        current_entry->frame_ipc_manager->publishYoloWorkerEnqueueRejected(
                            current_entry->ipc_frame_id,
                            current_entry->frame_id,
                            shaman_v2::fnv1a64(
                                camera_select->yolo_model
                                    ? build_model_id_from_path(camera_select->yolo_model)
                                    : std::string("unknown")));
                    }
                    if (current_entry->yolo_input_ready_event) {
                        cudaEventRecord(current_entry->yolo_input_ready_event, stream);
                        current_entry->yolo_input_ready_event_recorded.store(
                            true,
                            std::memory_order_release);
                    }
                    if (current_entry->yolo_completion_event) {
                        cudaEventRecord(*current_entry->yolo_completion_event, stream);
                        current_entry->yolo_completion_event_recorded.store(
                            true,
                            std::memory_order_release);
                    }
                };

                auto enqueue_yolo = [&]() -> bool {
                    current_entry->yolo_enqueue_host_ns = steady_clock_now_ns();
                    current_entry->yolo_queue_depth_at_enqueue =
                        yolo_worker->GetCountQueueInSize();
                    bool enqueue_rejected = false;
                    if (!retain_and_enqueue_worker_entry(
                            yolo_worker,
                            resources->recycle_queue,
                            current_entry,
                            WorkerEntryReleaseContext{
                                camera_params->camera_serial.c_str(),
                                "yolo"},
                            &enqueue_rejected)) {
                        mark_yolo_enqueue_failed();
                        if (enqueue_rejected) {
                            log_fanout_enqueue_rejected("yolo");
                        }
                        return false;
                    }
                    return true;
                };
                const bool dispatch_yolo_before_recording =
                    detect_priority_recording && will_record && will_yolo;

                if (will_display) {
                    bool enqueue_rejected = false;
                    if (!retain_and_enqueue_worker_entry(
                            openGLDisplay,
                            resources->recycle_queue,
                            current_entry,
                            WorkerEntryReleaseContext{
                                camera_params->camera_serial.c_str(),
                                "display"},
                            &enqueue_rejected) &&
                        enqueue_rejected) {
                        log_fanout_enqueue_rejected("display");
                    }
                }
                if (dispatch_yolo_before_recording) {
                    enqueue_yolo();
                }
                if (will_snapshot &&
                    spatial_snapshot_worker->TryClaimNextFrame(camera_timestamp_ns)) {
                    if (!retain_and_try_enqueue_worker_entry(
                            spatial_snapshot_worker,
                            resources->recycle_queue,
                            current_entry,
                            WorkerEntryReleaseContext{
                                camera_params->camera_serial.c_str(),
                                "spatial_snapshot"},
                            8u)) {
                        if (!spatial_snapshot_worker->UndoClaimAfterEnqueueFailure()) {
                            spatial_snapshot_worker->CompleteClaimedRequestWithError(
                                "Full-resolution stream snapshot could not enqueue the acquisition frame.");
                        }
                        log_fanout_enqueue_rejected("spatial_snapshot");
                    }
                }
                if (will_burst) {
                    // Never blocks: the entry is retained and queued, or the burst fails.
                    empty_background_burst->OfferFrame(
                        current_entry,
                        camera_control->record_video || camera_control->recording_draining,
                        free_entries_available,
                        free_events_available);
                }
                if (will_record) {
                    if (will_yolo) {
                        current_entry->yolo_before_recording_submit_host_ns = steady_clock_now_ns();
                    }
                    WorkerEntryLease recording_lease = TryRetainWorkerEntryLease(
                        resources->recycle_queue,
                        current_entry,
                        WorkerEntryReleaseContext{
                            camera_params->camera_serial.c_str(),
                            "recording"});
                    const bool recording_retained = recording_lease.active();
                    bool recording_accepted = false;
                    if (recording_lease) {
                        recording_accepted = recording_ingress->SubmitFrame(current_entry);
                        if (recording_accepted) {
                            recording_lease.TransferToConsumer();
                        }
                    }
                    if (!recording_accepted) {
                        if (recording_retained) {
                            log_fanout_enqueue_rejected("recording");
                            if (camera_control->record_video &&
                                recording_ingress->fail_on_drop()) {
                                std::cerr << "[ACQ][ERROR] recording failed:"
                                          << " frame dropped while recording.fail_on_drop"
                                          << " is enabled; stopping recording cleanly"
                                          << " cam=" << camera_params->camera_serial
                                          << " frame=" << current_entry->frame_id
                                          << " recording_frame="
                                          << current_entry->recording_frame_id
                                          << std::endl;
                                {
                                    // Record the cause before flipping the
                                    // flags so the GUI stop reconciler can
                                    // attach it to the run manifest.
                                    std::lock_guard<std::mutex> stop_reason_lock(
                                        camera_control->recording_folder_mutex);
                                    if (camera_control->worker_stop_reason.empty()) {
                                        camera_control->worker_stop_reason = "fail_on_drop";
                                    }
                                }
                                camera_control->record_video = false;
                                camera_control->recording_draining = true;
                                camera_control->stop_record = true;
                            }
                        }
                    }
                    if (will_yolo) {
                        current_entry->yolo_after_recording_submit_host_ns = steady_clock_now_ns();
                    }
                    if (camera_control->sync_camera) {
                        RecordingSubmitHistoryEntry submit_entry;
                        submit_entry.local_frame_id = current_entry->frame_id;
                        submit_entry.recording_frame_id = current_entry->recording_frame_id;
                        submit_entry.camera_frame_id = received_frame->frame_id;
                        submit_entry.dispatch_count = dispatch_count;
                        submit_entry.use_direct_pointer = use_direct_pointer;
                        submit_entry.use_ring_copy = use_ring_copy;
                        submit_entry.ingress_stats = recording_ingress->GetStats();
                        append_recording_submit_history(
                            &recording_submit_history,
                            submit_entry);
                    }
                }
                // Normal-path YOLO dispatch (the detect-priority path enqueued
                // earlier). This must precede the deferred latch below, or the
                // latch frames still reach the worker late.
                if (!dispatch_yolo_before_recording && will_yolo) {
                    enqueue_yolo();
                }
                // Deferred PTP register latch: every consumer already has
                // the frame, so the control-channel round trips no longer
                // delay detection. Runs before the cadence probe so the
                // sample carries the fresh latch and its cost.
                run_deferred_ptp_latch();
                const uint64_t probe_frame_id =
                    current_entry->recording_frame_id > 0
                        ? current_entry->recording_frame_id
                        : current_entry->frame_id;
                // The recorder applies the 80-160 window (or every frame with
                // ORANGE_ACQ_CADENCE_PROBE_ALL=1); this outer gate only skips
                // building the sample outside the window when not recording all.
                if (!live_recording_folder.empty() &&
                    (acquisition_cadence_probe_recorder.RecordsAllFrames() ||
                     (probe_frame_id >= kAcquisitionCadenceProbeFrameMin &&
                      probe_frame_id <= kAcquisitionCadenceProbeFrameMax))) {
                    AcquisitionCadenceProbeSample cadence_sample;
                    cadence_sample.timestamp_realtime_ns = orange::timing::realtime_now_ns();
                    cadence_sample.local_frame_id = current_entry->frame_id;
                    cadence_sample.recording_frame_id = current_entry->recording_frame_id;
                    cadence_sample.camera_frame_id = received_frame->frame_id;
                    cadence_sample.camera_timestamp_ns = camera_timestamp_ns;
                    cadence_sample.camera_timestamp_delta_ns = camera_timestamp_delta_ns;
                    cadence_sample.receive_host_ns = receive_host_ns;
                    cadence_sample.receive_delta_ns = receive_delta_ns;
                    cadence_sample.get_frame_wait_ns = get_frame_wait_ns;
                    cadence_sample.ptp_active = camera_control->sync_camera;
                    cadence_sample.ptp_register_read =
                        camera_control->sync_camera &&
                        ptp_state.ptp_register_read_this_frame;
                    cadence_sample.ptp_register_read_decimate = ptp_register_read_decimate();
                    cadence_sample.ptp_register_read_age_frames =
                        (camera_control->sync_camera &&
                         current_entry->frame_id >= ptp_state.last_ptp_register_read_frame)
                            ? current_entry->frame_id - ptp_state.last_ptp_register_read_frame
                            : 0;
                    cadence_sample.latched_ptp_time_ns =
                        camera_control->sync_camera ? ptp_state.ptp_time : 0;
                    cadence_sample.latch_minus_frame_ns =
                        camera_control->sync_camera
                            ? static_cast<int64_t>(ptp_state.ptp_time) -
                                  static_cast<int64_t>(ptp_state.frame_ts)
                            : 0;
                    cadence_sample.latch_delta_ns =
                        camera_control->sync_camera ? ptp_state.ptp_time_delta : 0;
                    cadence_sample.ptp_latch_deferred = ptp_latch_deferred;
                    cadence_sample.ptp_latch_ns = ptp_latch_ns;
                    cadence_sample.record_active = camera_control->record_video;
                    cadence_sample.dispatch_count = dispatch_count;
                    cadence_sample.will_display = will_display;
                    cadence_sample.display_preview_max_fps = display_preview_max_fps;
                    cadence_sample.display_preview_eligible_frames = display_preview_eligible_frames;
                    cadence_sample.display_preview_selected_frames = display_preview_selected_frames;
                    cadence_sample.display_preview_skipped_frames = display_preview_skipped_frames;
                    cadence_sample.will_record = will_record;
                    cadence_sample.will_yolo = will_yolo;
                    cadence_sample.use_direct_pointer = use_direct_pointer;
                    cadence_sample.use_ring_copy = use_ring_copy;
                    cadence_sample.free_entries_available = free_entries_available;
                    cadence_sample.free_entries_low_watermark = free_entries_low;
                    cadence_sample.free_events_available = free_events_available;
                    cadence_sample.free_events_low_watermark = free_events_low;
                    cadence_sample.yolo_events_available = yolo_events_available;
                    cadence_sample.yolo_events_low_watermark = yolo_events_low;
                    cadence_sample.pending_requeues = pending_requeues.size();
                    cadence_sample.acquisition_resource_starvations =
                        acquisition_resource_starvations;
                    cadence_sample.worker_enqueue_rejections = worker_enqueue_rejections;
                    cadence_sample.camera_dropped_frames = camera_state.dropped_frames;
                    cadence_sample.get_frame_errors = camera_state.get_frame_errors;
                    cadence_sample.last_get_frame_error_code =
                        camera_state.last_get_frame_error_code;
                    cadence_sample.recording_submit_host_ns =
                        current_entry->recording_submit_host_ns;
                    cadence_sample.receive_to_submit_ns =
                        current_entry->recording_submit_host_ns > receive_host_ns
                            ? current_entry->recording_submit_host_ns - receive_host_ns
                            : 0;
                    cadence_sample.recording_target_gpu_id =
                        current_entry->recording_target_gpu_id;
                    cadence_sample.recording_helper_requested =
                        current_entry->recording_helper_requested;
                    cadence_sample.recording_route_helper =
                        current_entry->recording_route_helper;
                    cadence_sample.helper_enqueue_queue_depth =
                        current_entry->helper_enqueue_queue_depth;
                    cadence_sample.helper_enqueue_available_buffers =
                        current_entry->helper_enqueue_available_buffers;
                    cadence_sample.helper_enqueue_available_events =
                        current_entry->helper_enqueue_available_events;
                    cadence_sample.helper_enqueue_delay_ns =
                        current_entry->helper_enqueue_host_ns > receive_host_ns
                            ? current_entry->helper_enqueue_host_ns - receive_host_ns
                            : 0;
                    cadence_sample.ingress_stats =
                        recording_ingress ? recording_ingress->GetStats()
                                          : RecordingIngressStats{};
                    acquisition_cadence_probe_recorder.Record(cadence_sample);
                }

            } else {
                // FRAME_IPC: Important - even if no workers are active, we still sent the frame IPC above
                // This ensures frame synchronization works even when just recording without display/YOLO
                if (use_direct_pointer && !use_ring_copy) {
                    EVT_CameraQueueFrame(&ecam->camera, frame_to_requeue);
                }
                resources->free_events_queue->push(current_event);
                if (yolo_event) {
                    resources->yolo_events_queue->push(yolo_event);
                    yolo_events_available++;
                }
                resources->free_entries_queue->push(current_entry);
                free_events_available++;
                free_entries_available++;
            }
            // Fallback for frames that skipped the fanout block: a pending
            // latch must never carry over to a later frame.
            run_deferred_ptp_latch();

            frame_counter_for_fps++;
            auto now = std::chrono::steady_clock::now();
            std::chrono::duration<double> elapsed = now - last_fps_update_time;
            if (elapsed.count() >= 1.0) {
                current_acquisition_fps = frame_counter_for_fps / elapsed.count();
                streaming_fps.store(current_acquisition_fps);
                frame_counter_for_fps = 0;
                last_fps_update_time = now;
            }

            std::chrono::duration<double> direct_elapsed = now - last_gpu_direct_log_time;
            if (direct_elapsed.count() >= 1.0) {
                if (camera_control->sync_camera && camera_state.frame_count > 0) {
                    const int64_t latch_minus_frame_ns =
                        static_cast<int64_t>(ptp_state.ptp_time) - static_cast<int64_t>(ptp_state.frame_ts);
                    const uint64_t delta_samples =
                        (camera_state.frame_count > 1) ? (camera_state.frame_count - 1) : 0;
                    const uint64_t avg_frame_delta_ns =
                        (delta_samples > 0) ? (ptp_state.frame_ts_delta_sum / delta_samples) : 0;
                    const uint64_t avg_latch_delta_ns =
                        (ptp_state.ptp_time_delta_samples > 0)
                            ? (ptp_state.ptp_time_delta_sum / ptp_state.ptp_time_delta_samples)
                            : 0;
                    const uint64_t ptp_register_read_age_frames =
                        camera_state.frame_count >= ptp_state.last_ptp_register_read_frame
                            ? camera_state.frame_count - ptp_state.last_ptp_register_read_frame
                            : 0;
                    int32_t current_ptp_offset = 0;
                    EVT_ERROR ptp_offset_ret = EVT_CameraGetInt32Param(&ecam->camera, "PtpOffset", &current_ptp_offset);
                    if (ptp_offset_ret == EVT_SUCCESS && !ptp_readback_evidence.closed()) {
                        ptp_offset_stats.add(current_ptp_offset);
                    }
                    sample_ptp_readbacks();
                    if (!ptp_summary_recording_folder.empty() && !ptp_summary_final_posted) {
                        post_ptp_sync_summary(ptp_summary_recording_folder, build_ptp_camera_summary_json(ptp_readback_evidence.closed()));
                    }
                    if (ptp_offset_ret == EVT_SUCCESS) {
                        std::cout << "[PTP_LIVE] Cam " << camera_params->camera_serial
                                  << " frame=" << camera_state.frame_count
                                  << " ptp_offset_ns=" << current_ptp_offset
                                  << " latch_minus_frame_ns=" << latch_minus_frame_ns
                                  << " frame_delta_ns=" << ptp_state.frame_ts_delta
                                  << " latch_delta_ns=" << ptp_state.ptp_time_delta
                                  << " avg_frame_delta_ns=" << avg_frame_delta_ns
                                  << " avg_latch_delta_ns=" << avg_latch_delta_ns
                                  << " ptp_register_read=" << (ptp_state.ptp_register_read_this_frame ? 1 : 0)
                                  << " ptp_register_read_age_frames=" << ptp_register_read_age_frames
                                  << std::endl;
                    } else {
                        std::cout << "[PTP_LIVE] Cam " << camera_params->camera_serial
                                  << " frame=" << camera_state.frame_count
                                  << " ptp_offset_ns=NA"
                                  << " latch_minus_frame_ns=" << latch_minus_frame_ns
                                  << " frame_delta_ns=" << ptp_state.frame_ts_delta
                                  << " latch_delta_ns=" << ptp_state.ptp_time_delta
                                  << " avg_frame_delta_ns=" << avg_frame_delta_ns
                                  << " avg_latch_delta_ns=" << avg_latch_delta_ns
                                  << " ptp_register_read=" << (ptp_state.ptp_register_read_this_frame ? 1 : 0)
                                  << " ptp_register_read_age_frames=" << ptp_register_read_age_frames
                                  << std::endl;
                    }
                }
                std::cout << "[GPU_DIRECT] Cam " << camera_params->camera_serial
                          << " GPU " << camera_params->gpu_id
                          << " direct=" << gpu_direct_frames
                          << " ring=" << gpu_ring_copy_frames
                          << " copy=" << gpu_copy_frames
                          << " attr_err=" << gpu_direct_attr_errors
                          << " non_dev=" << gpu_direct_non_device
                          << " wrong_dev=" << gpu_direct_wrong_device
                          << " stream=" << (camera_select->stream_on ? "on" : "off")
                          << " display_selected=" << display_preview_selected_frames
                          << " display_skipped=" << display_preview_skipped_frames
                          << " display_max_fps=" << display_preview_max_fps
                          << " yolo=" << (camera_select->yolo ? "on" : "off")
                          << " record=" << (camera_control->record_video ? "on" : "off")
                          << std::endl;
                const PipelinePerfSample pipeline_sample = build_pipeline_perf_sample();
                if (!live_recording_folder.empty() &&
                    live_recording_folder == pipeline_perf_recorder.current_folder()) {
                    pipeline_perf_recorder.Record(pipeline_sample);
                }
                std::cout << "[PIPELINE] Cam " << camera_params->camera_serial
                          << " acq_fps=" << pipeline_sample.acquisition_fps
                          << " pre_fps=" << pipeline_sample.preprocess_fps
                          << " enc_fps=" << pipeline_sample.encode_fps
                          << " free=" << pipeline_sample.free_entries_available
                          << "/" << pipeline_sample.free_entries_low_watermark
                          << " ev=" << pipeline_sample.free_events_available
                          << "/" << pipeline_sample.free_events_low_watermark
                          << " yev=" << pipeline_sample.yolo_events_available
                          << "/" << pipeline_sample.yolo_events_low_watermark
                          << " pend=" << pipeline_sample.pending_requeues
                          << " acq_starve=" << pipeline_sample.acquisition_resource_starvations
                          << " q(d/y/p/e)="
                          << pipeline_sample.display_queue_depth << "/"
                          << pipeline_sample.yolo_queue_depth << "/"
                          << pipeline_sample.preprocess_queue_depth << "/"
                          << pipeline_sample.encode_queue_depth
                          << " enc_buf=" << pipeline_sample.preprocess_buffers_available
                          << " enc_evt=" << pipeline_sample.preprocess_events_available
                          << " enc_waits=" << pipeline_sample.preprocess_resource_waits
                          << " pre_drop=" << pipeline_sample.preprocess_frames_dropped
                          << " detect_gate=" << pipeline_sample.detect_priority_gated_frames
                          << " detect_wait=" << pipeline_sample.detect_priority_waited_frames
                          << " detect_wait_timeout=" << pipeline_sample.detect_priority_wait_timeouts
                          << " enc_fail=" << pipeline_sample.encode_failures
                          << " enc_slow=" << pipeline_sample.encode_slow_frames
                          << " frame_id_gaps=" << pipeline_sample.camera_dropped_frames
                          << " get_frame_errors=" << pipeline_sample.get_frame_errors
                          << " last_get_frame_error=" << pipeline_sample.last_get_frame_error_code
                          << " display_selected=" << pipeline_sample.display_preview_selected_frames
                          << " display_skipped=" << pipeline_sample.display_preview_skipped_frames
                          << std::endl;
                gpu_direct_frames = 0;
                gpu_ring_copy_frames = 0;
                gpu_copy_frames = 0;
                gpu_direct_attr_errors = 0;
                gpu_direct_non_device = 0;
                gpu_direct_wrong_device = 0;
                last_gpu_direct_log_time = now;
                free_entries_low = free_entries_available;
                free_events_low = free_events_available;
                yolo_events_low = yolo_events_available;
            }
            if (ptp_params->network_sync &&
                ptp_params->network_set_stop_ptp &&
                camera_control->sync_camera &&
                ((ptp_register_read_decimate() <= 1
                      ? ptp_state.ptp_time
                      : ptp_state.frame_ts) > ptp_params->ptp_stop_time)) {
                const uint64_t observed_stop_ns =
                    ptp_register_read_decimate() <= 1
                        ? ptp_state.ptp_time
                        : ptp_state.frame_ts;
                uint64_t ptp_stop_counter = sync_fetch_and_add(&ptp_params->ptp_stop_counter, 1);
                std::cout << "[PTP_STOP] Cam " << camera_params->camera_serial
                          << " reached stop gate count=" << ptp_stop_counter
                          << " target_ns=" << ptp_params->ptp_stop_time
                          << " observed_ns=" << observed_stop_ns
                          << " observed_source="
                          << (ptp_register_read_decimate() <= 1 ? "latched_ptp" : "frame_timestamp")
                          << std::endl;
                while (ptp_params->ptp_stop_counter != static_cast<uint64_t>(camera_params->num_cameras)) {
                    usleep(10);
                }
                ptp_params->ptp_stop_reached = true;
                camera_control->subscribe = false;
                NVTX_RANGE_POP();
                break;
            }
        } else {
            camera_state.get_frame_errors++;
            {
                // One audit event per failed GetFrame, so a recording says when
                // each one happened and whether the call waited out its 1000 ms
                // timeout or returned early (2026-11-10: three EVT_ERROR_AGAIN
                // returns inside a 250 Hz recording cost no frame).
                const uint64_t get_frame_return_host_ns = steady_clock_now_ns();
                struct timespec ts_error{};
                clock_gettime(CLOCK_REALTIME, &ts_error);
                const uint64_t error_realtime_ns =
                    static_cast<uint64_t>(ts_error.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts_error.tv_nsec);
                orange::camera_stream::StreamEventLog::Row error_row;
                error_row.event = orange::camera_stream::StreamEventLog::Event::kGetFrameError;
                error_row.host_realtime_ns = error_realtime_ns;
                error_row.stream_frames_received = camera_state.frame_count;
                error_row.previous_camera_frame_id = camera_state.id_prev;
                error_row.get_frame_return_code = camera_state.camera_return;
                error_row.get_frame_wait_ns = get_frame_return_host_ns > get_frame_call_host_ns
                                                  ? get_frame_return_host_ns - get_frame_call_host_ns
                                                  : 0;
                error_row.get_frame_timeout_ms = kGetFrameTimeoutMs;
                error_row.get_frame_errors_total = camera_state.get_frame_errors;
                error_row.camera_dropped_frames_total = camera_state.dropped_frames;
                error_row.sdk_dropped_frames = ecam->camera.GetDroppedFrameCount();
                error_row.record_active = camera_control->record_video;
                stream_event_log.Emit(error_row);
                orange::RecordingStartupAudit::Instance().MarkStreamFrame(
                    camera_params->camera_serial, "get_frame_error",
                    "code=" + std::to_string(camera_state.camera_return) + " wait_ns=" +
                        std::to_string(get_frame_return_host_ns > get_frame_call_host_ns
                                           ? get_frame_return_host_ns - get_frame_call_host_ns
                                           : 0) +
                        " timeout_ms=" + std::to_string(kGetFrameTimeoutMs) +
                        " previous_camera_frame_id=" + std::to_string(camera_state.id_prev) +
                        " error_realtime_ns=" + std::to_string(error_realtime_ns) +
                        " errors_total=" + std::to_string(camera_state.get_frame_errors) +
                        " dropped_total=" + std::to_string(camera_state.dropped_frames) +
                        " sdk_dropped_frames=" + std::to_string(ecam->camera.GetDroppedFrameCount()),
                    camera_state.frame_count + 1);
            }
            orange::recording::MasterFrameFact fact;
            fact.kind = orange::recording::MasterFactKind::receive_error;
            fact.reject_reason = orange::recording::MasterRejectReason::receive_failed;
            master_iteration.Submit(fact);
            camera_state.last_get_frame_error_code = camera_state.camera_return;
            get_frame_errors_by_code[camera_state.camera_return]++;
            std::cerr << "EVT_CameraGetFrame Error, " << camera_state.camera_return
                      << " (" << get_evt_error_string(static_cast<EVT_ERROR>(camera_state.camera_return)) << ")"
                      << ", camera serial, " << camera_params->camera_serial << std::endl;
            if (current_event) {
                resources->free_events_queue->push(current_event);
                free_events_available++;
            }
            if (yolo_event) {
                resources->yolo_events_queue->push(yolo_event);
                yolo_events_available++;
            }
            if (current_entry) {
                resources->free_entries_queue->push(current_entry);
                free_entries_available++;
            }
        }
        NVTX_RANGE_POP();
    }

    std::cout << "[SDK_COUNTERS] Cam " << camera_params->camera_serial
              << " sdk_dropped_frames=" << ecam->camera.GetDroppedFrameCount()
              << " orange_frame_id_gaps=" << camera_state.dropped_frames
              << " get_frame_errors=" << camera_state.get_frame_errors << std::endl;
    if (frame_ipc_manager && frame_ipc_manager->isV2Enabled()) {
        // Shaman v2 live-state counters for this camera's session: readers
        // only see pose when pose updates are published rather than
        // stale-suppressed (2026-09-22 frame-id fix).
        const shaman_v2::LiveStateCounters v2 = frame_ipc_manager->getV2Counters();
        std::cout << "[FRAME_IPC_V2] Cam " << camera_params->camera_serial
                  << " frames_published=" << v2.frames_published
                  << " yolo_published=" << v2.yolo_updates_published
                  << " pose_published=" << v2.pose_updates_published
                  << " yolo_stale_suppressed=" << v2.yolo_stale_suppressed
                  << " pose_stale_suppressed=" << v2.pose_stale_suppressed
                  << " pending_drops=" << v2.pending_drops
                  << " queue_drops=" << v2.queue_drops
                  << " push_failures=" << v2.push_failures << std::endl;
    }
    for (const auto& pending : pending_requeues) {
        if (pending.copy_ready_event) {
            cudaEventSynchronize(*pending.copy_ready_event);
        }
        if (pending.consumer_done_event) {
            cudaEventSynchronize(*pending.consumer_done_event);
        }
        EVT_CameraQueueFrame(pending.camera, pending.frame);
    }
    pending_requeues.clear();

    if (camera_control->sync_camera && !ptp_summary_recording_folder.empty() && !ptp_summary_final_posted) {
        post_ptp_sync_summary(ptp_summary_recording_folder, build_ptp_camera_summary_json(true));
    }
    release_ptp_evidence_open();
    // The acquisition thread is ending: wait for the final summary update
    // (finalize reads ptp_sync_summary.json).
    ptp_summary_jobs->Retire();
    // Cleanup
    {
        NVTX_RANGE("Cleanup_and_Shutdown");
        CUDA_CTX_LOG("=== ACQUIRE FRAMES CLEANUP ===");

        // FRAME_IPC: Log final statistics if IPC was active
        if (ipc_manager) {
            // IPC logging disabled: final stats.
        }

        if (recording_ingress) {
            const auto source_release_drain_deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!recording_ingress->IsDrained() &&
                   std::chrono::steady_clock::now() < source_release_drain_deadline) {
                usleep(1000);
            }
            if (!recording_ingress->IsDrained()) {
                std::cerr << "[SOURCE_RELEASE] Timed out waiting for recording ingress "
                          << "to drain before AcquisitionStop for camera "
                          << camera_params->camera_serial << std::endl;
            }
        }

        (void)finalize_pipeline_perf_recorder_if_drained();
        acquisition_cadence_probe_recorder.Close();
        ring_release_recorder.Close();

        if (acquisition_started) {
            NVTX_CAMERA("Camera_Acquisition_Stop");
            check_camera_errors(EVT_CameraExecuteCommand(&ecam->camera, "AcquisitionStop"), camera_params->camera_serial.c_str());
        }

        if (!ptp_params->network_sync) {
            try_stop_timer();
        }
        double time_diff = w.Stop();
        const RecordingIngressStats final_recording_stats =
            recording_ingress ? recording_ingress->GetStats() : RecordingIngressStats{};
        report_statistics(
            camera_params,
            &camera_state,
            time_diff,
            final_recording_stats.preprocess_resource_waits,
            final_recording_stats.preprocess_frames_dropped,
            final_recording_stats.encode_failures,
            final_recording_stats.encode_slow_frames);

        {
            NVTX_RANGE("Memory_Cleanup");
            cudaFree(frame_process_save.frame_original.d_orig);
            cudaFree(frame_process_save.debayer.d_debayer);
            cudaFree(frame_process_save.d_convert);
            free(frame_process_save.frame_cpu.frame);
        }

        CUDA_STREAM_LOG("Destroying acquisition stream", stream);
        cudaStreamDestroy(stream);

        CUDA_CTX_LOG("=== ACQUIRE FRAMES END ===");
        std::cout << "Acquire frames thread finished for camera: " << camera_params->camera_serial << std::endl;
    }
}
