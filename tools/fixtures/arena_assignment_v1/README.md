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
3. Per region, d = sqrt(dx*dx + dy*dy) from the centroid to the fitted centre. The region's
   detection circle is concentric with the fitted rim, radius `radius + centroid_gate_outset`
   (outset >= 0). Inside when d <= radius + centroid_gate_outset.
   - This is the single-dish gate, `bounding_box_centroid_inside_valid_detection_region` (signed
     distance >= 0), with the same runtime outset: `src/yolo_spatial_mask.h`
     `kDefaultCentroidGateOutsetPx` = 25 px (Jeremy 2026-11-23, from the 2026-11-22 fish audit:
     wall-hugging fish had centroids 1-6 px outside the registered circle; override
     `ORANGE_YOLO_SPATIAL_MASK_GATE_OUTSET_PX`). The group fit records the value per region
     (`orange.arena_group` v1 `centroid_gate_outset_px`).
   - Revised 2026-12-20 (Jeremy: "Wall behavior definitely matters"). The first draft had an
     inward `dead_zone_inset` (40 px in the fixtures) that sent wall-hugging larvae to the camera
     parent; it is gone.
4. `assigned` when exactly one region has the centroid inside; `ambiguous` when two or more do;
   `outside` otherwise. Never forced into the nearest region. A written fit cannot produce
   `ambiguous`: `orange.arena_group` v1 refuses detection circles that touch or overlap.
5. Outcome codes keep Citrus's numbers: 0 assigned, 1 outside, 3 ambiguous, 4 invalid. Code 2
   (the former `dead_zone`) is retired and never written.

Files:

- `conformance_cases.json`: 30 cases (frame, region set, box, expected record), revised
  2026-12-20 for the outward outset. The four_dishes set uses the production outset, 25 px.
  Wall cases: just inside the rim, on the rim, between the rim and the outward edge, on the
  outward edge, one px past it, and between two neighbouring wells. Citrus's four additions
  (negative w, negative h, no regions, centroid origin from a non-zero box) are kept. Expected values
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
