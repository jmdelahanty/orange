#!/usr/bin/env python3
"""Synthetic checks for scripts/projector_outline_focus.py (juicebox env).

Draws an arena-outline rectangle blurred by a known Gaussian, then checks the
FWHM on all four edges (Gaussian FWHM = 2.3548 sigma), the --max-fwhm-px exit
code and the missing-capture refusal.
"""

from __future__ import annotations

import contextlib
import io
import sys
import tempfile
from pathlib import Path

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

import projector_outline_focus as tool  # noqa: E402

SIZE = 1200
WINDOW = 150
MARGIN = 300


def outline_image(sigma: float, inset: int = 60) -> np.ndarray:
    x = np.arange(SIZE, dtype=np.float64)

    def line(center: float) -> np.ndarray:
        return np.exp(-0.5 * ((x - center) / sigma) ** 2)

    rows = line(inset) + line(SIZE - 1 - inset)  # top and bottom, along y
    cols = line(inset) + line(SIZE - 1 - inset)  # left and right, along x
    image = 20.0 + 200.0 * np.maximum(rows[:, None], cols[None, :])
    return np.clip(image, 0, 255)


def write_session(root: Path, sigma: float) -> Path:
    session = root / "calsess_test"
    for serial, arena in tool.DEFAULT_CAMERA_ARENAS:
        captures = session / "artifacts" / f"Cam{serial}_{arena}" / "captures"
        captures.mkdir(parents=True)
        Image.fromarray(outline_image(sigma).astype(np.uint8)).save(
            captures / "arena_projection_0001.png"
        )
    return session


def run(args: list[str]) -> int:
    with contextlib.redirect_stdout(io.StringIO()):
        return tool.main(args)


def test_fwhm_matches_gaussian() -> None:
    for sigma in (4.0, 8.0):
        measured = tool.measure_image(outline_image(sigma), WINDOW, 1 / 3, MARGIN)
        expected = 2.3548 * sigma
        for name in tool.EDGES:
            edge = measured["edges"][name]
            assert edge["status"] == "measured", (name, edge)
            assert abs(edge["fwhm_px"] - expected) < 0.6, (sigma, name, edge["fwhm_px"], expected)


def test_exit_codes_and_refusal() -> None:
    common = ["--edge-window-px", str(WINDOW), "--interior-margin-px", str(MARGIN)]
    with tempfile.TemporaryDirectory() as tmp:
        session = write_session(Path(tmp), sigma=6.0)  # FWHM about 14.1 px
        assert run([str(session), *common]) == 0
        assert run([str(session), *common, "--max-fwhm-px", "16"]) == 0
        assert run([str(session), *common, "--max-fwhm-px", "12"]) == 1
        json_path = Path(tmp) / "out.json"
        assert run([str(session), *common, "--json", str(json_path)]) == 0
        assert "2010096" in json_path.read_text()
        try:
            run([str(session), *common, "--camera-arenas", "2010099:arena_9"])
        except FileNotFoundError:
            pass
        else:
            raise AssertionError("missing capture was not refused")


def main() -> int:
    for test in (test_fwhm_matches_gaussian, test_exit_codes_and_refusal):
        test()
        print(f"ok {test.__name__}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
