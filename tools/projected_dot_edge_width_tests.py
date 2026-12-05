#!/usr/bin/env python3
"""Synthetic checks for scripts/projected_dot_edge_width.py (juicebox env).

Draws a grid of discs blurred by a known Gaussian, then checks the fitted edge
FWHM (2.3548 sigma), the screen/reference ratio, the --max-ratio exit code, a
camera missing from one session, and the brightest-unclipped capture choice.
"""

from __future__ import annotations

import contextlib
import io
import sys
import tempfile
from pathlib import Path

import numpy as np
from PIL import Image
from scipy import ndimage

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

import projected_dot_edge_width as tool  # noqa: E402

SIZE = 1000
RADIUS = 30
PITCH = 160


def dot_image(sigma: float, level: float = 150.0) -> np.ndarray:
    yy, xx = np.mgrid[0:SIZE, 0:SIZE]
    discs = np.zeros((SIZE, SIZE))
    for cy in range(120, SIZE - 100, PITCH):
        for cx in range(120, SIZE - 100, PITCH):
            discs[(yy - cy) ** 2 + (xx - cx) ** 2 <= RADIUS ** 2] = 1.0
    image = 25.0 + level * ndimage.gaussian_filter(discs, sigma)
    return np.clip(np.round(image), 0, 255).astype(np.uint8)


def write_session(root: Path, name: str, sigma: float, serials=("2010093",),
                  extra_clipped: bool = False) -> Path:
    session = root / name
    for serial in serials:
        captures = session / "artifacts" / f"Cam{serial}_arena_1" / "captures"
        captures.mkdir(parents=True)
        Image.fromarray(dot_image(sigma, 60.0)).save(captures / "homography_grid_0001.png")
        Image.fromarray(dot_image(sigma)).save(captures / "homography_grid_0002.png")
        if extra_clipped:
            Image.fromarray(dot_image(sigma, 400.0)).save(captures / "homography_grid_0003.png")
    return session


def run(args: list[str]) -> int:
    with contextlib.redirect_stdout(io.StringIO()):
        return tool.main(args)


def test_fwhm_matches_gaussian() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        for sigma in (4.0, 8.0):
            session = write_session(Path(tmp), f"s{sigma}", sigma)
            path = tool.find_captures(session, "homography_grid")["2010093"]
            measured = tool.measure_image(path, 250, 200, 40)
            expected = 2.3548 * sigma
            assert measured["dots_measured"] >= 16, measured
            assert abs(measured["edge_fwhm_px_median"] - expected) < 0.06 * expected, (
                sigma, measured["edge_fwhm_px_median"], expected)


def test_ratio_and_exit_codes() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        reference = write_session(root, "ref", 5.0, ("2010093", "2010094"), extra_clipped=True)
        same = write_session(root, "same", 5.0, ("2010093",))
        wider = write_session(root, "wider", 7.0, ("2010093",))
        # the clipped capture is never chosen
        assert tool.find_captures(reference, "homography_grid")["2010093"].name.endswith("0002.png")
        # 2010094 has no screen capture: reported and skipped (single-arena screen)
        assert run(["--reference", str(reference), "--screen", str(same), "--max-ratio", "1.1"]) == 0
        assert run(["--reference", str(reference), "--screen", str(wider), "--max-ratio", "1.1"]) == 1
        json_path = root / "out.json"
        assert run(["--reference", str(reference), "--screen", str(wider), "--json", str(json_path)]) == 0
        text = json_path.read_text()
        assert '"missing_screen"' in text and '"edge_fwhm_ratio"' in text
        nothing = write_session(root, "other", 5.0, ("2010095",))
        assert run(["--reference", str(reference), "--screen", str(nothing)]) == 1


def main() -> int:
    for test in (test_fwhm_matches_gaussian, test_ratio_and_exit_codes):
        test()
        print(f"ok {test.__name__}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
