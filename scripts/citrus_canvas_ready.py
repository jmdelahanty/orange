#!/usr/bin/env python3
"""Wait until the Citrus a launcher started has loaded the expected canvas, else refuse.

The capture launchers start their own Citrus with CITRUS_GUI_AUTORUN_CANVAS.
Before 2026-12-05 run_gui_guided_capture_smoke.sh hard-coded `shadow` there, so
captures for another canvas (omnifin0 kenji) would have been projected from
shadow while Orange labelled them with the other canvas's config. This check
reads Citrus's own status before any capture: every loaded arena's
canvas_name must equal --canvas, on the expected rig.

    citrus_canvas_ready.py --socket /tmp/citrus_local_control.sock --rig-id omnifin0 \
        --canvas kenji [--timeout-seconds 120] [--status-json out.json]

Exit 0 when ready (prints the canvas and arena ids); 1 on timeout or on a
different canvas or rig. Read only: it sends status requests only.
"""

from __future__ import annotations

import argparse
import json
import sys
import time
import uuid
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))
from orange_citrus_orchestrator import (  # noqa: E402
    CITRUS_REQUEST_SCHEMA_ID,
    build_status_request,
    send_unix_json,
)


def canvas_state(response: dict[str, Any], rig_id: str, canvas: str) -> tuple[str, str]:
    """('ready' | 'wait' | 'fail', reason) for one Citrus status response."""
    if not isinstance(response, dict) or not response.get("ok", False):
        error = response.get("error") if isinstance(response, dict) else None
        code = error.get("code") if isinstance(error, dict) else error
        return "wait", f"status_not_ok:{code}"
    status = response.get("status")
    if not isinstance(status, dict):
        return "wait", "status_missing"
    claim = status.get("rig_claim")
    if "rig_claim" in status:
        if claim is None:
            return "wait", "rig_not_claimed_yet"
        if not isinstance(claim, dict) or claim.get("rig_id") != rig_id:
            claimed = claim.get("rig_id") if isinstance(claim, dict) else claim
            return "fail", f"citrus_claimed_another_rig:{claimed}"
    arenas = status.get("arenas")
    if not isinstance(arenas, list):
        return "wait", "status_has_no_arenas"
    loaded = [a for a in arenas if isinstance(a, dict) and a.get("loaded")]
    if not loaded:
        return "wait", "no_arena_loaded_yet"
    names = sorted({str(a.get("canvas_name", "")) for a in loaded})
    rigs = sorted({str(a.get("rig_id", "")) for a in loaded})
    if names != [canvas]:
        return "fail", f"citrus_loaded_canvas:{','.join(names)} (expected {canvas})"
    if rigs != [rig_id]:
        return "fail", f"citrus_loaded_rig:{','.join(rigs)} (expected {rig_id})"
    ids = ",".join(str(a.get("arena_id", "")) for a in loaded)
    return "ready", f"canvas:{canvas} arenas:{ids}"


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--socket", required=True)
    parser.add_argument("--rig-id", required=True)
    parser.add_argument("--canvas", required=True)
    parser.add_argument("--timeout-seconds", type=float, default=120.0)
    parser.add_argument("--status-json", type=Path, help="write the deciding status response here")
    args = parser.parse_args(argv)
    deadline = time.monotonic() + args.timeout_seconds
    last = ""
    while True:
        try:
            response = send_unix_json(
                args.socket,
                build_status_request(CITRUS_REQUEST_SCHEMA_ID, f"canvas_ready:{uuid.uuid4()}",
                                     "orange_capture_launcher"),
                5.0,
            )
        except Exception as error:  # the socket may not answer yet
            response = {"ok": False, "error": {"code": f"socket:{type(error).__name__}"}}
        state, reason = canvas_state(response, args.rig_id, args.canvas)
        if reason != last:
            print(f"[citrus_canvas_ready] {state}: {reason}", flush=True)
            last = reason
        if state != "wait" or time.monotonic() > deadline:
            if args.status_json:
                args.status_json.write_text(json.dumps(response, indent=2) + "\n", encoding="utf-8")
            if state == "ready":
                return 0
            if state == "wait":
                print(f"[citrus_canvas_ready] fail: timed out ({reason})", flush=True)
            return 1
        time.sleep(0.5)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
