# Pose event v4 fixtures (DRAFT)

Lines for the `orange.pose_event` v4 draft (2026-12-20, arena groups design doc Phase 1):
`Cam<serial>_pose_events.jsonl` for a camera with an arena group (`orange.arena_group` v1, four
~40 mm dishes of one part, one larva per dish). Orange does not write v4 yet, and Palette and
Citrus have not agreed to it. A camera without an arena group keeps writing v3 exactly as before;
v4 appears only for arena-group cameras, the same cameras that write `orange.yolo_event` v6. A
camera's log never mixes versions.

Schema: `docs/schemas/orange_pose_event_v4.schema.json`. Companion drafts:
`orange_yolo_event_v6`, `orange_crop_ledger_v2` (`tools/fixtures/crop_ledger_v2`),
`orange_stream_manifest_v1`, `orange_arena_group_v1`.

## Line shape: one line per frame, a `regions` list

A frame line holds `regions`: one entry per region of the group, ascending `region_id`, on every
frame (the same shape as yolo_event v6 `regions`). The alternative, one line per (frame, region),
was rejected:

- One writer per camera stays one writer per camera. The pose worker gets one frame's region crops
  as one batch and finishes them together, so it has the whole frame in hand when it writes. One
  line per region would put four lines per frame in one file, with an order rule to state.
- The join stays simple. A reader finds the line by `recording_frame_id`, then the region at
  position `region_id - 1`, exactly as in yolo_event v6. `event_sequence` still counts frame lines
  from 1, and the pose log still has one line per frame, like the yolo log.
- Frame identity, timestamps and latencies are written once per frame, not four times.

## What changed from v3

- **Session header**:
  - `arena_group` (required): the same block, field for field, as the yolo_event v6 header
    (`arena_group_id`, `group_fit_relative_path`, `group_fit_sha256`, `registration_id`,
    `region_count`, `assignment_rule`, `selection_rule`).
  - `crop` now declares the window sizes: `subject_crop_width_px` / `_height_px` (384, the
    region's subject_crop stream) and `pose_crop_width_px` / `_height_px` (192, the inference
    window). It also declares `clamp_bounds: region_stream_rect`: both windows stay inside the
    region's `stream_rect`.
  - The pose model identity block is unchanged.
- **Frame line**: the frame-level `crop`, `detection`, `pose` and `poses` blocks move into
  `regions[]`. Each entry has:
  - `region_id` (1..16);
  - `source_detection_index`: the raw detector index of the selected box, which equals yolo_event
    v6 `regions[r-1].selected_source_detection_index`;
  - `detection_confidence`;
  - `subject_crop`: the subject crop stream window. It equals the crop ledger v2 row.
  - `pose_crop`: the inference window and the origin of the keypoints, as v3 `crop`;
  - `pose` (`status`, `instance_count`, optional `error`) and `poses` (unchanged from v3).
- **New status `no_selection`**: the region had no selected box on this frame. Its index,
  confidence and both crops are null, it has no instances, and its subject crop is not encoded.
  `crop.blank_frame` and `detection.has_detection` are gone.
- **`latency_ms` stays frame-level**: the region crops go through pose as one batch, so there is
  one value per stage per frame.
- Patterns are anchored with `(?![\s\S])` (v3 used `$`).
- Unchanged: line kinds and order, frame identity, timestamps, rounding (0.001 px, confidences
  1e-4, latencies 1 us) and `event_sequence`.

## Join rule (yolo_event v6, pose_event v4, crop ledger v2, subject_crop stream)

The key is (`camera_serial`, `recording_frame_id`, `region_id`), and readers join by it, never by
line or row position. For region r on recording frame R:

| Record | Where |
|---|---|
| yolo_event v6 | the `yolo_result` line with `frame.recording_frame_id` R, `regions[r-1]`; the box is `detections[selected_source_detection_index]` |
| pose_event v4 | the `pose_result` line with `frame.recording_frame_id` R, `regions[r-1]` |
| crop ledger v2 | the row with `recording_frame_id` R in the `crop_metadata` file of the subject_crop stream whose manifest `recording_key.region_id` is r (one row per camera frame of the window, so the row always exists) |
| subject_crop stream | when the ledger row's `crop_state` is `encoded`: the stream's metadata row with `recording_frame_id` R, which is the video frame at the ledger's `stream_video_frame_index`. Otherwise R is absent from the stream (`not_encoded`). |

Agreement across the four:

- `source_detection_index` (pose) = `selected_source_detection_index` (yolo) =
  `source_detection_index` (ledger). All three are null together.
- `subject_crop` (pose) = (`crop_x`, `crop_y`, `crop_w`, `crop_h`) of the ledger row.
- Pose status `no_selection` happens exactly when the ledger row is `not_selected` or
  `no_detector_result`.
- A ledger `dropped` row has a pose result, because pose ran, but no encoded frame.

A keypoint (kx, ky) is at source pixel (`pose_crop.x_px + kx`, `pose_crop.y_px + ky`). In the
subject crop video it is at (`pose_crop.x_px + kx - subject_crop.x_px`,
`pose_crop.y_px + ky - subject_crop.y_px`), which is the stream manifest's `u = x - crop_x`,
`v = y - crop_y`.

