# Camera delivery v1 fixtures (DRAFT)

Documents for the `orange.camera_delivery` v1 draft
(`docs/schemas/orange_camera_delivery_v1.schema.json`, 2026-12-20, arena groups design doc Phase 1).
Orange does not write this file yet. Palette, Citrus and the transfer sealer (pancake-plate) have
not agreed to it. It answers the stream manifest v1 open question "where do the parent's declared
outputs live, and in what schema" with a proposal.

## Purpose

One document per camera per recording: the camera's parent declaration. The transfer sealer needs
it to tell a region declared failed from an undeclared or missing file, and Palette needs it to
decide, per camera, what is a delivery-level fault and what is a per-region refusal.

It holds:

- **Identity**: `session_id` (`recording_session.json` `session_id`), `camera_serial`,
  `start_snapshot_sha256` (the sealed `recording_snapshot_start.json`), and `supersedes_sha256`
  (null for the first delivery; a repaired delivery names the one it replaces).
- **Group**: `arena_layout` (`arena_group` or `single_dish`, as the geometry contract v4) and
  `arena_group`: `arena_group_id`, `fit_sha256` (the group-fit digest), `region_count`,
  `region_ids`.
- **Scope**: `file_name_prefix` (`Cam<serial>_`) and `directories` owned by this camera. Together
  they say which files of the recording are this camera's, so "undeclared file" is decidable.
- **Frame window**: `master_frames_in_window` and the first and last `recording_frame_id`, from
  the master frame journal; every child counts against it.
