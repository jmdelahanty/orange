// src/target_filter.h
//
// Orange target filter v1 (hold last good position, jump gate), the rule of
// agent-contracts citrus-orange/target_filter_v1_2026-12-01.md section 1 and
// docs/orange_target_filter_design.md. The reference implementation is
// sim.py in ~/orange_data/analysis/detection_jump_bout_analysis_2026_11_22_sessions
// (simulate_relock with relock_ms = inf); tools/target_filter_tests.cpp
// replays its decisions.
//
// One header for host and device: step_target_filter() is the whole rule,
// templated on the float operations like select_detect_roi in detect_roi.cu
// (round-to-nearest intrinsics on the device so nvcc cannot contract
// expressions into FMAs, plain operations on the host), so the device result
// and the host twin agree bit for bit.
//
// State is per region. Version 1 runs one region per camera (contract 1.1);
// the state array and the region index exist so arena groups (several dishes
// under one camera, one fish each) become a later version and a region count,
// not a rewrite.
#pragma once

#include <cmath>
#include <cstdint>

#ifdef __CUDACC__
#define ORANGE_TF_HD __host__ __device__
#else
#define ORANGE_TF_HD
#endif

namespace orange::target_filter {

inline constexpr uint32_t kRuleVersion = 1;
inline constexpr int kMaxRegions = 64;  // SHAMAN kMaxObjects; v1 uses 1

enum class Mode : uint32_t { kOff = 0, kAudit = 1, kEnforce = 2 };

// Contract section 2 values (SHAMAN revision 5 target_state).
enum class State : uint32_t {
    kDisabled = 0,
    kAcquiring = 1,
    kFresh = 2,
    kRelocated = 3,
    kHeld = 4,
    kLost = 5,
};

// What happened to this frame's box (event log).
enum class Decision : uint32_t {
    kNoBox = 0,
    kAccepted = 1,
    kRejected = 2,      // fed a candidate that did not (yet) win
    kRelocated = 3,     // candidate became the target while locked
    kAcquired = 4,      // candidate became the first target
};

// Parameters as configured (integers, contract section 5). Units in the name.
struct Config {
    Mode mode = Mode::kOff;
    int gate_min_mm = 3;
    int max_speed_mm_per_s = 300;
    int relocate_persist_ms = 500;
    int relocate_cluster_mm = 2;
    int candidate_gap_ms = 100;
    int acquire_persist_ms = 100;
    int hold_ms = 1000;
};

// Parameters as applied: pixels from the registration scale, time in ns.
// Plain data, copied into the per-frame kernel arguments.
struct Params {
    int enabled = 0;           // 0 = the filter does not run
    int region_count = 1;
    float gate_min_px = 0.0f;
    float max_speed_px_per_ms = 0.0f;
    float cluster_px = 0.0f;
    int64_t candidate_gap_ns = 0;
    int64_t relocate_persist_ns = 0;
    int64_t acquire_persist_ns = 0;
    int64_t hold_ns = 0;
};

inline Params apply(const Config& c, double pixels_per_mm)
{
    Params p;
    p.enabled = c.mode == Mode::kOff ? 0 : 1;
    p.region_count = 1;
    p.gate_min_px = static_cast<float>(c.gate_min_mm * pixels_per_mm);
    p.max_speed_px_per_ms = static_cast<float>(c.max_speed_mm_per_s * pixels_per_mm / 1000.0);
    p.cluster_px = static_cast<float>(c.relocate_cluster_mm * pixels_per_mm);
    p.candidate_gap_ns = static_cast<int64_t>(c.candidate_gap_ms) * 1000000;
    p.relocate_persist_ns = static_cast<int64_t>(c.relocate_persist_ms) * 1000000;
    p.acquire_persist_ns = static_cast<int64_t>(c.acquire_persist_ms) * 1000000;
    p.hold_ns = static_cast<int64_t>(c.hold_ms) * 1000000;
    return p;
}

// Per-region state, kept in device memory between frames (reset at arm).
struct RegionState {
    int locked = 0;
    float target_cx = 0.0f;     // centroid of the last accepted box
    float target_cy = 0.0f;
    int64_t target_t_ns = 0;    // camera timestamp of the last accepted box
    float box_x = 0.0f, box_y = 0.0f, box_w = 0.0f, box_h = 0.0f, box_conf = 0.0f;
    uint64_t source_stream_frame_id = 0;
    uint64_t source_recording_frame_id = 0;
    int candidate = 0;
    float cand_cx = 0.0f;
    float cand_cy = 0.0f;
    int64_t cand_last_ns = 0;
    int64_t cand_start_ns = 0;
    uint32_t cand_count = 0;      // nc: detections in the candidate
    uint32_t target_count = 0;    // na: target acceptances since the candidate began
};

// This frame's input for one region.
struct FrameInput {
    int has_box = 0;
    float box_x = 0.0f, box_y = 0.0f, box_w = 0.0f, box_h = 0.0f;  // top-left + size, source px
    float box_conf = 0.0f;
    int64_t t_ns = 0;               // camera exposure timestamp
    uint64_t stream_frame_id = 0;
    uint64_t recording_frame_id = 0;
};

// This frame's output for one region.
struct FrameOutput {
    uint32_t state = 0;             // State
    uint32_t decision = 0;          // Decision
    uint32_t rejected_this_frame = 0;
    float distance_px = -1.0f;      // box centroid to the target (-1: no box or no lock)
    float gate_radius_px = -1.0f;   // gate used (-1: no lock)
    // Published position (valid on fresh, relocated, held, lost).
    float box_x = 0.0f, box_y = 0.0f, box_w = 0.0f, box_h = 0.0f, box_conf = 0.0f;
    uint64_t source_stream_frame_id = 0;
    uint64_t source_recording_frame_id = 0;
    int64_t source_t_ns = 0;
    int64_t age_ns = 0;
};

struct HostFloatOps {
    ORANGE_TF_HD static inline float add(float a, float b) { return a + b; }
    ORANGE_TF_HD static inline float sub(float a, float b) { return a - b; }
    ORANGE_TF_HD static inline float mul(float a, float b) { return a * b; }
};

#ifdef __CUDACC__
struct DeviceFloatOps {
    __device__ static inline float add(float a, float b) { return __fadd_rn(a, b); }
    __device__ static inline float sub(float a, float b) { return __fsub_rn(a, b); }
    __device__ static inline float mul(float a, float b) { return __fmul_rn(a, b); }
};
#endif

// ns -> ms as float, exact for the integer part up to 2^24 ms (4.6 h) of gap
// and well inside the gate's resolution beyond that.
ORANGE_TF_HD inline float ns_to_ms(int64_t ns)
{
    return static_cast<float>(static_cast<double>(ns) * 1e-6);
}

template <typename Ops>
ORANGE_TF_HD inline float dist2(float ax, float ay, float bx, float by)
{
    const float dx = Ops::sub(ax, bx);
    const float dy = Ops::sub(ay, by);
    return Ops::add(Ops::mul(dx, dx), Ops::mul(dy, dy));
}

template <typename Ops>
ORANGE_TF_HD inline void take_target(RegionState& s, const FrameInput& in, float cx, float cy)
{
    s.locked = 1;
    s.target_cx = cx;
    s.target_cy = cy;
    s.target_t_ns = in.t_ns;
    s.box_x = in.box_x; s.box_y = in.box_y; s.box_w = in.box_w; s.box_h = in.box_h;
    s.box_conf = in.box_conf;
    s.source_stream_frame_id = in.stream_frame_id;
    s.source_recording_frame_id = in.recording_frame_id;
}

// The rule, contract section 1. Mutates the region state, fills the output.
template <typename Ops>
ORANGE_TF_HD inline void step_target_filter(
    const Params& p, RegionState& s, const FrameInput& in, FrameOutput& out)
{
    out = FrameOutput{};
    if (!p.enabled) {
        out.state = static_cast<uint32_t>(State::kDisabled);
        return;
    }
    Decision decision = Decision::kNoBox;
    if (in.has_box) {
        const float cx = Ops::add(in.box_x, Ops::mul(in.box_w, 0.5f));
        const float cy = Ops::add(in.box_y, Ops::mul(in.box_h, 0.5f));
        bool accepted = false;
        if (s.locked) {
            const float dt_ms = ns_to_ms(in.t_ns - s.target_t_ns);
            const float r = Ops::add(p.gate_min_px, Ops::mul(p.max_speed_px_per_ms, dt_ms));
            const float d2 = dist2<Ops>(cx, cy, s.target_cx, s.target_cy);
            out.gate_radius_px = r;
            out.distance_px = sqrtf(d2);
            if (d2 <= Ops::mul(r, r)) {
                take_target<Ops>(s, in, cx, cy);
                s.target_count += 1;
                accepted = true;
                decision = Decision::kAccepted;
            }
        }
        if (!accepted) {
            decision = Decision::kRejected;
            const int64_t dtc_ns = in.t_ns - s.cand_last_ns;
            bool extends = false;
            if (s.candidate && dtc_ns <= p.candidate_gap_ns) {
                const float rc = Ops::add(p.cluster_px, Ops::mul(p.max_speed_px_per_ms, ns_to_ms(dtc_ns)));
                extends = dist2<Ops>(cx, cy, s.cand_cx, s.cand_cy) <= Ops::mul(rc, rc);
            }
            if (extends) {
                s.cand_cx = cx; s.cand_cy = cy; s.cand_last_ns = in.t_ns;
                s.cand_count += 1;
            } else {
                s.candidate = 1;
                s.cand_cx = cx; s.cand_cy = cy; s.cand_last_ns = in.t_ns; s.cand_start_ns = in.t_ns;
                s.cand_count = 1;
                s.target_count = 0;
            }
            const int64_t need = s.locked ? p.relocate_persist_ns : p.acquire_persist_ns;
            if (in.t_ns - s.cand_start_ns >= need && (!s.locked || s.cand_count > s.target_count)) {
                decision = s.locked ? Decision::kRelocated : Decision::kAcquired;
                take_target<Ops>(s, in, cx, cy);
                s.candidate = 0;
                s.cand_count = 0;
                s.target_count = 0;
            }
        }
    }

    out.decision = static_cast<uint32_t>(decision);
    out.rejected_this_frame = decision == Decision::kRejected ? 1u : 0u;
    if (!s.locked) {
        out.state = static_cast<uint32_t>(State::kAcquiring);
        return;
    }
    if (decision == Decision::kAccepted) {
        out.state = static_cast<uint32_t>(State::kFresh);
    } else if (decision == Decision::kRelocated || decision == Decision::kAcquired) {
        out.state = static_cast<uint32_t>(State::kRelocated);
    } else {
        out.state = static_cast<uint32_t>(
            (in.t_ns - s.target_t_ns) <= p.hold_ns ? State::kHeld : State::kLost);
    }
    out.box_x = s.box_x; out.box_y = s.box_y; out.box_w = s.box_w; out.box_h = s.box_h;
    out.box_conf = s.box_conf;
    out.source_stream_frame_id = s.source_stream_frame_id;
    out.source_recording_frame_id = s.source_recording_frame_id;
    out.source_t_ns = s.target_t_ns;
    out.age_ns = in.t_ns - s.target_t_ns;
}

}  // namespace orange::target_filter
