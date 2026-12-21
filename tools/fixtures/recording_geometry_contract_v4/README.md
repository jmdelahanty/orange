# Recording geometry contract v4 fixtures (DRAFT)

Documents for the `orange.recording.geometry_contract` v4 draft
(`docs/schemas/orange_recording_geometry_contract_v4.schema.json`, 2026-12-20, arena groups design
doc Phase 1). Orange does not write v4 yet. Palette and Citrus have not agreed to it.

## When Orange writes v4 (version gating)

Orange writes v4 only when at least one participating camera has `arena_layout` `arena_group`. A
recording with no group camera keeps writing v3 byte for byte, so Palette's v3 reader keeps
admitting single-dish sessions until it ships a v4 reader. The same recording writes subject
confirmation v3 and `physical_registration_geometry` v2; without a group camera it writes
confirmation v2 and v1.

`valid/single_dish_v3_observation.json` is a v4 document with no group camera. Orange never writes
it (it would write v3); it stays to show that a single-dish camera's entry is unchanged inside v4.

## What changed from v3

v3 is itself a draft (agent-contracts `orange-palette/dish_rim_registration_v4`). It is v2 plus rim
observation v4 acceptance and the declared `freshness` block. v4 keeps all of v3 and adds arena
groups.

- **`cameras.<serial>.arena_layout`**: `single_dish` or `arena_group`. Absent means
  `single_dish`. A camera without it keeps exactly the v3 shape, so the contract stays backward
  compatible camera by camera: see `valid/single_dish_v3_observation.json`, and the second camera
  of `valid/mixed_group_and_single_dish.json`.
- **`cameras.<serial>.arena_group`**: required for `arena_group`, forbidden otherwise. It carries:
  - `arena_group_id`;
  - `relative_path`, the sealed copy of the fit relative to the recording root (the bundle root).
    It is always `recording_geometry_assets/arena_groups/Cam<serial>_<arena_group_id>.json` (the
    schema's pattern), and the file is listed in `recording_geometry_assets/manifest.json`
    (`orange.recording.geometry_assets` v3, draft, written only beside contract v4) with role
    `arena_group_fit` and `required: true`, so Palette's asset-manifest check covers it. Manifest
    rows are relative to the asset bundle root, so the row's `relative_path` is
    `arena_groups/Cam<serial>_<arena_group_id>.json`. `materialized_assets.schema_version` is 3.
    Citrus, 2026-12-20: sessions move, so no absolute host path in a sealed record; the absolute
    path is only in the START handoff to Citrus;
  - `sha256` of the file's raw bytes. This is the group-fit digest;
  - `registration_id`;
  - `part`: `part_id` and `layout_sha256`;
  - `canvas`: `canvas_id` and `canvas_sha256`. `canvas_id` must equal
    `selection.selected_canvas_name` (a fit is valid only on the selected canvas). The group
    fixtures now select `omnifin0_arena_groups_16`, the canvas the fit names;
  - `assignment_rule`: `orange.arena_assignment` v1;
  - `region_background`, a const;
  - `regions`, keyed by the decimal `region_id`.
- **Physical registration of a group camera.** Its snapshot entry (under both
  `cameras.<serial>.physical_registration` and `physical_registration_geometry.cameras.<serial>`)
  is a `registeredWellGroup`. That is the snapshot of a rim observation v5:
  - `artifact_schema_version` 5;
  - `registration_id`;
  - one `acceptance`;
  - `wells[]` with each well's accepted inner rim and mask;
  - `gating_semantics` `orange_arena_assignment_v1_against_arena_group`.

  A group camera has no camera-level `arena_id`; each region carries its own. A single-dish camera
  must have a v3/v4 entry, and a group camera a v5 entry. `rimSnapshotEntry` is a `oneOf` of the
  two entry types; the artifact version tells them apart.
- **Background.** Each region's background is the camera's one full-frame empty-dish median.
  `region_background` is the const `camera_full_frame_median`, and there is no per-arena background
  file.
- **Palette identity.** One Palette recording per arena stream, keyed by (acquisition session,
  `camera_serial`, `arena_group_id`, `region_id`). Palette mints the id; Orange does not. Every key
  part is in this file.
- **`cameras.<serial>.daily_registration_geometry` has per-region entries for a group camera**
  (revised 2026-12-20 after Citrus's answer, below). The entry is now a `oneOf` of two versions of
  `orange.recording.daily_registration_camera_geometry`, told apart by `schema_version`:
  - **v2** (`dailyRegistrationDishEntry`): the single-dish entry, unchanged. Its `registration`
    keeps `source_path` (absolute) and `sha256`, and its `recording_snapshot_entry` is a v3/v4
    `registeredDishMask`.
  - **v3** (`dailyRegistrationGroupEntry`, closed object): for an `arena_group` camera.
    - `schema_id`, `schema_version` 3, `status` `resolved`, `mode`
      `selected_daily_registration`, and `registration_id` (the Citrus daily registration set's
      id, as in v2).
    - `registration`: Citrus's `registration.json` as a `relative_path` plus `sha256`. There is
      no absolute path.
    - `recording_snapshot_entry`: the `registeredWellGroup` snapshot of the one v5 rim
      observation.
    - `regions`, keyed by the decimal `region_id`. Each is a `dailyRegistrationRegion` (closed):
      - `region_id` (1..16), `well_id` and `arena_id`;
      - `rim_center_camera_px` `{x, y}`: the observation centre. This is the group similarity
        transform evaluated at the well's nominal centre, not the well's own fitted centre;
      - `rim_center_rule`: the const
        `orange_arena_group_transform_at_nominal_well_center_v1`;
      - `observed_rim_radius_camera_px`: the fitted radius;
      - `rim_observation`: `artifact_id`, `artifact_schema_id`, `artifact_schema_version` 5,
        `relative_path` and `sha256`.

    The field names follow Citrus's daily registration observation (`rim_center_camera_px`,
    `observed_rim_radius_camera_px`, `rim_observation`).

  A camera `allOf` rule ties the version to the layout: `single_dish` (or no `arena_layout`) needs
  v2, and `arena_group` needs v3. The entry stays optional, as before.

  Relative paths use the same pattern as `arena_group.relative_path`: '/' separated, no leading
  '/', and no '..'. They are relative to the recording root (the bundle root). The Citrus
  cross-check matches the registration and each region's `rim_observation` by sha256 (and
  `artifact_id`), never by path. In the fixtures they name
  the copies under `recording_geometry_assets/` that Orange already materializes:
  - `cameras/Cam<serial>/daily_registration/rim_observation/observation.json`;
  - `daily_registration/registration.json`.
