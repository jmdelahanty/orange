# YOLO event v6 fixtures (DRAFT)

Lines for the `orange.yolo_event` v6 draft (2026-12-20, arena groups design doc Phase 1):
`Cam<serial>_yolo_events.jsonl` for a camera with an arena group (`orange.arena_group` v1, four
~40 mm dishes of one part, one larva per dish). Orange does not write v6 yet, and Palette and
Citrus have not agreed to it. A camera without an arena group keeps writing v5 (or v3) exactly as
before; v6 appears only for arena-group cameras.

Schema: `docs/schemas/orange_yolo_event_v6.schema.json`. The per-detection record is
`docs/schemas/orange_arena_assignment_v1.schema.json`, referenced by file so the two cannot
drift.

## What changed from v5

- **Session header `arena_group`** (required): `arena_group_id`, `group_fit_relative_path` (the sealed copy, relative to the
  recording root; the absolute path is only in the START handoff to Citrus), `group_fit_sha256` (`sha256:` + hex of the fit file's raw bytes: the
  group-fit digest), `registration_id`, `region_count` (1..16), `assignment_rule`
  (`orange.arena_assignment` v1) and `selection_rule` (`highest_confidence_lowest_index_v1`). The
  rule id and the digest are recorded once here, not per detection. The group is constant for the
  recording: there is no `arena_group_policy` line kind, a new fit needs a new recording.
- **`detections` lists every raw detector box**, in the detector's raw order, before the spatial
  mask. `index` is the raw detector index (= position = `arena_assignment.source_detection_index`).
  In v5 the list held only the boxes downstream of the mask and `index` was the downstream
  position. Each item adds:
  - `spatial_mask_kept`: true when the box is downstream of the mask (v5's list); false when the
    mask rejected it (it is also in `spatial_mask.outside_detections` under the same `raw_index`).
  - `arena_assignment`: the `orange.arena_assignment` v1 record. `boundary_distance_px` is written at
    0.001 px like every other coordinate. The outcome is authoritative, not the sign of the rounded
    distance.
  - `yolo.detection_count` therefore equals `spatial_mask.result.raw_detection_count`. In v5 it
    equalled `downstream_detection_count`: a reader porting v5 checks must change this one.
- **`regions` replaces the frame-level `target_filter`**: one entry per region, ascending
  `region_id`, each with `eligible_detection_count` (assigned to this region and kept by the mask),
  `selected_source_detection_index` (the box the region's target filter, device ROI crop and pose
  see; null when none is eligible) and, when the filter is on, the region's `target_filter` output
  (the v5 block, unchanged in shape).
- **`target_filter` policy block** (header and `target_filter_policy` lines): `region_count` is
  1..16 (v5: const 1) and equals `arena_group.region_count`. There is one independent target filter
  v1 instance per region with the same parameters, each fed only its region's selected box.
- Every pattern is anchored with `(?![\s\S])` (v5 used `$`, which accepts a trailing newline).
- Unchanged: the line kinds and their order, frame identity, timestamps, `yolo` status, the
  `spatial_mask` block with `outside_detections`, `citrus_live_ipc`, rounding, `event_sequence`
  (frame lines only, from 1).
- **Joins are by key only.** `event_sequence` counts lines and is never a join key: every v6 join
  is by (`recording_frame_id`, `region_id`) (crop ledger v2, pose_event v4). The log is not
  promised a line per camera frame (its writer queue is bounded and counts what it drops), so the
  crop ledger v2, one row per frame, is the per-frame record. A frame with yolo status `timeout`
  or `failed` has every region's selection null, and its ledger rows say `no_detector_result`,
  not `not_selected`.
- **Which geometry governs a region**: the group fit first (`arena_assignment` against the fit's
  regions), then the camera spatial mask. A box assigned to region r is eligible for r only when
  `spatial_mask_kept` is true. In `frame_spatial_mask_rejected_box`, detection 0 is assigned to
  region 3 but rejected by the mask, so region 3 has no selection (ledger `not_selected`, a policy
  skip).
- **Boundary cases**: the logged `arena_assignment` outcome is authoritative. Readers never
  recompute it from the 0.001 px logged box or `boundary_distance_px`; the pipeline assigned from
  the float32 box.

## Choices

- **Every box is kept, masked or unassigned.** Palette: "a box with no single region (outside,
  ambiguous, invalid) belongs to the camera parent, never to an arena recording". (The first
  draft's dead zone is gone since 2026-12-20: a box past the fitted rim but inside the region's
  outward centroid-gate band is assigned, as for a single dish.) The
  log keeps every raw box with its assignment, so the parent's boxes are on the same line as the
  arena boxes. The alternative, v5's downstream list plus assignments on `outside_detections`,
  would split one frame's boxes over two lists and, in audit mode, list a box twice.
- **The assignment ignores the spatial mask.** The rule is stateless and runs on every raw box.
  The mask only decides eligibility for a region's selection. A box assigned to a region but
  rejected by the mask stays on the line (`frame_spatial_mask_rejected_box.json`) and feeds
  nothing.
- **One `regions` entry per region on every frame**, even with no detection, because the filter
  publishes held / lost / acquiring per region with no box. "At most one selection per region"
  follows from one entry per region.
- **The selection is explicit** (a raw index). In v5 the selected box was implicit: the highest
  score after the mask.

## Rules jsonschema cannot state (checked by the writer and readers)

1. `group_fit_sha256` is the sha256 of the bytes at `group_fit_relative_path`, and that file's
   `arena_group_id`, `registration_id`, `camera_serial` and region count equal the header's.
