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
- At least two regions (decided by Jeremy, 2026-12-20, "I agree"; Palette's Q4 choice): `regions` has
  `minItems: 2`. A single dish uses `arena_layout` `single_dish` and keeps Palette's v2
  identity; a one-region group is refused, so the same dish never mints a different id depending
  on how it was recorded. The former `valid/one_dish.json` is now
  `invalid/one_region_group_refused.json`. The part's `wells` also has at least two entries
  (`invalid/part_one_well_refused.json`).
- Checked by the writer and readers, not by jsonschema: region_id values unique and 1..N in
  `camera_row_major_v1` order; well_id values unique and present in `part.wells`; arena_id values
  unique; circles, detection circles and stream rectangles inside the source frame, and each
  detection circle inside its region's stream_rect; no two detection circles touch or overlap
  (centre distance greater than (r1 + o1) + (r2 + o2), o the regions'
  `centroid_gate_outset_px`; Citrus's no-overlap rule of 2026-12-20, applied to the widened
  circles). The fixture's wells pass with the production outset: centre spacing about 2255.7 px
  against 2 x (1069.8 + 25) = 2189.6 px, a 66 px gap.
- Each region's `centroid_gate_outset_px` (since 2026-12-20, replacing the inward
  `dead_zone_inset_px`; Jeremy: "Wall behavior definitely matters") is the single-dish
  centroid-gate outset, `src/yolo_spatial_mask.h` `kDefaultCentroidGateOutsetPx` = 25 px (Jeremy
  2026-11-23; override `ORANGE_YOLO_SPATIAL_MASK_GATE_OUTSET_PX`), written into the fit so the
  value a recording used is sealed with it. The fixture's sha256 changed with it (now
  `sha256:8fa076e6…`) and is replaced in every fixture that names it.

Everything under `valid/` must validate and everything under `invalid/` must fail, in jsonschema
(`tools/arena_groups_schema_fixture_tests.py`) and in the generated C++ reader
(`arena_groups_schema_fixture_tests`) alike. Each invalid file breaks exactly one rule, which its
name states. Digests and fit values are illustrative, not computed from an image.
