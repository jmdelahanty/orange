# Dish top-rim observation v6 fixtures (DRAFT)

Schema: `docs/schemas/orange_calibration_dish_top_rim_observation_v6.schema.json`
(`orange.calibration.dish_top_rim_observation.v6`, "version 6 DRAFT", 2026-12-20).

## What v6 is

The single-dish successor of rim observation v4, which is published in agent-contracts
(`orange-palette/dish_rim_registration_v4/schemas/orange_calibration_dish_top_rim_observation_v4.schema.json`,
origin/main 0f2a70a). Palette chose a v4 successor (h5, 2026-12-20), and Jeremy gave the go the
same day.

v6 is v4 field for field and rule for rule, with one difference: a `quality_gate` acceptance
embeds gate v2 (`orange.calibration.dish_rim_gate_evaluation` v2, gate
`orange_dish_rim_auto_accept_v2`, `docs/dish_rim_gate_v2_draft.md`) in place of gate v1. The
embedded gate has these constraints:

- `layout` is `single_dish`.
- `wells[]` has exactly one entry, and its `well_id` is `null`. That entry's `fit` is this
  observation's `accepted_inner_rim_boundary` circle (a consumer check).
- `anchor.observation_schema_version` is 3, 4 or 6, and `acceptance_basis` is
  `operator_review`. Both v4 and v6 anchors are admitted, so the drift chain carries across the
  upgrade. Gate v2 itself now admits 3 to 6.
- `inputs.part` is `pinned` and names the single dish's hardware_part file. `inputs.sample`
  names the physical copy when one is identified.
- `inputs.part_selection.source` is `run_plan_declaration` or `gui_operator`. `none` cannot
  accept, because the run plan names the part (Jeremy, 2026-12-20).

`circle_detection`, `accepted_inner_rim_boundary`, `accepted_mask` and `valid_detection_region`
are unchanged and required. The single-dish detection gate,
`bounding_box_centroid_inside_valid_detection_region`, reads them as before. `schema_version`
alone tells a reader the layout: 3, 4 and 6 are a single dish, 5 is an arena group.

### Code-generator restatement

The restatement for the code generator's subset changes no rule. These are its differences from
the v4 file:

- `exclusiveMinimum: 0` on radii is written `minimum: 1`, as v5 does.
- The requester transport rules (`gui_panel` for operator_review, `local_control_socket` for the
  gate) move from `allOf`-with-`$ref` into the top-level `allOf`.
- Objects carry `additionalProperties: true` explicitly, which is v4's default.
- `accepted_mask.center_px` and `valid_detection_region.offset_direction` get the property
  definitions v4 left implicit.
- The embedded gate is constrained by the fields this observation depends on. Readers validate it
  whole against `orange_calibration_dish_rim_gate_evaluation_v2.schema.json`, and every embedded
  gate in these fixtures does validate whole.

## When Orange writes v6 instead of v4

Today Orange writes neither: v3 comes from the GUI, and v4 is a draft (gate v1, 80 mm only, scripted
registration in `evaluate_only`).

Once gate v2 is agreed and Palette admits v6, Orange writes v6:

- for every single-dish observation accepted by gate v2 (`quality_gate`), at any dish size, since
  gate v2 reads the dimensions from the pinned part;
- for every operator-reviewed single-dish observation from the same release on. One version per
  layout keeps readers simple. An operator-reviewed v6 carries no gate, so it names no part.

Palette admits v6 through geometry contract v4: `registeredDishMask.artifact_schema_version`
`[3, 4, 6]`, and a v6 entry carries its acceptance, as a v4 one does. Until both are in place,
Orange keeps v4 with gate v1 for the 80 mm palm dish only, and a person reviews every other
dish.

## Fixtures

`check`: everything under `valid/` must validate, and everything under `invalid/` must fail.
Validation uses jsonschema `Draft202012Validator`, with `$ref`s resolved through a
`referencing.Registry` over `docs/schemas/*.schema.json`. Each invalid file gives exactly one
error. The generated strict reader (`tools/arena_groups_schema_fixture_tests.cpp`) parses and
round-trips each valid file and refuses each invalid one.

### `valid/` (3)

- `operator_review`: the agent-contracts v4 fixture `observation_v4_operator_review.json` with
  `schema_version` 6 and nothing else changed. An operator-reviewed v4 and v6 differ only in
  that number.
- `quality_gate_palm2f_c1_measured_copy`: the agent-contracts v4 quality-gate fixture rebuilt as
  follows:
  - the acceptance gate is
    `tools/fixtures/dish_rim_gate_evaluation_v2/valid/single_dish_palm2f_c1_measured_copy.json`,
    verbatim (frosted palm2, copy c1, measured);
  - `circle_detection.detected_circle` and `accepted_inner_rim_boundary` are that gate's
    `wells[0].fit`;
  - `accepted_mask` and `valid_detection_region` are that circle widened by the v4 fixture's
    centroid-gate outset (16.90 px, 0.31 mm);
  - `created_utc`, `artifact_id` and `accepted_at_utc` are the gate's `evaluated_at_utc`.
- `quality_gate_palm2_c1_falls_back_to_part`: the same construction from
  `single_dish_palm2_c1_falls_back_to_part.json`.

### `invalid/` (20)

These are copies of a valid file with one change, which the file name states.

- The gate:
  - `gate_v1_embedded`: `schema_version` 1;
  - `gate_id_v1`;
  - `gate_layout_arena_group`;
  - `gate_two_wells`;
  - `gate_well_id_string`;
  - `gate_outcome_refused`;
  - `gate_part_not_pinned`;
  - `gate_part_selection_none`;
  - `gate_anchor_quality_gate`;
  - `gate_anchor_group_observation`: an anchor v5;
  - `gate_requester_gui_panel`.
- The v4 blocks kept:
  - `valid_detection_region_missing`;
  - `accepted_mask_missing`;
  - `circle_detection_missing`.
- v4's acceptance rules:
  - `quality_gate_with_operator_review`;
  - `quality_gate_operator_flag_true`;
  - `operator_review_missing`;
  - `operator_review_not_accepted`;
  - `operator_requester_socket`.
- `schema_version_4`: a v4 number on a v6 document.

## Provenance

- **Real:** everything the v4 fixtures and the gate v2 single-dish fixtures carry as real. That
  covers the Cam2010093 detected circles, the anchors' real sha256, and the part, sample and
  sidecar digests. See `tools/fixtures/dish_rim_gate_evaluation_v2/README.md`.
- **Synthetic:** the requester ids, the build commit, the edge-support fractions and the part
  selection, as in those fixtures.
- **Copied without change:** the v4 fixtures' other v3 blocks (artifacts, capture,
  observed_boundary and the rest). They describe a 2026-11-04 frame, not the 2026-12 ones.
  Nothing reads them across blocks.
