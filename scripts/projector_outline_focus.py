#!/usr/bin/env python3
"""Projector focus check: edge width of the projected arena outline per camera.

Reads one calibration session's arena_projection captures (the arena-outline
rectangle that arena centering projects) and measures, for each camera, the
four outline edges (top, bottom, left, right): peak height above the interior
background and the full width at half maximum (FWHM) of the line profile, in
camera pixels. A sharper projector focus gives a narrower edge.

History: used as a scratch tool during the 2026-11-18/19 omnifin0 recommission
(blurred outline 43-66 px after a disturbance, 39-46 px after Jeremy refocused,
the same band as 2026-11-13). Those numbers belong to the gel_cup_holder screen
height; a new screen plane (e.g. rev 18 gel_in_dish_on_solid_shelf) needs its
own pass line, which this tool does not set. It only measures; --max-fwhm-px
turns the measurement into an exit code when the caller has a line.

Profiles: each edge is the mean of a band of rows (top/bottom) or columns
(left/right) through the middle of the image, searched within --edge-window-px
of the image border, where the outline lands for a camera that sees its whole
arena rectangle. FWHM is measured at half the peak height above the background
(median of the image interior), with linear interpolation at both crossings.
The 11-19 scratch numbers counted whole pixels, so on the same session
(calsess_2026_11_19T02_09_50Z_shadow) this tool reads about 1 px narrower:
37.8-44.2 px against 39-46.

Usage (juicebox env: numpy + PIL):
  projector_outline_focus.py <calsess dir> [--json out.json] [--max-fwhm-px N]
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Any

import numpy as np
from PIL import Image

# omnifin0: camera serial -> arena (cameras 93..96 look at arenas 1..4).
DEFAULT_CAMERA_ARENAS = (
    ("2010093", "arena_1"),
    ("2010094", "arena_2"),
    ("2010095", "arena_3"),
    ("2010096", "arena_4"),
)
EDGES = ("top", "bottom", "left", "right")


def parse_camera_arenas(value: str) -> list[tuple[str, str]]:
    pairs = []
    for item in value.split(","):
        serial, sep, arena = item.partition(":")
        if not sep or not serial or not arena:
            raise argparse.ArgumentTypeError(
                f"expected serial:arena_id[,serial:arena_id...], got {item!r}"
            )
        pairs.append((serial.strip(), arena.strip()))
    return pairs


def edge_profile(profile: np.ndarray, lo: int, hi: int, background: float) -> dict[str, Any]:
    """Peak and FWHM of the brightest line in profile[lo:hi]."""
    segment = profile[lo:hi]
    peak_index = int(np.argmax(segment))
    peak = float(segment[peak_index]) - background
    if peak <= 0.0:
        return {"status": "no_line", "peak_above_background": peak}
    half = background + peak / 2.0

    left = peak_index
    while left > 0 and segment[left] > half:
        left -= 1
    right = peak_index
    while right < len(segment) - 1 and segment[right] > half:
        right += 1
    if segment[left] > half or segment[right] > half:
        return {
            "status": "line_touches_window",
            "peak_above_background": round(peak, 2),
            "position_px": lo + peak_index,
        }

    def crossing(outside: int, inside: int) -> float:
        a, b = float(segment[outside]), float(segment[inside])
        return outside + (half - a) / (b - a) * (inside - outside) if b != a else float(outside)

    left_x = crossing(left, left + 1)
    right_x = crossing(right, right - 1)
    return {
        "status": "measured",
        "peak_above_background": round(peak, 2),
        "fwhm_px": round(right_x - left_x, 2),
        "position_px": lo + peak_index,
    }


def measure_image(
    image: np.ndarray, edge_window_px: int, band_fraction: float, interior_margin_px: int
) -> dict[str, Any]:
    height, width = image.shape
    if min(height, width) <= 2 * max(edge_window_px, interior_margin_px):
        raise ValueError(f"image {width}x{height} is too small for the edge window")
    interior = image[interior_margin_px:height - interior_margin_px,
                     interior_margin_px:width - interior_margin_px]
    background = float(np.median(interior))
    band_rows = (int(height * (0.5 - band_fraction / 2)), int(height * (0.5 + band_fraction / 2)))
    band_cols = (int(width * (0.5 - band_fraction / 2)), int(width * (0.5 + band_fraction / 2)))
    column_profile = image[:, band_cols[0]:band_cols[1]].mean(axis=1)  # along y
    row_profile = image[band_rows[0]:band_rows[1], :].mean(axis=0)  # along x
    edges = {
        "top": edge_profile(column_profile, 0, edge_window_px, background),
        "bottom": edge_profile(column_profile, height - edge_window_px, height, background),
        "left": edge_profile(row_profile, 0, edge_window_px, background),
        "right": edge_profile(row_profile, width - edge_window_px, width, background),
    }
    return {"background": round(background, 2), "edges": edges}


def find_capture(session: Path, serial: str, arena_id: str) -> Path:
    captures = sorted(
        (session / "artifacts" / f"Cam{serial}_{arena_id}" / "captures").glob(
            "arena_projection_*.png"
        )
    )
    if not captures:
        raise FileNotFoundError(
            f"no arena_projection capture for Cam{serial}_{arena_id} under {session}"
        )
    return captures[0]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("session", type=Path, help="calibration session directory (calsess_*)")
    parser.add_argument(
        "--camera-arenas", type=parse_camera_arenas, default=list(DEFAULT_CAMERA_ARENAS),
        help="serial:arena_id pairs (default: omnifin0's 2010093..96 -> arena_1..4)",
    )
    parser.add_argument("--edge-window-px", type=int, default=300)
    parser.add_argument("--band-fraction", type=float, default=1.0 / 3.0,
                        help="central fraction of the image averaged into each profile")
    parser.add_argument("--interior-margin-px", type=int, default=600)
    parser.add_argument("--max-fwhm-px", type=float,
                        help="exit 1 if any edge is unmeasured or wider than this")
    parser.add_argument("--json", type=Path, help="also write the results here")
    args = parser.parse_args(argv)
    if not 0.0 < args.band_fraction <= 1.0:
        parser.error("--band-fraction must be in (0, 1]")

    results: dict[str, Any] = {
        "tool": "projector_outline_focus",
        "session": str(args.session.resolve()),
        "parameters": {
            "edge_window_px": args.edge_window_px,
            "band_fraction": args.band_fraction,
            "interior_margin_px": args.interior_margin_px,
            "max_fwhm_px": args.max_fwhm_px,
        },
        "cameras": {},
    }
    failed = False
    for serial, arena_id in args.camera_arenas:
        path = find_capture(args.session, serial, arena_id)
        image = np.asarray(Image.open(path).convert("L"), dtype=np.float64)
        measured = measure_image(
            image, args.edge_window_px, args.band_fraction, args.interior_margin_px
        )
        measured["capture"] = str(path)
        results["cameras"][serial] = {"arena_id": arena_id, **measured}
        cells = []
        for name in EDGES:
            edge = measured["edges"][name]
            if edge["status"] != "measured":
                failed = True
                cells.append(f"{name[0].upper()} {edge['status']}")
                continue
            if args.max_fwhm_px is not None and edge["fwhm_px"] > args.max_fwhm_px:
                failed = True
            cells.append(
                f"{name[0].upper()} fwhm {edge['fwhm_px']:.1f} pk {edge['peak_above_background']:.0f}"
                f" at {edge['position_px']}"
            )
        print(f"{serial} {arena_id} bg {measured['background']:.0f}  " + "  ".join(cells))

    if args.json:
        args.json.write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    if args.max_fwhm_px is not None:
        print("PASS" if not failed else f"FAIL (an edge is unmeasured or wider than {args.max_fwhm_px} px)")
        return 1 if failed else 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
