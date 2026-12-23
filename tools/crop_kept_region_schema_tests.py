#!/usr/bin/env python3
"""Grey-outside-the-box drafts (sw-5mpc): fixtures against the six draft schemas, in jsonschema.

Everything under tools/fixtures/crop_kept_region_v1/valid must validate and everything under
invalid/ must fail. The version 1 crop output schema (which Palette pins) must refuse the
version 2 document, and the version 1/2 output descriptor schema the version 4 one: a reader
that does not know the mode must not accept such a recording. The reasons in the row schema
and in the counts are the same closed list.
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
    "counts_": "orange_external_recorder_outside_fill_v1.schema.json",
    "summary_": "orange_external_recorder_summary_v3.schema.json",
    "output_": "orange_recording_output_v4.schema.json",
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
    for old, document in (("orange_recording_crop_output_v1", "crop_output_v2"),
                          ("orange_recording_output_v1", "output_v4")):
        reader = Draft202012Validator(load(SCHEMAS / f"{old}.schema.json"), registry=reg)
        if reader.is_valid(load(FIXTURES / "valid" / f"{document}.json")):
            failures += 1
            print(f"[FAIL] {old} accepts {document}.json")
    reasons = load(SCHEMAS / KINDS["row_"])["properties"]["kept_reason"]["enum"]
    counted = load(SCHEMAS / KINDS["counts_"])["properties"]["kept_reason_counts"]
    if reasons != counted["required"] or reasons != list(counted["properties"]):
        failures += 1
        print("[FAIL] the counts and the row schema do not list the same reasons")
    for path in sorted((FIXTURES / "valid").glob("counts_*.json")):
        document = load(path)
        if document["frame_count"] is not None and \
                sum(document["kept_reason_counts"].values()) != document["frame_count"]:
            failures += 1
            print(f"[FAIL] {path.name}: the counts do not add up to frame_count")
    if counts["valid"] < 12 or counts["invalid"] < 32:
        failures += 1
        print(f"[FAIL] fixture set incomplete: {counts}")
    print(f"crop_kept_region_schema_tests: {counts}, {failures} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