- **The top-level `daily_registration_geometry` (resolver) block is v3 and required.** The real
  writer always emits it (`src/citrus_recording_geometry.cpp`, `resolve_daily_registration_geometry`)
  and Palette's loader requires it. v3 is v2 plus:
  - `arena_layout` on every `cameras.<serial>` record (required);
  - a `single_dish` record keeps v2's fields: camera-level `arena_id` and, when resolved, a
    `registeredDishMask` `recording_snapshot_entry`;
  - an `arena_group` record has no `arena_id` and no `recording_snapshot_entry`. It carries
    `arena_group_id`, `arena_group_sha256`, `regions` (one Citrus target per region, keyed by the
    decimal `region_id`, each with `region_id`, `well_id`, `arena_id`, `status`,
    `registration_target`, `errors`) and, when resolved, `recording_snapshot_group_entry` (the
    `registeredWellGroup`).
  Every valid fixture now carries this block. `single_dish_v3_observation` has `base_only` (no
  daily selection), as the writer emits it.
- **`physical_registration_geometry` is v2**: v1 plus well-group entries (no `arena_id`) for
  group cameras. A v1 reader assumed every entry has an `arena_id`.
- **A region's dish mask is its fitted circle** (`center_x_px`, `center_y_px`, `radius_px` in
  `arena_group.regions`, equal to the v5 well's accepted circle). `rim_center_camera_px` is the
  centre Citrus registered (transform at the nominal well centre), for the cross-check only.

### Citrus's answer (citrus-agent, 2026-12-20, from Citrus main 2425df7)

> Group parts go through Citrus's daily registration set, because that's where Citrus gets each
> arena's translation. No new shape is needed on Citrus's side: targets and observations are
> already keyed by (arena_id, camera_id), so four arenas on one camera are four targets. Per arena,
> give the observation centre as the group transform evaluated at that well's nominal centre, the
> fitted radius, and the rim_observation evidence (v5 path + sha256) plus a well_id. So
> daily_registration_geometry needs per-region entries, i.e. v5 entries.

Also from Citrus: any record that gets sealed uses paths relative to the recording root,
never absolute ones. The v3 entries follow that rule. The v2 entries keep their absolute paths
unchanged.

