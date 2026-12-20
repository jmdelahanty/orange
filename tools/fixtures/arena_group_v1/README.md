# Arena group v1 fixtures (DRAFT)

Documents for the `orange.arena_group` v1 draft (2026-12-20, arena groups design doc Phase 1):
one camera's fit of several dishes (wells) of one group part, all from one source frame of one
daily registration, confirmed once. Orange does not write this file yet, and Palette and Citrus
have not agreed to it.

- The file is immutable once written. Its sha256 (raw bytes) is the group-fit digest that the
  recording, the YOLO event log header, the stream manifests and Citrus (path and sha256 at
  START) name.
- Region to arena is a canvas fact (Citrus, 2026-12-19): each region carries the canvas
  `arena_id`, and `canvas` names the canvas and its digest.
- Per-recording facts (which subject is in which arena) are not in this file; they go in the
  start declaration (v3), so one fit serves every session of the day.
- At least two regions (pending Jeremy; Palette's Q4 choice, 2026-12-20): `regions` has
  `minItems: 2`. A single dish uses `arena_layout` `single_dish` and keeps Palette's v2
  identity; a one-region group is refused, so the same dish never mints a different id depending
  on how it was recorded. The former `valid/one_dish.json` is now
  `invalid/one_region_group_refused.json`.
- Checked by the writer and readers, not by jsonschema: region_id values unique and 1..N in
  `camera_row_major_v1` order; well_id values unique and present in `part.wells`; arena_id values
  unique; circles and stream rectangles inside the source frame; dead_zone_inset_px below
  radius_px; no two circles overlap (centre distance at least r1 + r2; Citrus, 2026-12-20).

Everything under `valid/` must validate and everything under `invalid/` must fail, in jsonschema
(`tools/arena_groups_schema_fixture_tests.py`) and in the generated C++ reader
(`arena_groups_schema_fixture_tests`) alike. Each invalid file breaks exactly one rule, which its
name states. Digests and fit values are illustrative, not computed from an image.
