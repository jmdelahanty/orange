# Crop ledger v2 fixtures (DRAFT)

Rows for the `orange.crop_ledger` v2 draft (2026-12-20, arena groups design doc Phase 1). Orange
does not write v2 yet. Palette, Citrus and the transfer sealer (pancake-plate) have not agreed to
it.

Schema: `docs/schemas/orange_crop_ledger_v2.schema.json`.

## What is version 1

Version 1 is today's `Cam<serial>_crop_meta.csv`:

- the header contract is in `docs/output_artifacts_contract.md`, under "Crop Metadata CSV";
- the writer is `CropAndEncodeWorker::write_metadata_row` in `src/crop_and_encode_worker.cpp`;
- realtime_products lists it with role `crop_ledger_session`.

It has one file per camera and one row per crop frame, and it joins to the event logs by row
position ("frame line i pairs with crop ledger row i"). It never had a JSON Schema. The v2 schema
is the first one, so there is no v1 schema to restate in the codegen subset. Cameras without an
arena group keep writing v1 unchanged.

## Where v2 lives

There is one v2 file per arena-group subject_crop stream, which means one per (camera, arena
group, region). It is the file `orange.stream_manifest` v1 lists with role `crop_metadata`
(`clip_index` null).

One file per stream, rather than one camera file with every region's rows, keeps each arena's
Palette recording to its own rows. The camera parent's data never travels inside an arena's
stream. The camera's crop worker writes all of its regions' files, so it is still one writer per
camera.

The file is CSV: comma separated, LF line ends, one header line, and no quoting needed. The
schema describes one data row after parsing: an empty cell is null, numeric columns are JSON
numbers, and `crop_state` and `drop_reason` are strings. Each fixture here is one parsed row. The
header line is exactly:

```text
recording_frame_id,stream_frame_id,camera_frame_id,timestamp,timestamp_sys,region_id,crop_state,source_detection_index,detection_confidence,detection_x,detection_y,detection_w,detection_h,crop_x,crop_y,crop_w,crop_h,stream_video_frame_index,drop_reason
```

The valid fixtures as CSV rows (in the real files, each row would sit in its own region's file):

```text
1200,1300,1207,1797779412000000000,1797779375009100000,1,encoded,0,0.9312,1218.9,815.65,60.0,24.0,1056,635,384,384,1187,
1201,1301,1208,1797779412010000000,1797779375019100000,3,not_selected,,,,,,,,,,,,
1203,1303,1210,1797779412030000000,1797779375039100000,2,dropped,1,0.8802,2949.2,1174.9,60.0,24.0,2787,994,384,384,,crop_pool_exhausted
```

## Unselected frames have a row

The ledger has one row per camera frame of the recording window, including frames on which the
region had no selected box. Those rows have `crop_state` `not_selected` and every selection, crop
and index cell empty. The subject_crop stream itself does not encode them: the stream manifest's
`unselected_frame_policy` is `not_encoded`.

Why every frame gets a row:

- The stream manifest README already assumes it: `crop_metadata` is "per camera frame of the
  window, like today's `Cam<serial>_crop_meta.csv`".
- The manifest's counters can be checked from the ledger alone: `encoded` rows = `frame_count`
  (= `metadata_rows`), `not_selected` = `source_frames_skipped_by_policy`, `dropped` =
  `source_frames_dropped`, and the row count = `master_frames_in_window`.
- A lookup of (R, r) always finds a row. A missing row is a defect, never "not selected".
- The cost is small: about 40 bytes per empty row, at most about 7 MB for a 30-minute stream at 100 fps.

## What changed from v1

- **Rows keyed (`recording_frame_id`, `region_id`)**, joined by key, never by position. There is
  a row for every camera frame of the window, with no gap in `recording_frame_id`.
- **`crop_state`**: `encoded` (selected, encoded), `not_selected` (nothing encoded) or `dropped`
  (selected, but the crop never reached the encoder, and `drop_reason` says why). It replaces
  `has_detection`, `blank_frame`, v1's `crop_state` (`detected_crop` / `blank_no_detection`),
  `crop_rect_valid` and `detection_rect_valid`. There are no blank frames any more.
- **`source_detection_index`** names the selected box (yolo_event v6
  `regions[r-1].selected_source_detection_index`). `detection_*` and `detection_confidence` are
  that box.
- **`crop_x` / `crop_y`** are the origin columns named by the stream manifest's
  `per_frame_translation_v1` (`u = x - crop_x`, `v = y - crop_y`). `crop_w` / `crop_h` equal its
  `width_px` / `height_px`.
- **`stream_video_frame_index`** replaces `crop_video_frame_index` and
  `session_crop_video_frame_index`. It is the 0-based position among the stream's encoded frames
  across all clips. A v2 ledger is one stream-level file and is never split per clip. Clip rows
  are the stream's per-clip metadata files, joined by `recording_frame_id`.
- **Dropped constant columns**: `crop_rect_coordinate_space`, `crop_rect_layout`,
  `crop_rect_semantics`, the `detection_rect_*` equivalents, `detection_source` and
  `selection_policy`. The stream manifest's `source_to_stream` declares them once (window size,
  bounds, origin columns, `selection_rule`).
- **Kept as in v1**: `recording_frame_id`, `stream_frame_id`, `camera_frame_id`, `timestamp`
  (camera, ns) and `timestamp_sys` (host receive, ns). The event logs' `camera_timestamp` /
  `timestamp_sys_ns` names were not adopted, so v1 readers keep their column code.

