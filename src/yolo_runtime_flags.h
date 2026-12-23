// src/yolo_runtime_flags.h
//
// Single source of truth for the environment flags that shape the YOLO
// worker's hot path. YoloWorker reads these at start; recording snapshots
// write the resolved values so a run can be interpreted without knowing the
// launch environment. Keep defaults here and nowhere else.

#pragma once

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string>

namespace orange::yolo_flags {

// Returns `default_on` when the variable is unset or empty. Otherwise "0",
// "false", "off", and "no" (any case) mean off; anything else means on.
inline bool EnvFlag(const char* name, bool default_on)
{
    const char* env = std::getenv(name);
    if (!env || !*env) {
        return default_on;
    }
    std::string normalized(env);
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

// How YOLOv8::make_pipe creates the detector's CUDA stream.
struct DetectorStreamFlags {
    // ORANGE_YOLO_STREAM_PRIORITY: "high", "low" or an integer. Unset or not
    // recognised: "0", which is the least priority on NVIDIA devices.
    std::string priority = "0";
    bool nonblocking = false;
    // True when only the fused frame graph made the stream non-blocking.
    bool nonblocking_forced_by_fused_frame = false;
};

inline DetectorStreamFlags ResolveDetectorStream()
{
    // Only "0" means off here (not EnvFlag's "off" and "no").
    const auto set_and_not_zero = [](const char* name) {
        const char* env = std::getenv(name);
        return env && *env && std::strcmp(env, "0") != 0;
    };
    DetectorStreamFlags stream;
    if (const char* env = std::getenv("ORANGE_YOLO_STREAM_PRIORITY"); env && *env) {
        if (std::strcmp(env, "high") == 0 || std::strcmp(env, "low") == 0) {
            stream.priority = env;
        } else {
            char* end = nullptr;
            const long parsed = std::strtol(env, &end, 10);
            if (end != env && *end == '\0') {
                stream.priority = std::to_string(parsed);
            }
        }
    }
    stream.nonblocking = set_and_not_zero("ORANGE_YOLO_STREAM_NONBLOCKING");
    // The fused frame graph (step 3) is captured on this stream. A
    // legacy-blocking stream inherits an implicit dependency on any
    // other thread's null-stream work during capture, which invalidates
    // it (seen as TensorRT "previous error during capture"), so the
    // stream must be non-blocking on that path.
    // Read as the worker reads it, so "off" is off for both.
    if (!stream.nonblocking && EnvFlag("ORANGE_ANALYTICS_FUSED_FRAME", false)) {
        stream.nonblocking = true;
        stream.nonblocking_forced_by_fused_frame = true;
    }
    return stream;
}

// The CUDA priority for DetectorStreamFlags::priority, limited to the device's
// range (greatest is the most negative number, least is 0).
inline int DetectorStreamPriorityValue(const std::string& priority, int least, int greatest)
{
    if (priority == "high") {
        return greatest;
    }
    if (priority == "low") {
        return least;
    }
    const long value = std::strtol(priority.c_str(), nullptr, 10);
    return static_cast<int>(std::max<long>(greatest, std::min<long>(least, value)));
}

// Whether YoloWorker writes Cam*_yolo_perf.csv, and every how many frames.
struct PerfLogFlags {
    bool enabled = true;
    int sample_rate = 1;
};

inline PerfLogFlags ResolvePerfLog()
{
    PerfLogFlags perf;
    // Parsed as a number: "0" and any text that is not a number turn it off.
    if (const char* env = std::getenv("ORANGE_YOLO_PERF_LOG")) {
        perf.enabled = std::atoi(env) != 0;
    }
    if (const char* env = std::getenv("ORANGE_YOLO_PERF_SAMPLE")) {
        perf.sample_rate = std::max(1, std::atoi(env));
    }
    return perf;
}

// Two settings that decide whether the device path can run and that the GUI
// takes from the environment. orange_client has no switch for the pose device
// stage and takes the prewarm count from the spec, so it passes its own.
struct DevicePathSettings {
    bool pose_device_stage = true;     // ORANGE_POSE_DEVICE_STAGE
    int yolo_prewarm_iterations = 3;   // ORANGE_YOLO_PREWARM_ITERATIONS
};

inline DevicePathSettings GuiDevicePathSettings()
{
    DevicePathSettings settings;
    settings.pose_device_stage = EnvFlag("ORANGE_POSE_DEVICE_STAGE", true);
    if (const char* env = std::getenv("ORANGE_YOLO_PREWARM_ITERATIONS"); env && *env) {
        char* end = nullptr;
        const long parsed = std::strtol(env, &end, 10);
        if (end != env && *end == '\0') {
            settings.yolo_prewarm_iterations = static_cast<int>(std::max(0L, parsed));
        }
    }
    return settings;
}

// PoseWorker's mode: true for the TensorRT engine, false for the no-op stand-in.
inline bool PoseWorkerIsReal()
{
    if (const char* mode = std::getenv("ORANGE_POSE_MODE")) {
        return std::strcmp(mode, "real") == 0;
    }
    const char* engine_path = std::getenv("ORANGE_POSE_ENGINE_PATH");
    return engine_path && *engine_path;
}

// Synthetic boxes replace the detections on the CPU (headless plumbing tests).
inline bool SyntheticDetectionsEnabled()
{
    const char* env = std::getenv("ORANGE_HEADLESS_POSE_SYNTHETIC_RUNTIME_DETECTIONS");
    return env && *env && std::strcmp(env, "0") != 0;
}

// Whether to ask a camera's pose worker for its device stage, which cuts the
// pose crop from the device ROI. Without the stage there is no device crop
// and no fused graph.
struct DeviceStageRequest {
    bool crop_requested = false;  // ORANGE_ANALYTICS_DEVICE_CROP, stage allowed
    bool roi_requested = false;   // ORANGE_ANALYTICS_DEVICE_ROI, which it needs
    bool enabled() const { return crop_requested && roi_requested; }
};

inline DeviceStageRequest ResolveDeviceStage(const DevicePathSettings& settings)
{
    DeviceStageRequest request;
    request.crop_requested =
        EnvFlag("ORANGE_ANALYTICS_DEVICE_CROP", false) && settings.pose_device_stage;
    request.roi_requested = EnvFlag("ORANGE_ANALYTICS_DEVICE_ROI", false);
    return request;
}

// The rules below are applied by the workers per frame or per camera and by
// Resolve() to the settings.

// Whether the device ROI runs outside the fused graph (the graph contains it).
inline bool DeviceRoiRuns(bool requested, bool skip_cpu_results)
{
    return requested && !skip_cpu_results;
}

// Whether frames take the fused graph once the graphs are captured.
inline bool FusedFrameRuns(bool captured, bool skip_cpu_results, bool synthetic_detections)
{
    return captured && !skip_cpu_results && !synthetic_detections;
}

// A fused frame always waits on its detect-done event.
inline bool WaitsOnEvent(bool sync_event_requested, bool fused_frame)
{
    return sync_event_requested || fused_frame;
}

// ORANGE_ANALYTICS_EARLY_OWNED_FRAME=0 is ignored while the recorder needs an
// owned source.
inline bool OwnedCopyRequested(bool early_owned_frame, bool recorder_needs_owned_source)
{
    return early_owned_frame || recorder_needs_owned_source;
}

// The detect path as the process-wide settings decide it: a path counts as on
// only when everything it needs is on too. What differs per camera or fails at
// run time (pose not selected, a graph capture that failed) is not known here;
// camera_detect_path.h states it.
struct ResolvedFlags {
    // ORANGE_YOLO_SYNC_EVENT: wait for inference with cudaEventSynchronize
    // instead of polling cudaStreamQuery with usleep(100). Default on since
    // 2026-09-03 (about 80 us per frame, verified in the three-camera A/B).
    // Fused frames always wait on an event.
    bool sync_event = true;
    // ORANGE_YOLO_DETACH_INPUT: record an input-ready event after preprocess so
    // the source frame can be released before inference finishes.
    bool detach_input = true;
    // ORANGE_YOLO_READY_EVENT_FASTPATH: skip cudaStreamWaitEvent when the
    // ingress event has already completed.
    bool ready_event_fast_path = true;
    // ORANGE_INLINE_CROP_PRODUCER: run the crop producer on the YOLO thread.
    bool inline_crop_producer = false;
    // ORANGE_YOLO_SKIP_CPU_RESULTS: diagnostic; drop postprocess/IPC/tracking.
    bool skip_cpu_results = false;
    // ORANGE_ANALYTICS_DEVICE_ROI: select the crop origin on the device from
    // the EfficientNMS outputs (src/detect_roi.h) right after the detect
    // graph, and compare it against the CPU crop origin on every frame
    // (device_roi_valid / device_roi_match perf columns). Default off.
    bool device_roi = false;
    // The pose device stage is asked for and the pose worker is real. Not in
    // runtime_flags; detect_path (camera_detect_path.h) states it per camera.
    bool pose_device_stage = false;
    // ORANGE_ANALYTICS_DEVICE_CROP: with device_roi, cut the pose crop from
    // the device ROI and queue pose right behind the detect graph on the
    // YOLO thread (no crop-thread hop; step 1 of the fused-graph plan).
    // The crop producer keeps feeding the recorder and preview. Default off.
    bool device_crop = false;
    // ORANGE_ANALYTICS_EARLY_OWNED_FRAME: the YOLO worker makes the owned pool
    // copy (late_owned_copy.h). Default on.
    bool late_owned_copy = true;
    // ORANGE_ANALYTICS_COPY_AFTER_POSE: with the device crop path, queue the
    // late owned pool copy (lever 2d) on the pose stream right behind the
    // pose graph instead of on the acquisition stream at detect done, so the
    // 20 MB copy does not overlap the pose graph on the die (step 4) and no
    // cross-stream wait is needed. The recorder and display see the owned
    // frame about one pose later. Default on; off restores the copy at
    // detect done for an A/B. In the fused graph the copy always follows pose;
    // without the device crop path it never does.
    bool copy_after_pose = true;
    // ORANGE_ANALYTICS_FUSED_FRAME: with the device crop path, capture one
    // CUDA graph per pose slot covering preprocess, detect, ROI, crop, pose,
    // the output copies and the pool copy (step 3). Default off.
    bool fused_frame = false;
    // ORANGE_ANALYTICS_COPY_STREAM: with the fused frame graph, leave the pool
    // copy out of the captured graph and issue it on the pose worker's device
    // stage stream after the graph's end node. The next frame's graph on the
    // analytics stream then never waits for the copy, which runs slow while
    // the die's encoder reads the pool (the recorder-on tail, 2026-09-18).
    bool copy_stream = false;
    // The detector's stream, from ResolveDetectorStream().
    std::string stream_priority = "0";
    bool stream_nonblocking = false;
    // ORANGE_YOLO_GPU_TIMING: record CUDA events around the ingress wait,
    // preprocess, and the TensorRT graph on the YOLO stream, and around the
    // early-owned copy on the acquisition stream, and report the elapsed
    // GPU times per frame (pre_ms, gap_ms, infer_ms, early_copy_ms). Default
    // on since 2026-09-04 (lever 2d, measured first): the elapsed reads
    // happen after the completion wait the worker already does, so the cost
    // is six event records per frame.
    bool gpu_timing = true;
    // ORANGE_YOLO_PERF_LOG / ORANGE_YOLO_PERF_SAMPLE, from ResolvePerfLog().
    bool perf_log = true;
    int perf_sample = 1;
};

inline ResolvedFlags Resolve(bool recorder_needs_owned_source, const DevicePathSettings& settings)
{
    ResolvedFlags flags;
    flags.detach_input = EnvFlag("ORANGE_YOLO_DETACH_INPUT", true);
    flags.ready_event_fast_path = EnvFlag("ORANGE_YOLO_READY_EVENT_FASTPATH", true);
    flags.inline_crop_producer = EnvFlag("ORANGE_INLINE_CROP_PRODUCER", false);
    flags.skip_cpu_results = EnvFlag("ORANGE_YOLO_SKIP_CPU_RESULTS", false);
    const DeviceStageRequest stage = ResolveDeviceStage(settings);
    flags.pose_device_stage = stage.enabled() && PoseWorkerIsReal();
    const bool synthetic = SyntheticDetectionsEnabled();
    // The fused graph needs the stage and so the ROI flag: this covers it too.
    flags.device_roi = DeviceRoiRuns(stage.roi_requested, flags.skip_cpu_results);
    flags.device_crop = flags.pose_device_stage && flags.device_roi && !synthetic;
    // YoloWorker::Warmup captures the graphs; with no iterations it does nothing.
    flags.fused_frame = FusedFrameRuns(
        EnvFlag("ORANGE_ANALYTICS_FUSED_FRAME", false) && flags.pose_device_stage &&
            settings.yolo_prewarm_iterations > 0,
        flags.skip_cpu_results, synthetic);
    flags.sync_event = WaitsOnEvent(EnvFlag("ORANGE_YOLO_SYNC_EVENT", true), flags.fused_frame);
    flags.late_owned_copy = OwnedCopyRequested(
        EnvFlag("ORANGE_ANALYTICS_EARLY_OWNED_FRAME", true), recorder_needs_owned_source);
    flags.copy_after_pose = flags.late_owned_copy &&
        (flags.fused_frame ||
         (flags.device_crop && EnvFlag("ORANGE_ANALYTICS_COPY_AFTER_POSE", true)));
    flags.copy_stream = flags.late_owned_copy && flags.fused_frame &&
        EnvFlag("ORANGE_ANALYTICS_COPY_STREAM", false);
    const DetectorStreamFlags stream = ResolveDetectorStream();
    flags.stream_priority = stream.priority;
    flags.stream_nonblocking = stream.nonblocking;
    flags.gpu_timing = EnvFlag("ORANGE_YOLO_GPU_TIMING", true);
    const PerfLogFlags perf = ResolvePerfLog();
    flags.perf_log = perf.enabled;
    flags.perf_sample = perf.sample_rate;
    return flags;
}

// Short label written into every Cam*_yolo_perf.csv row.
inline const char* SyncModeLabel(bool sync_event)
{
    return sync_event ? "event" : "poll";
}

}  // namespace orange::yolo_flags
