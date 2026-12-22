// tools/yolo_frame_failure_tests.cpp
//
// A detector exception ends the frame as failed (src/yolo_frame_failure.h).
// YoloWorker itself needs a GPU, so a stand-in worker runs the same steps
// around a fake detection that throws: the real worker thread
// (CThreadWorker), the real live-state publisher and the real event log.
//  - a waiting display is let go, and every later frame still gets a pose slot;
//  - the live state ends as failed / processing_failed, never pending;
//  - the log has a schema-valid `failed` row, one row per frame;
//  - the worker keeps running and its fatal-error latch (the GUI banner) is set;
//  - a late copy that throws too does not stop any of this.
#include "frame_ipc_manager.h"
#include "threadworker.h"
#include "timing/log_writer.h"
#include "yolo_event_log.h"
#include "yolo_event_log_validation.h"
#include "yolo_frame_failure.h"

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

bool make_folder(std::string path)
{
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return !ec;
}

namespace {

namespace yff = orange::yolo_frame_failure;

void check(bool value, const std::string& message)
{
    if (!value) throw std::runtime_error(message);
}

template <typename Done>
bool wait_until(Done&& done)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// The WORKER_ENTRY fields the failure path touches.
struct Frame {
    uint64_t id = 0;
    std::vector<int> detections{7};  // left over from the entry's last use
    bool has_detections = true;
    std::atomic<bool> detections_ready{false};
    bool yolo_input_detach_requested = true;
    std::atomic<bool> yolo_input_ready_event_recorded{false};
    int completion_event = 0;
    int* yolo_completion_event = &completion_event;
    std::atomic<bool> yolo_completion_event_recorded{false};
    std::atomic<bool> returned_to_pool{false};
};

// PoseWorker's slot ring: only the next slot is tried, and the ring does not
// advance past a busy one (PoseWorker::AcquireFusedSlot).
struct SlotRing {
    std::array<bool, 8> busy{};
    uint64_t next = 0;
    int acquire()
    {
        const int index = static_cast<int>(next % busy.size());
        if (busy[index]) return -1;
        busy[index] = true;
        ++next;
        return index;
    }
    void release(int index) { busy[index] = false; }
};

class StandInDetector final : public CThreadWorker<Frame> {
public:
    StandInDetector(FrameIPCManager& ipc, yolo_event_log::YoloEventLogger& log,
                    std::string folder, uint64_t failing_frame, bool late_copy_fails)
        : CThreadWorker<Frame>("StandInDetector"), ipc_(ipc), log_(log),
          folder_(std::move(folder)), failing_frame_(failing_frame), late_copy_fails_(late_copy_fails) {}
    ~StandInDetector() override { StopThread(); }  // a failed check must not hang the test

    int slot_busy = 0;  // read after StopThread
    std::vector<std::string> order;

private:
    bool WorkerFunction(Frame* frame) override
    {
        int held_slot = -1;
        bool failed = false;
        try {
            held_slot = ring_.acquire();
            if (held_slot < 0) ++slot_busy;
            if (frame->id == failing_frame_) throw std::runtime_error("cudaGraphLaunch failed");
            frame->detections.clear();
            if (held_slot >= 0) ring_.release(held_slot);  // the pose thread, done with it
            held_slot = -1;
        } catch (const std::exception& e) {
            failed = true;
            NoteWorkerException(e.what());
            const bool copied = yff::release_frame_resources(
                *frame, held_slot, [&]() { order.push_back("synchronize"); },
                [&](int slot) { order.push_back("release_slot"); ring_.release(slot); },
                [&]() {
                    order.push_back("late_copy");
                    if (late_copy_fails_) throw std::runtime_error("cudaMemcpyAsync failed");
                });
            check(copied == !late_copy_fails_, "the late copy's outcome is reported");
            check(held_slot == -1, "the slot is no longer held");
            yff::publish_no_detections_if_pending(*frame);
        }
        frame->has_detections = !frame->detections.empty();
        frame->detections_ready.store(true);
        ipc_.updateFrameWithDetectionResult(
            frame->id, frame->id,
            failed ? yff::kLiveStatus : shaman_v2::DetectionStatus::kZeroDetections, {}, 0, 0, 1,
            failed ? yff::kLiveReason : shaman_v2::DetectionResultReason::kNoSourceDetections);
        yolo_event_log::YoloResultRecord r;
        r.recording_folder = folder_;
        r.status = failed ? yff::kRowStatus : "zero_detections";
        r.error = failed ? yff::kRowError : "";
        r.local_frame_id = r.camera_frame_id = r.recording_frame_id = r.ipc_frame_id = frame->id;
        r.record_active = true;
        r.source_width = r.source_height = 4512;
        log_.Enqueue(std::move(r));
        frame->returned_to_pool.store(true);
        return false;
    }

