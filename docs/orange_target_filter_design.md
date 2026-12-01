# Orange Target Filter (Hold and Jump Gate) Design

Status: design draft 2026-11-30, revised the same day after citrus-agent's review. No code.

## Goal

Citrus consumes only the filtered per-camera target that Orange publishes
(Jeremy, 2026-11-23). Orange decides, per camera and per frame, whether the
detector's box is the fish, and publishes one target position with an explicit
state. Citrus removes its own stacked holds (arena 500 ms plus chaser 0.5 s)
and acts on Orange's state.

The filter is a runtime safety net, not the fix for false detections. Those are
to be fixed in the model with negative examples (Palette, agent
`palette-negative-detection`). A fixed list of excluded pixel spots is
deliberately not part of this design: dust lands in new places.

## Evidence the parameters come from

Offline measurement of the 2026-11-22 fish sessions (36 session-cameras,
100 fps, 2.7 M detections), kept at
`~/orange_data/analysis/detection_jump_bout_analysis_2026_11_22_sessions/`
(`sim.py` is the reference implementation of the rule below):

- Real fish step: p50 0.033 mm, p99.9 0.58 mm, max 2.13 mm per 10 ms.
- Every in-dish jump over 3 mm (2,618) was a false detection.
- Two real escapes: 34.3 mm in 170 ms and 25.5 mm in 90 ms (about 200-280 mm/s);
  Jeremy to confirm in video (15_48_07/2010093 frame 13432, 16_09_14/2010093
  frame 52304).
- Detection gaps: 99.6 % shorter than 1 s, median 20 ms.

Simulated with the defaults below and the rim gate on: 100 % of outside spots
rejected, 61 % of in-dish false detections rejected, 0.04 % of real fish
detections wrongly rejected (122 episodes, longest about 1 s), 0.17 % of frames
output from a false position.

## Parameters

Configured in mm and ms; converted to px and ns once at arm.

| Name | Default | Meaning |
|---|---|---|
| `gate_min_mm` | 3 | jump gate radius at dt = 0 |
| `max_speed_mm_per_s` | 300 | gate grows by this per second since the last accepted detection (no cap) |
| `relocate_persist_ms` | 500 | a far candidate must last this long to become the target |
| `relocate_cluster_mm` | 2 | candidate linking radius at dt = 0 (grows with max speed, as the gate) |
| `candidate_gap_ms` | 100 | a candidate with no detection for this long is dropped |
| `acquire_persist_ms` | 100 | same rule for the first lock (Jeremy, 2026-11-30; simulated: first lock on the fish in 36/36, see `sim_acq100.py`) |
| `hold_ms` | 1000 | how long the last accepted position is published as held before lost |

The pixel scale is the selected registration's
`camera_scale.pixels_per_mm` (radius px / 40 mm, about 53.6 px/mm, dish-top-rim
plane). The fish plane differs by about 1 %, which does not matter at these
thresholds. A non-off filter mode without a resolved registration is an arm
error, as for the spatial mask.

