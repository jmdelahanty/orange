#ifndef ORANGE_CROP_PRODUCER_WORKER_H
#define ORANGE_CROP_PRODUCER_WORKER_H

#include "bounded_object_pool.h"
#include "crop_pipeline_types.h"
#include "threadworker.h"
#include "video_capture.h"

#include <atomic>
#include <cstddef>
#include <mutex>
#include <memory>
#include <string>

class CropAndEncodeWorker;
class CropPreviewWorker;
class PoseWorker;

class CropProducerWorker : public CThreadWorker<WORKER_ENTRY> {
public:
    static constexpr size_t kDefaultEncodeJobPoolSize = 512;
    static constexpr size_t kDefaultPreviewJobPoolSize = 64;

    struct CropJobPoolCounters {
        size_t capacity = 0;
        size_t available = 0;
        size_t active = 0;
        size_t high_water = 0;
        uint64_t misses_total = 0;
        uint64_t invalid_returns_total = 0;
        uint64_t double_returns_total = 0;
    };

    struct RecordingCounters {
        uint64_t jobs_offered = 0;
        uint64_t jobs_enqueued = 0;
        uint64_t queue_full_drops = 0;
        uint64_t blank_jobs_offered = 0;
        uint64_t blank_jobs_enqueued = 0;
        uint64_t dropped_jobs_offered = 0;
        uint64_t dropped_jobs_enqueued = 0;
        CropJobPoolCounters encode_job_pool;
        CropJobPoolCounters preview_job_pool;
    };

    static constexpr int kDefaultCropSize = CameraCropPipelineConfig::kDefaultCropSizePx;
    static constexpr int kMinCropSize = CameraCropPipelineConfig::kMinCropSizePx;
    static constexpr int kMaxCropSize = CameraCropPipelineConfig::kMaxCropSizePx;

    static int SanitizeCropSize(int requested_size_px);

    CropProducerWorker(
        const char* name,
        CameraParams* camera_params,
        SafeQueue<WORKER_ENTRY*>& recycle_queue,
        CameraControl* camera_control,
        int crop_size_px);
    // Arena-groups harness: a fixed rectangle cut from every frame.
    CropProducerWorker(
        const char* name,
        CameraParams* camera_params,
        SafeQueue<WORKER_ENTRY*>& recycle_queue,
        CameraControl* camera_control,
        const CameraCropPipelineConfig::FixedRegion& region);
    ~CropProducerWorker() override;
    bool fixed_region() const { return fixed_region_; }

    void SetCropAndEncodeWorker(CropAndEncodeWorker* crop_worker);
    void SetCropPreviewWorker(CropPreviewWorker* crop_preview_worker);
    // crop_fanout=false keeps the pose worker for flush ticks but stops
    // offering it crops (the device crop path feeds it from the YOLO thread).
    void SetPoseWorker(PoseWorker* pose_worker, bool crop_fanout = true);
    CropProducer* GetCropProducer() const { return crop_producer_.get(); }
    int crop_width() const { return crop_width_; }
    int crop_height() const { return crop_height_; }
    void RotateRecordingFolder(const std::string& recording_folder);
    void CloseRecording();
    void ResetRecordingCounters();
    RecordingCounters GetRecordingCounters() const;
    CropEncodeJob* BorrowCropEncodeJob();
    void ReturnCropEncodeJob(CropEncodeJob* job);
    CropPreviewJob* BorrowCropPreviewJob();
    void ReturnCropPreviewJob(CropPreviewJob* job);
    bool ProcessEntryInline(WORKER_ENTRY* entry);

protected:
    bool WorkerFunction(WORKER_ENTRY* entry) override;
    void OnFlushTick() override;  // drain poll + downstream cascade forwarding

private:
    bool ProcessEntryImpl(WORKER_ENTRY*& entry, bool release_source_entry);
    bool ForwardRecordingDrainIfReady();
    void log_job_pool_miss(const char* pool_name, uint64_t misses_total) const;

    struct CropEncodeJobReset {
        void operator()(CropEncodeJob& job) const { job.ResetForReuse(); }
    };
    struct CropPreviewJobReset {
        void operator()(CropPreviewJob& job) const { job.ResetForReuse(); }
    };
    using CropEncodeJobPool = BoundedObjectPool<CropEncodeJob, CropEncodeJobReset>;
    using CropPreviewJobPool = BoundedObjectPool<CropPreviewJob, CropPreviewJobReset>;
    static CropJobPoolCounters ToCropJobPoolCounters(const CropEncodeJobPool::Stats& stats);
    static CropJobPoolCounters ToCropJobPoolCounters(const CropPreviewJobPool::Stats& stats);

    CameraParams* camera_params_ = nullptr;
    SafeQueue<WORKER_ENTRY*>& recycle_queue_;
    CameraControl* camera_control_ = nullptr;
    int crop_width_ = kDefaultCropSize;
    int crop_height_ = kDefaultCropSize;
    bool fixed_region_ = false;
    int fixed_x_ = 0;
    int fixed_y_ = 0;
    std::unique_ptr<CropProducer> crop_producer_;
    CropAndEncodeWorker* crop_worker_ = nullptr;
    CropPreviewWorker* crop_preview_worker_ = nullptr;
    PoseWorker* pose_worker_ = nullptr;
    bool pose_enabled_ = false;
    uint64_t jobs_offered_ = 0;
    uint64_t jobs_enqueued_ = 0;
    uint64_t queue_full_drops_ = 0;
    uint64_t blank_jobs_offered_ = 0;
    uint64_t blank_jobs_enqueued_ = 0;
    uint64_t dropped_jobs_offered_ = 0;
    uint64_t dropped_jobs_enqueued_ = 0;
    std::atomic<uint64_t> run_jobs_offered_{0};
    std::atomic<uint64_t> run_jobs_enqueued_{0};
    std::atomic<uint64_t> run_queue_full_drops_{0};
    std::atomic<uint64_t> run_blank_jobs_offered_{0};
    std::atomic<uint64_t> run_blank_jobs_enqueued_{0};
    std::atomic<uint64_t> run_dropped_jobs_offered_{0};
    std::atomic<uint64_t> run_dropped_jobs_enqueued_{0};
    std::string current_recording_folder_;
    bool recording_drain_forwarded_ = false;
    std::mutex process_mutex_;
    CropEncodeJobPool encode_job_pool_;
    CropPreviewJobPool preview_job_pool_;
};

#endif  // ORANGE_CROP_PRODUCER_WORKER_H
