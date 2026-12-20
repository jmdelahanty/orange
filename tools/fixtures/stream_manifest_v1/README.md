# Stream manifest v1 fixtures (DRAFT)

Documents for the `orange.stream_manifest` v1 draft
(`docs/schemas/orange_stream_manifest_v1.schema.json`, 2026-12-20, arena groups design doc Phase 1).
Orange does not write this file yet. Palette, Citrus and the transfer sealer (pancake-plate) have
not agreed to it.

## Purpose

An arena-group recording has no full-frame video. Under each camera, every region (dish) of the
group fit has two encoded streams:

- `arena_region`: the fixed whole-dish rectangle (`stream_rect` of the `orange.arena_group` v1 fit),
  one encoded frame per camera frame.
- `subject_crop`: a fixed-size window that follows the detection assigned to that region
  (`orange.arena_assignment` v1). It is encoded only on frames that have such a detection.

Each stream gets one `stream_manifest.json`, written when the stream ends and sealed with the
recording. It holds:

- the identity key;
- the source image size and the declared source-to-stream transform;
- the group-fit digest and a copy of that region's fit values;
- the assignment rule;
- the encoder settings;
- the frame identity counters;
- the empty-background capture;
- every file of the stream with its sha256;
- the outcome: `finalized`, or `failed` with a reason.

## Identity rule

Jeremy and Palette decided on 2026-12-19: one Palette recording per arena. Palette mints the
recording id from `recording_key`, and only from it:

- `session_id`: the acquisition session, `recording_session.json` `session_id`;
- `camera_serial`;
- `arena_group_id`;
- `region_id`.

The manifest carries no minted id; the fixture `minted_recording_id_present` is refused. Both
streams of a region carry the same key, and `stream_kind` tells them apart. Identity comes only
from the sealed manifest. Readers never derive it from folder names, file names or `stream_id`.

## Sealing

The parent recording declares every stream as an output keyed
(`arena_group_id`, `region_id`, `stream_kind`), with the sha256 of its manifest.

- A `failed` stream seals as failed. Palette makes no recording row for it, and its siblings still
  admit.
- An undeclared or missing output refuses the whole delivery.
- After a recorder crash the MP4 has no moov atom. The manifest says `failed`, with
  `failure.container_state = no_moov_atom`. Files that exist are listed with `exists: true` and
  their digest; expected files that are missing are listed with `exists: false` and null size and
  digest. See `valid/arena_region_failed_recorder_crash.json`.

## Frame counts

`recording_frame_id` is shared by every stream of the camera and by its master frame journal.

- `arena_region` streams have one metadata row per camera frame and no gaps, so
  `frame_count_authority` is `stream_metadata`.
- `subject_crop` streams have gaps: `continuity_policy` is `encoded_subset` and
  `unselected_frame_policy` is `not_encoded`. Their `frame_count_authority` is
  `camera_master_frame_journal`.
- A detection that no single region holds belongs to the camera parent, never to an arena
  recording.

## Encoder

- `arena_region` uses the full-frame profile: VBR is enforced, and production uses HEVC p1, low
  latency, GOP 25.
- `subject_crop` is all-intra constant QP: `cqp` and `gop_length` 1 are enforced.
- `qp` is set only for `cqp`. `target_bps` and `max_bps` are set only for VBR or CBR.

## Rules jsonschema cannot state (checked by the writer and readers)

- **Group fit**
  - `arena_group.fit_sha256` is the sha256 of the raw bytes at `fit_relative_path`.
  - That file is an `orange.arena_group` v1 document with the same `arena_group_id` and
    `camera_serial` as `recording_key`, and with the same canvas.
  - `arena_group.region` equals, field for field, the fit's region whose `region_id` is
    `recording_key.region_id`.
- **Geometry**
  - `source` width and height equal the fit's `source_frame` size.
  - For `arena_region`, the `source_to_stream` offset and size equal `region.stream_rect`.
  - For `subject_crop`, `bounds` equals `region.stream_rect`, and the window is no larger than
    `bounds`.
  - Every rectangle lies inside the source frame, and every width and height is even.
- **Declaration**
  - `stream_id` is unique within the recording.
  - The parent's declared output for this key names this manifest's sha256.
