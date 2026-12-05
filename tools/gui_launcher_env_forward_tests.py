#!/usr/bin/env python3
"""Every ORANGE_* key run_gui_guided_capture_smoke.sh puts in the Orange GUI's
environment must be forwarded to the sudo wrapper by run_gui_aq_off_validation.sh.

On 2026-12-05 (omnifin0 kenji, step 6) ORANGE_GUI_FIXTURE_STATE and
ORANGE_GUI_FIXTURE_APERTURE_SHAPE were set by the guided launcher and allowed by
the wrapper, but run_gui_aq_off_validation.sh never forwarded them, so the GUI
captured with its default holder_installed_dish_absent and Citrus refused the
fit. Static check: a key is forwarded when run_gui_aq_off_validation.sh names it
in ENV_ARGS, in a forwarded-name list, under a forwarded compgen prefix, or
reads it itself.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GUIDED = (ROOT / "scripts/run_gui_guided_capture_smoke.sh").read_text(encoding="utf-8")
AQ_OFF = (ROOT / "scripts/run_gui_aq_off_validation.sh").read_text(encoding="utf-8")
FOURCAM = (ROOT / "scripts/run_gui_fourcam_external_ipc_validation.sh").read_text(encoding="utf-8")


def guided_keys() -> set[str]:
    return set(re.findall(r'"(ORANGE_[A-Z0-9_]+)=', GUIDED))


def forwarded(key: str) -> bool:
    prefixes = re.findall(r"compgen -e (ORANGE_[A-Z0-9_]+)", AQ_OFF)
    if any(key.startswith(prefix) for prefix in prefixes):
        return True
    if re.search(rf'ENV_ARGS\+=\("{key}=', AQ_OFF):
        return True
    if re.search(rf"^\s*{key}\s*(\\|;)", AQ_OFF, re.MULTILINE):  # in a `for var_name in` list
        return True
    # read by the launcher itself (e.g. ORANGE_GUI_EXPECT_CAMERAS -> its camera check)
    if re.search(r"\$\{" + key + r"(:-|\})", AQ_OFF):
        return True
    # set by the four-camera launcher itself from the same variable, then forwarded
    if re.search(rf"export {key}=", FOURCAM) and re.search(rf'"{key}=', AQ_OFF):
        return True
    return False


def main() -> int:
    keys = guided_keys()
    assert "ORANGE_GUI_FIXTURE_STATE" in keys and len(keys) > 20, keys
    missing = sorted(key for key in keys if not forwarded(key))
    if missing:
        print("FAIL: set by run_gui_guided_capture_smoke.sh but not forwarded by "
              "run_gui_aq_off_validation.sh: " + ", ".join(missing))
        return 1
    print(f"ok: all {len(keys)} guided-capture env keys are forwarded")
    return 0


if __name__ == "__main__":
    sys.exit(main())
