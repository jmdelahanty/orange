# Recording subject reference v4 fixtures (DRAFT)

Documents for the `orange.recording_subject_reference` v4 draft
(`docs/schemas/orange_recording_subject_reference_v4.schema.json`, 2026-12-20, arena groups
design doc Phase 1). Orange does not write v4 and keeps writing v2. Palette, which admits only
v1 and v2, has not agreed to it.

## What Orange writes today (v2)

`recording_snapshot_start.json` `session.subject_references` (copied verbatim into
`recording_session.json` `subject_references`) is a map keyed by exact camera serial with one
entry per recording camera. Each entry is `{schema_id, schema_version: 2, status, reason,
zebrobot, dish, dish_fish, dish_fish_lookup, subject_count}`: the MetaZebrobot lookup of the
camera's declared dish, or `not_collected` with `declared_blank` or `no_dish_declared`
(`src/recording_subject_reference.h`, `BuildSubjectReference`). With four arenas under one
camera there is only one entry, so it cannot say which dish and count belong to which arena.

## Why "v4", and why it builds on v2

Version 3 is taken twice, and neither version is built:
- Orange's draft `docs/schemas/orange_recording_subject_reference_v3.schema.json` (2026-10-10),
  which adds a selected fish, a Citrus binding copy and an operator alias;
- agent-contracts `citrus-orange/subject_declaration_v1_2026-10-11.md` section 5, which adds the
  Citrus receipt overlay (`source`, `citrus_subject_*`, `operator_entry`).

Orange writes neither and Palette admits neither. Since then, subject identity v4 has kept fish
ids with Citrus and MetaZebrobot. v4 therefore adds arena groups to **v2** (what is written and
admitted today) and carries no v3 field, so the number 3 stays with those drafts. If an overlay
comes later, it goes per region in a later version.

## Decision: per-camera entry with regions inside, not per-region documents

A group camera's entry is `{schema_id, schema_version: 4, arena_layout: "arena_group",
arena_group: {arena_group_id, sha256}, regions: {"<region_id>": {region_id, arena_id, status,
reason, zebrobot, dish, dish_fish, dish_fish_lookup, subject_count}}}`. Each region carries v2's
per-camera fields for its own declaration and its own lookup. The camera has no status of its own.

The alternative was a separate document per region, keyed for example `<serial>/<arena_id>`. It
was rejected for these reasons:
- the block stays keyed by exact serial, so Orange's manifest gate
  (`ApplySubjectReferencesGate`: block membership == manifest cameras) and every reader's
  per-camera loop keep their meaning;
- the fit pin is stated once per camera, next to the regions it covers;
- a region inside its camera's entry is a v2 entry body plus `region_id` and `arena_id`, so a
  reader can reuse its v2 rules per region unchanged.

A camera without an arena group is `arena_layout: "single_dish"` plus v2's fields, which is v2's
entry with one more key.

### The schema describes one entry

v1 to v3 describe the block, a map keyed by serial. Orange's code generator needs an object root,
so v4 describes **one entry**, the value under a serial. Every entry already carries its own
`schema_id` and `schema_version`, so validation per entry loses nothing. The block-level rules
(non-empty, non-empty serial keys, V1) are listed below. The fixtures here are whole blocks, and
the check validates each value against the schema.

## What changed from v2

- `schema_version` is 4, and `arena_layout` (`single_dish` | `arena_group`) is required. This is
  the root `oneOf` discriminator, and it uses the same values as recording geometry contract v4.
- The `arena_group` entry is described above. `regions` is keyed by the decimal `region_id`, as in
  geometry contract v4 and confirmation v3, with 1 to 16 regions. `arena_id` uses the canvas form
  `arena_<n>`.
- `subject_count` in a region above 1 is a dish_group of several larvae in one arena. It is valid
  here.
- These parts are restated in the generator's subset (v1-v3 do not pass it):
  - nullable objects use `type: [object, null]` instead of `oneOf` with `null`;
  - patterns end in `(?![\s\S])`;
  - `base_url` is `^http://` followed by no space or control character, which tightens v2's
    prefix-only pattern;
  - `queried_at_utc` is the full `YYYY-MM-DDTHH:MM:SSZ` form Orange writes, which tightens v2's
    `Z$`;
  - the status rules are if/then on nested properties, and v2's `dish_fish: maxItems 0` inside a
    `then` moves to rule S1.
- Two rules Orange's validator already enforces are now stated in the schema:
  - `dish_fish_lookup.error` is an object exactly when its `status` is `failed`;
  - `collected` requires a `dish_fish_lookup` object.

  `subject_count` gains the declaration's maximum of 100000.

## How Palette would read it

Palette admits entries with `schema_version` 1 and 2 only. A v4 entry is refused until Palette adds
v4. That is why Orange would write v4 only for recordings with an arena group (V1): every other
recording stays v2 and keeps being admitted. A reader for v4 could work like this:

