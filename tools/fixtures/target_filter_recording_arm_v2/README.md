# Target filter recording arm v2 fixtures (DRAFT)

Documents for the `orange.analytics.target_filter_recording_arm` v2 draft
(`docs/schemas/orange_analytics_target_filter_recording_arm_v2.schema.json`, 2026-12-20, arena
groups design doc Phase 1; Jeremy's go to draft on 2026-12-20). Orange does not write v2 yet.
Citrus and Palette have not agreed to it.

## Where v1 lives

- Schema: `docs/schemas/orange_analytics_target_filter_recording_arm_v1.schema.json`, written by
  `src/target_filter_arm_record.h` (GUI and headless) at `recording_geometry_contract.json`
  `analytics_runtime.target_filter`.
- Rule: agent-contracts `citrus-orange/target_filter_v1_2026-12-01.md` (sections 1-7); Orange
  design `docs/orange_target_filter_design.md`; code `src/target_filter.h` (the device kernel
  already keeps a `RegionState` per region, and `Params::region_count` is fixed at 1).
- Palette pins v1 with `rule_version` 1 and `region_count` 1.

## What v2 says

- **When it is written.** Orange writes v2 only when the geometry contract is v4 (some camera
  has `arena_layout` `arena_group`). Every other recording keeps writing v1 byte for byte.
- **What stays v1.** The per-frame rule (contract section 1, steps 1-4), the states, the
  parameter object and its identity. `parameters.target_filter_version` stays 1: it names the
  per-instance rule. So `config_digest` and `config_hash_hex` are computed as in v1, and the same
  parameters give the same digest on every camera.
- **What changes: scope moves to each camera.** `cameras.<serial>` is one of two shapes:
  - `single_dish` with `rule_version` 1: v1's camera object plus `arena_layout`, one instance.
  - `arena_group` with `rule_version` 2: one independent instance per region. Each instance has
    the same parameters and applied values, its own state, and is fed only its region's
    selected box. That box is chosen among the detections assigned to the region
    (`orange.arena_assignment` v1) and kept by the camera spatial mask: the highest confidence,
    with ties going to the lowest raw index. This is `highest_confidence_lowest_index_v1`,
    exactly as in YOLO v6 `arena_group.selection_rule`.
  - A group entry also names `arena_group_id`, `group_fit_sha256` and `regions` (region_id,
    arena_id). `pixels_per_mm` is the fit's `transform.scale_px_per_mm`.
- **Per region, not per subject.** `instance_key` is the const `camera_serial_region_id_v1`. A
  later version may add a subject index (several larvae in one well) under a new key; v2 does
  not rule that out.
- **Enforce.** Enforce on a group camera needs a SHAMAN revision with one target block per
  region; revision 5 has one per camera. That revision is not drafted. Until it exists the arm
  refuses enforce when any camera is a group (status `failed`, see
  `valid/failed_enforce_with_group_camera.json`), and audit runs per region.
- **YOLO v6.** The header's `target_filter` block is this record's camera entry for its camera.

## Rules jsonschema cannot state (writer and readers)

- `cameras` holds exactly the participating cameras with a resolved spatial mask policy.
- Each camera's `arena_layout` equals geometry v4's.
- A group entry's `arena_group_id`, `group_fit_sha256`, `regions` (in order), `region_count` and
  `pixels_per_mm` equal geometry v4 `cameras.<serial>.arena_group` and the fit.
- Applied values are v1's formulas on `pixels_per_mm`.
- `arena_id` values are unique across the record.
- Enforce is refused with any group camera.

## Files

- `valid/` (5 files):
  - `group_audit_four_regions`: one group camera, Cam2010093 `group_1`, four regions. The fit
    digest is the real sha256 of `tools/fixtures/arena_group_v1/valid/four_dishes.json`, and
    `config_digest` is the real digest of the default parameters.
  - `mixed_group_and_single_dish`: the same, plus Cam2010094 as `single_dish`, rule_version 1.
  - `headless_armed_before_worker_start`: the headless status.
  - `failed_enforce_with_group_camera`: enforce refused because a camera is a group.
  - `off`: filter off.
- `invalid/` (20 files): each breaks one rule, which its name states, and gives exactly one
  jsonschema error.

Both checks run in `tools/arena_groups_schema_fixture_tests.{py,cpp}` (ctest).

## Open questions

- **Citrus:**
  - Answered (citrus-agent, 2026-12-20): keep `target_filter_version` 1, since the per-instance
    rule is unchanged. A reader never takes `config_digest` alone as a group camera's filter
    identity; it keys on `config_digest` + `rule_version` + `region_count`.
  - The per-region SHAMAN target block (the revision after 5) is yours to scope.
- **Palette:** admitting arm v2 is a reader change. For every single-dish recording v1 stays
  byte for byte.
