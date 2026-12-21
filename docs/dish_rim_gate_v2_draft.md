# Dish-rim gate v2 (`orange_dish_rim_auto_accept_v2`): part values from the rig (DRAFT)

Status: draft, 2026-12-20 (arena groups, design doc Phase 1). Orange does not write it. Not yet
agreed with Palette, Citrus or pancake-batter.

**Jeremy's decisions (2026-12-20):**
- **Name:** this draft replaces the unpublished 2026-11-15 gate-v2 draft ("Lets replace it
  because it hasn't been done yet"). The names stay `orange_dish_rim_auto_accept_v2` and
  evaluation v2. That branch is left as it is.
- **Radius band:** `max(2 %, 0.8 mm)` is approved ("Yes").
- **One failing well refuses the whole observation** ("Yes").
- **Who names the part and copy:** the signed run plan ("I agree with the runplan"); the operator
  names them only in GUI sessions.
- **The group part** is one resin-printed part with 4 wells, still being designed and built by the
  engineer. Its hardware_library shape (one part with a `wells[]` block) is rig-designer's to
  draft once the design settles.

Files:
- schema: `docs/schemas/orange_calibration_dish_rim_gate_evaluation_v2.schema.json`;
- fixtures: `tools/fixtures/dish_rim_gate_evaluation_v2/` (7 valid, 20 invalid).

## Why

Gate v1 (`orange_dish_rim_auto_accept_v1`, agent-contracts #133) builds the 80 mm palm dish into
the gate itself:
- its evaluation schema pins `inner_diameter_mm: 80.0`, `wall_height_mm: 2.8` and the water index
  as consts;
- every limit is a px const (135 px, 35 px), set from 80 mm dishes at about 53.4 px/mm.

So it cannot judge the ~40 mm wells of an arena-group part (four wells of one part under each
camera). The observation v5 draft has left the well gate open
(`tools/fixtures/dish_top_rim_observation_v5/README.md`). Jeremy, 2026-12-20: "We should make
this more flexible and available from a given rig/shelf/etc probably".

Gate v2 keeps v1's four checks. Every value that depends on the part comes from the rig's own
part files, and the evaluation records which files and values it used.

**Name clash.** An unpublished local draft already uses the names `orange_dish_rim_auto_accept_v2`
and evaluation schema v2. It is on Orange branch `agent/gui/dish-rim-gate-eval-v2-20261115`
(d425b5b0, 2026-11-15). That draft keeps the calipered 80.15 mm as a gate constant, so a new
dish batch means a new gate version. It was never pushed or published. This draft replaces it
(Jeremy, 2026-12-20).

## The rule: gate constants vs rig inputs

- **Gate constants.** Every threshold and every formula is a const in the schema, in its
  `limits` block. A different constant means a new gate version and a new schema version. The
  constants are:
  - the radius-band fraction and floor;
  - the anchor limits, in mm;
  - the edge-support numbers;
  - the required Hough pass;
  - the water index;
  - the band formula, the dimension-precedence rule and the observation rule.
- **Rig inputs.** These are part identity and dimensions: inner diameter, wall height, the well
  layout and per-copy calipered values. A changed part or sample file keeps the same gate version.
  The new values are recorded, with the file's sha256, so every evaluation can be recomputed.
- **Orange calibration inputs.** These are the accepted fish-plane scale file and the anchor
  observation. They are recorded the same way, by path or id and sha256, and are not gate
  constants.
- **Session inputs.** These say which part, and which physical copy, is under this camera today.

Physical constants that are not part properties (water n = 1.333) stay gate constants.

## Where each value comes from

| Value | Source | Recorded as |
|---|---|---|
| rig id, revision | `/etc/pancakebatter/rigs/<rig_id>.yml` (Orange's rig pin, as v1) | `inputs.rig_config` (status, rig_id, rig_geometry_revision, path, sha256) |
| the set of parts the rig may use | `/etc/pancakebatter/parts/<rig_id>/parts.source` (pancakebatter `rig_parts.py`); its sha256 must equal the rig `.source` `parts_sidecar_sha256` | `inputs.rig_parts` (status, sidecar path, sha256, hardware_library commit) |
| which part (and copy) is under this camera | **session data, not the rig file** (see below): the signed run plan's per-arena `dish_part` (Jeremy 2026-12-20; a scripted `register_dish_rims` request carries the plan's selection), or the GUI operator in GUI sessions only | `inputs.part_selection` (source `run_plan_declaration`, `gui_operator` or `none`; part_id, sample_id) |
| part file | `/etc/pancakebatter/parts/<rig_id>/<part_id>.yml`, bytes matching the sidecar's per-file sha256 | `inputs.part` (status, part_id, path, sha256, the part's own status) |
| copy file | `/etc/pancakebatter/parts/<rig_id>/samples/<sample_id>.yml`, same check, and its `part_id` must be the part | `inputs.sample` (null when no copy is identified) |
| inner diameter, wall height | the copy's `size` entry when it gives one, else the part's `dimensions` (rule `sample_then_part_v1`, pancakebatter's own fallback); usable statuses are `measured`, `datasheet` and `declared` | per well, `dimensions.<name>`: value_mm, status, `from` (sample, part or none), source text |
| well ids, per-well diameters (group) | the group part's wells (needs a hardware_part shape that has wells, see below) | one `wells[]` entry per well |
| scale model | Orange's accepted `orange.calibration.fish_plane_scale` v1 for the camera | `inputs.fish_plane_scale` (path, sha256, s_floor, k, p_floor, e) |
| anchor | the camera's newest operator-reviewed observation with the same layout and, for a group, the same part_id | `anchor`, and per well `change_from_anchor.anchor_circle` |

**What the rig file does not say.** omnifin0's rig.yml does not say which dish part sits in which
arena. Its `media_stack` evidence (2026-11-13) says "which dish is in which arena, the fill and the
eye height belong to the session". The rig pins only:
- the allowed imaging configurations and their seats;
- the set of dish parts the rig may use (`parts.yml` `dish_parts`, installed with `parts.source`).

So gate v2 takes the part's **values** from the pinned rig parts, but the part's **identity** per
camera from the session. It refuses a part that is not in the pinned set. Citrus already selects
`dish_part` per arena at START, from the GUI or the run plan (Citrus
`docs/imaging_configurations_citrus_scope_2026-12-01.md` sections 3 and 6). One proposal, a
question for Citrus: Orange's registration request carries the run plan's part, and Citrus refuses START when
its `dish_part_id` for an arena differs from the part of that camera's accepted rim fit.

**Never from Orange calibration.** The fish-plane scale file's `rim_fit_edge_diameter` (the
kenji/shadow workaround, e.g. 80.92 / 80.98 mm on 2010094/95, image-derived) is never a gate
input. It comes from the same kind of rim fit the gate judges, so it is circular. The gate keeps
the physical bore, and the band absorbs the imaged edge offset (worked numbers below). The daily
fit's own known radius may keep using it.

## The four checks

### 1. Radius within the physical range

- The expected band in px is v1's model with the part's values:
  - expected radius = r × s(z_low) .. r × s(z_high), where r = inner_diameter / 2;
  - 1/s(z) = 1/s_floor - (z - p_floor - e)/k;
  - z_low = p_floor + wall (1 - 1/n), the floor/wall corner seen through the water;
  - z_high = p_floor + wall, the rim top in air.
  The wall height is now the part's (or the copy's), not a const 2.8.
