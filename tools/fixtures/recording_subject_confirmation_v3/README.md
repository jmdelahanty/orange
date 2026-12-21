# Recording subject confirmation v3 fixtures (DRAFT)

Documents for the `orange.recording_subject_confirmation` v3 draft
(`docs/schemas/orange_recording_subject_confirmation_v3.schema.json`, 2026-12-20, arena groups
design doc Phase 1). Orange does not write or read v3 yet and keeps writing v2. Palette, Citrus
and experiment-spec (orchard) have not agreed to it.

This draft answers open question 1 of `tools/fixtures/recording_start_declaration_v3/README.md`
for the confirmation. The per-region subject reference is in
`tools/fixtures/recording_subject_reference_v4/`.

## When Orange would write v3

**W1.** The confirmation's version follows the declaration's: v3 exactly when `declaration` is a
start declaration v3, or, for a panel confirmation with no declaration, when at least one recording
camera has an arena group fit. A declaration v3 always has an arena-group entry (declaration G6),
and a group camera needs one (G3), so the two readings coincide. Palette compares a run spec's
`fixed.declaration` with the confirmation's copy byte for byte, so the declaration cannot be
relabelled to fit another confirmation version. Every other recording keeps confirmation v2 exactly as written today, so Palette's
current v1/v2 reader is not affected by recordings that have no arena groups. A recording with an
arena-group camera needs a declaration v3 anyway (declaration G3 refuses v2 shapes for a group
camera), so v3 never carries a v1 or v2 declaration.

## What changed from v2

v2 is agent-contracts `orange-palette/recording_start_declaration_v2/schemas/orange_recording_subject_confirmation_v2.schema.json`
(sha256 `1e1249e3…`, the route relaxed on 2026-11-20). The writer is Orange
`src/session/recording_start_declaration.h` `BuildSubjectConfirmation`.

- `schema_version` is 3.
- `declaration` is `null` (panel confirmation) or a **start declaration v3**. v1 and v2 are not
  accepted (see W1).
- `config` is a `subject_references` **schema 3** block, the declaration v3 block. For a panel
  confirmation it is the Subject panel's table, which must therefore also hold regions.
- `cameras`, keyed by exact serial as before:
  - a camera **without** an arena group keeps v2's `{dish_id, subject_count}`;
  - a camera **with** one is `{arena_group, regions}`:
    - `arena_group`: `{arena_group_id, sha256}`, the fit the regions were checked against (see
      "Pinning the fit" below);
    - `regions`: one entry per region of the fit, keyed by the decimal `region_id`, each
      `{region_id, arena_id, dish_id, subject_count, blank}`. `dish_id` and `subject_count` are
      resolved the way v2 resolves a camera: the region's own value, else `default`, else `null`.
      `blank` is `true` only for a region declared `{"blank": true}`, and then `dish_id` and
      `subject_count` are `null`.
- `confirmed_by`, `confirmed_at_utc` and the three `requester` shapes (`gui_panel`,
  `local_control_socket` with a nullable `peer`, `run_spec` with `spec_copy_relative_path`,
  `run_stamp` and `experiment_id`) are v2's. Only the patterns' end anchor changed, to
  `(?![\s\S])`.

### Choices

- **Regions are keyed by `region_id`, not listed in an array.** The declaration is input, so its
  regions are an array in any order. The confirmation and the subject reference are Orange's
  output. As in recording geometry contract v4, keying them by `region_id` makes a repeated region
  impossible and makes lookup direct. The key must equal the value's `region_id` (C5).
- **`blank` per region.** v2 resolves a stated blank and an undeclared camera to the same nulls,
  and a reader has to consult `config` or the subject reference `reason` to tell them apart. That
  is kept for plain cameras, which keep v2's shape. Regions are new, so this draft states the
  distinction directly. Palette can ask for it to be dropped.
- **The route rule is part of the schema shape.** v2 states its route rules (R6) as `allOf`
  if/then blocks with `$ref`s inside `then`, which Orange's code generator cannot read. v3 is a
  root `oneOf` with one branch per `confirmed_by`. Each branch fixes the requester shape and
  whether there is a declaration, and limits `declaration.source.kind`:
  - `gui_operator`: no declaration;
  - `local_control`: `operator` or `orchard_run_plan`;
  - `run_spec`: `orchard_run_plan` or `orange_run_spec`.

  The documents admitted are v2's routes exactly.
- **`config` restates declaration v3's block.** The generator follows only whole-file `$ref`s, so
  `$defs` `dish_id` through `subject_references` are copies of declaration v3's `$defs` and must
  stay byte-equal to them. The fixture check compares them.

## Pinning the fit (declaration v3 question 5)

**Recommendation: the confirmation pins the fit and the declaration does not.** Each group
camera's `cameras` entry carries `arena_group: {arena_group_id, sha256}`.

- The declaration comes from an orchard plan that is signed before the day's registration, so it
  cannot know the fit's sha256. Pinning there would force a plan regeneration after every
  registration.
