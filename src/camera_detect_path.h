// src/camera_detect_path.h
//
// session.yolo_worker.detect_path of the recording snapshots: what each
// camera's detect path runs. runtime_flags beside it is one block for the whole
// recording and follows from the settings; a camera whose pose device stage or
// fused graph capture failed at stream start falls back on its own, and only
// its workers know. YoloWorker::DetectPathState reads them.

#pragma once

#include "json.hpp"
#include "yolo_runtime_flags.h"

#include <string>

namespace orange::yolo_flags {

struct CameraDetectPathState {
    std::string camera;                // key, as in affinity.per_camera
    bool detector = false;             // a YOLO worker gets this camera's frames
    bool pose_worker = false;
    bool color = false;
    bool pose_device_stage = false;    // PoseWorker::device_stage_enabled()
    bool device_crop = false;          // the YOLO worker cuts the pose crop on the device
    bool fused_frame = false;          // graphs captured and used
    bool fused_capture_failed = false;
    // What acquisition decides the owned copy from.
    bool early_owned_frame = true;     // ORANGE_ANALYTICS_EARLY_OWNED_FRAME
    bool recorder_needs_owned_source = false;  // this camera's full-frame recorder
    bool gpu_direct = false;
    bool force_ring_copy = false;      // acquisition_buffer_mode
};

// One camera's entry. off_reasons has one word for every path that is off:
//   off_for_recording        off for every camera, see runtime_flags
//   no_detector              no YOLO worker, or YOLO not selected
//   no_pose_worker           pose not selected for the camera
//   color_camera             the pose device stage is mono only
//   device_stage_refused     PoseWorker::EnableDeviceStage failed
//   no_device_roi            the worker does not run the device ROI
//   graph_capture_failed     YoloWorker::CaptureFusedGraphs failed
//   graph_not_captured       YoloWorker::Warmup ended before the capture
//   no_gpu_direct            frames do not arrive on the GPU
//   force_ring_copy          acquisition makes its own copy instead
//   no_full_frame_recording  early owned frame off, no recorder that needs it
inline nlohmann::json CameraDetectPathJson(const CameraDetectPathState& state,
                                           const ResolvedFlags& recording)
{
    const char* stage_reason = !state.pose_worker ? "no_pose_worker"
        : state.color                             ? "color_camera"
                                                  : "device_stage_refused";
    const bool owned_copy_requested =
        OwnedCopyRequested(state.early_owned_frame, state.recorder_needs_owned_source);
    // The condition of acquire_frames.cpp for a frame YOLO gets.
    const bool late_owned_copy = state.detector && owned_copy_requested &&
        state.gpu_direct && !state.force_ring_copy;
    const bool device_crop = state.detector && state.device_crop;
    const bool fused_frame = state.detector && state.fused_frame;

    nlohmann::json reasons = nlohmann::json::object();
    if (!state.pose_device_stage) {
        reasons["pose_device_stage"] =
            !recording.pose_device_stage ? "off_for_recording" : stage_reason;
    }
    if (!device_crop) {
        reasons["device_crop"] = !recording.device_crop ? "off_for_recording"
            : !state.detector                           ? "no_detector"
            : !state.pose_device_stage                  ? stage_reason
                                                        : "no_device_roi";
    }
    if (!fused_frame) {
        reasons["fused_frame"] = !recording.fused_frame ? "off_for_recording"
            : !state.detector                           ? "no_detector"
            : !state.pose_device_stage                  ? stage_reason
            : state.fused_capture_failed                ? "graph_capture_failed"
                                                        : "graph_not_captured";
    }
    if (!late_owned_copy) {
        reasons["late_owned_copy"] = !recording.late_owned_copy ? "off_for_recording"
            : !state.detector                                   ? "no_detector"
            : !state.gpu_direct                                 ? "no_gpu_direct"
            : state.force_ring_copy                             ? "force_ring_copy"
                                                                : "no_full_frame_recording";
    }
    return {
        {"detector", state.detector},
        {"pose_device_stage", state.pose_device_stage},
        {"device_crop", device_crop},
        {"fused_frame", fused_frame},
        {"late_owned_copy", late_owned_copy},
        {"off_reasons", reasons}
    };
}

}  // namespace orange::yolo_flags