- **The band has a floor in mm:** half-width h = max(0.02 × r, 0.8 mm), accepted in
  [(r - h) × s(z_low), (r + h) × s(z_high)].
  - At 80 mm this is exactly v1: 0.02 × 40 = 0.8 mm.
  - At 40 mm the floor holds the band at ±0.8 mm where a pure 2 % would give ±0.4 mm.
- **Why a floor.** The scatter v1 measured is mostly absolute, not proportional:
  - which edge the detector finds (the floor/wall corner is 16-32 px, 0.3-0.6 mm, inside the
    wall top);
  - the gel-disc edge about 0.5 mm inside;
  - copy-to-copy size. On 2026-12-16 the palm2 copies under 2010094/95 imaged their edge at
    80.92 / 80.98 mm against the calipered 80.15, about +0.4 mm in radius.
  The same +0.4 mm on a 20 mm well is +2.0 %, right on a pure-2 % limit. With the floor it is
  half the band. Scale errors are proportional, but small: d ln s / dz = s/k ≈ 0.13 % per mm of
  height.
- A missing inner diameter or wall height (status missing, estimate or unknown) refuses the well:
  `inner_diameter_missing` or `wall_height_missing`. palm3, a lane dish, has neither and is
  refused. A check that cannot be computed fails under the code of the input it is missing.

