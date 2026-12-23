// src/crop_kept_region.h
//
// Which pixels of a moving-crop frame stay camera data when everything else is
// replaced by one grey level before the encoder ("grey outside the box",
// problem-tree node sw-5mpc). Rule version 1:
//
//   no crop            nothing is kept and nothing is filled (the blank picture
//                      Orange writes without a detection stays as it is);
//   trusted box        detection box + margin, rounded outward to whole pixels,
//                      optionally snapped outward to a grid counted from the
//                      crop's top-left corner, clipped to the crop;
//   box not trusted    (none, low confidence, jumped) the whole crop, or the
//                      last trusted box at the same place in the full frame for
//                      at most hold_max_frames frames, as declared per cause;
//   box unusable       (numbers not usable, or wholly outside its crop) the
//                      whole crop.
//
// decide() is the whole rule: a pure function, no I/O, no CUDA. It takes the
// previous state and returns the next one, so a caller can commit the state
// only once the frame was really submitted. Used by the recorder's offline
// re-encode (tools/external_recorder_ipc_probe.cpp); the live crop path does
// not use it yet. Names and declaration of the outputs: crop_kept_region_record.h.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace orange::crop_kept_region {

inline constexpr int kRuleVersion = 1;

enum class Policy : uint32_t { kWholeCrop = 0, kHoldPrevious = 1 };

enum class Reason : uint32_t {
    kBoxMargin = 0,
    kNoCrop,
    kWholeCropNoDetection,
    kWholeCropLowConfidence,
    kWholeCropJump,
    kWholeCropInvalidDetection,
    kWholeCropBoxOutsideCrop,
    kHeldNoDetection,
    kHeldLowConfidence,
    kHeldJump,
};

// The declared parameters. Integers in pixels, so box + margin has one
// floating-point addition and rounds the same with and without -ffast-math.
struct Params {
    int margin_px = 16;
    int snap_px = 0;              // 0 = no grid
    double min_confidence = 0.5;  // 0 = no confidence check
    int max_jump_px = 50;         // box centre against the last trusted box; 0 = no check
    Policy on_no_detection = Policy::kWholeCrop;
    Policy on_low_confidence = Policy::kWholeCrop;
    Policy on_jump = Policy::kWholeCrop;
    int hold_max_frames = 0;
};

struct Rect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