- **Empty background**: the attached capture (`capture_id`, descriptor sha256) or null.
- **Camera files**: named slots for the files the intake checks one by one: `yolo_event_log`,
  `pose_event_log`, `arena_group_fit`, `context_image`, `empty_background_image`,
  `master_frame_journal`, `crop_ledger`. Each slot has a path, `exists`, size, sha256 and
  `content_schema`. A missing file is declared with `exists: false`, never left out. A slot is
  null when the camera has no such file by design.
  - For an `arena_group` camera, the YOLO log is v6 and the pose log v4.
  - `crop_ledger` (today's `Cam<serial>_crop_meta.csv`, crop ledger v1) is for `single_dish`
    cameras only. An arena-group camera's ledgers are `orange.crop_ledger` v2, one per
    `subject_crop` stream, and its stream manifest lists them.
- **Other files**: everything else in scope that no child stream lists: perf, diagnostic,
  recorder logs, master acquisition evidence, and for `single_dish` cameras the full-frame and
  crop media of `recording_session.json` `recording_outputs`.
- **Regions**: `region_id`, `arena_id`, and `declared_outcome` per region.
- **Children**: two per region, keyed (`arena_group_id`, `region_id`, `stream_kind`). Each has
  its `stream_id`, its `orange.stream_manifest` v1 path and sha256, its `declared_outcome`, and
  its `failure` (`reason_code`, `container_state`, copied from the manifest; null when finalized).

## Where and when

- **Path**: `Cam<serial>_camera_delivery.json` at the recording root. It is in its own camera's
  scope by prefix and lists every file in that scope except itself.
- **Found by**: `recording_session.json`, which should name each camera's delivery by path and
  sha256. That needs a session-manifest change, which is not drafted here.
- **When**: the finalizer writes it after every recorder of the camera has exited (finalized or
  failed) and every stream manifest is written. It hashes the per-frame logs, so the standing rule
  applies: it is written after `LogWriter::SealFolder`, like `realtime_products`, and before
  `recording_session.json`. The transfer sealer reads it later. Orange never rewrites it.
- **Every camera gets one, `single_dish` included (recommended).** A `single_dish` camera has
  `arena_group`, `regions` and `children` null, and lists its media under `other_files`. Its media
  stay declared in `recording_session.json` as today. The undeclared-file rule and the reader are
  then the same for every camera, and a mixed recording (group and single-dish cameras side by
  side) needs no special case.

## How the sealer and Palette use it

The intake rule (Palette, intake-workflow, Jeremy 2026-12-20), mapped to fields:

| Intake rule | Fields |
| --- | --- |
| Palette identity: one recording per arena stream, keyed (session, camera_serial, arena_group_id, region_id). Palette mints the id. | `session_id`, `camera_serial`, `children[].arena_group_id`, `children[].region_id`. Each child manifest carries the same `recording_key`. No minted id anywhere (`minted_recording_id_present` is refused). |
| Delivery fault: an undeclared file. | Files in `scope` minus (camera slots and `other_files` with `exists` true, the child manifests, their files with `exists` true, and this document). If anything is left over, the whole camera delivery is refused. A file in no camera's scope that the sealer's recording-level profile does not name refuses the whole recording. |
| Delivery fault: a declared output is missing. | A child manifest that is absent or whose sha256 differs from `manifest_sha256`. A camera slot or other file with `exists` false. A file listed with `exists` true that is absent or whose digest differs. |
| Delivery fault: the region_count or region_id set differs from the parent's. | `arena_group.region_count` and `region_ids`, compared against `regions[]`, `children[]`, the group fit's `regions[]` and the YOLO v6 header's `arena_group.region_count`. |
| Delivery fault: a bad camera-level file (YOLO log, arena_group.json, context image, background). | The `camera_files` slots. `content_schema` says what each holds (for an `arena_group` camera, the schema enforces `orange.yolo_event` v6 and, when pose is on, `orange.pose_event` v4). |
| A region declared failed gets no recording row. | `regions[].declared_outcome = failed`. The refusal recorded on the parent is `region_id` plus a Palette code; the `children[].failure.reason_code` values say why. |
| A region declared finalized but refused at admission gets no row. | `regions[].declared_outcome = finalized`. The read-only admission pass checks that region's two manifests; a refusal is recorded on the parent with `region_id` and a code. |
| The parent row is always written once the delivery checks pass. | Everything at camera level. Detections no single region holds stay in the YOLO log and belong to the parent. |
| Publish: parent, admitted regions and refusals in one all-or-none step. | No field. This document plus the child manifests are the whole input to the read-only pass. |
| Supersede re-imports the whole camera delivery. | A repair writes a new delivery with `supersedes_sha256`. The delivery's sha256 is the unit. |

## Rules jsonschema cannot state (checked by the writer and readers)

These are also in the schema description.

- **Scope**
  - `file_name_prefix` is `Cam` + `camera_serial` + `_`.
  - A file is this camera's when its base name starts with the prefix or it lies under one of
    `directories`. Directories of two cameras never nest or overlap.
  - Every path this document or its children list lies in scope.
  - The sealed files in scope are exactly the declared ones (see the table above).
  - A file listed with `exists` false is absent.
- **Paths**: every `relative_path` is unique across `camera_files`, `other_files`, the child
  manifests and their files.
- **Group**
  - `arena_group.fit_sha256` equals `camera_files.arena_group_fit.sha256`. That file is an
    `orange.arena_group` v1 with the same `arena_group_id` and `camera_serial`.
  - `region_ids` are ascending, unique, exactly 1..`region_count`, and equal the fit's region ids.
  - The YOLO v6 `session_header.arena_group` names the same id, `group_fit_sha256` and
    `region_count`, and its `group_fit_relative_path` equals `camera_files.arena_group_fit`'s
    path. The pose v4 header does the same when pose is on.
- **Regions**
  - `regions[]` lists each region id once, ascending, with the fit's `arena_id`.
  - A region is `finalized` exactly when both of its children are.
- **Children**
  - There is exactly one child per (`region_id`, `stream_kind`) for every region and both kinds:
    2 x `region_count` children, ordered by region, then `arena_region` before `subject_crop`.
  - Every child's `arena_group_id` equals the group's.
  - `manifest_sha256` is the sha256 of the raw bytes at `manifest_relative_path`.
  - That manifest's `recording_key`, `stream_kind`, `stream_id`, `outcome`,
    `start_snapshot_sha256`, `arena_group.fit_sha256` and failure equal the child's and this
    document's.
  - `stream_id` is unique.
  - The set of children equals the arena outputs the start snapshot declared for the camera.
- **Frame window**
  - `master_frames_in_window` equals every child manifest's `counters.master_frames_in_window`
    (where counters are not null) and the master journal's count for the window.
  - The first and last ids are null exactly when it is 0.
- **Camera files**
  - `content_schema` matches the slot.
  - `crop_ledger` is a `single_dish` camera's v1 ledger only.
  - `empty_background_image` is null exactly when `empty_background` is null.
  - The context and background images have the fit's source frame size.
- **Other files**: `clip_index` is set only for `full_frame_output` and `crop_output`, and runs
  0..K-1 with the recording's clips.

The schema itself enforces the following:

- For an `arena_group` camera: `arena_group`, `regions`, `children`, the YOLO log (v6), the fit
  file, the context image and the master frame journal are present; the pose log, if any, is v4;
  `crop_ledger` is null.
- For a `single_dish` camera: `arena_group`, `regions`, `children`, the fit file and the context
  image are null.
- `failure` is null exactly when a child is finalized.
- sha256 and size are null exactly when `exists` is false.

## Files

- `valid/` (5 files):
  - `four_regions_finalized`: Cam2010093, `group_1`, four regions, eight children all finalized.
    The fit and the context image are under `Cam2010093/`, and the streams under
    `arena_streams/` (see the layout note below).
  - `region_4_failed_recorder_crash`: the region 4 `arena_region` recorder died on SIGSEGV
    (`recorder_crashed`, `no_moov_atom`). Region 4 is declared failed, its `subject_crop` is
    still finalized, and regions 1-3 are unaffected.
  - `region_4_subject_crop_failed_arena_kept`: the region 4 `subject_crop` recorder died on
    SIGSEGV (`recorder_crashed`, `no_moov_atom`) while its `arena_region` finalized. Region 4 is
    declared finalized (rule 4: the region follows its `arena_region`), and the crop child keeps
    `failed` with its failure block, so Palette records it as a failed product of region 4's
    recording.
  - `four_regions_no_background_no_pose`: no empty background attached and pose off, so those
    slots are null.
  - `single_dish_camera_rolling_clips`: Cam2010094 without a group. YOLO v5, pose v3, crop
    ledger v1, two rolling clips with full-frame and crop media under `other_files`, and
    `arena_group`, `regions` and `children` null.
- `invalid/` (23 files): each breaks exactly one rule, which its name states. Two refuse a
  group of one (Jeremy, 2026-12-20): `region_count_1_group_refused` and
  `regions_one_entry_group_refused` (`region_count` minimum 2, `region_ids` and `regions`
  minItems 2, `children` minItems 4). Each gives exactly
  one jsonschema error.

Everything under `valid/` validates and everything under `invalid/` fails, both in jsonschema
(Draft 2020-12, with a `referencing` registry over `docs/schemas/*.schema.json` keyed by `$id` and
by file name) and in the generated C++ reader. The valid files also round-trip through the C++
reader. Both checks run in `tools/arena_groups_schema_fixture_tests.{py,cpp}` (ctest).
`invalid/child_subject_crop_declared_outcome_missing` is the missing-output case beside the new
valid file: a crop declared with no outcome is not a failed crop, and refuses the whole camera
delivery (rule 4).

### Real digests and illustrative ones

These digests are real:

- `arena_group.fit_sha256` and the fit file's size are those of
  `tools/fixtures/arena_group_v1/valid/four_dishes.json`.
- Region 4's `manifest_sha256` values are the real sha256 of the stream manifest fixtures:
  - `arena_region_finalized_two_clips.json` (finalized `arena_region`);
  - `subject_crop_finalized_with_gaps.json` (`subject_crop`);
  - `arena_region_failed_recorder_crash.json` (the failed `arena_region`).
  - `subject_crop_failed_recorder_crash.json` (the failed `subject_crop`, in
    `region_4_subject_crop_failed_arena_kept` and the matching invalid file).
- `session_id`, `start_snapshot_sha256`, the empty-background descriptor digest and the master
  journal digest match what those manifests carry.

Every other digest, size and count is illustrative.

Only region 4's stream manifests exist as fixture files. Regions 1-3 name manifest digests with
no file behind them, so rule 5's cross-file check runs end to end on region 4 only. The fixture
set Orange proposes to agent-contracts will be bytes from a real fish-free run, with every
child's manifest included, the producing commit and SHA256SUMS (Palette, 2026-12-20).

The stream manifest fixtures do not list the recorder logs. This draft puts them in the parent's
`other_files` under the stream's directory, so they stay in the camera's scope.

**Layout note.** The fit has one path everywhere (h5 review, 2026-12-20):
`recording_geometry_assets/arena_groups/Cam2010093_group_1.json`, relative to the recording root,
listed in the geometry assets manifest (role `arena_group_fit`). Its base name starts with
`Cam2010093_`, so it is in this camera's scope by prefix. The streams are under
`arena_streams/Cam2010093_group_1_r<N>/`, which `scope.directories` lists with `Cam2010093`.

## Open questions

- **Transfer sealer (pancake-plate)**
  - Is the scope rule (name prefix plus owned directories) acceptable? The alternative is
    everything of a camera under `Cam<serial>/`. The other drafts are moving the fit there, but
    that changes today's flat layout for single-dish cameras and the rolling clip directories
    that all cameras share.
  - Should the sealer re-hash every declared file (today it hashes everything) or trust the
    declared digests and compare?
  - Which recording-level files does the parent-recording profile name, so that a file outside
    every camera's scope can be judged? Today: `recording_session.json`, the snapshots, clip
    manifests and indexes, Citrus artifacts and binding files.
  - How should the sealer find the deliveries: a `camera_deliveries.<serial>` entry in
    `recording_session.json` (proposed), or the file name only?
  - How should a failed stream's partial files be carried (sealed into the delivery, as drafted,
    or quarantined)?
  - The envelope's parent key today is (session, camera_serial),
    `orange_session_id_and_camera_serial_v1`. Does an arena-group delivery need a new parent
    profile, with children under the parent?
