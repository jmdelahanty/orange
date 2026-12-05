#!/usr/bin/env python3
"""Unit tests for scripts/citrus_canvas_ready.py and the guided launcher's canvas resolution."""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from citrus_canvas_ready import canvas_state  # noqa: E402


def check(got: tuple[str, str], want: str, what: str) -> None:
    if got[0] != want:
        raise SystemExit(f"FAIL {what}: {got}")
    print(f"ok: {what} -> {got[0]} ({got[1]})")


def status(canvas: str, loaded: bool = True, rig: str = "omnifin0", claim: object = "omnifin0") -> dict:
    claim_json = {"rig_id": claim, "source": "autorun"} if isinstance(claim, str) else claim
    return {"ok": True, "status": {"rig_claim": claim_json, "arenas": [
        {"arena_id": f"arena_{i}", "rig_id": rig, "canvas_name": canvas, "loaded": loaded} for i in (1, 2)]}}


CITRUS_ROOT = Path(tempfile.mkdtemp(prefix="citrus_canvas_ready_tests_"))
for _canvas in ("kenji", "shadow"):
    (CITRUS_ROOT / "targets/rigs/omnifin0" / _canvas).mkdir(parents=True)
    (CITRUS_ROOT / "targets/rigs/omnifin0" / _canvas / f"{_canvas}.json").write_text("{}\n")


def plan_line(*args: str) -> str:
    completed = subprocess.run(
        [str(ROOT / "scripts/run_gui_guided_capture_smoke.sh"), "--profile", "unobstructed_canvas_commissioning",
         "--recipe", "homography_rings", "--cameras", "2010093", "--foreground-gray-u8", "24", *args],
        capture_output=True, text=True, check=False, env={**os.environ, "CITRUS_ROOT": str(CITRUS_ROOT)})
    return completed.stdout + completed.stderr


def main() -> int:
    check(canvas_state(status("kenji"), "omnifin0", "kenji"), "ready", "kenji loaded on omnifin0")
    check(canvas_state(status("shadow"), "omnifin0", "kenji"), "fail", "shadow loaded, kenji expected")
    check(canvas_state(status("kenji", loaded=False), "omnifin0", "kenji"), "wait", "no arena loaded yet")
    check(canvas_state(status("kenji", claim=None), "omnifin0", "kenji"), "wait", "rig not claimed yet")
    check(canvas_state(status("kenji", claim="other"), "omnifin0", "kenji"), "fail", "another rig claimed")
    check(canvas_state(status("kenji", rig="other"), "omnifin0", "kenji"), "fail", "arenas of another rig")
    check(canvas_state({"ok": False, "error": {"code": "x"}}, "omnifin0", "kenji"), "wait", "status refused")
    check(canvas_state({}, "omnifin0", "kenji"), "wait", "empty response")

    # Launcher dry runs (no --execute): Citrus canvas and config agree, or the launcher refuses.
    out = plan_line("--canvas", "kenji")
    assert f"citrus_canvas=kenji citrus_config={CITRUS_ROOT}/targets/rigs/omnifin0/kenji/kenji.json" in out, out
    assert "CITRUS_GUI_AUTORUN_CANVAS=kenji" in out, out
    out = plan_line("--citrus-config", str(CITRUS_ROOT / "targets/rigs/omnifin0/kenji/kenji.json"))
    assert "citrus_canvas=kenji" in out and "CITRUS_GUI_AUTORUN_CANVAS=kenji" in out, out
    out = plan_line()
    assert "citrus_canvas=shadow" in out and "CITRUS_GUI_AUTORUN_CANVAS=shadow" in out, out
    out = plan_line("--canvas", "kenji", "--citrus-config", str(CITRUS_ROOT / "targets/rigs/omnifin0/shadow/shadow.json"))
    assert "is not canvas kenji's file" in out, out
    out = plan_line("--canvas", "../shadow")
    assert "plain canvas name" in out, out
    print("ok: launcher canvas resolution (5 dry runs)")
    print("citrus_canvas_ready_tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