## Rules jsonschema cannot state (checked by the writer and readers)

1. `arena_group` equals the same camera's yolo_event v6 header block, and `group_fit_sha256` is
   the sha256 of the bytes at `group_fit_relative_path`.
2. `regions` has exactly `arena_group.region_count` entries, with `region_id` i at position i-1.
3. `frame.recording_frame_id` is unique in the file, and each frame line has a yolo_event v6 line
   with the same id.
4. `source_detection_index` equals that yolo line's `regions[r-1].selected_source_detection_index`
   (null with null), and `detection_confidence` equals `detections[index].confidence`.
5. Status is `no_selection` exactly when `source_detection_index` is null. The schema enforces
   the nulls that go with it, and the non-null crops when there is a selection.
6. `subject_crop` equals the region's ledger row crop columns, and is null exactly when that row
   is `not_selected` or `no_detector_result`.
7. Window sizes equal the header's sizes, and the subject crop size equals the stream manifest's
   `source_to_stream.width_px` / `height_px`.
8. Each window's origin is Orange's device ROI rule (`src/detect_roi.cu`) applied per region:
   from the float32 box the pipeline selected (not the 0.001 px logged value),
   `cx = x + 0.5*w` in float32, origin `(int)cx - size/2` (equal to `floor(cx - size/2)` for
   `cx >= 0` and an even size), then clamped inside the region's `stream_rect`; likewise in y.
   So the pose crop lies inside the subject crop.
9. `instance_count == len(poses)`, `poses` is non-empty only with status `poses` (the schema checks
   the count against the status), every instance has `len(keypoint_labels)` keypoints, and
   `error` appears only with `failed`.

## Files

- `valid/` (5):
  - `session_header.json`;
  - `frame_four_regions_posed.json`: R 1200, the yolo_event v6 fixture
    `frame_four_larvae_assigned`; four regions posed;
  - `frame_one_region_lost.json`: R 1201, region 3 `no_selection`;
  - `frame_no_result_failed_and_clamped.json`: R 1202, region 1 `no_result`, region 2 `failed`
    with an error, region 4's subject crop clamped at the right edge of its `stream_rect`
    (x 4128);
  - `frame_no_selection.json`: R 1400, the yolo_event v6 `frame_no_detections`; all four
    regions `no_selection`, latencies still present because the frame went through the pose stage.
- `invalid/` (22): each breaks exactly one rule, which its file name states. Two refuse a group
  of one (Jeremy, 2026-12-20): `header_region_count_1_group_refused` and
  `frame_regions_one_entry`.

Crop windows were computed from the yolo_event v6 fixture boxes and the `stream_rect`s of
`tools/fixtures/arena_group_v1/valid/four_dishes.json`. Keypoints, latencies, model identity and
frames 1201-1203 are illustrative. The matching ledger rows are in `tools/fixtures/crop_ledger_v2`.

Verification:
- jsonschema `Draft202012Validator` with a `referencing.Registry` over
  `docs/schemas/*.schema.json`, keyed by `$id` and by file name: 5/5 valid pass, 20/20 invalid
  refused, each for its named rule. That was checked against the matching `oneOf` branch.
- `tools/schema_codegen/codegen.py` generates the reader. Compiled in a scratch driver, it agrees
  on all 25 fixtures, and the valid ones round-trip.
- Not wired into CMake or a `tools/*_tests.py` yet.

## Open questions

Palette:

- Is one line per frame with `regions[]` acceptable, or does Palette's per-arena intake want the
  log split per region (one file per arena recording, like the subject_crop stream's ledger)? The
  draft keeps one per-camera file, sealed with the parent, so a per-arena import filters by
  `region_id`.
- `region_id` is the only region key on the line. `arena_id` is in the digest-pinned fit and in
  each stream manifest's region copy, and is not repeated here. Agree with the same question on
  yolo_event v6 (header region -> `arena_id` map or not).
- `no_selection` as a fourth status, or a `no_result` with null selection as in v3's
  no-detection frames?
- Keypoints stay in pose-crop pixels as in v3. Would Palette rather have them in subject-crop
  pixels, so they index the arena's crop video directly?

Citrus:

- SHAMAN v2 carries one pose result per frame slot today. Does Citrus need per-region pose live
  (a wire change in shaman-ipc), or only the selected box per region?

Orange (not partners):

- Per-region latencies: if pose ever runs per crop instead of as one batch per frame, `latency_ms`
  would need a per-region block.
- The 192 px pose window clamped to the region's `stream_rect` (not the source frame) follows the
  stream manifest draft's open bounds question. If that answer changes, `clamp_bounds` changes
  with it.
- The pose engine runs a batch of `region_count` crops every frame, even for regions with no
  selection (a fixed device graph). Is that the plan, or a dynamic batch?

## Per region, not per subject

Pose windows and results follow the region's one selected box per frame. With `subject_count` > 1
in a region they may follow different larvae on different frames. Nothing in v4 is keyed by
subject; a later version may add a subject index beside `region_id`.