inline bool operator==(const Rect& a, const Rect& b)
{
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

struct FrameInput {
    uint64_t recording_frame_id = 0;
    bool crop_valid = false;
    Rect crop;                    // full-frame pixels
    bool has_detection = false;
    double detection_x = 0.0;     // full-frame pixels, top-left + size; the box
    double detection_y = 0.0;     // covers [x, x + w), pixel i covers [i, i + 1)
    double detection_w = 0.0;
    double detection_h = 0.0;
    double detection_confidence = 0.0;
};

struct State {
    bool has_box = false;
    double centre_x = 0.0;        // jump reference: last box that passed the
    double centre_y = 0.0;        // confidence check, jumped or not
    bool has_region = false;
    Rect region;                  // last trusted box + margin, full-frame pixels,
                                  // before snapping and clipping
    uint64_t region_recording_frame_id = 0;
    uint64_t frames_since_region = 0;  // decide() calls, blank frames included
};

struct Result {
    Rect kept;                    // crop pixels; empty for kNoCrop
    Reason reason = Reason::kNoCrop;
    uint64_t source_recording_frame_id = 0;  // frame whose box gave `kept`; 0 = none
    State next;
};

inline const char* reason_name(Reason reason)
{
    switch (reason) {
    case Reason::kBoxMargin: return "box_margin";
    case Reason::kNoCrop: return "no_crop";
    case Reason::kWholeCropNoDetection: return "whole_crop_no_detection";
    case Reason::kWholeCropLowConfidence: return "whole_crop_low_confidence";
    case Reason::kWholeCropJump: return "whole_crop_jump";
    case Reason::kWholeCropInvalidDetection: return "whole_crop_invalid_detection";
    case Reason::kWholeCropBoxOutsideCrop: return "whole_crop_box_outside_crop";
    case Reason::kHeldNoDetection: return "held_no_detection";
    case Reason::kHeldLowConfidence: return "held_low_confidence";
    case Reason::kHeldJump: return "held_jump";
    }
    return "unknown";
}

inline const char* policy_name(Policy policy)
{
    return policy == Policy::kHoldPrevious ? "hold_previous" : "whole_crop";
}

inline bool parse_policy(const std::string& text, Policy* out)
{
    if (text == "whole_crop") {
        *out = Policy::kWholeCrop;
    } else if (text == "hold_previous") {
        *out = Policy::kHoldPrevious;
    } else {
        return false;
    }
    return true;
}

// Finite and small enough for an int. Tested on the bits: the host build uses
// -ffast-math, under which std::isfinite may be folded to true.
inline bool usable_number(double value)
{
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    // Biased exponent below 1023 + 24: |value| < 2^24, which excludes inf and NaN.
    return ((bits >> 52) & 0x7FFu) < 1023u + 24u;
}

inline bool validate(const Params& p, std::string* error)
{
    const char* problem = nullptr;
    if (p.margin_px < 0 || p.margin_px > 4096) {
        problem = "margin_px must be 0..4096";
    } else if (p.snap_px < 0 || p.snap_px > 4096) {
        problem = "snap_px must be 0..4096";
    } else if (!usable_number(p.min_confidence) || p.min_confidence < 0.0 || p.min_confidence > 1.0) {
        problem = "min_confidence must be 0..1";
    } else if (p.max_jump_px < 0 || p.max_jump_px > 65536) {
        problem = "max_jump_px must be 0..65536";
    } else if (p.hold_max_frames < 0) {
        problem = "hold_max_frames must not be negative";
    } else {
        const bool holds = p.on_no_detection == Policy::kHoldPrevious ||
                           p.on_low_confidence == Policy::kHoldPrevious ||
                           p.on_jump == Policy::kHoldPrevious;
        if (holds != (p.hold_max_frames > 0)) {
            problem = "hold_max_frames must be > 0 exactly when a policy is hold_previous";
        }
    }
    if (problem && error) {
        *error = problem;
    }
    return problem == nullptr;
}

namespace detail {

inline int snap_down(int value, int grid)
{
    const int rest = value % grid;
    return value - (rest < 0 ? rest + grid : rest);
}

// A full-frame region in the crop's pixels, snapped and clipped. False when no
// pixel of it lies in the crop.
inline bool place(const Rect& region, const Rect& crop, int snap_px, Rect* out)
{
    int x0 = region.x - crop.x;
    int y0 = region.y - crop.y;
    int x1 = x0 + region.w;
    int y1 = y0 + region.h;
    if (x1 <= 0 || y1 <= 0 || x0 >= crop.w || y0 >= crop.h) {
        return false;
    }
    if (snap_px > 1) {
        x0 = snap_down(x0, snap_px);
        y0 = snap_down(y0, snap_px);
        x1 = snap_down(x1 + snap_px - 1, snap_px);
        y1 = snap_down(y1 + snap_px - 1, snap_px);
    }
    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);
    x1 = std::min(x1, crop.w);
    y1 = std::min(y1, crop.h);
    *out = Rect{x0, y0, x1 - x0, y1 - y0};
    return true;
}

}  // namespace detail

