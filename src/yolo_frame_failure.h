// src/yolo_frame_failure.h
//
// What the YOLO worker does with a frame whose detection threw (a CUDA call
// that failed, an allocation). The frame then takes the ordinary result path
// as a failed frame: these are its log row and live-state values, and the
// release of what the frame held. No CUDA here, so it is tested without a GPU
// (tools/yolo_frame_failure_tests.cpp).
#pragma once

#include <atomic>
#include <exception>

#include "shaman_v2.h"

namespace orange::yolo_frame_failure {

inline constexpr const char* kRowStatus = "failed";
inline constexpr const char* kRowError = "processing_failed";
inline constexpr shaman_v2::DetectionStatus kLiveStatus = shaman_v2::DetectionStatus::kFailed;
inline constexpr shaman_v2::DetectionResultReason kLiveReason =
    shaman_v2::DetectionResultReason::kProcessingFailed;

// Release what the frame still holds. `synchronize` ends the GPU work already
// queued for it, so the pose slot and the camera buffer are no longer in use.
// `held_pose_slot` is the fused slot the pose thread has not taken (-1: none);
// it is freed and set to -1. `late_copy` issues the owned copy the recorder and
// the display wait for. It can fail for the same reason the frame did: the
// return value is then false and nothing is thrown, so the caller still ends
// the frame and returns its pool entry. Calling this twice is harmless.
template <typename Entry, typename Synchronize, typename ReleasePoseSlot, typename LateCopy>
bool release_frame_resources(Entry& entry, int& held_pose_slot, Synchronize&& synchronize,
                             ReleasePoseSlot&& release_pose_slot, LateCopy&& late_copy)
{
    synchronize();
    if (held_pose_slot >= 0) {
        release_pose_slot(held_pose_slot);
        held_pose_slot = -1;
    }
    if (entry.yolo_input_detach_requested) {
        entry.yolo_input_ready_event_recorded.store(true, std::memory_order_release);
    }
    if (entry.yolo_completion_event) {
        entry.yolo_completion_event_recorded.store(true, std::memory_order_release);
    }
    try {
        late_copy();
    } catch (const std::exception&) {
        return false;
    }
    return true;
}

// For a frame that never reached the result path: publish "no detections" so
// the display and the recorder stop waiting. A published result is left alone.
template <typename Entry>
void publish_no_detections_if_pending(Entry& entry)
{
    if (entry.detections_ready.load(std::memory_order_acquire)) {
        return;
    }
    entry.detections.clear();
    entry.has_detections = false;
    entry.detections_ready.store(true, std::memory_order_release);
}

}  // namespace orange::yolo_frame_failure