- The confirmation is written at record start, after Orange has chosen the fit and checked
  declaration G1/G2 against it (region set, region-to-arena mapping). Recording which fit was used
  lets a reader re-run that check from the sealed recording alone. It also ties three documents to
  one fit:
  - the confirmation;
  - the subject reference v4 entry, which carries the same pin;
  - recording geometry contract v4 `cameras.<serial>.arena_group` (`arena_group_id`, `sha256`).
- `arena_group_id` on its own is not enough, because it stays the same across sessions for the
  same part placement. Only the sha256 names the exact fit.

## Rules jsonschema cannot state (checked by the writer and readers)

- **W1** v3 exactly when the declaration is v3 (or, with no declaration, when a recording camera
  has an arena group); otherwise v2, unchanged. The same recordings write geometry contract v4.
- **C1** (v2) When `declaration` is not null, `config` equals `declaration.subject_references`.
- **C2** (v2, extended) `cameras` is `config` resolved per recording camera:
  - a plain camera as in v2;
  - a group camera with one region per region of its fit, each value resolved field by field
    (declaration G4);
  - a region blank gives nulls with `blank: true`; every other region has `blank: false`.
- **C3** (v2) For `run_spec`, `requester.spec_copy_relative_path` is
  `run_spec/<spec_sha256>.json`, and that file's bytes hash to `spec_sha256`.
- **C4** The keys of `cameras` are exactly the recording cameras. A camera has the group shape if
  and only if it has an arena group fit for the recording (declaration G3). Its pin equals
  geometry contract v4 `cameras.<serial>.arena_group` (`arena_group_id`, `sha256`).
- **C5** Each `regions` key is the decimal `region_id` of its value. The region set equals the
  pinned fit's, with every region present and none added. Each `arena_id` is the fit's for that
  region (declaration G1, G2). `arena_id` is unique across the region entries of the whole
  confirmation. A v2 camera entry has no `arena_id`; a single-dish camera's arena is checked
  against the regions' in the geometry contract v4 (its `arena_id` is unique across the
  recording's cameras and regions).
- **C6** The per-region values equal the subject reference v4 region of the same camera and
  `region_id`: the `dish_id` that was looked up, `subject_count`, and `blank` if and only if
  `reason` is `declared_blank`.
- **R1-R3, R5, G1-G5** are the declaration's own rules (declaration v3 README). They apply to
  `declaration` and, where they concern the block, to `config`. **R4** (orange_client file checks)
  is unchanged.
- **T1** Every integer is a JSON integer token, so `5.0` and `true` are refused. This includes
  `subject_count`, `region_id` and the peer's `uid`, `gid` and `pid`.

A document that breaks only one of these rules passes jsonschema, so none is under `invalid/`
(the region-key mismatch, for example). The check below enforces C1, C2 (region set and
arena_id), C3, the C5 key rule, arena_id uniqueness and T1 on the valid files.

## Open questions

For Palette:
1. Is W1 right (v3 only for recordings with arena groups, v2 otherwise), or should Orange switch
   every recording to v3 at once?
2. Keep or drop the per-region `blank`?
3. Regions keyed by `region_id` (as in geometry contract v4) in the confirmation and the subject
   reference, while the declaration keeps an array: acceptable?
4. Palette's suggested reader rules 1-6 in the v2 README carry over. Rule 5 (read a stated blank
   from the subject reference) also holds per region. Is there anything Palette wants checked
   between the pin and geometry contract v4 beyond equality?

For orchard (experiment-spec):
5. Nothing new is needed from `declare.py`: the pin is Orange's at record start. Should the run
   record (RESULT fields) cite the pin per camera, so the plan's record names the fit the session
   ran on?

## Files

- `valid/` (8):
  - four group cameras x four regions, orchard source, through `run_spec` and through
    `local_control`;
  - one region blank (operator source);
  - mixed: two group cameras, a plain camera with a dish and count 5, and a plain camera blank;
  - a region with `subject_count` 2;
  - a `default` count resolved into regions;
  - an undeclared region, with `peer` null;
  - a `gui_operator` panel confirmation (`declaration` null, `config` schema 3).
- `invalid/` (20): each breaks the one schema rule its file name states. Routes, requester shape,
  missing or malformed pin, region key 17 or `01`, a blank region with a dish, a missing `blank`,
  a camera mixing both shapes, `config`/`declaration` at version 2, and so on.

The declarations are the `tools/fixtures/recording_start_declaration_v3/valid` documents.
Requesters, hashes, dish ids and the pins of 2010094-2010096 are placeholders. 2010093's pin is
the geometry contract v4 fixture's.

These files were checked with jsonschema `Draft202012Validator` (floats refused for T1), with a
`referencing.Registry` over `docs/schemas/*.schema.json` by file name and `$id`. The schema
passes `tools/schema_codegen/codegen.py` with
`--ref orange_recording_start_declaration_v3=recording_start_declaration_v3`, and the generated
header compiles (`g++ -fsyntax-only`). No repo test or CMake entry runs these files yet: they
come with the go to build v3.

## At least two regions (decided by Jeremy, 2026-12-20)

A group camera's `regions` has at least two entries. A single dish uses the v2 shape
(`arena_layout` `single_dish`); a one-region group is refused, so the same dish never gets a
different Palette id depending on how it was declared (Palette's Q4 choice, 2026-12-20).