### 2. Change against the anchor (mm, absolute)

- The limits become mm constants and are converted with the rim's mean scale:
  - centre shift at most **2.53 mm**;
  - radius change at most **0.66 mm**.
  These are v1's 135 px and 35 px at 53.4 px/mm. At the gel_cup_holder scale the limits are
  135.0 / 35.2 px, at the frosted scale 134.1 / 35.0 px.
- **Recommendation: both stay absolute; neither scales with the diameter.**
  - The centre shift is placement play: the dish in its 92 mm bore (±1 mm) or by-eye placement on
    a flat seat. That play does not depend on the dish size. A group part's wells move together
    with the part.
  - The radius change is edge choice and copy-to-copy size. Both are absolute (see check 1).
  - A proportional limit would give 1.27 mm / 0.33 mm on a 40 mm well. 0.33 mm is below the
    observed copy differences (0.4 mm).
- **Caveat.** Flat-rest configurations are placed by eye, within 2 mm of the commissioned centre
  (Citrus refuses START beyond that). Two legitimate placements can therefore differ by more than
  2.53 mm. Such a fit is refused and a person reviews it, which is the safe side. Seen so far:
  - frosted, 12-10 → 12-15: 0.42 mm;
  - gel_cup_holder, 12-16 → 12-19: 0.59 mm.
  The rig's `placement_tolerance_mm` per configuration could feed this limit later. That would
  make it a rig input, and it is a question for Jeremy.
- **Anchor.**
  - Single dish: v1's rule. The anchor is any operator-reviewed single-dish fit of the camera
    (v3, v4 and v6 observations have no part_id; v4 and v6 are both admitted as anchors, so the
    chain carries across the upgrade). The radius-change limit covers a change of copy.
  - Group: the newest operator-reviewed v5 observation of the camera with the **same part_id**.
    Each well is compared with the anchor's well of the same `well_id`. A well the anchor lacks
    fails (`anchor_well_missing`). No such anchor means a person reviews (`anchor_fit_missing`).
  - The drift rule (`compare_to_last_operator_reviewed_fit`) and `chain_depth` are v1's.
  - Orange reads each anchor with the reader of its own version (v3, v4, v5 or v6), never with
    the v6 reader. v6 has a few limits tighter than v4's (they come from restating v4 in the codegen
    subset), so a v4 anchor read by the v6 reader could be refused wrongly. Palette binds an anchor
    by artifact id and sha256 only and never opens it (h5, 2026-12-20).
  - No group-level rigidity check is added: the arena_group fit's similarity transform and
    residual limits already refuse a non-rigid fit.

### 3. Edge support (unchanged)

The check is unchanged: at least 0.40 of 720 circle points with a radial step of at least 12 DN
within ±6 px.
- On a 40 mm well (r ≈ 1067 px) the points are 9.3 px apart, against 18.6 px at 80 mm. That is
  still well spread.
- No 40 mm well frame exists yet. Before writes are enabled, the 0.40 / 12 DN separation should be
  measured again on the first group frames, as v1 did on 64 frames: true circles against ±2.5 %
  circles. A new part material or wall may image differently.

### 4. First Hough pass (unchanged)

Per well: `hough_pass_index` must be 1.

## Per-well evaluation and the observation's verdict

- One `wells[]` entry per well, each with its own dimensions, fit, four checks, outcome and
  failures. A single dish is one entry with `well_id: null` (`layout: single_dish`).
- **Decided (Jeremy 2026-12-20): one failing well refuses the whole observation** (`observation_rule:
  every_well_must_pass`; observation failure `well_refused`, with `wells_refused` counting them).
  - Observation v5 has one acceptance for all wells, and the group fit is one rigid placement. A
    bad well usually means a wrong fit, placement or part for the whole group.
  - Partial acceptance would need per-region acceptance in contract v4, and Palette admission per
    region.
  - The cost of refusing is small: a person confirms in the GUI, as today.
- Observation-level refusals:
  - `rig_config_not_pinned`, `rig_parts_not_pinned`;
  - `part_not_selected`, `part_not_pinned`, `sample_not_pinned`, `part_layout_mismatch`;
  - `scale_model_missing`, `anchor_fit_missing`, `anchor_not_operator_reviewed`.