inline Result decide(const Params& p, const FrameInput& in, const State& previous)
{
    Result r;
    r.next = previous;
    if (r.next.has_region) {
        ++r.next.frames_since_region;
    }
    if (!in.crop_valid || in.crop.w <= 0 || in.crop.h <= 0) {
        return r;
    }

    const auto whole_crop = [&](Reason reason) {
        r.kept = Rect{0, 0, in.crop.w, in.crop.h};
        r.reason = reason;
        return r;
    };
    const auto doubtful = [&](Policy policy, Reason held, Reason whole) {
        if (policy == Policy::kHoldPrevious && previous.has_region &&
            r.next.frames_since_region <= static_cast<uint64_t>(std::max(0, p.hold_max_frames)) &&
            detail::place(previous.region, in.crop, p.snap_px, &r.kept)) {
            r.reason = held;
            r.source_recording_frame_id = previous.region_recording_frame_id;
            return r;
        }
        return whole_crop(whole);
    };

    if (!in.has_detection) {
        return doubtful(p.on_no_detection, Reason::kHeldNoDetection, Reason::kWholeCropNoDetection);
    }
    if (!usable_number(in.detection_x) || !usable_number(in.detection_y) ||
        !usable_number(in.detection_w) || !usable_number(in.detection_h) ||
        in.detection_w <= 0.0 || in.detection_h <= 0.0) {
        return whole_crop(Reason::kWholeCropInvalidDetection);
    }
    if (p.min_confidence > 0.0 &&
        (!usable_number(in.detection_confidence) || in.detection_confidence < p.min_confidence)) {
        return doubtful(p.on_low_confidence, Reason::kHeldLowConfidence, Reason::kWholeCropLowConfidence);
    }

    // Outward: every pixel the box touches is inside, then the margin.
    const int x0 = static_cast<int>(std::floor(in.detection_x));
    const int y0 = static_cast<int>(std::floor(in.detection_y));
    const int x1 = static_cast<int>(std::ceil(in.detection_x + in.detection_w));
    const int y1 = static_cast<int>(std::ceil(in.detection_y + in.detection_h));
    if (x1 <= in.crop.x || y1 <= in.crop.y || x0 >= in.crop.x + in.crop.w || y0 >= in.crop.y + in.crop.h) {
        return whole_crop(Reason::kWholeCropBoxOutsideCrop);
    }

    const double centre_x = in.detection_x + in.detection_w * 0.5;
    const double centre_y = in.detection_y + in.detection_h * 0.5;
    const double dx = centre_x - previous.centre_x;
    const double dy = centre_y - previous.centre_y;
    const double limit = static_cast<double>(p.max_jump_px);
    const bool jumped = p.max_jump_px > 0 && previous.has_box && dx * dx + dy * dy > limit * limit;
    r.next.has_box = true;
    r.next.centre_x = centre_x;
    r.next.centre_y = centre_y;
    if (jumped) {
        return doubtful(p.on_jump, Reason::kHeldJump, Reason::kWholeCropJump);
    }

    const Rect region{x0 - p.margin_px, y0 - p.margin_px,
                      x1 - x0 + 2 * p.margin_px, y1 - y0 + 2 * p.margin_px};
    detail::place(region, in.crop, p.snap_px, &r.kept);
    r.reason = Reason::kBoxMargin;
    r.source_recording_frame_id = in.recording_frame_id;
    r.next.has_region = true;
    r.next.region = region;
    r.next.region_recording_frame_id = in.recording_frame_id;
    r.next.frames_since_region = 0;
    return r;
}

// Sets every luma pixel outside `kept` to `luma`, in host memory. The caller
// does not call it for kNoCrop (the blank picture is not filled).
inline void fill_outside(uint8_t* pixels, std::size_t pitch, int width, int height,
                         const Rect& kept, uint8_t luma)
{
    for (int y = 0; y < height; ++y) {
        uint8_t* row = pixels + static_cast<std::size_t>(y) * pitch;
        if (y < kept.y || y >= kept.y + kept.h) {
            std::memset(row, luma, static_cast<std::size_t>(width));
            continue;
        }
        std::memset(row, luma, static_cast<std::size_t>(kept.x));
        const int right = kept.x + kept.w;
        std::memset(row + right, luma, static_cast<std::size_t>(width - right));
    }
}

}  // namespace orange::crop_kept_region