### Restated in the generator's subset

Contract v2 and v3 do not pass `tools/schema_codegen/codegen.py`. v4 must pass it, so these parts
are restated. The documents they admit are the same, except where noted.

- **The live-pipeline `oneOf` of `registeredDishMask`** (mode absent, off/audit, `gate_only`,
  `gate_and_input_mask`) is now two if/else rules:
  - mode absent, off or audit: the pipeline flag is `false`; otherwise it is `true` and
    `active_in_orange_neural_input_mask` is required;
  - mode absent, off, audit or `gate_only`: the input-mask flag is `false`; otherwise it is `true`.

  One v3 rule is lost to the schema and is now checked by readers: an off/audit entry must carry
  `active_in_orange_neural_input_mask`. The generator cannot test whether a key is present in an
  `if`.
- **`if` blocks no longer list `required`.** The keys they test are required anyway.
- **Patterns.** sha256 patterns end in `(?![\s\S])` instead of `$`, which used to admit a trailing
  newline.
- **Radii** are `minimum: 1`, where v3 had `exclusiveMinimum: 0`, as in arena_group v1.
- **The acceptance branches** are local `$defs` (`operatorReviewAcceptance`,
  `qualityGateAcceptance`) instead of fragment `$ref`s into rim observation v4.
- **The gate requester.** The operator branch's requester is `orange.requester.v1`; an enclosing
  rule pins it to transport `gui_panel`. A quality_gate evaluation's requester is pinned to
  `local_control_socket` the same way.
- **The quality_gate evaluation is checked less strictly.** v3 checks it against the whole
  `orange.calibration.dish_rim_gate_evaluation` v1. v4 constrains only its identifying fields:
  `schema_id`, `schema_version`, `gate_id`, `gate_version`, `outcome` (accepted), `camera_serial`
  and `requester`. The reason is that evaluation v1 is not in Orange's `docs/schemas` yet; it is
  on the unpushed dish-registration branch and in agent-contracts. Once it lands, the v4 entry for
  a v4 observation should `$ref` it.

## Copy, not reference, for region values

Every region's `well_id`, `arena_id`, fitted circle (`center_x_px`, `center_y_px`, `radius_px`),
`centroid_gate_outset_px` and `stream_rect` are **copied** from `arena_group.json`, with the same field
names and values, and the file's `sha256` is pinned beside them.

Why copy:

- The fit file is sealed in the bundle (listed in the assets manifest), but a reader should not
  need to open it to build each arena's identity and mask.
- With a copy, the sealed recording-start snapshot (which binds this file by sha256) is enough to
  build each arena stream's identity and mask. Nothing has to be fetched from an Orange calibration
  path that may be gone by intake.
- The digest still binds the copy to the file. A reader that has the file checks equality, and any
  difference is an error.

Fit evidence is not copied: `rim_coverage`, `free_minus_known_radius_px`, `residual_px`, the
transform and the limits. It is in the file and in the rim observation v5.

## Rules jsonschema cannot state (checked by the writer and readers)

- **Bindings across files:**
  - `arena_group.canvas.canvas_id` equals `selection.selected_canvas_name`;
  - every stream manifest and the camera delivery of a group camera name the same
    `arena_group_id` and fit sha256 as `cameras.<serial>.arena_group`;
  - the resolver record's `arena_group_id`, `arena_group_sha256` and regions equal
    `cameras.<serial>.arena_group`'s, and its `recording_snapshot_group_entry` equals the
    per-camera daily entry's `recording_snapshot_entry`;
  - the file at `relative_path` is the one the assets manifest lists, with the same sha256.