- **A part that is not pinned or has no inner diameter fails, as v1's unpinned rig file does.**
  Today every group evaluation would be refused `part_not_pinned`, because no group part is in
  hardware_library (fixture `four_wells_part_not_in_rig_refused`).

## Worked numbers (Cam2010093)

| Scale file | Inner Ø (mm) | px/mm low / high | expected r (px) | h (mm) | accepted v2 (px) | pure 2 % (px) | anchor limits (px) |
|---|---|---|---|---|---|---|---|
| gel_cup_holder (shadow 12-16, p_floor 8.13) | 80.0 | 53.303 / 53.452 | 2132.1-2138.1 | 0.800 | 2089.5-2180.8 (39.20-40.80 mm) | same | 135.0 / 35.2 |
| gel_cup_holder | 80.14 | 53.303 / 53.452 | 2135.8-2141.8 | 0.801 | 2093.1-2184.7 (39.27-40.87 mm) | same | 135.0 / 35.2 |
| gel_cup_holder | 40.0 | 53.303 / 53.452 | 1066.1-1069.0 | 0.800 (floor) | 1023.4-1111.8 (19.20-20.80 mm) | 1044.7-1090.4 (19.60-20.40 mm) | 135.0 / 35.2 |
| frosted v2 (p_floor 3.06) | 80.0 | 52.939 / 53.087 | 2117.6-2123.5 | 0.800 | 2075.2-2165.9 (39.20-40.80 mm) | same | 134.1 / 35.0 |
| frosted v2 | 80.14 | 52.939 / 53.087 | 2121.3-2127.2 | 0.801 | 2078.9-2169.7 (39.27-40.87 mm) | same | 134.1 / 35.0 |
| frosted v2 | 40.0 | 52.939 / 53.087 | 1058.8-1061.7 | 0.800 (floor) | 1016.4-1104.2 (19.20-20.80 mm) | 1037.6-1083.0 (19.60-20.40 mm) | 134.1 / 35.0 |

All rows use a 2.8 mm wall; the group fixtures use a hypothetical 3.0 mm wall.

Real fits against these bands:
- 2026-12-19 detection, gel_cup_holder: r = 2158.8 px = 40.44 mm (+1.1 % above 80.0). It passes.
  Against the 12-16 anchor: shift 31.4 px (0.59 mm), radius change +16.7 px (0.31 mm).
- 2026-12-15 detection, frosted: r = 2149.7 px = 40.55 mm. It passes. Against the 12-10 anchor:
  shift 22.2 px (0.42 mm), radius change +22.5 px (0.42 mm).
- An 80.98 mm imaged edge (2010095 on 12-16) is r 40.49 mm, inside 39.20-40.80.
- At 40 mm the arena-group fixture's wells (r 1069.8 px = 20.04 mm) pass with 0.76 mm to spare. A
  well imaged 0.4-0.5 mm outside its bore, as the palm2 copies are, would fail the pure-2 % band
  and pass the floored one.

## arena_group v1's part block and hardware_library

These are recommendations; no file outside the new drafts was changed.

- **Reference the part file; don't restate it.** arena_group v1 `part` should carry the
  hardware_library `part_id` and the installed part file's sha256 (the sidecar's per-file digest
  in `sha256:` form). Today it carries `part_id` and a separately computed `layout_sha256`.
  - Simplest: define `layout_sha256` as that file digest, or replace it with `part_file_sha256`.
  - The `wells[]` copy can stay, so readers need not open the part. The digest binds the copy,
    as contract v4 does with the arena_group regions.
  - The fixtures' `four_dish_group_40mm_v1` is not a hardware_library id
    (`^[a-z0-9_]+(\.[a-z0-9_]+)+$`). A group part would be something like
    `tank.fish_imaging.<name>`.
- **hardware_library needs a multi-well shape (pancake-batter / rig-designer).**
  - `hardware_part` v1 `dimensions` is a flat map of quantities, and `interfaces` are poses with no
    dimensions. Neither can say "four wells, each with a centre and an inner diameter".
  - A `wells[]` block would do it, in a hardware_part v2 or as an optional block: `well_id`, the
    centre (x, y mm) in the part's datum frame, and an `inner_diameter` and `wall_height` (depth)
    quantity each.
  - `hardware_sample` would need per-well calipered sizes (`size.wells.<well_id>.inner_diameter`).
  - This is their call. The gate draft only assumes that each well has an inner diameter and a
    wall height with a status and a source.

