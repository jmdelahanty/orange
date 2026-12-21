# Dish-rim gate evaluation v2 fixtures (DRAFT)

Documents for the `orange.calibration.dish_rim_gate_evaluation` v2 draft
(`docs/schemas/orange_calibration_dish_rim_gate_evaluation_v2.schema.json`, gate
`orange_dish_rim_auto_accept_v2`, 2026-12-20). The design is
`docs/dish_rim_gate_v2_draft.md`. Orange does not write v2. Palette, Citrus and pancake-batter
have not agreed to it.

Jeremy's decisions (2026-12-20):
- this draft **replaces** the unpublished 2026-11-15 gate-v2 draft of the same name (branch
  `agent/gui/dish-rim-gate-eval-v2-20261115`, d425b5b0, left as it is): "Lets replace it because
  it hasn't been done yet";
- the radius band `max(2 %, 0.8 mm)` is approved;
- one failing well refuses the whole observation (`every_well_must_pass`);
- the signed run plan names the part and copy under each camera ("I agree with the runplan"); the
  operator names them only in GUI sessions. `part_selection.source` is `run_plan_declaration`,
  `gui_operator` (GUI sessions only) or `none`; the former `local_control_request` source is gone
  (a scripted request carries the run plan's selection). Every fixture that said
  `local_control_request` now says `run_plan_declaration`.
- the group part is one resin-printed part with 4 wells, still being designed by the engineer.
  Its hardware_library shape is rig-designer's to draft; `tank.fish_imaging.four_well_40mm` here
  is hypothetical.

Everything under `valid/` must validate and everything under `invalid/` must fail. Checked with
jsonschema `Draft202012Validator` and a `referencing.Registry` over `docs/schemas/*.schema.json`,
keyed by `$id` and by file name. Each invalid file breaks the one rule its name states.

## valid/ (7)

| File | Part, copy | Outcome |
|---|---|---|
| `single_dish_palm2_frosted_declared` | `tank.fish_imaging.palm2_frosted`, declared 80.0 mm, no copy identified | accepted |
| `single_dish_palm2f_c1_measured_copy` | the same, copy `palm2f-c1`, calipered 80.14 mm | accepted |
| `single_dish_palm2_c1_falls_back_to_part` | `tank.fish_imaging.palm2`, copy `palm2-c1`, which has no inner diameter, so the part's 80.0 mm is used (`from: part`) | accepted |
| `single_dish_palm3_no_inner_diameter_refused` | `tank.fish_imaging.palm3`, a lane dish with no `inner_diameter` or `wall_height` | refused: `inner_diameter_missing`, `wall_height_missing` |
| `four_wells_all_pass` | hypothetical group part `tank.fish_imaging.four_well_40mm`, wells W1-W4, declared 40.0 mm | accepted |
| `four_wells_one_failing_refused` | the same, W3 edge support 0.23 | refused: W3 `edge_support_below_limit`, observation `well_refused` |
| `four_wells_part_not_in_rig_refused` | the same part as installed today, which is not in the rig's parts | refused: `part_not_pinned`, `anchor_fit_missing`, every well missing its dimensions |

Every computed value (z, px/mm, expected and accepted bands, shifts, limits in px) is the draft
gate's arithmetic on the inputs below, rounded to 4 decimals. A reader comparing them should allow
1e-3.

## invalid/ (21)

- Identity: `schema_version_1`, `gate_id_v1`.
- Constants: `limit_tolerance_fraction_changed`, `limit_floor_mm_changed`,
  `limit_center_shift_px_not_mm`.
- An `accepted` evaluation needs pinned inputs and a reviewed anchor:
  - `accepted_rig_config_not_pinned`, `accepted_rig_parts_not_pinned`;
  - `accepted_part_digest_mismatch`, `accepted_sample_part_mismatch`, `accepted_part_not_selected`;
  - `accepted_without_anchor`, `accepted_anchor_quality_gate`;
  - `accepted_wells_refused_nonzero`.
- An `accepted` well needs passing checks and usable dimensions: `well_accepted_edge_check_failed`
  and `well_accepted_inner_diameter_missing`.
- Dimensions: `dimension_status_estimate` (estimate and unknown are not usable) and
  `dimension_from_scale_file` (an Orange calibration value is never a dimension source).
- Shape: `part_id_not_hardware_library`, `wells_empty`, `requester_missing`.
- Selection: `part_selection_from_request_not_run_plan` (source `local_control_request`, removed
  2026-12-20).

`part_id_not_hardware_library` uses the arena_group v1 fixtures' `four_dish_group_40mm_v1`. That
id is not a hardware_library part id. It is set in both `part_selection` and `part`, so the
validator reports the one pattern rule twice. Every other invalid file gives exactly one error.

## Where the values come from

**Real (read 2026-12-20):**
- the rig file `/etc/pancakebatter/rigs/omnifin0.yml`, revision 19, `sha256:deeb98c9…`;
- the parts sidecar `/etc/pancakebatter/parts/omnifin0/parts.source`, `sha256:2133d78b…`, which
  equals the rig `.source` `parts_sidecar_sha256`. The hardware_library commit is `ee4287dc…`;
- the part and sample files and their sha256 from that sidecar (`palm2`, `palm2_frosted`, `palm3`,
  `palm2-c1`, `palm2f-c1`), with each dimension's value, status and source text;
- the fish-plane scale files, with Cam2010093's model:
  - frosted: `fish_plane_scale_frosted_v2_20261209.1.json`, `sha256:1f24d190…`, p_floor 3.06;
  - gel_cup_holder: `registration_inputs/shadow_20261216/fish_plane_scale_shadow_1119_rim_a2a3img_20261216.json`,
    `sha256:29d44206…`, p_floor 8.13;
- the fits and anchors. Each fit is a real Cam2010093 detected circle, and each anchor is the
  accepted circle of an operator-reviewed v3 observation, named by its real sha256:
  - frosted: the 2026-12-15 detection against the 2026-12-10 anchor
    `dishrim_2026-12-10T18_42_07Z_2010093`;
  - gel_cup_holder: the 2026-12-19 detection against the 2026-12-16 anchor
    `dishrim_2026-12-16T22_22_54Z_2010093`.

**Synthetic placeholders:**
- `orange_build.commit` (`aaaa…`);
- the requester's peer and ids, and `evaluated_at_utc`;
- every `edge_support.fraction` and `hough_pass_index` (the v3 observations do not record them);
- which part and copy was under the camera, and the selection source. These are illustrative:
  nobody records them today.

**Hypothetical (the group part does not exist yet):**
- the part id `tank.fish_imaging.four_well_40mm`, with W1-W4 at 40.0 mm and a 3.0 mm wall,
  both `declared`;
- its file sha256 (`dddd…`), and a future parts sidecar (`eeee…`) that would list it;
- the anchor observation (`9999…`, v5);
- the well fits, which are the regions of `tools/fixtures/arena_group_v1/valid/four_dishes.json`,
  evaluated with the gel_cup_holder scale.

A group part needs its own configuration and scale commissioning, so the group numbers only show
the band, not a real rig state.

`four_wells_all_pass` also validates as `acceptance.gate` of
`tools/fixtures/dish_top_rim_observation_v5/valid/four_wells_quality_gate.json`, in place of that
file's placeholder gate. Its part id differs from that fixture's `part` (a reader rule, not a
schema rule).

The fixtures were generated by a script from these inputs, not by Orange code; no gate code exists
for v2. CMake does not generate this schema, and no C++ or Python test in the tree runs these
fixtures yet.