2. When the filter is on, `target_filter.region_count` == `arena_group.region_count`.
3. `detections[i].index == i == detections[i].arena_assignment.source_detection_index`.
4. `len(detections) == yolo.detection_count == spatial_mask.result.raw_detection_count`.
5. The number of `spatial_mask_kept: true` items == `spatial_mask.result.downstream_detection_count`.
   `spatial_mask_kept` is false exactly for the `raw_index` values in `outside_detections` whose
   decision is `rejected` (never in mode `off` or `audit`).
6. Every `region_id` and `candidate_region_ids` value is within 1..`region_count`.
7. `regions` has exactly `region_count` entries, with `region_id` i at position i-1.
8. `eligible_detection_count` for region r == the number of detections with `spatial_mask_kept`,
   outcome `assigned` and `region_id` r. `selected_source_detection_index` is null exactly when
   that count is 0. Otherwise it names the eligible detection with the highest `confidence` (as
   written, 1e-4), ties to the lowest raw index. A detection is therefore selected by at most one
   region.
9. `target_filter` is on every `regions` entry when the header carries `target_filter`, and on
   none otherwise.
10. A status other than `detections` has an empty `detections` and every selection null.
11. The outcome/code/region/distance pairings of the record itself are in the record schema
    (if/then). The rule's arithmetic is checked against `tools/fixtures/arena_assignment_v1/conformance_cases.json`.

## Files

- `valid/` (10): `session_header.json` (filter on, region_count 4),
  `session_header_target_filter_off.json`, `spatial_mask_policy.json`, `target_filter_policy.json`,
  `frame_four_larvae_assigned.json` (one larva per region), `frame_outside_wall_band_invalid.json`
  (three assigned boxes, one of them 20 px past region 1's fitted rim and inside its 25 px
  outward band, so region 1 has two eligible boxes; plus an outside and an invalid box: centroid
  off the frame),
  `frame_no_detections.json`, `frame_two_boxes_one_region.json` (the higher confidence is
  selected), `frame_spatial_mask_rejected_box.json`, `frame_target_filter_off.json`.
- `invalid/` (23): each breaks exactly one rule, named in the file name. Three refuse a group of
  one (Jeremy, 2026-12-20): `header_region_count_1_group_refused`,
  `target_filter_policy_region_count_1` and `frame_regions_one_entry` (`region_count` minimum 2,
  frame `regions` minItems 2).

Assignment records were computed with `tools/arena_assignment_reference.py` against
`tools/fixtures/arena_group_v1/valid/four_dishes.json`. The valid frame lines also satisfy rules
3-10 above. Digests, paths and model identity are illustrative. These fixtures are not yet in a
test target (no CMake or `tools/*_tests.py` entry). Checked by hand with
`Draft202012Validator` and a `referencing.Registry` over `docs/schemas/*.schema.json` (by file
name and `$id`), and `tools/schema_codegen/codegen.py ... --ref orange_arena_assignment_v1=...`
generates the reader.

## Open questions

Palette:
- Is a raw-order `detections` list with `spatial_mask_kept` acceptable, or should v6 keep v5's
  downstream list and put assignments beside it?
- Should the header also carry the region -> `arena_id` map, or is the fit digest enough? The map
  is in the fit file and is a canvas fact.
- Is the camera parent's set "every box whose outcome is not assigned", or also assigned boxes
  the spatial mask rejected?
- Pose: `orange.pose_event` v3 has one `pose_result` per frame. With up to four crops per frame it
  needs a `region_id` (v4), and the crop ledger needs one row per region crop. Answered: the join
  key is (`recording_frame_id`, `region_id`) everywhere; row position is never a key.

Citrus:
- Answered by Citrus (2026-12-20): Citrus never reads this log; live it reads SHAMAN revision 5
  (every box with region_id, outcome code and the selected-for-region flag) and uses
  highest_confidence_lowest_index_v1 in the shadow phase. The per-region target filter is
  rule_version 2 (v1 keeps its one-region meaning), now drafted as target filter arm v2. The
  fit path in any sealed record is relative to the recording root.

Orange (not partners):
- Is the camera-level spatial mask still armed for an arena-group camera, and in which mode? The
  draft allows any mode.
- The detector is top-k 1 today. Four larvae per frame need a group detector with top-k of at least
  4 (blocked on Palette).
- The selection's tie rule (`highest_confidence_lowest_index_v1`) must match what the fused device
  ROI kernel does per region. It is unverified until that kernel exists. The crop origin rule is
  today's `src/detect_roi.cu` (`(int)cx - size/2` from the float32 box), applied per region and
  clamped to the region's `stream_rect`.

## Pending work this draft depends on

- **Target filter arm v2** (`orange.analytics.target_filter_recording_arm` v2): drafted
  2026-12-20 (`docs/schemas/orange_analytics_target_filter_recording_arm_v2.schema.json`,
  fixtures in `tools/fixtures/target_filter_recording_arm_v2/`). It defines `rule_version` 2:
  one instance per region, version 1's per-frame rule and parameters, scope per camera. The
  header's `target_filter` block is this camera's arm v2 entry. Palette pins arm v1 only
  (`rule_version` and `region_count` const 1), so a v6 log with the filter on is admitted only
  once Palette admits arm v2. Enforce on a group camera also needs a SHAMAN revision with one
  target per region (not drafted); until then the arm refuses enforce on a group camera.

## Per region, not per subject

`regions[]` holds one selection per region per frame, and the subject crop, pose, target filter
and crop ledger follow it. With `subject_count` > 1 in a region they may follow different larvae
on different frames. Nothing in v6 is keyed by subject; a later version may add a subject index
beside `region_id`.
