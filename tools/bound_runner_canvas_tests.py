#!/usr/bin/env python3
"""scripts/run_orange_citrus_bound.sh: which Citrus canvas a run launches (dry runs only).

2026-12-06: the runner started Citrus on shadow unless --canvas was given, whatever
canvas the orchard plan named. Now a plan-declared run (--declaration-dir) launches the
canvas_name of the plan's Citrus declaration request, refuses a --canvas that differs,
and refuses a plan that names no canvas; a blank run keeps --canvas, default shadow.
Uses a temporary Citrus root (canvas configs, system_config.yml, a stub binary) and a
one-file camera preset; nothing is launched (no --execute).
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RUNNER = ROOT / "scripts" / "run_orange_citrus_bound.sh"


def make_env(tmp: Path) -> tuple[dict, Path, Path]:
    citrus = tmp / "citrus"
    for canvas in ("shadow", "kenji"):
        folder = citrus / "targets" / "rigs" / "omnifin0" / canvas
        folder.mkdir(parents=True)
        (folder / f"{canvas}.json").write_text("{}")
    (citrus / "system_config.yml").write_text("recording_observation_acceptance_schema_version: 4\n")
    binary = citrus / "targets" / "citrus"
    binary.write_text("#!/bin/sh\nexit 0\n")
    binary.chmod(0o755)
    preset = tmp / "preset"
    preset.mkdir()
    (preset / "2010093.json").write_text('{"camera": 1}')
    protocol = tmp / "protocol.json"
    protocol.write_text("{}")
    env = dict(os.environ, CITRUS_ROOT=str(citrus))
    return env, preset, protocol


def declaration(tmp: Path, canvas_name) -> Path:
    folder = tmp / f"decl_{canvas_name}"
    folder.mkdir()
    (folder / "S1.orange_declaration.json").write_text("{}")
    request = {"schema_id": "x", "rig_id": "omnifin0", "arenas": []}
    if canvas_name is not None:
        request["canvas_name"] = canvas_name
    (folder / "S1.citrus_declaration_request.json").write_text(json.dumps(request))
    return folder


def run(env: dict, preset: Path, protocol: Path, tmp: Path, *extra: str) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["bash", str(RUNNER), "--protocol", str(protocol), "--declared-by", "tester",
         "--camera-config-dir", str(preset), "--out-dir", str(tmp / "out"), *extra],
        env=env, capture_output=True, text=True, timeout=60)


def launched_canvas(result: subprocess.CompletedProcess) -> str:
    for line in result.stderr.splitlines():
        if line.startswith("[bound-run]"):
            for field in line.split():
                if field.startswith("canvas="):
                    return Path(field.split("=", 1)[1]).parent.name
    raise AssertionError(f"no [bound-run] line:\n{result.stderr}")


def main() -> int:
    with tempfile.TemporaryDirectory() as name:
        tmp = Path(name)
        env, preset, protocol = make_env(tmp)
        kenji_plan = declaration(tmp, "kenji")

        result = run(env, preset, protocol, tmp)
        assert launched_canvas(result) == "shadow", result.stderr
        print("ok blank run without --canvas: shadow")

        result = run(env, preset, protocol, tmp, "--canvas", "kenji")
        assert launched_canvas(result) == "kenji", result.stderr
        print("ok blank run with --canvas kenji: kenji")

        result = run(env, preset, protocol, tmp, "--declaration-dir", str(kenji_plan))
        assert launched_canvas(result) == "kenji", result.stderr
        print("ok plan run without --canvas: the plan's canvas")

        result = run(env, preset, protocol, tmp, "--declaration-dir", str(kenji_plan), "--canvas", "kenji")
        assert launched_canvas(result) == "kenji", result.stderr
        print("ok plan run with the same --canvas")

        result = run(env, preset, protocol, tmp, "--declaration-dir", str(kenji_plan), "--canvas", "shadow")
        assert result.returncode == 2 and "differs from the plan's canvas kenji" in result.stderr, result.stderr
        print("ok plan run with a different --canvas is refused")

        for bad in (None, "PLACEHOLDER_CANVAS"):
            folder = declaration(tmp, bad)
            result = run(env, preset, protocol, tmp, "--declaration-dir", str(folder))
            assert result.returncode == 2 and "names no canvas" in result.stderr, result.stderr
        print("ok plan without a canvas (missing, placeholder) is refused")
    return 0


if __name__ == "__main__":
    sys.exit(main())
