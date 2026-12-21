#!/usr/bin/env python3
"""Arena-group DRAFT fixtures against their schemas, in jsonschema.

Each folder in SETS against its schema (arena_assignment_v1: the record_* files; its
conformance_cases.json is not a record): everything under valid/ must validate and
everything under invalid/ must fail. The generated C++ readers are checked on the same files by
arena_groups_schema_fixture_tests (C++); the assignment rule's conformance cases by
arena_assignment_tests (C++) and tools/arena_assignment_reference.py.

  arena_groups_schema_fixture_tests.py
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

try:
    from jsonschema import Draft202012Validator
    from referencing import Registry, Resource
    from referencing.jsonschema import DRAFT202012
except ImportError:
    sys.exit("arena_groups_schema_fixture_tests: python3 needs the jsonschema package")

REPO = Path(__file__).resolve().parents[1]
SCHEMAS = REPO / "docs" / "schemas"
FIXTURES = REPO / "tools" / "fixtures"
# (fixture dir, schema, minimum valid, minimum invalid)
SETS = [
    ("arena_group_v1", "orange_arena_group_v1.schema.json", 1, 25),
    ("arena_assignment_v1", "orange_arena_assignment_v1.schema.json", 5, 11),
    ("dish_top_rim_observation_v5", "orange_calibration_dish_top_rim_observation_v5.schema.json", 2, 25),
    ("recording_geometry_contract_v4", "orange_recording_geometry_contract_v4.schema.json", 4, 33),
    ("recording_start_declaration_v3", "orange_recording_start_declaration_v3.schema.json", 8, 20),
    ("yolo_event_v6", "orange_yolo_event_v6.schema.json", 10, 20),
    ("stream_manifest_v1", "orange_stream_manifest_v1.schema.json", 5, 20),
    ("pose_event_v4", "orange_pose_event_v4.schema.json", 5, 20),
    ("crop_ledger_v2", "orange_crop_ledger_v2.schema.json", 9, 20),
    ("camera_delivery_v1", "orange_camera_delivery_v1.schema.json", 5, 21),
    ("recording_subject_confirmation_v3", "orange_recording_subject_confirmation_v3.schema.json", 8, 20),
    ("recording_subject_reference_v4", "orange_recording_subject_reference_v4.schema.json", 7, 19),
    ("dish_rim_gate_evaluation_v2", "orange_calibration_dish_rim_gate_evaluation_v2.schema.json", 7, 20),
    ("dish_top_rim_observation_v6", "orange_calibration_dish_top_rim_observation_v6.schema.json", 3, 20),
    ("recording_geometry_assets_v3", "orange_recording_geometry_assets_v3.schema.json", 4, 21),
    ("target_filter_recording_arm_v2", "orange_analytics_target_filter_recording_arm_v2.schema.json", 5, 20),
]
# Fixtures that are a block keyed by camera serial, each value one document (the schema describes
# one camera's entry): valid when every value validates, invalid when at least one fails.
BLOCK_SETS = {"recording_subject_reference_v4"}


def registry():
    """Every schema in docs/schemas, by $id and by file name (the drafts $ref both ways)."""
    resources = []
    for path in sorted(SCHEMAS.glob("*.schema.json")):
        contents = json.loads(path.read_text())
        resource = Resource.from_contents(contents, default_specification=DRAFT202012)
        resources.append((path.name, resource))
        if "$id" in contents:
            resources.append((contents["$id"], resource))
    return Registry().with_resources(resources)


def main() -> int:
    failures = 0
    schemas = registry()
    for folder, schema_name, min_valid, min_invalid in SETS:
        schema = json.loads((SCHEMAS / schema_name).read_text())
        Draft202012Validator.check_schema(schema)
        validator = Draft202012Validator(schema, registry=schemas)
        for kind, should_pass, minimum in (("valid", True, min_valid), ("invalid", False, min_invalid)):
            paths = sorted((FIXTURES / folder / kind).glob("*.json"))
            if len(paths) < minimum:
                print(f"[FAIL] {folder}/{kind}: {len(paths)} files, expected at least {minimum}")
                failures += 1
            for path in paths:
                if folder == "arena_assignment_v1" and not path.name.startswith("record_"):
                    continue
                doc = json.loads(path.read_text())
                docs = list(doc.values()) if folder in BLOCK_SETS else [doc]
                errors = [e for d in docs for e in validator.iter_errors(d)]
                ok = (not errors) if should_pass else bool(errors)
                detail = "" if ok else (f": {errors[0].message}" if errors else ": validated but must fail")
                print(f"[{'PASS' if ok else 'FAIL'}] {folder}/{kind}/{path.name}{detail}")
                failures += 0 if ok else 1
    print("all arena-group fixtures agree with their schemas" if failures == 0 else f"{failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