## Join rule (yolo_event v6, pose_event v4, crop ledger v2, subject_crop stream)

The key is (`camera_serial`, `recording_frame_id`, `region_id`). For region r on recording frame
R:

- **This ledger**: the row R in the file of the subject_crop stream whose manifest
  `recording_key.region_id` is r.
- **yolo_event v6**: the line with `frame.recording_frame_id` R, entry `regions[r-1]`.
  - `selected_source_detection_index` = `source_detection_index`.
  - `detections[index]` gives `detection_x/y/w/h` and `detection_confidence`.
- **pose_event v4**: the line with `frame.recording_frame_id` R, entry `regions[r-1]`.
  - `subject_crop` = (`crop_x`, `crop_y`, `crop_w`, `crop_h`).
  - Status `no_selection` happens exactly when the row is `not_selected`.
- **subject_crop stream**: only when `crop_state` is `encoded`.
  - The stream metadata has a row with `recording_frame_id` R.
  - That row is the video frame at `stream_video_frame_index`.
  - `not_selected` and `dropped` frames are absent from the stream.

## Rules jsonschema cannot state (checked by the writer and readers)

1. The header line is exactly the one above.
2. `recording_frame_id` ascends with no gap, and the rows span the recording window of the
   camera's master frame journal: row count = `master_frames_in_window`.
3. `region_id` is the same on every row and equals the manifest's `recording_key.region_id`.
4. Row counts by `crop_state` equal the manifest counters (`encoded` = `frame_count` =
   `metadata_rows`, `not_selected` = `source_frames_skipped_by_policy`, `dropped` =
   `source_frames_dropped`).
5. `stream_video_frame_index` runs 0, 1, 2, ... over the `encoded` rows in order, and the
   stream's metadata row at that position has the same `recording_frame_id`.
6. `source_detection_index` equals the yolo_event v6 selection for (R, r), and is null exactly
   when that selection is null. `detection_*` and `detection_confidence` equal that detection.
7. `crop_w` / `crop_h` equal the manifest's `source_to_stream` size. The window lies inside
   `source_to_stream.bounds` (the region's `stream_rect`) and is centred on the selected box's
   centroid before clamping, with integer origin `int(cx) - size/2`.
8. The crop columns equal pose_event v4 `regions[r-1].subject_crop` for R.

The schema itself enforces which cells are null for each `crop_state`:

- `not_selected`: all selection and crop cells are empty.
- `encoded`: they are all set, with an index and no `drop_reason`.
- `dropped`: they are all set, with no index and a `drop_reason`.

## Files

- `valid/` (8 rows):
  - (1200, 1..4) `encoded`: the yolo_event v6 `frame_four_larvae_assigned` boxes;
  - (1201, 3) `not_selected`: one region lost;
  - (1400, 1) `not_selected`: no selection on the frame (yolo_event v6 `frame_no_detections`);
  - (1202, 4) `encoded`, with the window clamped to the right edge of region 4's `stream_rect`
    (`crop_x` 4128);
  - (1203, 2) `dropped`.
- `invalid/` (19): each breaks exactly one rule, which its file name states.

Windows were computed from the boxes and from the `stream_rect`s of
`tools/fixtures/arena_group_v1/valid/four_dishes.json`. Indices into the stream and frames
1201-1203 are illustrative. The matching pose lines are in `tools/fixtures/pose_event_v4`.

Verification:

- jsonschema `Draft202012Validator`, with a `referencing.Registry` over
  `docs/schemas/*.schema.json` keyed by `$id` and file name: 8/8 valid pass and 19/19 invalid are
  refused, each for its named rule.
- The `tools/schema_codegen/codegen.py` reader, compiled in a scratch driver, agrees on all 27,
  and the valid rows round-trip.
- Not wired into CMake or a `tools/*_tests.py` yet. A CSV-to-row parser for the test is not
  written either.

## Open questions

Palette:

- Is a row per camera frame, including `not_selected`, what Palette wants? It answers the stream
  manifest README's open question: "every frame (draft) or only encoded frames".
- Is CSV identified by its header line (as v1) enough, or should a v2 file carry its version
  explicitly? Options are a `schema_version` column, a sidecar, or JSONL with a header line like
  the event logs. The stream manifest's file role tells a reader which format to expect, but not
  the version.
- `stream_video_frame_index` counts across clips. Is a clip-local index also needed, or does the
  per-clip stream metadata cover that?

Citrus:

- None directly. Citrus reads selections live from SHAMAN v2, not from the ledger.

Transfer sealer (pancake-plate):

- Four ledgers per camera instead of one. Each is listed in its stream manifest. Does the
  realtime_products `crop_ledger_session` role still apply, or do the files live only under the
  stream manifests?

Orange (not partners):

- `dropped` covers drops Orange sees before submission: `crop_pool_exhausted` and
  `push_slot_unavailable` are examples, not an agreed list. If the external recorder drops a
  submitted frame (`encode_dropped`), the ledger row already says `encoded`, the stream's frame
  identity proof fails, and the stream seals as failed. Should the finalizer rewrite such rows as
  `dropped` instead?
- Should a `dropped` frame still get a pose result? The draft says yes, because pose ran on the
  device crop, which is independent of the encoder.