- **Files**
  - `relative_path` values are unique and relative to the recording root, with no `..`. The schema
    also refuses any `..`.
  - `clip_index` values run 0..K-1, and each clip has exactly one video, metadata, keyframes and
    container_finalization file.
  - `summary` and `crop_metadata` have `clip_index` null.
  - A `subject_crop` stream has exactly one `crop_metadata` file, and an `arena_region` stream has
    none.
- **Finalized streams**
  - Every file exists.
  - The summary's `frame_identity_proof` is `passed`, and every video's finalization record is
    `complete`.
  - `frame_count` = `metadata_rows` = the sum of the clips' keyframe `total_frames`.
  - For `arena_region`: `frame_count` = `master_frames_in_window`. The schema enforces gaps,
    skipped and dropped = 0.
  - For `subject_crop`: `frame_count` + `source_frames_skipped_by_policy` +
    `source_frames_dropped` = `master_frames_in_window`.
- **Counters**
  - `first_recording_frame_id` and `last_recording_frame_id` are null exactly when `frame_count`
    is 0.
- **Failed streams**
  - An MP4 without a moov atom gives `container_state = no_moov_atom`, and that file is listed with
    `exists: true`.

## Files

- `valid/` (5 files):
  - `arena_region_finalized_two_clips`: region 4, rectangle at (2256, 2256), not at the origin;
    two 15-minute clips.
  - `subject_crop_finalized_with_gaps`: 177,674 of 180,000 frames encoded.
  - `subject_crop_finalized_no_frames`: the target was never assigned; first and last ids are
    null.
  - `arena_region_failed_recorder_crash`: SIGSEGV in clip 1; no moov atom; keyframes,
    finalization and summary are missing.
  - `subject_crop_failed_recorder_crash`: the region 4 crop recorder died on SIGSEGV; no moov
    atom; keyframes, finalization and summary are missing. Its region still admits from the
    `arena_region` stream (camera_delivery rule 4).
- `invalid/` (20 files): each breaks exactly one rule, which its name states.

Everything under `valid/` must validate and everything under `invalid/` must fail, in jsonschema
(Draft 2020-12, with `$ref`s resolved over `docs/schemas` by `$id`, as
`tools/empty_background_schema_fixture_tests.py` does) and in the generated C++ reader alike.
Neither test is wired into CMake yet.

`arena_group.fit_sha256` is the sha256 of `tools/fixtures/arena_group_v1/valid/four_dishes.json`
at the time of writing. The region values are copied from that fixture. Every other digest, size
and count is illustrative.

## Open questions

- **Palette**
  - Does a Palette recording hold both streams of a region (`arena_region` and `subject_crop`)
    under the one minted id? This draft assumes it does.
  - Is `session_id` (`recording_session.json`) the acquisition session id Palette wants, or does
    it want the master journal's `producer_instance_id` / `stream_generation` too?
  - Must the subject crop's `crop_metadata` (origin and assigned detection per camera frame) cover
    every camera frame of the window, or only encoded frames? The draft assumes every frame, like
    today's `Cam<serial>_crop_meta.csv`.
  - The subject crop follows the region's selected box (`highest_confidence_lowest_index_v1`, the
    same rule as the yolo_event v6 draft). When the target filter is on, should it follow the
    filter's output instead? Ask Palette and Citrus.
  - Is the crop window clamped to the region's `stream_rect` (draft) or to the source frame?
  - Does a stream with zero encoded frames (`subject_crop_finalized_no_frames`) admit as a
    finalized recording, or should it be a third outcome?
- **Transfer sealer (pancake-plate)**
  - Should the manifest's file digests be trusted as declared, or re-hashed at seal time? Today
    the sealer hashes everything.
  - How should a failed stream's partial files be carried: sealed into the delivery, or quarantined?
  - Where does the parent's declared-outputs list live (start snapshot or finalized session), and
    what is its schema? It is not drafted yet.
  - Rolling clips: one manifest per stream spanning all clips (draft), or one per clip?
- **Orange-side**
  - The file layout (`arena_streams/Cam<serial>_<group>_r<N>/...`, `arena_groups/...`) is
    illustrative.
  - Lossless subject crops (QP unset today means lossless) have no `cqp` QP value yet. Decide
    whether they are `cqp` with `qp` 0 and tuning `lossless`.
