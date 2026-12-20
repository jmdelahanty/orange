#ifndef ORANGE_CROP_PRODUCER_H
#define ORANGE_CROP_PRODUCER_H

#include "video_capture.h"
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

class PoseWorker;
class CropProducer;

struct CropFrameSnapshot {
    uint64_t recording_frame_id = 0;
    uint64_t local_frame_id = 0;
    uint64_t camera_frame_id = 0;
    uint64_t timestamp = 0;
    uint64_t timestamp_sys = 0;
    std::string recording_folder;
    int source_width = 0;
    int source_height = 0;
    uint64_t acquisition_receive_host_ns = 0;
    uint64_t yolo_detect_done_host_ns = 0;
    uint64_t crop_producer_worker_start_host_ns = 0;
    uint64_t crop_ready_host_ns = 0;
    bool has_detection = false;
    bool blank_frame = false;
    float detection_confidence = 0.0f;
    int crop_x = 0;
    int crop_y = 0;
    int crop_w = 0;
    int crop_h = 0;
    float detection_x = 0.0f;
    float detection_y = 0.0f;
    float detection_w = 0.0f;
    float detection_h = 0.0f;
    // The video/preview crop (crop_pipeline.crop_size_px) when it differs from
    // the pose crop above (device ROI path: pose crop is head-sized, e.g. 192,
    // inside the 384 recording crop, same centroid). 0 = same as crop_*.
    int preview_crop_x = 0;
    int preview_crop_y = 0;
    int preview_crop_w = 0;
    int preview_crop_h = 0;

    void ResetForReuse()
    {
        recording_frame_id = 0;
        local_frame_id = 0;
        camera_frame_id = 0;
        timestamp = 0;
        timestamp_sys = 0;
        recording_folder.clear();
        source_width = 0;
        source_height = 0;
        acquisition_receive_host_ns = 0;
        yolo_detect_done_host_ns = 0;
        crop_producer_worker_start_host_ns = 0;
        crop_ready_host_ns = 0;
        has_detection = false;
        blank_frame = false;
        detection_confidence = 0.0f;
        crop_x = 0;
        crop_y = 0;
        crop_w = 0;
        crop_h = 0;
        detection_x = 0.0f;
        detection_y = 0.0f;
        detection_w = 0.0f;
        detection_h = 0.0f;
        preview_crop_x = 0;
        preview_crop_y = 0;
        preview_crop_w = 0;
        preview_crop_h = 0;
    }
};

struct CropFrame {
    unsigned char* d_crop_mono = nullptr;
    cudaEvent_t crop_copy_start_event = nullptr;
    cudaEvent_t crop_copy_stop_event = nullptr;
    cudaEvent_t crop_ready_event = nullptr;
    cudaEvent_t recycle_event = nullptr;
    std::atomic<int> active_leases{0};
    CropFrameSnapshot frame;

    CropFrame() = default;

    CropFrame(const CropFrame& other)
        : d_crop_mono(other.d_crop_mono),
          crop_copy_start_event(other.crop_copy_start_event),
          crop_copy_stop_event(other.crop_copy_stop_event),
          crop_ready_event(other.crop_ready_event),
          recycle_event(other.recycle_event),
          active_leases(other.active_leases.load(std::memory_order_relaxed)),
          frame(other.frame) {}

    CropFrame& operator=(const CropFrame& other)
    {
        if (this != &other) {
            d_crop_mono = other.d_crop_mono;
            crop_copy_start_event = other.crop_copy_start_event;
            crop_copy_stop_event = other.crop_copy_stop_event;
            crop_ready_event = other.crop_ready_event;
            recycle_event = other.recycle_event;
            active_leases.store(other.active_leases.load(std::memory_order_relaxed), std::memory_order_relaxed);
            frame = other.frame;
        }
        return *this;
    }

    CropFrame(CropFrame&& other) noexcept
        : d_crop_mono(other.d_crop_mono),
          crop_copy_start_event(other.crop_copy_start_event),
          crop_copy_stop_event(other.crop_copy_stop_event),
          crop_ready_event(other.crop_ready_event),
          recycle_event(other.recycle_event),
          active_leases(other.active_leases.load(std::memory_order_relaxed)),
          frame(std::move(other.frame)) {}