- **At least two regions (decided by Jeremy, 2026-12-20).** A well group's `wells` also has at least two entries (`invalid/well_group_one_well_refused.json`). A single dish uses `arena_layout` `single_dish`; a
  one-region group is refused (`minProperties: 2`), so a group of one never mints a different
  Palette id from the same dish recorded as single-dish (Palette's Q4 choice, 2026-12-20).
- **Region values and keys:**
  - each region equals `arena_group.json`'s region of the same `region_id`, and the file's raw
    sha256 equals `arena_group.sha256`;
  - each region's key is its decimal `region_id`;
  - `region_id` values run 1..N.
- **Uniqueness:**
  - `well_id` and `arena_id` are unique across a camera's regions;
  - `arena_id` is unique across the recording's cameras and regions.
- **Region geometry:**
  - `stream_rect` width and height are even, and the rectangle lies inside the frame;
  - no two regions' detection circles (`radius_px` + `centroid_gate_outset_px`) touch or overlap.
- **The group and the v5 entry agree:**
  - `arena_group.registration_id` equals the v5 entry's `registration_id`;
  - the v5 entry's `wells[].well_id` are exactly the regions' `well_id`s;
  - each well's accepted circle equals its region's circle.
- **A group camera's daily registration (v3 entry):**
  - each `regions` key is the decimal `region_id`;
  - the `region_id`s, `well_id`s and `arena_id`s are exactly those of
    `cameras.<serial>.arena_group.regions`, region by region. That makes one Citrus target per
    region, keyed by (`arena_id`, camera serial);
  - `observed_rim_radius_camera_px` equals the region's `radius_px` (the fitted radius, which is
    also the v5 well's accepted radius);
  - `rim_center_camera_px` is `arena_group.json`'s `transform` (rotate `rotation_deg`, scale
    `scale_px_per_mm`, translate `translation_x_px`/`translation_y_px`) applied to
    `part.wells[well_id]` (`center_x_mm`, `center_y_mm`). The file is the one at
    `arena_group.relative_path`, with sha256 equal to `arena_group.sha256`. So this centre's
    distance from the region's fitted centre is that region's `residual_px`;
  - every region's `rim_observation` names the same file (one v5 observation per camera). Its
    `artifact_id` equals `recording_snapshot_entry.artifact_id`, and its `wells[]` hold the
    region's `well_id`;
  - `recording_snapshot_entry.registration_id` equals `arena_group.registration_id`, and its
    `wells[].well_id` are the regions' `well_id`s;
  - `registration_id` is the Citrus set's id. It is not compared with the rim observation's
    `registration_id`.
- **Rules kept from v2/v3:**
  - an off/audit entry carries `active_in_orange_neural_input_mask`;
  - a v4/v5 entry carries the observation's acceptance verbatim, and a v3 entry carries none;
  - the two per-camera copies are identical.
- **Absent acceptance.** An entry with no `acceptance` also trips both basis rules. JSON Schema's
  `if` holds on an absent value, and the generator's `if` cannot require presence. This is harmless
  but noisy: see `invalid/well_group_entry_acceptance_missing.json`.

## Fixtures

`check`: everything under `valid/` must validate and everything under `invalid/` must fail.
Validated with jsonschema `Draft202012Validator`, with `$ref`s resolved through a
`referencing.Registry` over `docs/schemas/*.schema.json` by `$id`. Each invalid file breaks exactly
one rule, which its name states.

- `valid/` (5):
  - `four_dish_group_camera` (operator_review);
  - `four_dish_group_quality_gate`;
  - `mixed_group_and_single_dish`: 2010093 as a four-well group, plus 2010094 as a plain v3-shape
    camera with a v4 quality-gate entry. 2010093 carries a v3 (per-region) daily entry, and 2010094
    a v2 daily entry;
  - `mixed_group_and_v6_single_dish`: `mixed_group_and_single_dish` with 2010094's entries from a
    rim observation v6 (DRAFT): `artifact_schema_version` 6 and the gate v2 single-dish evaluation
    of `tools/fixtures/dish_top_rim_observation_v6/valid/quality_gate_palm2f_c1_measured_copy.json`
    (camera serial set to 2010094). `registeredDishMask` admits 3, 4 and 6 (2026-12-20);
  - `single_dish_v3_observation`: the v3 operator fixture with `schema_version` 4 (never written
    by Orange, see version gating).

  The three group fixtures each carry a v3 daily entry for 2010093.
