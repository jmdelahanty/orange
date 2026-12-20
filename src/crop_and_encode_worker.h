#ifndef CROP_AND_ENCODE_WORKER_H
#define CROP_AND_ENCODE_WORKER_H

#include <string>
#include "crop_pipeline_types.h"
#include "threadworker.h"
#include "video_capture.h"
#include "recording_writer_types.h"
#include "FFmpegWriter.h"
#include "NvEncoder/NvEncoderCuda.h"
#include "image_processing.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <memory>
#include <vector>

class CropProducer;
class CropProducerWorker;
class CropPreviewWorker;

class CropAndEncodeWorker : public CThreadWorker<CropEncodeJob> {
public:
    static constexpr int kDefaultCropSize = CameraCropPipelineConfig::kDefaultCropSizePx;
    static constexpr int kMinCropSize = CameraCropPipelineConfig::kMinCropSizePx;
    static constexpr int kMaxCropSize = CameraCropPipelineConfig::kMaxCropSizePx;

    static int SanitizeCropSize(int requested_size_px);

    CropAndEncodeWorker(
        const char* name,
        CameraParams *camera_params,
        const std::string& folder_name,
        SafeQueue<WORKER_ENTRY*>& recycle_queue,
        unsigned char* display_buffer_pbo,
        CameraControl* camera_control,
        int crop_size_px
    );
    // Arena-groups harness: one fixed region, its own external stream
    // "<serial><region.suffix>". External IPC sink only.
    CropAndEncodeWorker(
        const char* name,
        CameraParams *camera_params,
        const std::string& folder_name,
        SafeQueue<WORKER_ENTRY*>& recycle_queue,
        CameraControl* camera_control,
        const CameraCropPipelineConfig::FixedRegion& region
    );
    ~CropAndEncodeWorker() override;
    const std::string& stream_suffix() const { return stream_suffix_; }

    void flush_and_close();
    void finalize_recording();
    void SetMaxQueueSize(int size);
    bool TryEnqueueJob(CropEncodeJob* job);
    void SetCropProducer(CropProducer* crop_producer);  // also hands the crop pool to the external client
    // Preparation handshake state for the GUI readiness gate.
    bool crop_recorder_expected() const;
    bool crop_recorder_prepared() const;
    std::string crop_recorder_prepare_state() const;
    bool PostReadinessTick();  // EnqueueFlushTick + counter (GUI readiness gate)
    std::atomic<uint64_t> gate_ticks_posted_{0};
    uint64_t flush_ticks_ = 0;  // OnFlushTick calls (diagnostic)
    std::atomic<int> worker_stage_{0};        // 0 idle, 1 job, 2 stream sync, 3 finalize, 4 flush/close, 5 tick
    std::atomic<uint64_t> last_tick_ns_{0};
    std::atomic<uint64_t> last_job_ns_{0};
    void SetCropProducerWorker(CropProducerWorker* crop_producer_worker) { crop_producer_worker_ = crop_producer_worker; }
    void SetCropPreviewWorker(CropPreviewWorker* crop_preview_worker) { crop_preview_worker_ = crop_preview_worker; }
    void RotateRecordingFolder(const std::string& recording_folder);
    int crop_width() const { return crop_width_; }
    const std::string& camera_serial() const { return camera_params_->camera_serial; }
    // Run accounting for the headless crop check (read after StopThread()).
    uint64_t jobs_enqueued_total() const { return jobs_enqueued_.load(std::memory_order_relaxed); }
    uint64_t queue_full_drops_total() const { return queue_full_drops_.load(std::memory_order_relaxed); }
    uint64_t encoded_frames_total() const { return encoded_frames_; }
    uint64_t dropped_frames_total() const { return dropped_frames_; }
    int crop_height() const { return crop_height_; }

protected:
    bool WorkerFunction(CropEncodeJob* f) override;
    void OnFlushTick() override;  // drain notify + finalize crop recording

private:
    class ExternalCropIpcClient;

    bool drain_ready();
    bool ensure_recording_started(const std::string& recording_folder);
    bool external_crop_recording_enabled() const;
    bool submit_external_crop_frame(const CropFrameSnapshot& frame,
                                    unsigned char* d_crop_mono,
                                    CropEncodePerfSample* perf);
    void push_encoded_packets(std::vector<std::vector<uint8_t>>& packets,
                              const std::vector<uint64_t>& output_timestamps,
                              uint64_t fallback_zero_based_frame);
    void write_metadata_row(const CropFrameSnapshot& frame);
    void write_perf_row(const CropFrameSnapshot& frame, const CropEncodePerfSample& sample);
    void write_sidecar_summary();
    void reset_recording_counters();
    void release_job(CropEncodeJob* job);

    uint64_t last_frame_id_used_ = 0;
    CameraParams* camera_params_;
    std::string base_folder_name_; // Renamed from folder_name_
    CropAndEncodeWorker(
        const char* name,
        CameraParams *camera_params,
        const std::string& folder_name,
        SafeQueue<WORKER_ENTRY*>& recycle_queue,
        unsigned char* display_buffer_pbo,
        CameraControl* camera_control,
        int crop_width,
        int crop_height,
        const CameraCropPipelineConfig::FixedRegion* region);
    int crop_width_ = kDefaultCropSize;
    int crop_height_ = kDefaultCropSize;
    std::string stream_suffix_ = "_crop";
    Writer writer_;
    NvEncoderCuda* encoder_ = nullptr;
    std::unique_ptr<ExternalCropIpcClient> external_crop_ipc_;
    unsigned char* d_cropped_bgr_ = nullptr;
    unsigned char* d_yuv_buffer_ = nullptr;
    unsigned char* d_blank_frame_ = nullptr;
    int encoder_pitch_ = 0;
    cudaStream_t m_stream = nullptr;
    std::string crop_perf_file_;
    std::ofstream crop_perf_;
    CropProducer* crop_producer_ = nullptr;
    std::chrono::steady_clock::time_point last_crop_connect_attempt_{};
    CropProducerWorker* crop_producer_worker_ = nullptr;
    CropPreviewWorker* crop_preview_worker_ = nullptr;
    std::string crop_sidecar_perf_file_;
    std::string current_sidecar_recording_folder_;
    // Session folder claimed on CameraControl when this recording started
    // (mirrors EncoderHwWorker::active_recording_session_folder_): the
    // finalize path may clear CameraControl::recording_folder only when it
    // still matches this capture and preservation was not requested.
    std::string active_recording_session_folder_;
    int max_queue_size_ = 40;
    std::atomic<uint64_t> jobs_enqueued_{0};
    std::atomic<uint64_t> queue_full_drops_{0};
    std::atomic<int> queue_high_water_{0};
    uint64_t run_jobs_enqueued_ = 0;
    uint64_t run_queue_full_drops_ = 0;
    int run_queue_high_water_ = 0;
    int frame_counter_ = 0;
    SafeQueue<WORKER_ENTRY*>& m_recycle_queue;
    Debayer debayer_gpu_;
    CameraControl* camera_control_;
    bool is_recording_ = false;
    bool encoder_flushed_ = false;
    std::string crop_recording_sink_mode_ = "in_process";
    uint64_t encoded_frames_ = 0;
    uint64_t blank_frames_encoded_ = 0;
    uint64_t dropped_frames_ = 0;
    uint64_t crop_metadata_row_index_ = 0;
};

#endif // CROP_AND_ENCODE_WORKER_H