    CropFrame& operator=(CropFrame&& other) noexcept
    {
        if (this != &other) {
            d_crop_mono = other.d_crop_mono;
            crop_copy_start_event = other.crop_copy_start_event;
            crop_copy_stop_event = other.crop_copy_stop_event;
            crop_ready_event = other.crop_ready_event;
            recycle_event = other.recycle_event;
            active_leases.store(other.active_leases.load(std::memory_order_relaxed), std::memory_order_relaxed);
            frame = std::move(other.frame);
        }
        return *this;
    }
};

class CropFrameLease {
public:
    enum class RetainMode {
        AdoptExisting,
        RetainNew
    };

    CropFrameLease() = default;
    CropFrameLease(CropProducer* producer,
                   CropFrame* crop_frame,
                   RetainMode retain_mode = RetainMode::AdoptExisting);
    ~CropFrameLease();

    CropFrameLease(const CropFrameLease&) = delete;
    CropFrameLease& operator=(const CropFrameLease&) = delete;
    CropFrameLease(CropFrameLease&& other) noexcept;
    CropFrameLease& operator=(CropFrameLease&& other) noexcept;

    CropFrame* get() const { return crop_frame_; }
    explicit operator bool() const { return crop_frame_ != nullptr; }

    void Reset(CropProducer* producer,
               CropFrame* crop_frame,
               RetainMode retain_mode = RetainMode::AdoptExisting);
    CropFrame* Transfer();
    void ReleaseNow();
    void ReleaseAfterStream(cudaStream_t consumer_stream);

private:
    void ReleaseNowNoexcept();

    CropProducer* producer_ = nullptr;
    CropFrame* crop_frame_ = nullptr;
};

struct CropProducerPerfSample {
    double event_wait_cpu_ms = 0.0;
    double crop_pool_wait_ms = 0.0;
    double crop_producer_cpu_ms = 0.0;
    double crop_source_wait_enqueue_cpu_ms = 0.0;
    double analytics_owned_wait_cpu_ms = 0.0;
    double source_stage_enqueue_cpu_ms = 0.0;
    double crop_copy_start_event_record_cpu_ms = 0.0;
    double crop_roi_copy_enqueue_cpu_ms = 0.0;
    double crop_ready_event_record_cpu_ms = 0.0;
    double source_release_event_record_cpu_ms = 0.0;
    double crop_copy_gpu_ms = -1.0;
};

class CropProducer {
public:
    static constexpr int kDefaultCropFramePoolSize = 32;
    static constexpr int kMinCropFramePoolSize = 1;
    static constexpr int kMaxCropFramePoolSize = 512;

    struct ProduceResult {
        CropFrame* crop_frame = nullptr;
        bool dropped = false;
        const char* drop_reason = "";
    };

    enum class Consumer {
        kRecording,
        kPreview,
        kPose
    };

    struct FanoutCounters {
        uint64_t recording_crop_frame_offered = 0;
        uint64_t recording_crop_frame_accepted = 0;
        uint64_t recording_crop_frame_dropped = 0;
        uint64_t preview_crop_frame_offered = 0;
        uint64_t preview_crop_frame_accepted = 0;
        uint64_t preview_crop_frame_dropped = 0;
        uint64_t pose_crop_frame_offered = 0;
        uint64_t pose_crop_frame_accepted = 0;
        uint64_t pose_crop_frame_dropped = 0;
        uint64_t frames_produced_total = 0;
        uint64_t frames_recycled_total = 0;
        uint64_t crop_frame_release_total = 0;
        uint64_t crop_frame_pool_misses_total = 0;
        uint64_t source_release_event_misses_total = 0;
        int pending_source_releases = 0;
        int pending_crop_frame_recycles = 0;
    };

    CropProducer(
        CameraParams* camera_params,
        SafeQueue<WORKER_ENTRY*>& recycle_queue,
        int crop_width,
        int crop_height,
        int pool_gpu_id = -1);  // -1: slots on the camera's GPU (production)
    ~CropProducer();
    // GPU that holds the crop slots (the camera's GPU unless a fixed region
    // asked for the card's other die; the copy is then a peer push).
    int pool_gpu_id() const { return pool_gpu_id_; }

    CropProducer(const CropProducer&) = delete;
    CropProducer& operator=(const CropProducer&) = delete;
    int crop_frame_pool_size() const { return crop_frame_pool_size_; }
    // Every crop pool buffer with its byte size, for the external crop
    // recorder preparation handshake (2026-09-21).
    std::vector<std::pair<unsigned char*, size_t>> crop_frame_pool_buffers() const {
        std::vector<std::pair<unsigned char*, size_t>> out;
        for (const auto& frame : crop_frame_pool_) {
            if (frame.d_crop_mono) {
                out.emplace_back(frame.d_crop_mono,
                                 static_cast<size_t>(crop_width_) * static_cast<size_t>(crop_height_));
            }
        }
        return out;
    }