## What else would have to change (not drafted here)

- **Recordings do not pin the parts set yet.** Orange's `session.rig_config` (v3) pins the rig
  file, the events ledger and the rig `.source`, but not `parts.source`. A rig_config v4 would add
  the parts sidecar (path, sha256, whether it matches the rig `.source`).
- **Single dishes need an observation that admits evaluation v2.** Rim observation v4 (published,
  agent-contracts #133) embeds evaluation v1 only, and v5 is for groups. Palette chose a v4
  successor (h5, 2026-12-20) and Jeremy gave the go: rim observation v6 (DRAFT,
  `docs/schemas/orange_calibration_dish_top_rim_observation_v6.schema.json`). Until v6 is agreed,
  single dishes stay on gate v1, which is 80 mm only.
- **Observation v5's placeholder gate** (`orange.calibration.arena_group_rim_gate_evaluation`,
  `orange_arena_well_rim_auto_accept_v1`) would become this schema and gate. A v2 group
  evaluation already validates as v5's `acceptance.gate`. Contract v4 copies the gate verbatim and
  constrains it by identifying fields only, so it needs no change.
- **Daily rim fit.** `src/daily_rim_fit.h` still defaults to the calipered 80.15 mm and the
  scale-file override. It should read the same part and sample values for its known radius.
- **Gate code.** `src/dish_rim_auto_accept.h` exists only on the unpushed dish-registration
  branch. A v2 needs the part reader (`/etc/pancakebatter/parts`, sidecar check), the selection
  input on `register_dish_rims` and the GUI, and a per-well loop.

## Generator subset notes

- The schema passes `tools/schema_codegen/codegen.py` with
  `--ref orange_requester_v1=requester_v1`.
- The subset cannot say "failures is empty when accepted": an `if/then` cannot constrain
  `maxItems`, and there is no `uniqueItems`. The integer `wells_refused` stands in for the first,
  with `const 0` when accepted. The exact failure lists are reader rules, listed in the schema
  description.
- Nullable objects (`sample`, `fish_plane_scale`, `anchor`, `anchor_circle`) are
  `type: [object, null]`.

## Open questions

Answered by Jeremy on 2026-12-20, now in the decisions at the top: the name (replace), the radius
band floor, one failing well, and who names the part (the run plan). Palette answered the
single-dish observation (v6).

**Jeremy**
1. Are the anchor limits absolute mm (2.53 / 0.66) for every size? And keep 2.53 mm on flat-rest
   configurations, or derive it from the configuration's `placement_tolerance_mm`?
2. Are `declared` dimensions acceptable for automatic acceptance, as v1 accepted the declared
   80 mm, or must a group part be `measured`?
3. Can copies be physically labelled? palm2-c1/c2 are "NOT YET MARKED", and "copy N in arena N"
   exists only in a scale-file note. Until then their copy is recorded as unknown (sample null)
   and the part's value is used.
4. The 0.8 mm floor was set from 80 mm dishes; confirm it on real frames of the resin part's wells
   once they exist (who confirms the well's nearest wrong edges?).

**pancake-batter / rig-designer**
1. The multi-well part shape (one resin part with 4 wells, Jeremy 2026-12-20): wells with
   positions, diameters and depths in hardware_part, and per-well sizes in hardware_sample.
   rig-designer drafts it once the engineer's design settles.
2. A rig.yml revision for a four-well configuration, and the part pin (pancake-batter).
3. Re-caliper palm2-c1/c2 (inner diameter left out pending re-measure).

Answered: copy placement stays session data (both, 2026-12-20).

**Palette**
1. Is evaluation v2's record (part, copy and parts-sidecar digests, per-dimension status and
   source, limits in mm) enough to recompute, as Palette's (b) asked of v1?
2. arena_group `part`: is the part file digest acceptable as the layout identity?

**Citrus**
1. A START cross-check: Citrus's per-arena `dish_part_id` must equal the part of the camera's
   accepted rim fit (refuse otherwise). This needs a citrus-orange contract item.
