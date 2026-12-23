// src/yolo_worker.h
#ifndef YOLO_WORKER_H
#define YOLO_WORKER_H

#include "threadworker.h"
#include "yolov8_det.h"
#include "image_processing.h" // For FrameGPU, Debayer
#include "camera.h"           // For CameraParams
#include "video_capture.h"    // For CameraEachSelect, WORKER_ENTRY
#include "network_base.h"     // For EnetContext, ENetPeer
#include "shaman.h"           // shaman::Object
#include "velocity_tracker.h" // For VelocityTracker
#include "yolo_spatial_mask.h"
#include "fused_frame_args.h"
#include <functional>
#include <chrono>
#include <vector>
#include <chrono>
#include <cuda.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include "common.hpp"         // For pose::Object

class COpenGLDisplay;
class CropProducerWorker;
class PoseWorker;
namespace orange::yolo_flags { struct CameraDetectPathState; }
namespace yolo_perf {
class YoloPerfLogger;
}
namespace yolo_event_log { class YoloEventLogger; }

class YoloWorker : public CThreadWorker<WORKER_ENTRY>
{
public:
    YoloWorker(const char* name,
               CameraParams* cam_params,
               CameraEachSelect* cam_select,
               CameraControl* camera_control,
               SafeQueue<WORKER_ENTRY*>& recycle_queue);
    ~YoloWorker() override;

    void SetENetTarget(EnetContext* host_ctx, ENetPeer* target_peer);
    void SetDisplayWorker(COpenGLDisplay* display_worker);
    void SetCropProducerWorker(CropProducerWorker* crop_worker);
    // Device crop path (ORANGE_ANALYTICS_DEVICE_CROP): the pose worker whose
    // device stage this thread feeds right after the detect graph.
    void SetPoseWorker(PoseWorker* pose_worker);
    void Warmup(int iterations);
    // What this camera's detect path runs, for the recording snapshot. Either
    // worker may be null. Call on the thread that owns the workers, after
    // Warmup: nothing read here changes until they are destroyed.
    static orange::yolo_flags::CameraDetectPathState DetectPathState(
        const YoloWorker* yolo_worker,
        const PoseWorker* pose_worker,
        const CameraParams& camera_params,
        const CameraEachSelect& camera_select,
        bool recorder_needs_owned_source);
    // Step 3: per-worker timing events the fused graph records as nodes.
    struct FusedTimingEvents {
        cudaEvent_t pre_start = nullptr;
        cudaEvent_t pre_end = nullptr;
        cudaEvent_t infer_start = nullptr;
        cudaEvent_t infer_end = nullptr;
    };
    // Policies are requested from the control thread and applied only at a
    // worker frame boundary. A nonzero generation is acknowledged by
    // WaitForSpatialMaskPolicy before recording is allowed to begin.
    bool RequestSpatialMaskPolicy(
        const orange::analytics_mask::Policy& policy,
        std::uint64_t* generation_out,
        std::string* error_out = nullptr);
    bool WaitForSpatialMaskPolicy(
        std::uint64_t generation,
        std::chrono::milliseconds timeout,
        std::string* error_out = nullptr);
    void DumpNextFrame() { m_dump_next_frame.store(true);}
    std::vector<TrackedObject> getTrackedObjects() const {
        return velocity_tracker_.getTrackedObjects();
    }
    float getSpeedCmPerSec(int track_id) const {
        return velocity_tracker_.getSpeedCmPerSec(track_id);
    }

    CameraParams* GetCameraParams() const { return associated_camera_params_; }
    // Snapshot on the owner/control thread before worker teardown. Finalization
    // may retain the logger, never the YoloWorker or a WORKER_ENTRY.
    std::shared_ptr<yolo_event_log::YoloEventLogger> EventLogger() const { return event_logger_; }

    struct YoloDetectionOutput {
        unsigned long long frame_id;
        unsigned long long timestamp;
        uint64_t timestamp_sys;
        std::vector<pose::Object> detections;
    };

    double get_fps() const {
        return current_fps_.load(std::memory_order_relaxed);
    }

private:
    bool WorkerFunction(WORKER_ENTRY* f) override;
    void OnFlushTick() override {}  // no flush-time housekeeping
    void WorkerReset() override;
    void OnQueueInEnqueued(WORKER_ENTRY* entry, int queue_depth_after_enqueue) override;
    void OnQueueInDequeued(WORKER_ENTRY* entry, int queue_depth_after_dequeue) override;
    void ApplyPendingSpatialMaskPolicyAtFrameBoundary();

    std::atomic<bool> m_dump_next_frame;

    YOLOv8* yolov8_instance_;
    CameraParams* associated_camera_params_;
    CameraEachSelect* associated_camera_select_;
    CameraControl* camera_control_;