    ProduceResult Produce(
        WORKER_ENTRY*& entry,
        const CropFrameSnapshot& frame,
        int crop_x,
        int crop_y,
        bool needs_crop_frame,
        CropProducerPerfSample* perf,
        bool release_source_entry = true);

    void ReleaseSourceEntry(WORKER_ENTRY*& entry);
    void SetPoseWorker(PoseWorker* pose_worker);
    void ResetRunFanoutCounters();
    void NoteConsumerOffered(Consumer consumer);
    void NoteConsumerAccepted(Consumer consumer);
    void NoteConsumerDropped(Consumer consumer);
    FanoutCounters GetFanoutCounters() const;
    void RetainLease(CropFrame* crop_frame);
    void RecycleAfterConsumerStream(CropFrame* crop_frame, cudaStream_t consumer_stream);
    void RecycleNow(CropFrame* crop_frame);
    void QueryCopyTiming(CropFrame* crop_frame, CropProducerPerfSample* perf);
    void DrainPending(bool synchronize_all);
    bool DrainReady();

private:
    struct PendingSourceRelease {
        WORKER_ENTRY* entry = nullptr;
        cudaEvent_t* event = nullptr;
    };

    struct PendingCropFrameRecycle {
        CropFrame* crop_frame = nullptr;
    };

    void release_entry(WORKER_ENTRY* entry);
    cudaEvent_t* acquire_source_release_event();
    void defer_source_release(WORKER_ENTRY* entry, cudaEvent_t* event);
    void drain_pending_source_releases(bool synchronize_all);
    CropFrame* acquire_crop_frame();
    void recycle_crop_frame(CropFrame* crop_frame);
    void release_crop_frame_lease(CropFrame* crop_frame);
    void defer_crop_frame_recycle(CropFrame* crop_frame);
    void drain_pending_crop_frames(bool synchronize_all);
    size_t crop_mono_bytes() const;
    void ensure_source_stage_buffer(int width, int height);

    CameraParams* camera_params_ = nullptr;
    SafeQueue<WORKER_ENTRY*>& recycle_queue_;
    int crop_width_ = 0;
    int crop_height_ = 0;
    int pool_gpu_id_ = -1;
    cudaStream_t producer_stream_ = nullptr;
    unsigned char* d_source_stage_mono_ = nullptr;
    int source_stage_width_ = 0;
    int source_stage_height_ = 0;
    std::vector<cudaEvent_t> source_release_event_pool_;
    SafeQueue<cudaEvent_t*> free_source_release_events_;
    std::deque<PendingSourceRelease> pending_source_releases_;
    std::mutex pending_source_releases_mutex_;
    std::vector<CropFrame> crop_frame_pool_;
    SafeQueue<CropFrame*> free_crop_frames_;
    std::deque<PendingCropFrameRecycle> pending_crop_frame_recycles_;
    std::mutex pending_crop_frame_recycles_mutex_;
    bool crop_copy_timing_enabled_ = true;
    bool crop_copy_kernel_enabled_ = false;
    bool crop_source_stage_enabled_ = false;
    bool crop_early_owned_frame_enabled_ = false;
    int crop_frame_pool_size_ = 0;
    PoseWorker* pose_worker_ = nullptr;
    std::atomic<int> pending_source_release_count_{0};
    std::atomic<int> pending_crop_frame_recycle_count_{0};
    std::atomic<uint64_t> source_release_event_misses_{0};
    std::atomic<uint64_t> crop_frame_pool_misses_{0};
    std::atomic<uint64_t> frames_produced_{0};
    std::atomic<uint64_t> frames_recycled_{0};
    std::atomic<uint64_t> crop_frame_release_count_{0};
    std::atomic<uint64_t> pose_frames_offered_{0};
    std::atomic<uint64_t> pose_frames_accepted_{0};
    std::atomic<uint64_t> pose_frames_dropped_{0};
    std::atomic<uint64_t> preview_frames_offered_{0};
    std::atomic<uint64_t> preview_frames_accepted_{0};
    std::atomic<uint64_t> preview_frames_dropped_{0};
    std::atomic<uint64_t> recording_frames_offered_{0};
    std::atomic<uint64_t> recording_frames_accepted_{0};
    std::atomic<uint64_t> recording_frames_dropped_{0};
};

#endif // ORANGE_CROP_PRODUCER_H
