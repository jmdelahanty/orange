#!/usr/bin/env python3
"""Grey-outside-the-box drafts (sw-5mpc): fixtures against the three draft schemas, in jsonschema.

Everything under tools/fixtures/crop_kept_region_v1/valid must validate and everything under
invalid/ must fail. The version 1 crop output schema (which Palette pins) must refuse the
version 2 document: a reader that does not know the mode must not accept such a recording.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

try:
    from jsonschema import Draft202012Validator
    from referencing import Registry, Resource
except ImportError:
    sys.exit("crop_kept_region_schema_tests: python3 needs the jsonschema package")

REPO = Path(__file__).resolve().parents[1]
SCHEMAS = REPO / "docs" / "schemas"
FIXTURES = REPO / "tools" / "fixtures" / "crop_kept_region_v1"
KINDS = {
    "fill_": "orange_crop_outside_fill_v1.schema.json",
    "row_": "orange_crop_kept_region_v1.schema.json",
    "crop_output_": "orange_recording_crop_output_v2.schema.json",
}


def load(path: Path):
    return json.loads(path.read_text(encoding="utf-8"))


def registry() -> Registry:
    # A $ref by file name resolves against the referring schema's $id, which has no path,
    # so the file name itself is the key.
    return Registry().with_resources(
        [(p.name, Resource.from_contents(load(p))) for p in sorted(SCHEMAS.glob("*.schema.json"))])


def main() -> int:
    reg = registry()
    validators = {}
    for prefix, name in KINDS.items():
        schema = load(SCHEMAS / name)
        Draft202012Validator.check_schema(schema)
        assert "DRAFT" in schema["title"], f"{name}: a draft says DRAFT in its title"
        validators[prefix] = Draft202012Validator(schema, registry=reg)
    failures = 0
    counts = {"valid": 0, "invalid": 0}
    for expected in counts:
        for path in sorted((FIXTURES / expected).glob("*.json")):
            prefix = next(p for p in KINDS if path.name.startswith(p))
            ok = validators[prefix].is_valid(load(path))
            counts[expected] += 1
            if ok != (expected == "valid"):
                failures += 1
                print(f"[FAIL] {expected} {path.name}: jsonschema says {'valid' if ok else 'invalid'}")
    v1 = Draft202012Validator(load(SCHEMAS / "orange_recording_crop_output_v1.schema.json"), registry=reg)
    if v1.is_valid(load(FIXTURES / "valid" / "crop_output_v2.json")):
        failures += 1
        print("[FAIL] the version 1 crop output schema accepts a version 2 document")
    if counts["valid"] < 7 or counts["invalid"] < 17:
        failures += 1
        print(f"[FAIL] fixture set incomplete: {counts}")
    print(f"crop_kept_region_schema_tests: {counts}, {failures} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