- `invalid/` (46): the 28 earlier files, 11 that each break one daily-registration rule, 5
  added with the h5 review (2026-12-20), `well_group_one_well_refused` (a well group has at
  least two wells; Jeremy, 2026-12-20) and `single_dish_v6_entry_without_acceptance` (a v6 entry,
  like a v4 one, carries the observation's acceptance). `region_centroid_gate_outset_missing` was
  `region_dead_zone_inset_missing` before the wall rule changed. The h5 additions:
  - `daily_resolver_missing`: no top-level `daily_registration_geometry`;
  - `daily_resolver_schema_version_2`;
  - `daily_resolver_group_camera_with_arena_id`: a group resolver record with a camera-level
    `arena_id`;
  - `physical_registration_geometry_version_1`;
  - `arena_group_relative_path_outside_assets`: the old `Cam2010093/arena_group.json` path.

  The 11 daily-registration files
  are copies of `valid/mixed_group_and_single_dish.json` with one change:
  - `daily_group_camera_single_dish_entry`: a group camera with a v2 entry;
  - `daily_single_dish_camera_region_entry`: a single-dish camera with a v3 entry;
  - `daily_group_entry_regions_missing`;
  - `daily_group_registration_source_path`: a v3 entry whose `registration` has an absolute
    `source_path`;
  - `daily_region_well_id_missing`;
  - `daily_region_id_0`;
  - `daily_region_radius_0`;
  - `daily_region_rim_center_rule_fitted_center`;
  - `daily_region_rim_observation_absolute_path`;
  - `daily_region_rim_observation_dotdot_path`;
  - `daily_region_rim_observation_v4`.

Where the values come from:

- **The group camera:** from `tools/fixtures/arena_group_v1/valid/four_dishes.json`.
  - `arena_group.sha256` is that file's real sha256 (`sha256:8fa076e6…`). If the file changes,
    the fixtures must be regenerated.
  - The path is the canonical `recording_geometry_assets/arena_groups/Cam2010093_group_1.json`.
- **The single-dish camera and the shared top-level blocks:** from the agent-contracts v3 fixtures
  (recording `2026_11_15_10_51_40`, reduced). In the mixed file, the camera is renamed 2010094 and
  `arena_5`.
- **Synthetic:** the observation sha256 (`dddd…`) and the source paths.
- **Daily entries:**
  - `rim_center_camera_px` is computed from `four_dishes.json`'s transform and well centres,
    rounded to 0.01 px. The v3 entry's `recording_snapshot_entry` copies the camera's physical
    v5 entry, with the daily `intended_recording_relative_path`.
  - Synthetic: `registration_id`, `registration.sha256` (`eeee…`) and the v2 `source_path`.
  - `arena_group_v1/valid/four_dishes.json` was refitted on 2026-12-20 so its transform agrees
    with its fitted centres (residuals 0.08-0.24 px); the daily entries' centres follow from it.

CMake generates the reader, and `arena_groups_schema_fixture_tests` (C++) and
`tools/arena_groups_schema_fixture_tests.py` (jsonschema) run every fixture here.

## Open questions

**Palette:**

- Answered (h5, 2026-12-20): the fit is materialized under `recording_geometry_assets/` and
  listed in the assets manifest; the copy in this contract stays. The group form of the assets
  manifest is drafted as `orange.recording.geometry_assets` v3
  (`tools/fixtures/recording_geometry_assets_v3/`): group cameras leave `scope.arena_by_camera`
  and get `scope.arena_groups_by_camera`, and every row of a group camera carries
  `context.arena_group_id` and `context.region_id`.
- Should the four live-pipeline fields on a `registeredWellGroup` mean the union of the wells'
  masks (as drafted), or should a group entry drop them? Group detections are assigned by
  `orange.arena_assignment` v1, not gated by a circle.
- Is (session, `camera_serial`, `arena_group_id`, `region_id`) enough for your id, or do you also
  want the group-fit digest in the key, since `arena_group_id` is stable across re-fits of the same
  placement?
- Should the per-arena dish mask be the region's circle (copied here) or the rim observation's
  accepted mask per well? They are equal by rule. Which one do you want to read?

**Citrus:**

- Answered on 2026-12-20: group parts go through Citrus's daily registration set, which gives one
  target per (arena_id, camera). The v3 per-region entry above is the answer. Still open:
  - does Citrus want anything else per region, such as an `alignment_basis` (rim only, because
    the IR cameras cannot see a projected marker)?
  - does Citrus accept `rim_center_camera_px` as the transform at the nominal centre, given that
    it differs from the well's fitted centre by `residual_px`?
- `arena_id` uniqueness across cameras: confirm that the canvas never repeats an arena name between
  cameras.

**Orange-side follow-ups:**

- Redraft the top-level `daily_registration_geometry.cameras.<serial>` resolver record for group
  cameras. Today it requires `arena_id` and a `registeredDishMask` when it is resolved, so a
  resolved group camera cannot appear there yet. The fixtures carry no top-level block.

- Add evaluation v1 to `docs/schemas`, then `$ref` it from the v4 entry.
- Add a CMake codegen entry and a C++ fixture test once the drafts are agreed.
