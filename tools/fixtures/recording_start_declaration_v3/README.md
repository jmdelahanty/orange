# Recording start declaration v3 fixtures (DRAFT)

Documents for the `orange.recording_start_declaration` v3 draft
(`docs/schemas/orange_recording_start_declaration_v3.schema.json`, 2026-12-20, arena groups
design doc Phase 1). Orange does not write or read v3 yet and keeps writing v2. Palette, Citrus
and experiment-spec (orchard) have not agreed to it.

## What changed from v2

v2 is `agent-contracts` `orange-palette/recording_start_declaration_v2/` (Orange
`src/session/recording_start_declaration.h`).

- `schema_version` 3, and `subject_references.schema_version` 3. As in v2, the block's version
  must equal the declaration's version. It is not `orange.recording_subject_reference`.
- A camera entry may be an **arena-group entry**, `{"regions": [...]}`, with one entry per region
  of the camera's arena group fit (`orange.arena_group` v1). Each region entry has:
  - `region_id`: 1..16, the fit's region;
  - `arena_id`: the canvas arena name, `arena_<n>`;
  - one of:
    - `{dish_id?, subject_count?}`, a declaration;
    - `{"blank": true}`, a stated blank for that arena.

  Before v3, four arenas under one camera shared one camera entry, so the last arena written
  overwrote the others.
- A region with neither `dish_id` nor `subject_count` is **undeclared**. It resolves from
  `default` if there is one, and is otherwise `no_dish_declared`. Regions are never omitted, so an
  undeclared region has to be stated this way.
- A camera without an arena group keeps v2's entry shapes:
  - `{dish_id, subject_count?}`;
  - `{subject_count}`;
  - `{"blank": true}`.

  A document whose cameras all use these shapes must be written as a v2 declaration (G6), not
  as v3 with the version numbers changed.
- `subject_count` above 1 in a region (a dish_group of several larvae in one arena) is a valid
  declaration. If a live path refuses it for now, that is the path's rule, not this schema's.
- `source` (operator, orange_run_spec, orchard_run_plan) and its rules are v2's, unchanged.
- Like v2, there are no fish ids. Members stay with Citrus and MetaZebrobot.
- Only for the code generator: v2's `{dish_id?, subject_count?}` with at least one key
  (`minProperties: 1`) is written as two closed shapes, `dish_declaration` and
  `count_declaration`. The generator allows `minProperties` only on maps. The documents each
  version accepts are the same.

## Rules jsonschema cannot state (checked by the writer and readers)

- **G1** Within a camera, `region_id` values are unique. As a set, they equal the region_ids of
  that camera's arena group fit for the recording: every region is listed, and no region is
  added.
- **G2** Each region's `arena_id` equals the `arena_id` the fit gives that region_id (region to
  arena is a canvas fact). `arena_id` values are unique across the region entries of the whole
  declaration. A v2-shape (single-dish) entry carries no `arena_id`, so its Citrus arena is not
  checked here; the geometry contract v4 checks it against every region's (`arena_id` unique
  across the recording's cameras and regions).
- **G3** These are refused for a recording camera that has an arena group:
  - a v2-shape entry;
  - a camera-level `{"blank": true}`;
  - leaving the camera out;
  - relying on `default` alone.

  A camera without an arena group must not have an arena-group entry.
- **G6** A v3 declaration has at least one arena-group entry. A declaration whose camera entries
  are all v2-shape is written as v2, because the subject confirmation's version follows the
  declaration's (confirmation W1) and Palette compares a run spec's `fixed.declaration` with the
  confirmation's copy byte for byte.
- **Two regions or more (decided by Jeremy, 2026-12-20).** `regions` has at least two entries (`minItems: 2`).
  A single dish is declared with a v2-shape entry; a one-region group is refused (Palette's Q4
  choice, 2026-12-20).
- **G4** `default` applies field by field to every region, as it does to a v2-shape camera; the
  region's own value wins. A region's `{"blank": true}` replaces `default` entirely.
- **G5** With `source.kind` `orchard_run_plan`:
  - every recording camera is listed (v2 R5);
  - every region entry states `dish_id`, `subject_count` or `blank` itself, so no region is left
    undeclared or to `default`.
- **R1, R2, R3, T1** are v2's:
  - R1: `sign_off.by == declared_by`.
  - R2: the copy paths are derived from the hashes.
  - R3: byte lengths. `dish_id` is checked in `default`, camera and region entries.
  - T1: integers must be JSON integer tokens, so `2.0` is refused.

jsonschema accepts documents that break only G1 to G5, R1 to R3 or T1 (for example, a repeated
region_id or `subject_count: 2.0`). They are therefore not under `invalid/`. They belong in the
rule checker's tests once Orange has one for v3.