1. Dispatch on each entry's `schema_version`. A block has one version (V1).
2. `single_dish`: drop `arena_layout` and apply the v2 rules as they are.
3. `arena_group`:
   - check `arena_group` against geometry contract v4 `cameras.<serial>.arena_group` (same
     `arena_group_id` and `sha256`) and against confirmation v3's pin;
   - check that the region keys equal the contract's regions;
   - then apply the v2 rules to each region, minus `schema_id` and `schema_version`.

   Each region belongs to Palette's per-arena-stream recording (acquisition session,
   `camera_serial`, `arena_group_id`, `region_id`). The Citrus per-arena acceptance and receipt
   join on `arena_id`.
4. `dish_fish` is every fish registered to the source dish (S4). It is never "the larva in this
   arena". Per-arena fish identity comes from Citrus/MetaZebrobot (subject identity v4), not from
   this block.

## Rules jsonschema cannot state (checked by the writer and readers)

- **V1** One `schema_version` per block. Orange writes v4 for every recording camera exactly when
  at least one recording camera has an arena group fit; otherwise v2, unchanged. Every recording
  camera has an entry, keyed by exact serial, and the block is non-empty.
- **V2** `arena_layout` is `arena_group` if and only if geometry contract v4 gives the camera
  `arena_layout` `arena_group`. Then `arena_group` equals that contract's
  `cameras.<serial>.arena_group` (`arena_group_id`, `sha256`) and confirmation v3's pin.
- **V3** Each `regions` key is the decimal `region_id` of its value. The region set equals the
  fit's, with every region present and none added. Each `arena_id` is the fit's for that region,
  and `arena_id` is unique across the block.
- **V4** A region (or a `single_dish` entry) is built from confirmation v3's resolved values:
  - blank gives `not_collected` / `declared_blank` with `subject_count` null;
  - no dish gives `not_collected` / `no_dish_declared` with the resolved `subject_count`;
  - a dish gives that dish's MetaZebrobot lookup with the resolved `subject_count`.
- **S1** (v2) `dish_fish` is empty unless `dish_fish_lookup.status` is `complete`, so it is always
  empty for `not_collected` and `lookup_failed`.
- **S2** (v2 validator) `endpoint` and `fish_endpoint` name the same dish id, and a collected
  `dish.dish_id` equals it.
- **S3** MetaZebrobot `GET /version` is read once per start. `service_commit`,
  `service_commit_dirty` and `consumer_schema_sha256` are therefore the same in every entry and
  region that has a `zebrobot` block.
- **S4** `dish` and `dish_fish` describe the source dish as served at record start. Regions that
  name one dish carry the same `dish` and the same `dish_fish`.
- **T1** Every integer is a JSON integer token.

A document that breaks only these rules passes jsonschema, so none is under `invalid/`. The check
below enforces the V3 key rule, `arena_id` uniqueness, S1, S2, S3, V1 and T1 on the valid files.

## Open questions

For Palette:
1. Do you accept v4 as an entry-level schema (the block is a map of entries), and a
   per-camera entry with regions inside rather than per-region documents?
2. W1/V1: v4 only for recordings with arena groups, v2 otherwise. Or should every recording move
   to v4 when you admit it?
3. Is a per-region `subject_count` above 1 (dish_group) admitted at intake, or refused until
   Phase 2? This is declaration v3 question 2.
4. One MetaZebrobot lookup per region repeats the same `dish` and `dish_fish` for regions that
   share a source dish (S4). Is that fine, or do you prefer a per-camera `dishes` table that the
   regions reference by `dish_id`?
5. The v3 drafts: retire Orange's 2026-10-10 draft, and plan the Citrus overlay (section 5) per
   region on top of v4?

For orchard (experiment-spec): nothing. This block is Orange's lookup result. orchard's inputs
are the declaration v3 regions.

## Files

- `valid/` (7), each a whole block:
  - four group cameras x four regions, all collected from one source dish;
  - one region `declared_blank`;
  - mixed: two group cameras, a `single_dish` camera collected with count 5, and a `single_dish`
    camera `declared_blank`;
  - a region with `subject_count` 2;
  - an undeclared region (`no_dish_declared`);
  - a region whose dish lookup failed (`dish_lookup_http_404`);
  - a collected region whose fish lookup failed.

  Each block is derived from the matching `recording_subject_confirmation_v3` valid file by rule
  V4.
- `invalid/` (20; `group_camera_one_region_refused` added 2026-12-20: a group entry's `regions`
  has at least two keys): one entry of the block breaks the one schema rule the file name states:
  - missing or unknown `arena_layout`;
  - a camera-level status on a group entry;
  - a missing or malformed pin;
  - region key 17;
  - a region without `arena_id`;
  - a status rule broken in a region;
  - a non-UTC `queried_at_utc`;
  - a v3 `subject` block;
  - `regions` on a `single_dish` entry;
  - and others.

MetaZebrobot values (base URL, uuids, fish ids, digests) are placeholders.

These files were checked with jsonschema `Draft202012Validator` (floats refused for T1), with a
`referencing.Registry` over `docs/schemas/*.schema.json` by file name and `$id`. Each block value
was validated against the schema. The schema passes `tools/schema_codegen/codegen.py`, and the
generated header compiles (`g++ -fsyntax-only`). No repo test or CMake entry runs these files yet:
they come with the go to build v4.
