# Recording geometry assets manifest v3 fixtures (DRAFT)

Documents for the `orange.recording.geometry_assets` v3 draft
(`docs/schemas/orange_recording_geometry_assets_v3.schema.json`, 2026-12-20, arena groups
design doc Phase 1; Jeremy's go to draft on 2026-12-20). Orange does not write v3 yet. Palette
has not agreed to it.

`recording_geometry_assets/manifest.json` lists the exact-byte copies of the geometry evidence
the recording geometry contract references. Writer: `src/project.cpp` (`copy_asset`,
`record_failure`). v2: `docs/schemas/orange_recording_geometry_assets_v2.schema.json`.

## When Orange writes v3

Exactly when it writes geometry contract v4, i.e. some camera has `arena_layout`
`arena_group`. Every other recording keeps v2 byte for byte, so Palette's
`_verify_asset_manifest` keeps admitting single-dish sessions. The contract's
`materialized_assets.schema_version` is 3 in v4.

## What changes from v2

- **A single-dish camera** keeps its rows exactly as the v2 writer emits them: context
  `camera_serial` and `arena_id` plus the role's own keys. Its `scope.arena_by_camera` entry is
  also unchanged.
- **A group camera** has:
  - no `arena_by_camera` entry, since it has no camera-level arena;
  - an entry in the new `scope.arena_groups_by_camera`: `arena_group_id`, the fit's row path and
    sha256, `region_count` (2..16), and `regions` (region_id, well_id, arena_id);
  - exactly one row with role `arena_group_fit`, `required: true`, at
    `arena_groups/Cam<serial>_<arena_group_id>.json`, with context `region_id` null;
  - `context.arena_group_id` on every one of its rows. Camera-level rows (the fit, the v5 rim
    observation, the manifests) have `region_id` null and no `arena_id`. Per-region rows have
    that region's `region_id` and `arena_id`.
- **Paths.** Manifest paths are relative to the asset bundle root `recording_geometry_assets/`,
  as in v2. The contract's paths are relative to the recording root. So the contract path
  `recording_geometry_assets/arena_groups/Cam2010093_group_1.json` is the manifest row
  `arena_groups/Cam2010093_group_1.json`.
- **Closed.** v3 is closed; v2 was open. The keys the v2 writer already emits are declared,
  including `policy.selected_daily_registration_compact_assets_required` and the `declared_*`
  checksum fields. `context` stays open.

## Rules jsonschema cannot state (writer and readers)

- Binding to geometry v4:
  - `contract.schema_version` is 4, and the contract's `materialized_assets` names this file
    (sha256 of its raw bytes, `request_sha256` equal).
  - `scope.camera_serials` are the participating cameras.
  - `arena_by_camera` and `arena_groups_by_camera` split them by `arena_layout`.
  - Group scope equals `cameras.<serial>.arena_group` and the fit.
  - The `arena_group_fit` row's path, prefixed with `recording_geometry_assets/`, and its sha256
    equal `cameras.<serial>.arena_group.relative_path` and `.sha256`.
  - Every contract path under `recording_geometry_assets/` names a row with an equal sha256.
- A row's `region_id` is a region of its camera's group, with that region's `arena_id`.
- `arena_id` is unique across single-dish cameras and all regions.
- Row paths are unique.
- The counts are as in v2.
- A required `arena_group_fit` that fails to copy is a required failure (status `partial`), and
  that camera's arena outputs cannot be admitted.

## Files

- `valid/` (4 files):
  - `four_dish_group_camera`: Cam2010093 `group_1`. The rows are daily registration (3), the fit,
    the v5 rim observation and its manifest, and one per-region mask export per region. This
    matches geometry v4 `valid/four_dish_group_camera.json`.
  - `mixed_group_and_single_dish`: the same plus Cam2010094 (`arena_5`) with v2-shaped rows.
    This matches geometry v4 `valid/mixed_group_and_single_dish.json`.
  - `group_fit_copy_failed_partial`: the fit's copy failed. It appears in `failures`, and the
    status is `partial`.
  - `group_optional_images_partial`: optional per-region images requested; one copied, one
    failed.
- `invalid/` (21 files): each breaks one rule, which its name states, and gives exactly one
  jsonschema error.

Real digests: the fit's sha256 and size are those of
`tools/fixtures/arena_group_v1/valid/four_dishes.json`. The daily registration (`eeee…`) and
rim observation (`dddd…`) digests equal the geometry v4 fixtures' digests, which are
illustrative. Every other digest, size and host path is illustrative. The per-region mask export
role and path are illustrative too: the v2 writer has no per-region rows yet.

Both checks run in `tools/arena_groups_schema_fixture_tests.{py,cpp}` (ctest).

## Open questions (Palette)

- `_verify_asset_manifest` reads `scope.arena_by_camera` for every camera. In v3 a group camera
  is not there, so a v3 reader must also read `arena_groups_by_camera`.
- Answered (h5, 2026-12-20): a row is required exactly when geometry v4 references its file.
  - Unreferenced per-region files (review images, mask exports) stay optional, and a missing one
    refuses nothing.
  - A group camera's bound set is verified even when the selection is partial: the fit, the v5
    rim observation, and the registration pointer and active pointer. Any one missing or differing
    refuses the camera.
  - A referenced per-region file that is missing or differs refuses only that region's recording.
    A referenced camera-level file refuses the camera.
