#!/usr/bin/env python3
"""orange.arena_assignment v1 (DRAFT 2026-12-20) in plain Python, and its conformance check.

The same rule as src/arena_assignment.h, written independently so another implementation (Citrus)
can copy it. Run with no argument to check tools/fixtures/arena_assignment_v1/conformance_cases.json;
exit 1 on any mismatch.

  arena_assignment_reference.py [cases.json]
"""

from __future__ import annotations

import json
import math
import sys
from pathlib import Path

OUTCOME_CODES = {"assigned": 0, "outside": 1, "dead_zone": 2, "ambiguous": 3, "invalid": 4}
DEFAULT_CASES = Path(__file__).resolve().parent / "fixtures" / "arena_assignment_v1" / "conformance_cases.json"


def number(value) -> float:
    """JSON numbers, or the strings NaN / Infinity / -Infinity the cases use for non-finite values."""
    if isinstance(value, str):
        return {"NaN": math.nan, "Infinity": math.inf, "-Infinity": -math.inf}[value]
    return float(value)


def assign(box: dict, width_px: int, height_px: int, regions: list[dict]) -> dict:
    invalid = {"outcome": "invalid", "outcome_code": 4, "region_id": None,
               "candidate_region_ids": [], "boundary_distance_px": None}
    x, y, w, h = (number(box[k]) for k in ("x", "y", "w", "h"))
    if not regions or not all(math.isfinite(v) for v in (x, y, w, h)):
        return invalid
    cx = x + w / 2.0
    cy = y + h / 2.0
    if not (math.isfinite(cx) and math.isfinite(cy) and 0.0 <= cx < width_px and 0.0 <= cy < height_px):
        return invalid
    inside, dead_zone, best = [], [], -math.inf
    for region in regions:
        dx = cx - float(region["center_x_px"])
        dy = cy - float(region["center_y_px"])
        d = math.sqrt(dx * dx + dy * dy)
        valid_radius = float(region["radius_px"]) - float(region["dead_zone_inset_px"])
        if d <= valid_radius:
            inside.append(region["region_id"])
        elif d <= float(region["radius_px"]):
            dead_zone.append(region["region_id"])
        best = max(best, valid_radius - d)
    if len(inside) == 1:
        outcome, region_id, candidates = "assigned", inside[0], inside
    elif len(inside) > 1:
        outcome, region_id, candidates = "ambiguous", None, sorted(inside)
    elif dead_zone:
        outcome, region_id, candidates = "dead_zone", None, sorted(dead_zone)
    else:
        outcome, region_id, candidates = "outside", None, []
    return {"outcome": outcome, "outcome_code": OUTCOME_CODES[outcome], "region_id": region_id,
            "candidate_region_ids": candidates, "boundary_distance_px": best}


def check(path: Path) -> int:
    doc = json.loads(path.read_text())
    if doc.get("rule_id") != "orange.arena_assignment" or doc.get("rule_version") != 1:
        print(f"[FAIL] {path}: not orange.arena_assignment v1 cases")
        return 1
    failures = 0
    for case in doc["cases"]:
        regions = doc["region_sets"][case["regions"]]
        got = assign(case["box"], case["frame"]["width_px"], case["frame"]["height_px"], regions)
        want = case["expected"]
        ok = all(got[k] == want[k] for k in ("outcome", "outcome_code", "region_id", "candidate_region_ids"))
        if want["boundary_distance_px"] is None or got["boundary_distance_px"] is None:
            ok = ok and got["boundary_distance_px"] is None and want["boundary_distance_px"] is None
        else:
            ok = ok and abs(got["boundary_distance_px"] - want["boundary_distance_px"]) <= 1e-9
        print(f"[{'PASS' if ok else 'FAIL'}] {case['name']}" + ("" if ok else f": got {got}, want {want}"))
        failures += 0 if ok else 1
    print(f"{len(doc['cases']) - failures}/{len(doc['cases'])} cases pass")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(check(Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_CASES))
