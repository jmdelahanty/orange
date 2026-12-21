# Dish top-rim observation v5 fixtures (DRAFT)

Documents for the `orange.calibration.dish_top_rim_observation` v5 draft
(`docs/schemas/orange_calibration_dish_top_rim_observation_v5.schema.json`, 2026-12-20, arena
groups design doc Phase 1). Orange does not write v5 yet. Palette and Citrus have not agreed to it.

## Why a new version

Today one rim observation is one dish, with the id `dishrim_<created>_<serial>`. Two wells of one
group part fitted at one timestamp would collide on that id. v5 is one observation per camera and
fit:

- one source frame;
- one confirmation and one acceptance for the whole observation;
- one `wells[]` entry per well.

A camera that is not fitted as a group part keeps writing v3/v4.

## What changed from v4

- **New required fields:**
  - `registration_id`, the daily registration, equal to `orange.arena_group` v1's;
  - `part` (`part_id`, `layout_sha256`);
  - `source_frame` (`sha256`, `width_px`, `height_px`, the same block as arena_group v1's);
  - `wells[]` (1..16).
- **Each `wells[]` entry carries the well's own fit evidence**, which v4 carries once per dish:
  - `well_id`;
  - `circle_detection`, with `detected_circle` and `hough_pass_index`; Hough parameters are kept
    verbatim;
  - `known_radius_px`, the part's inner diameter / 2 times the fit's scale;
  - `free_minus_known_radius_px`;
  - `rim_coverage`;
  - `accepted_inner_rim_boundary` and `accepted_mask`;
  - `quality_flags`;
  - `operator_adjustment_px`, `observed_boundary` and `boundary_interpretation`, which are optional.

  Entries are closed (`additionalProperties: false`).
- **Moved into the wells.** The single-dish top-level blocks `circle_detection`,
  `accepted_inner_rim_boundary`, `accepted_mask` and `valid_detection_region` are forbidden at the
  top level.
- **No top-level `valid_detection_region`.** Detections are assigned by
  `orange.arena_assignment` v1: each region's detection circle is its fitted rim widened by the
  region's `centroid_gate_outset_px`, the single-dish outward centroid-gate convention (Jeremy
  2026-12-20; the first draft's inward dead zone is gone).
- **Not written for groups:** `compatibility_exports` (the single-dish Palette mask v2) and
  `arena_context`.
- **Unchanged and not restated** (the top level stays open, as in v4): `artifacts`,
  `review_artifacts`, `source_frames`, `capture`, `calibration_ref`, `runtime_verification` and
  `software`.
- **One place for the operator flags.** They live once, in `quality.operator_confirmed` and
  `quality.accepted_by_operator`, where v4 spread them over three blocks. The generator's `if` rules
  cannot reach into array items, and one confirmation is the point of v5 anyway.
- **Acceptance** is v4's model for the whole observation:
  - **`operator_review`**: requires `operator_review.accepted: true`, both quality flags `true`,
    and requester transport `gui_panel`;
  - **`quality_gate`**: forbids `operator_review`, requires both flags `false` and the gate
    requester's transport `local_control_socket`. `acceptance.gate` is the well gate's evaluation,
    which is constrained only by its identifying fields:
    - `schema_id` and `schema_version`;
    - `gate_id` and `gate_version`;
    - `outcome`, which must be `accepted`;
    - `camera_serial` and `requester`;
    - `wells[]`, each with `well_id` and outcome `accepted`.

    **The well gate is not designed.** `orange_dish_rim_auto_accept_v1` pins the 80 mm palm dish
    and cannot judge a 40 mm well. Orange writes no quality_gate v5 until a well gate is agreed.
- **Restated in the generator's subset.** v4 does not pass `codegen.py`; v5 does, with
  `--ref orange_requester_v1=requester_v1`:
  - radii are `minimum: 1`, not `exclusiveMinimum: 0`;
  - the requester is a plain `$ref` to `orange.requester.v1`, and the transport is pinned by the
    root rules, not by an `allOf` beside the `$ref`.

## Rules jsonschema cannot state (checked by the writer and readers)

- **Well ids.** `well_id` values are unique, and each names a well of `part` (arena_group v1
  `part.wells`).
- **Agreement with the arena-group fit.**
  - `registration_id`, `part` and `source_frame` equal the fit's.
  - Each well's `rim_coverage`, `free_minus_known_radius_px` and accepted circle equal its region's.
- **Within a well:**
  - `free_minus_known_radius_px` = `circle_detection.detected_circle.radius_px` -
    `known_radius_px`;
  - `accepted_inner_rim_boundary.geometry` and `accepted_mask` describe the same circle.
- **For quality_gate:**
  - every well's accepted circle equals its detected circle;
  - the gate lists exactly the observation's wells;
  - `acceptance.gate.camera_serial` equals `camera.serial`.
- **Frame and overlap.** `source_frame` width and height equal the camera's, and no two accepted
  circles overlap.
- **Absent acceptance.** A missing `acceptance` also trips both basis rules, because JSON Schema's
  `if` holds on an absent value. See `invalid/acceptance_missing.json`.

## Fixtures

Everything under `valid/` must validate and everything under `invalid/` must fail. Validated with
jsonschema `Draft202012Validator`, with a `referencing.Registry` over `docs/schemas` by `$id`. Each
invalid file breaks exactly one rule, which its name states.

- `valid/` (2):
  - `four_wells_operator_review`;
  - `four_wells_quality_gate`.
- `invalid/` (26). `one_well_group_refused` was `valid/one_well_operator_review` until
  2026-12-20: a group has at least two wells (Jeremy decided that a one-region group is refused;
  a single dish is a v4 or v6 single-dish observation). `wells` and `acceptance.gate.wells` have
  `minItems: 2`.

Where the values come from:

- **Well geometry**, `registration_id`, `part` and `source_frame` come from
  `tools/fixtures/arena_group_v1/valid/four_dishes.json`. `known_radius_px` is back-computed from
  that file's `free_minus_known_radius_px`.
- **`camera`, `registration_products`, `software` and `capture`** come from the real 2026-11-04
  Cam2010093 v4 observation fixture.
- **Synthetic:** the gate evaluation in the quality_gate fixture (schema id
  `orange.calibration.arena_group_rim_gate_evaluation`, gate `orange_arena_well_rim_auto_accept_v1`)
  is a placeholder. Neither the schema nor the gate exists.

CMake does not generate this schema, and no C++ reader test runs these fixtures yet.

## Open questions

**Palette and Citrus (both read the rim today):**

- Both must admit v5 before Orange writes it. Citrus's daily registration
  `rim_observation_mismatch` check compares one circle per camera. For a group, should it compare
  per `well_id`?
- Is the per-well `accepted_mask` what Palette wants as each arena's dish mask, or the arena-group
  region circle in the recording contract? They are equal by rule.

**Jeremy and Palette:**

- The well gate: its radius band for the 40 mm well, the anchor per well or per group, the edge
  support, and whether one failing well refuses the whole observation (drafted: the whole
  observation, since acceptance is one).
- Should v5 also carry the arena-group fit digest? The fit is written from this observation, so the
  observation cannot name the fit's sha256. Drafted: the link is `registration_id` plus `well_id`.