    FrameIPCManager& ipc_;
    yolo_event_log::YoloEventLogger& log_;
    std::string folder_;
    uint64_t failing_frame_;
    bool late_copy_fails_;
    SlotRing ring_;
};

void test_failed_frame(const std::string& folder, bool late_copy_fails)
{
    constexpr uint64_t kFrames = 20;
    constexpr uint64_t kFailing = 3;
    CameraParams camera{};
    camera.camera_serial = "yff" + std::to_string(getpid()) + (late_copy_fails ? "b" : "a");
    camera.camera_id = 1;
    camera.width = camera.height = 4512;
    const std::string queue_name = shaman_v2::queue_name_for_camera_serial(camera.camera_serial);

    struct Unlink {
        const std::string& name;
        ~Unlink() { shm_unlink(name.c_str()); }
    } unlink_queue{queue_name};

    std::vector<Frame> frames(kFrames);
    shaman_v2::Slot failed_slot;
    {
        FrameIPCManager ipc(&camera);
        check(ipc.isEnabled(), "live-state queue");
        shaman_v2::SharedLiveStateQueue reader(queue_name, false);
        yolo_event_log::YoloEventLogger log(camera.camera_serial, 1, "yff-test");
        StandInDetector detector(ipc, log, folder, kFailing, late_copy_fails);
        detector.StartThread();
        for (uint64_t i = 0; i < kFrames; ++i) {
            Frame& frame = frames[i];
            frame.id = i + 1;
            check(ipc.sendFrame(frame.id, frame.id, true), "base slot");
            detector.PutObjectToQueueIn(&frame);
            // The display's wait (COpenGLDisplay::WorkerFunction), with a limit.
            check(wait_until([&]() { return frame.detections_ready.load(); }),
                  "the display is let go on frame " + std::to_string(frame.id));
            check(wait_until([&]() { return frame.returned_to_pool.load(); }),
                  "frame " + std::to_string(frame.id) + " returns to the pool");
            if (frame.id == kFailing) {
                shaman_v2::Slot slot;
                check(wait_until([&]() {
                          while (reader.pop(slot)) {
                              if (slot.state_stream_frame_id == kFailing) failed_slot = slot;
                          }
                          return failed_slot.detection_status ==
                                 static_cast<uint32_t>(shaman_v2::DetectionStatus::kFailed);
                      }),
                      "the live state of the failed frame ends as failed");
            }
        }
        detector.StopThread();
        check(detector.HasFatalError(), "the failure is latched for the GUI banner");
        check(detector.GetFatalErrorCount() == 1, "reported once");
        check(detector.slot_busy == 0, "a pose slot leaked: " + std::to_string(detector.slot_busy) +
                                           " later frames found the ring busy");
        check(detector.order == std::vector<std::string>({"synchronize", "release_slot", "late_copy"}),
              "the GPU work ends before the slot is freed and the copy is issued");
        check(orange::timing::LogWriter::Instance().FlushAll(std::chrono::seconds(2)), "flush");
        log.Stop();
    }

    check(failed_slot.detection_reason ==
              static_cast<uint32_t>(shaman_v2::DetectionResultReason::kProcessingFailed) &&
              failed_slot.object_count == 0,
          "reason processing_failed, no objects");
    const Frame& failed = frames[kFailing - 1];
    check(!failed.has_detections && failed.detections.empty(), "no stale detections");
    check(failed.yolo_input_ready_event_recorded && failed.yolo_completion_event_recorded,
          "event waiters are let go");

    yolo_event_log::SyntheticYoloEventConfig config;
    config.mode = "real";
    const auto stats = yolo_event_log::summarize_yolo_event_log(folder, camera.camera_serial, config);
    check(stats.status == "pass", "event log validates: " + stats.error);
    check(stats.rows == kFrames && stats.failed_rows == 1 && stats.zero_rows == kFrames - 1,
          "one row per frame, one of them failed");
}

void test_published_result_is_kept()
{
    Frame frame;
    frame.detections_ready.store(true);
    yff::publish_no_detections_if_pending(frame);
    check(frame.has_detections && frame.detections.size() == 1,
          "a result the display may be reading is not touched");
}

}  // namespace

int main()
{
    std::string root = (std::filesystem::temp_directory_path() / "yolo_frame_failure_XXXXXX").string();
    try {
        check(mkdtemp(root.data()) != nullptr, "temporary directory");
        test_failed_frame(root + "/copy_ok", false);
        test_failed_frame(root + "/copy_fails", true);
        test_published_result_is_kept();
        std::filesystem::remove_all(root);
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << std::endl;
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        return 1;
    }
    std::cout << "yolo_frame_failure_tests: all passed" << std::endl;
    return 0;
}