Version 1 is one target per camera. `enforce` refuses the arm for a camera
with more than one region or a declared subject count other than 1 (Citrus
refuses START on mode 2 for a grouped camera too); `audit` may still log.
Per-region filtering is a later version (contract: agent-contracts
`citrus-orange/target_filter_v1_2026-12-01.md`, PR #146).

Time is the camera exposure timestamp (PTP), not the host clock, so dropped
frames and host jitter do not change the gate.

## The rule (per camera, per frame)

Input: the box that survives NMS and the rim gate (at most one today, see
"Top-k" below), its centroid in px, the frame's camera timestamp.

State kept between frames: `locked`, target position and time of the last
accepted detection, the candidate (position, last time, start time, its
detection count `nc`, the target's accepted count `na` since it began).

1. No box: nothing changes. Output is `held` if now - last accepted <=
   `hold_ms`, else `lost`; the position is the last accepted one.
2. Locked and the box is within `gate_min + max_speed * dt` of the target:
   accept (`fresh`), move the target, `na += 1`.
3. Otherwise the box is rejected and feeds the candidate: it extends the current
   candidate when within `cluster + max_speed * dt_c` of the candidate's last
   detection and `dt_c <= candidate_gap_ms`; else it starts a new candidate.
4. When the candidate has lasted `relocate_persist_ms` and `nc > na` (it
   produced more detections than the target over the same time), it becomes the
   target (`relocated`). Before the first lock the same rule acquires
   (`acquiring` until then), without the majority condition.

The lock is never dropped: after a long gap the gate has grown past the dish,
so the next detection is accepted. `lost` describes the output, not the lock.
This matches `sim.py` exactly; the C++ host twin is tested against it on the
saved arrays.

### Why the gate is uncapped and the lock kept (citrus-agent's question)

The gate reaches the dish diameter after about 0.26 s without an accepted
box, so after a longer gap the first box is accepted at once, dust included.
Two alternatives were simulated on the same data (`sim_relock.py`,
`sim_relock.json`, 2026-11-30), with all other values at the defaults:

| Rule | False in-dish accepted | Fish detections rejected | Longest fish rejection | Frames output false |
|---|---|---|---|---|
| A: uncapped, lock kept (this design) | 1,451 | 2,893 | 1.0 s | 4,701 |
| B: lock dropped after `hold_ms`, re-acquire (500 ms) | 1,451 | 3,661 | 3.7 s | 4,701 |
| B with 100 ms re-acquire | 1,451 | 1,574 | 3.3 s | 4,701 |
| C: gate capped at the dish radius | 1,272 | 3,582 | 30.6 s | 5,354 |

Re-acquiring after lost does not reject a single extra false detection: the
false boxes this rule accepts do not arrive after long gaps. It only delays the
fish. A cap cuts false accepts by 12 % but can lock out the fish for 30 s when
it reappears beyond the capped gate, and outputs more false frames overall.
Rule A stays.

## Output states

| State | Position published | Meaning |
|---|---|---|
| `acquiring` | none | no lock yet (start of stream or recording) |
| `fresh` | this frame's box | detection accepted |
| `relocated` | this frame's box | target moved to a persistent far candidate |
| `held` | last accepted box | no acceptable box, within `hold_ms` |
| `lost` | last accepted box, marked lost | no acceptable box for longer than `hold_ms` |

Every state carries the source frame of the position (stream frame id,
recording frame id and camera timestamp of the last accepted detection), and
its age computed by Orange on the camera clock, so Citrus never compares the
camera clock with its own.

`objects[]` rule (2026-12-01, replaces "a box only on fresh/relocated"):
`objects[]` holds exactly one object, the published target, on `fresh`,
`relocated` and `held` frames, and is empty on `disabled`, `acquiring` and
`lost`. The object's box is the published box (the held box on `held`), its
keypoints are the pose run on the crop centred on that box, and on `held` it
carries a new object flag `kObjectHeld` (bit 3), so a tool that reads only
`objects[]` still cannot mistake a held box for this frame's detection. The
target block repeats the position and carries the state, age and source frame
in every state, `lost` included. Pose on `lost` frames stays in Orange's pose
event log only.

The crop and pose follow the published position (Jeremy agreed): on `held` and
`lost` the crop stays at the last accepted position. Once lost, the crop uses
the raw box if there is one, so the crop video does not freeze on an empty
spot while the filter waits.

## Where it runs: on the GPU, no extra transfer

The filter lives in `select_detect_roi` (`src/detect_roi.cu`), after the
centroid gate, in the same single-thread kernel that already picks the box and
the crop origin. Nothing new is launched and nothing new is copied:

- State: one small struct per camera in device memory, owned by the YOLO
  worker, reset at arm. Each camera's graph runs in order on that camera's YOLO
  stream (`yolov8_instance_->stream`), so frames reach the state in order.
- Per-frame input: the camera timestamp and frame ids go into the per-slot
  `FusedFrameArgs` the host already writes before each launch.
- Output: the state fields are added to `DetectRoi`, which the graph already
  copies to pinned host memory (`v.h_roi`). The copy grows by a few dozen bytes.
- The crop origin is computed from the filtered position in the same kernel,
  so the device crop and pose need no change.

Cost: tens of floating-point operations on one thread, inside a kernel that
already runs. To be confirmed by the four-camera detect p95 (no material
regression; 0.1 ms is the investigation threshold).

The same template body compiles for the host (`HostOps`), as the ROI selection
does today. The YOLO worker already compares device and host results on every
frame; the comparison covers the filter fields too. The non-fused path runs the
host twin.

The existing CPU `velocity_tracker_` (host steady clock, track ids) is not
changed. The filter's decision is the target that SHAMAN carries.

## Top-k: a limit worth deciding

The engine keeps one box per frame (EfficientNMS top-k 1). The filter can then
only accept or reject that box. When dust outscores the fish, the filter holds
the last position but cannot pick the fish's box, because it was discarded
inside the engine. An engine built with top-k > 1 (for example 8) would let
the filter choose the candidate nearest the target. The loop over boxes in
`select_detect_roi` already handles N boxes. This needs an engine rebuild and
Palette's promotion path. Recommendation: keep top-k 1 for the first release
and decide after the negative-example retraining, which attacks the same
problem.

## SHAMAN v2: revision 5 (shaman-ipc release)

Citrus reads only the filtered target. Proposal: an append-only block after
the revision 4 fields of `Slot`, with a new `kSchemaVersion = 5` and a tagged
shaman-ipc release:

```cpp
uint32_t target_filter_mode;      // 0 off, 1 audit, 2 enforce
uint32_t target_state;            // 0 disabled, 1 acquiring, 2 fresh, 3 relocated, 4 held, 5 lost
uint32_t target_filter_version;   // rule version (1 = this document)
uint32_t target_rejected_this_frame;  // 1 when this frame's box was rejected (held because rejected)
uint64_t target_filter_config_hash;   // first 8 bytes of the sha256 of the canonical parameter JSON
uint64_t target_source_stream_frame_id;
uint64_t target_source_recording_frame_id;
uint64_t target_source_camera_timestamp_ns;
uint64_t target_age_ns;           // this frame's camera timestamp minus the source's (camera clock);
                                  // 0 when there is no source (disabled, acquiring): read the state first
float    target_x_px, target_y_px, target_width_px, target_height_px;  // published box
float    target_confidence;       // of the source detection
```

Detection status and counts in enforce mode. The revision 4 validator
(`slot_payload_valid`) forbids an object under `kZeroDetections` and needs
`retained_detection_count >= transmitted_object_count`, so a held object needs
a defined status. Revision 5 proposal:

- `retained_detection_count` counts boxes that survived the mask and the
  target filter (0 or 1 today); `source_detection_count` is unchanged.
- `fresh` / `relocated`: `kDetections`, one object, as today.
- A box rejected by the filter, with nothing held (`acquiring`, `lost`):
  `kZeroDetections` with a new reason `kAllDetectionsRejectedByTargetFilter`
  (8).
- `held`: a new status `kTargetHeld` (6). `retained_detection_count` is 0,
  `transmitted_object_count` is 1, the one object carries `kObjectHeld`, and
  the reason is `kNoSourceDetections`, `kAllDetectionsRejectedByMask` or
  `kAllDetectionsRejectedByTargetFilter`, as for zero detections. The
  validator rule `retained >= transmitted` excludes the held object.
- Reader rule, for every reader: an object with `kObjectHeld` is never a
  detection of this frame. Its source frame is
  `target_source_recording_frame_id`, not the slot's `recording_frame_id`
  (Citrus's reader today turns every boxed object under `kDetections` into a
  `bounding_boxes` row stamped with the slot's frame, which is why held uses
  its own status).
- Audit mode: statuses and counts are exactly revision 4's, on raw boxes.

The full sha256 of the parameter JSON is in the sealed arm record, so Citrus
records both and Palette can join them. Once revision 5 is installed on both
sides, audit mode fills the block (mode 1) while `objects[]` stays raw, so a
Citrus session can record Orange's decisions next to its own behaviour on raw
boxes. The raw detector box is always in Orange's YOLO event log.

### Install order (citrus-agent, 2026-12-01)

Citrus is pinned at shaman-ipc v4.0.0: its `queue_valid()` requires
`schema_version == 4` and `slot_bytes == sizeof(Slot)`, and
`detection_status_valid()` rejects values above `kFailed`. An Orange build that
publishes a revision 5 slot, in any mode, would make today's Citrus refuse the
whole queue (no tracking at all). Therefore:

1. Orange audit release: the filter runs and logs, SHAMAN stays revision 4
   (layout and statuses). Decisions are in Orange's own logs only.
2. Citrus revision 5 reader installed (accepts 4 and 5; on 5 acts only when
   `target_filter_mode == 2`).
3. Orange revision 5 release (audit, block filled), then enforce.

Each install is Jeremy's call; the agent-contracts entry states this order.

Citrus's proposal (citrus-agent, 2026-11-30, against Citrus main 1d1f4e3),
nothing changed until Jeremy and Palette agree:

- Bump `third_party/shaman-ipc` to the revision 5 tag; the reader accepts 4 and 5.
- Mode off or audit: Citrus behaves exactly as today, with both holds
  (`Arena::ProcessTrackingData` `kTrackingHoldNs` 500 ms, which every consumer
  sits behind (chaser, reactive phototaxis via `core/tracking_target_view`,
  video overlay, and arena-group routing in
  `src/runtime/arena_group_tracking_router.cpp`, which validates status,
  reason and counts per slot and needs the `kTargetHeld` case and the new
  reason), and the chaser's `target_missing_tolerance_s_` 0.5 s, which
  starts after the arena hold, so about 1.0 s in total today).
- Mode enforce: both holds off; `fresh`/`relocated` = detection; `held` =
  visible at the published position with Orange's age; `lost`/`acquiring` =
  not visible, and the existing TARGET_LOST / `on_target_lost` paths run. No
  protocol field changes in v1.
- Citrus H5: per session the filter mode, version and hash; per chaser frame
  the state and the source frame.

This is a contract change, written up in agent-contracts (citrus-orange). For
Palette: in enforce mode Citrus's `bounding_boxes` table holds published
targets only and raw detector boxes live only in Orange's YOLO event log. That
changes what the Citrus H5 means as evidence and probably needs an admission
revision; Palette is told before the first recording that carries it.

## Recording evidence

- YOLO event log (per frame): filter state, the raw box and its decision
  (accepted / rejected / candidate / relocated), its distance to the target in
  mm, the gate radius in mm, and the source frame of the published position.
  The fields are added to the event log schema as a new version; published
  schema files stay unchanged. These per-frame rows are also the source of
  negative-example candidates for Palette, so no new file at the recording root
  is needed for that.
- Arm record: filter mode, version, the parameters in mm/ms and as applied in
  px/ns, the registration and scale used, and the config hash. Sealed in the
  start snapshot and `session.effective_configuration`.

## Configuration and modes

App config `analytics.target_filter` (exported to env like the spatial mask,
because the GUI sudo wrapper passes no `ORANGE_*` filter variables):

```json
"analytics": { "target_filter": { "mode": "audit", "gate_min_mm": 3,
    "max_speed_mm_per_s": 300, "relocate_persist_ms": 500,
    "relocate_cluster_mm": 2, "candidate_gap_ms": 100,
    "acquire_persist_ms": 100, "hold_ms": 1000 } }
```

- `off` (default): today's behaviour.
- `audit`: computes and logs every decision, but the crop, pose and SHAMAN
  output stay raw. This is the first rig step, with no Citrus change: the first
  audit release keeps SHAMAN revision 4 (see "Install order").
- `enforce`: crop, pose and SHAMAN follow the filter. Needs Citrus revision 5.

## Validation plan (each rig step needs Jeremy's go)

1. Host twin against `sim.py` on the saved 2026-11-22 arrays: identical
   decisions frame by frame. Device against host on recorded boxes.
2. Fish-free audit run: lifecycle, logging, arm record.
3. Four-camera speed check with `gate_and_input_mask` and the filter in audit:
   detect p95, 0 drops, NIC counters.
4. Fish session in audit: the decisions are compared with the offline truth.
5. Citrus revision 5 reader installed, then the Orange revision 5 release in
   audit (block filled), then enforce, after Palette's notice.

## Pose on held frames

Pose runs on every crop. SHAMAN carries it on `held` frames as well as
`fresh` and `relocated`, in the target object (see the `objects[]` rule), with
the frame's `target_state` and `target_age_ns` (Jeremy, 2026-12-01). On `lost`
it stays in Orange's pose log.
citrus-agent's concern was that a held crop may show empty dish or dust. The
measurement says it usually shows the fish (`held_crop_check.py`, 2026-11-22
sessions, gaps between real fish detections):

| Gap | Gaps | Fish still inside the 192 px pose crop |
|---|---|---|
| 10-50 ms | 6,701 | 99.9 % |
| 50-200 ms | 843 | 94.7 % |
| 200-500 ms | 172 | 86.6 % |
| 500-1000 ms | 43 | 79.1 % |

The state and age make the held pose explicit. Using it is a stimulus
decision and belongs to Citrus: the cutoff (for example heading only while
`target_age_ns` <= 200 ms, where 94.7 % or more of fish are inside) and any
keypoint-confidence floor are recorded on the Citrus side, as a protocol field
or a versioned rule in the H5 (citrus-agent). Jeremy set N = 200 ms
(2026-12-01, relayed by citrus-agent): Citrus uses held-frame pose for heading
only while `target_age_ns` <= 200 ms. Jeremy settled the rest the same day:
the confidence floor is the `min_confidence` Citrus already applies to heading
on fresh frames, and the rule is fixed and versioned, `citrus.held_pose_heading.v1`,
recorded once per session in the H5 (not a protocol field). Orange is unchanged.

## Open questions

1. Top-k > 1 (above): after the retraining.