- **Palette**
  - Decided (Jeremy, 2026-12-20, relayed by Palette): a region follows its `arena_region`; a
    failed `subject_crop` is a failed product of the region's recording, not a dropped region.
  - Decided: an arena_group camera whose start snapshot's `session.rig_config` is not `pinned`
    with a rig_id refuses the whole camera delivery.
  - Answered by Palette (2026-12-20): `session_id` equals the sealer snapshot's
    `parent_key.recording_id` and the H5 binding's `recording_id` (Palette refuses otherwise);
    rig_id is read from the start snapshot's `session.rig_config.rig_id`; the file is required
    from a stated version on, never inferred from absence; per-region refusal records are
    Palette's own.
  - Refusal codes on the parent: which codes does Palette want? Should `declared_failed` carry
    the child's `reason_code`?
  - Is `supersedes_sha256` enough for supersede, or does Palette want a revision index?
  - Does Palette read the camera-level files' `content_schema`, or check each file itself?
- **Orange-side**
  - The start snapshot's per-camera declaration of arena outputs (the set that `children` must
    equal) is not drafted.
  - The context image: one at record start (draft), or also one at the end?
  - The file layout (`Cam<serial>/context_start.png`,
    `arena_streams/Cam<serial>_<group>_r<N>/`, `empty_background/Cam<serial>_median.png`) is
    illustrative.
