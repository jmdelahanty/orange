#!/usr/bin/env python3
"""Arena-group v1 DRAFT fixtures against their schemas, in jsonschema.

tools/fixtures/arena_group_v1 against orange_arena_group_v1 and tools/fixtures/arena_assignment_v1
(record_* files) against orange_arena_assignment_v1: everything under valid/ must validate and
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
except ImportError:
    sys.exit("arena_groups_schema_fixture_tests: python3 needs the jsonschema package")

REPO = Path(__file__).resolve().parents[1]
SCHEMAS = REPO / "docs" / "schemas"
FIXTURES = REPO / "tools" / "fixtures"
# (fixture dir, schema, minimum valid, minimum invalid)
SETS = [
    ("arena_group_v1", "orange_arena_group_v1.schema.json", 2, 24),
    ("arena_assignment_v1", "orange_arena_assignment_v1.schema.json", 5, 11),
]


def main() -> int:
    failures = 0
    for folder, schema_name, min_valid, min_invalid in SETS:
        schema = json.loads((SCHEMAS / schema_name).read_text())
        Draft202012Validator.check_schema(schema)
        validator = Draft202012Validator(schema)
        for kind, should_pass, minimum in (("valid", True, min_valid), ("invalid", False, min_invalid)):
            paths = sorted((FIXTURES / folder / kind).glob("*.json"))
            if len(paths) < minimum:
                print(f"[FAIL] {folder}/{kind}: {len(paths)} files, expected at least {minimum}")
                failures += 1
            for path in paths:
                errors = list(validator.iter_errors(json.loads(path.read_text())))
                ok = (not errors) if should_pass else bool(errors)
                detail = "" if ok else (f": {errors[0].message}" if errors else ": validated but must fail")
                print(f"[{'PASS' if ok else 'FAIL'}] {folder}/{kind}/{path.name}{detail}")
                failures += 0 if ok else 1
    print("all arena-group fixtures agree with their schemas" if failures == 0 else f"{failures} failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
