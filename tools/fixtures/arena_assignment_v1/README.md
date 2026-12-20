# Arena assignment v1 (DRAFT)

The stateless rule `orange.arena_assignment` v1 (2026-12-20, arena groups design doc Phase 1)
that assigns one detector box to at most one region of an `orange.arena_group` v1 fit, and the
record Orange keeps per detection.

Rule (arithmetic agreed with Citrus on 2026-12-19):

1. centroid = (x + w/2, y + h/2) in native source pixels, in double. Boxes arrive as float32
   (SHAMAN) and are widened to double before the centroid.
2. `invalid` when the region list is empty, when x, y, w or h is not finite, when w or h is
   negative (0 is allowed), or when the centroid is outside [0, width) x [0, height). Only the
   centroid is tested against the frame, not the whole box: the wells never reach the frame edge.
3. Per region, d = sqrt(dx*dx + dy*dy) from the centroid to the fitted centre. Inside when
   d <= radius - dead_zone_inset; in the region's dead zone when radius - dead_zone_inset < d <= radius.
4. `assigned` when exactly one region has the centroid inside (whatever other regions' dead zones
   say); `ambiguous` when two or more do; `dead_zone` when none does and at least one dead zone
   holds it; `outside` otherwise. Never forced into the nearest region.
5. Outcome codes, Citrus's order: 0 assigned, 1 outside, 2 dead_zone, 3 ambiguous, 4 invalid.

Files:

- `conformance_cases.json`: 26 cases (4 added by Citrus on 2026-12-20) (frame, region set, box, expected record). Expected values
  were worked out by hand; boundary cases sit on exact distances (3-4-5 triangles), so fused
  multiply-add cannot change them. An implementation passes when outcome, outcome_code,
  region_id and candidate_region_ids match exactly and boundary_distance_px within 1e-9.
  Non-finite inputs are written as the strings `NaN`, `Infinity`, `-Infinity`. Every input value
  must be exactly representable in float32 (the Python reference checks this).
- `valid/record_*`, `invalid/record_*`: per-detection records against
  `docs/schemas/orange_arena_assignment_v1.schema.json`.

Implementations: `src/arena_assignment.h` (C++, checked by `arena_assignment_tests`, built with
the host's -ffast-math; finiteness is tested on the bits because -ffinite-math-only may fold
std::isfinite to true) and `tools/arena_assignment_reference.py` (plain Python, for Citrus to
copy).