## Relation to Palette's #141 (`citrus.subject_declaration_request` v1)

#141 (agent-contracts `citrus-orange/citrus_subject_declaration_request_v1.schema.json`, "one
protocol per arena") is Citrus's `declare_subjects` request: `arenas[]` of `{arena_id,
camera_serial, protocol, declaration}`, where `declaration` is `citrus.subject_declaration` v2.
orchard's `declare.py` generates both that request and Orange's declaration from one signed plan.

- **Keying.** #141 lists arenas and names each arena's camera. v3 keys by camera, then
  `region_id`, and carries `arena_id`. Both reduce to the same set of (camera_serial, arena_id)
  pairs, which is the join key:
  - Orange's pre-arm cross-check pairs each Citrus per-arena acceptance with the Orange region
    that has the same `arena_id`;
  - it refuses the arm unless the Citrus `camera_serial` is the camera listing that region.

  #141 needs no `region_id` for this, so v3 does not require a change to #141.
- **arena_id form (conflict).** #141 allows `^arena_[0-9]+$`, which admits `arena_0` and
  `arena_01`. v3 and `orange.arena_group` v1 allow `^arena_[1-9][0-9]*`. Every Orange value is a
  valid #141 value, but not the other way round.
- **Subject content.** Per arena, Citrus carries `dish_id`, `subject_count`, `subject_type`,
  `fish_id`, `member_fish_ids`, `unit_id`, `source` and `run_plan`. Orange carries only `dish_id`
  and `subject_count`, by the v2 decision. Per arena, the cross-check compares:
  - dish and count, as v2 does per camera;
  - blank pairing: Orange's region `declared_blank` pairs only with a Citrus plan arena whose
    `dish_id` is null, and an undeclared Orange region pairs only with a Citrus panel blank;
  - `run_plan`: every arena's must equal Orange's single `source`, compared as canonical bytes.

  A region `subject_count: 2` corresponds to a Citrus `dish_group` with two members.
- **Not in v3.** v3 does not carry #141's request-level `rig_id` and `canvas_name`, or its
  per-arena `protocol`. Orange takes the canvas from the arena group fit's `canvas` block.

## Open questions

For Palette:
1. `subject_confirmation.json` v2 `cameras` holds one `{dish_id, subject_count}` per camera, and
   `orange.recording_subject_reference` is one entry per camera. Neither can hold regions. v3
   therefore needs a confirmation v3 and a per-region subject reference (a reference v4, or a
   per-arena block). Palette accepts reference versions 1 and 2 only. Which does Palette want?
2. Is a per-arena `dish_group` (count above 1) admitted at intake, or refused until Phase 2?
3. Should the arena_id pattern be one rule in every contract? That means #141 narrowing to
   `[1-9][0-9]*`, or Orange widening.

For orchard (experiment-spec):
4. `declare.py` must emit `region_id` per arena, from the canvas's (camera, region_id) to
   arena_id mapping. Is that mapping available to it? The alternative is to key regions by
   `arena_id` alone and have Orange derive `region_id` from the fit. That is simpler for orchard,
   but the design keys by region_id.
5. Should a declaration pin the arena-group fit (`arena_group_id` or the fit's sha256)? The draft
   does not: the plan is generated before the day's registration, and the recording names the
   fit anyway.
6. Some choices to confirm:
   - every region is listed, rather than an omitted region meaning undeclared as an omitted
     camera does;
   - `default` reaches regions (G4);
   - a camera-level blank is refused for a grouped camera, rather than meaning "every region
     blank" (G3).

## Files

- `valid/` (8):
  - all four cameras with four regions each, one larva per region (orchard source);
  - one region blank;
  - a mixed recording with v2-shape cameras (a dish and a camera blank);
  - a region with `subject_count` 2;
  - a `default` count with per-region dishes;
  - an undeclared region (operator source);
  - a two-region group with `orange_run_spec` (`run_spec_two_region_group`; it was a one-region
    group, now refused);
  - v2 shapes only (`v2_shapes_only_schema_valid_refused_by_g6`): schema-valid, but refused by
    G6. Orange writes such a declaration as v2. Kept to show that jsonschema alone cannot tell.
- `invalid/` (20): each breaks the one schema rule its file name states.

The orchard `source` is the object in `tools/fixtures/declaration_v2/orchard_v2`, which satisfies
R1 and R2. Dish ids are placeholders.

These files were checked with jsonschema `Draft202012Validator`, with a `referencing.Registry`
over `docs/schemas/*.schema.json` by file name and `$id`, as
`tools/empty_background_schema_fixture_tests.py` does. The schema also passes
`tools/schema_codegen/codegen.py`. No repo test runs these files yet: adding one, with its
CMake wiring, comes with the go to build v3.