    EnetContext* enet_host_context_;
    ENetPeer* enet_target_peer_;
    flatbuffers::FlatBufferBuilder* fb_builder_;

    FrameGPU frame_original_gpu_;
    Debayer debayer_gpu_;
    unsigned char* d_rgb_yolo_input_gpu_;

    std::chrono::steady_clock::time_point last_fps_update_time_;
    int frame_counter_;
    std::atomic<double> current_fps_;

    COpenGLDisplay* m_display_worker = nullptr;
    CropProducerWorker* m_crop_worker = nullptr;
    PoseWorker* m_pose_worker = nullptr;
    VelocityTracker velocity_tracker_;
    SafeQueue<WORKER_ENTRY*>& m_recycle_queue;
    std::unique_ptr<yolo_perf::YoloPerfLogger> perf_logger_;
    std::shared_ptr<yolo_event_log::YoloEventLogger> event_logger_;
    uint64_t perf_sample_counter_ = 0;
    // ORANGE_ANALYTICS_DEVICE_ROI comparison counters (see detect_roi.h).
    std::atomic<uint64_t> device_roi_frames_{0};
    std::atomic<uint64_t> device_roi_matches_{0};
    std::atomic<uint64_t> device_roi_mismatches_{0};
    std::atomic<uint64_t> device_roi_masked_{0};
    std::atomic<uint64_t> device_roi_logged_mismatches_{0};
    // ORANGE_ANALYTICS_DEVICE_CROP counters (see PoseWorker::EnqueueDeviceStage).
    std::atomic<uint64_t> device_crop_enqueued_{0};
    std::atomic<uint64_t> device_crop_slot_busy_{0};
    std::atomic<uint64_t> device_crop_skipped_{0};
    std::atomic<uint64_t> device_crop_failed_{0};
    // ORANGE_ANALYTICS_FUSED_FRAME (step 3): one captured graph per pose slot.
    bool fused_frame_ready_ = false;
    bool fused_frame_failed_ = false;
    std::atomic<uint64_t> fused_frames_{0};
    std::atomic<uint64_t> fused_slot_busy_{0};
    FusedTimingEvents fused_timing_;
    bool fused_timing_created_ = false;
    // Captured in Warmup, before acquisition starts, on the warm source.
    bool CaptureFusedGraphs(
        const unsigned char* d_source,
        int source_width,
        int source_height,
        const FusedTimingEvents* timing,
        const YoloPreprocessCircleMask* mask);
    // Device ROI parameters for a frame of this size under this mask policy.
    void FillDeviceRoiParams(
        DetectRoiParams& p,
        int source_width,
        int source_height,
        const orange::analytics_mask::Policy& policy) const;
    int perf_sample_rate_ = 1;
    std::string perf_log_folder_;

    mutable std::mutex spatial_mask_mutex_;
    std::condition_variable spatial_mask_cv_;
    orange::analytics_mask::Policy pending_spatial_mask_policy_;
    std::uint64_t pending_spatial_mask_generation_ = 0;
    std::atomic<std::uint64_t> requested_spatial_mask_generation_{0};
    std::atomic<std::uint64_t> applied_spatial_mask_generation_{0};
    // Worker-thread-owned after frame-boundary application.
    orange::analytics_mask::Policy active_spatial_mask_policy_;
    std::shared_ptr<const nlohmann::json> active_spatial_mask_policy_json_;

    // Target filter v1 (src/target_filter.h), applied with the spatial mask
    // policy. The device state is updated by the ROI selection on the YOLO
    // stream; the host twin steps on the CPU's detections and is compared
    // with the device output every frame (it stops comparing after a frame it
    // could not step, until the next arm).
    void StepTargetFilterHostTwin(WORKER_ENTRY* entry, bool device_ran, bool finished_in_time,
                                  const DetectRoi* device_result);
    orange::target_filter::Params active_target_filter_{};
    orange::target_filter::RegionState* d_target_filter_state_ = nullptr;
    orange::target_filter::RegionState host_target_filter_state_{};
    bool host_target_filter_synced_ = true;
    orange::target_filter::FrameOutput last_target_filter_output_{};
    bool target_filter_output_valid_this_frame_ = false;
    std::atomic<uint64_t> target_filter_frames_{0};
    std::atomic<uint64_t> target_filter_compared_{0};
    std::atomic<uint64_t> target_filter_mismatches_{0};
    std::atomic<uint64_t> target_filter_rejected_{0};
    std::atomic<uint64_t> target_filter_relocated_{0};
    std::atomic<uint64_t> target_filter_held_{0};
    std::atomic<uint64_t> target_filter_lost_{0};
};

#endif // YOLO_WORKER_H
