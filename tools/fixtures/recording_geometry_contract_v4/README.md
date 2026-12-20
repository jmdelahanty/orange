# Recording geometry contract v4 fixtures (DRAFT)

Documents for the `orange.recording.geometry_contract` v4 draft
(`docs/schemas/orange_recording_geometry_contract_v4.schema.json`, 2026-12-20, arena groups design
doc Phase 1). Orange does not write v4 yet. Palette and Citrus have not agreed to it.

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
  - `path`, the absolute path Orange read `arena_group.json` from, which is also the path handed
    to Citrus;
  - `sha256` of the file's raw bytes. This is the group-fit digest;
  - `registration_id`;
  - `part`: `part_id` and `layout_sha256`;
  - `canvas`: `canvas_id` and `canvas_sha256`;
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
- **`daily_registration_geometry` is unchanged.** It admits v3/v4 single-dish entries only. A group
  fit reaches the recording through Orange's physical-registration pointer.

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
`dead_zone_inset_px` and `stream_rect` are **copied** from `arena_group.json`, with the same field
names and values, and the file's `sha256` is pinned beside them.

Why copy:

- Palette reads this contract and is not handed `arena_group.json`. Only Citrus gets the file, at
  START.
- With a copy, the sealed recording-start snapshot (which binds this file by sha256) is enough to
  build each arena stream's identity and mask. Nothing has to be fetched from an Orange calibration
  path that may be gone by intake.
- The digest still binds the copy to the file. A reader that has the file checks equality, and any
  difference is an error.

Fit evidence is not copied: `rim_coverage`, `free_minus_known_radius_px`, `residual_px`, the
transform and the limits. It is in the file and in the rim observation v5.

## Rules jsonschema cannot state (checked by the writer and readers)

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
  - `dead_zone_inset_px` < `radius_px`.
- **The group and the v5 entry agree:**
  - `arena_group.registration_id` equals the v5 entry's `registration_id`;
  - the v5 entry's `wells[].well_id` are exactly the regions' `well_id`s;
  - each well's accepted circle equals its region's circle.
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

- `valid/` (4):
  - `four_dish_group_camera` (operator_review);
  - `four_dish_group_quality_gate`;
  - `mixed_group_and_single_dish`: 2010093 as a four-well group, plus 2010094 as a plain v3-shape
    camera with a v4 quality-gate entry;
  - `single_dish_v3_observation`: the v3 operator fixture with `schema_version` 4.
- `invalid/` (28).

Where the values come from:

- **The group camera:** from `tools/fixtures/arena_group_v1/valid/four_dishes.json`.
  - `arena_group.sha256` is that file's real sha256 (`sha256:71c624af…`). If the file changes,
    the fixtures must be regenerated.
  - The path is illustrative.
- **The single-dish camera and the shared top-level blocks:** from the agent-contracts v3 fixtures
  (recording `2026_11_15_10_51_40`, reduced). In the mixed file, the camera is renamed 2010094 and
  `arena_5`.
- **Synthetic:** the observation sha256 (`dddd…`) and the source paths.

`codegen.py` accepts the schema with `--ref orange_requester_v1=requester_v1`. CMake does not
generate it, and no C++ reader test runs these fixtures yet.

## Open questions

**Palette:**

- Is copy-plus-digest right, or do you want `arena_group.json` materialized into
  `recording_geometry_assets/` as well? That would mean a new asset kind in the geometry-assets
  manifest.
- Should the four live-pipeline fields on a `registeredWellGroup` mean the union of the wells'
  masks (as drafted), or should a group entry drop them? Group detections are assigned by
  `orange.arena_assignment` v1, not gated by a circle.
- Is (session, `camera_serial`, `arena_group_id`, `region_id`) enough for your id, or do you also
  want the group-fit digest in the key, since `arena_group_id` is stable across re-fits of the same
  placement?
- Should the per-arena dish mask be the region's circle (copied here) or the rim observation's
  accepted mask per well? They are equal by rule. Which one do you want to read?

**Citrus:**

- Does daily registration for group parts go through Citrus's daily registration set, so that
  `daily_registration_geometry` would also need v5 entries, or only through Orange's
  physical-registration pointer, as drafted?
- `arena_id` uniqueness across cameras: confirm that the canvas never repeats an arena name between
  cameras.

**Orange-side follow-ups:**

- Add evaluation v1 to `docs/schemas`, then `$ref` it from the v4 entry.
- Add a CMake codegen entry and a C++ fixture test once the drafts are agreed.
