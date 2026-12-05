#!/usr/bin/env python3
"""Projector focus at a raised screen: projected dot edge width, reference vs screen.

Compares the edge width of projected calibration dots in two calibration
sessions, per camera: a REFERENCE session (dots on the surface the projector was
focused on, e.g. a Cinegel sheet on the bare shelf) and a SCREEN session (the
same kind of dots on a raised screen, e.g. Cinegel discs in dishes, +2.7 mm on
omnifin0 rev 18). If the screen dots' edges are no wider than the reference
dots', the focus set at the reference surface holds at the screen plane.

Why dots and not the arena outline: on a dish screen the outline square around
the arena circle does not fit inside the dish (its corners fall outside the
disc and the middle of each side sits about 1 mm from the wall). The dots lie
inside the arena circle.

Per dot: centroid of the thresholded blob, then the azimuthally averaged radial
profile (0.25 px bins) out to the typical dot radius + --profile-margin-px. A
Gaussian-blurred disc edge (erfc) is fitted to it; the edge width is that
Gaussian's FWHM (2.3548 sigma, the line-spread width), with the measured
10-90 % edge rise (2.563 sigma for a Gaussian edge) reported beside it.
Dots are skipped when they are clipped (any pixel >= --clip-u8), touch the
image border, are too small, or have a neighbour inside the profile radius.
Per camera the median over dots is reported, and the screen/reference ratio.

The width is projector blur, camera blur and diffuser scatter together; the
comparison only asks whether it grew between the two surfaces. A camera
refocus between the two sessions invalidates the comparison.

Usage (juicebox env: numpy, scipy, PIL):
  projected_dot_edge_width.py --reference <calsess> --screen <calsess>
      [--reference-purpose homography_grid] [--screen-purpose homography_grid]
      [--cameras 2010093,...] [--max-ratio R] [--min-dots N] [--json out.json]
  The capture used per camera is the one with the most unclipped dot contrast
  (an intensity sweep stores several).

Checked on the omnifin0 2026-11-18/19 sessions (homography_grid, gray sweep):
repeat captures of the same surface agree to 1.000-1.013; the holder gel
against the bare shelf reads 1.02-1.06; the pre-refocus capture (outline
43-66 px) against the post-refocus one reads 1.46-1.70. Dots are found on a
top-hat (illumination falloff removed), so dim dots at the field edge count;
only the larger orientation markers and clipped dots are skipped.
  A camera present in only one session is reported and skipped, so a
  single-arena screen capture (one dish, one camera) works.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Any

import numpy as np
from PIL import Image
from scipy import ndimage, optimize, special

PURPOSES = ("homography_grid", "verification_dots", "homography_rings")


def find_captures(session: Path, purpose: str) -> dict[str, Path]:
    """camera serial -> that purpose's capture with the most unclipped dot contrast."""
    found: dict[str, Path] = {}
    for artifact in sorted((session / "artifacts").glob("Cam*_*")):
        serial = artifact.name[3:].split("_", 1)[0]
        captures = sorted((artifact / "captures").glob(f"{purpose}_*.png"))
        if captures and serial not in found:
            found[serial] = max(captures, key=dot_contrast)
    return found


def dot_contrast(path: Path) -> float:
    """99.9th percentile above the median: a sweep's brightest unclipped capture wins."""
    image = np.asarray(Image.open(path).convert("L"))[::4, ::4]
    top = float(np.percentile(image, 99.9))
    return -1.0 if top >= 250 else top - float(np.median(image))


def measure_dot(image: np.ndarray, cy: float, cx: float, radius_px: int,
                annulus_px: int) -> dict[str, float] | None:
    y0, y1 = int(cy) - radius_px, int(cy) + radius_px + 1
    x0, x1 = int(cx) - radius_px, int(cx) + radius_px + 1
    if y0 < 0 or x0 < 0 or y1 > image.shape[0] or x1 > image.shape[1]:
        return None
    patch = image[y0:y1, x0:x1]
    yy, xx = np.mgrid[y0:y1, x0:x1]
    r = np.hypot(yy - cy, xx - cx).ravel()
    bins = (r / 0.25).astype(int)
    keep = r <= radius_px
    sums = np.bincount(bins[keep], weights=patch.ravel()[keep])
    counts = np.bincount(bins[keep])
    valid = counts > 0
    radius = (np.arange(len(sums)) + 0.5) * 0.25
    profile = sums[valid] / counts[valid]
    radius = radius[valid]
    # the dot's own background: the profile's outer annulus (illumination falls off across the field)
    outer = radius > radius_px - annulus_px
    if not np.any(outer):
        return None
    background = float(np.median(profile[outer]))
    plateau = float(np.median(profile[radius < max(2.0, radius_px * 0.1)]))
    height = plateau - background
    if height <= 0:
        return None
    level = (profile - background) / height
    below = lambda v: radius[np.argmax(level < v)] if np.any(level < v) else None
    r90, r50, r10 = below(0.9), below(0.5), below(0.1)
    if r90 is None or r10 is None or not (0 < r90 < r50 < r10):
        return None

    # Gaussian-blurred disc edge: bg + h/2 erfc((r - r0) / (sqrt2 sigma)).
    def edge(r, bg, h, r0, sigma):
        return bg + 0.5 * h * special.erfc((r - r0) / (np.sqrt(2.0) * sigma))

    try:
        (_, _, r0, sigma), _ = optimize.curve_fit(
            edge, radius, profile, p0=(background, height, r50, max(1.0, (r10 - r90) / 2.563)),
            maxfev=4000)
    except (RuntimeError, ValueError):
        return None
    sigma = abs(float(sigma))
    if not 0.2 < sigma < radius_px:
        return None
    fwhm = 2.3548 * sigma
    return {"edge_fwhm_px": fwhm, "rise_10_90_px": float(r10 - r90), "radius_50_px": float(r0),
            "height": height}


def measure_image(path: Path, clip_u8: int, min_area_px: int,
                  profile_margin_px: int, background_window_px: int = 200) -> dict[str, Any]:
    image = np.asarray(Image.open(path).convert("L"), dtype=np.float64)
    background = float(np.median(image))
    # Detection on a top-hat (image minus its grey opening at --background-window-px,
    # computed 4x downsampled): dots stand on zero whatever the illumination falloff,
    # so dim dots at the edge of the field are found whole, not as fragments.
    small = image[::4, ::4]
    window = max(3, background_window_px // 4) | 1
    opened = ndimage.grey_opening(ndimage.uniform_filter(small, 3), size=(window, window))
    opened = np.kron(opened, np.ones((4, 4)))[: image.shape[0], : image.shape[1]]
    tophat = image - opened
    top = float(np.percentile(tophat, 99.9))
    if top < 10:
        raise ValueError(f"{path}: no dots above background")
    mask = tophat > 0.3 * top
    labels, count = ndimage.label(mask)
    objects = ndimage.find_objects(labels)
    areas = ndimage.sum_labels(np.ones_like(image), labels, index=np.arange(1, count + 1))
    centers = ndimage.center_of_mass(np.clip(tophat, 0, None), labels, index=np.arange(1, count + 1))
    candidates = [i for i in range(count) if areas[i] >= min_area_px]
    if not candidates:
        raise ValueError(f"{path}: no dot of at least {min_area_px} px")
    typical_area = float(np.median([areas[i] for i in candidates]))
    typical_radius = float(np.sqrt(typical_area / np.pi))
    radius_px = int(round(typical_radius + profile_margin_px))
    points = np.array([centers[i] for i in candidates])
    skipped = {"clipped": 0, "border_or_profile": 0, "crowded": 0, "size_outlier": 0}
    dots = []
    for n, i in enumerate(candidates):
        # drops the larger orientation-marker dots and fragments only
        if not 0.4 * typical_area <= areas[i] <= 1.8 * typical_area:
            skipped["size_outlier"] += 1
            continue
        if image[objects[i]].max() >= clip_u8:
            skipped["clipped"] += 1
            continue
        distance = np.hypot(*(points - points[n]).T)
        distance[n] = np.inf
        if distance.min() < 2 * radius_px:
            skipped["crowded"] += 1
            continue
        cy, cx = centers[i]
        measured = measure_dot(image, cy, cx, radius_px, max(5, profile_margin_px // 2))
        if measured is None:
            skipped["border_or_profile"] += 1
            continue
        dots.append(measured)
    if not dots:
        raise ValueError(f"{path}: no measurable dot ({skipped})")
    fwhm = np.array([d["edge_fwhm_px"] for d in dots])
    rise = np.array([d["rise_10_90_px"] for d in dots])
    r50 = np.array([d["radius_50_px"] for d in dots])
    return {
        "capture": str(path),
        "background": round(background, 2),
        "dots_measured": len(dots),
        "dots_skipped": skipped,
        "profile_radius_px": radius_px,
        "edge_fwhm_px_median": round(float(np.median(fwhm)), 2),
        "edge_fwhm_px_iqr": [round(float(q), 2) for q in np.percentile(fwhm, [25, 75])],
        "rise_10_90_px_median": round(float(np.median(rise)), 2),
        "dot_radius_50_px_median": round(float(np.median(r50)), 2),
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--reference", type=Path, required=True, help="calsess on the focus surface")
    parser.add_argument("--screen", type=Path, required=True, help="calsess on the raised screen")
    parser.add_argument("--reference-purpose", default="homography_grid", choices=PURPOSES)
    parser.add_argument("--screen-purpose", default="homography_grid", choices=PURPOSES)
    parser.add_argument("--cameras", help="comma-separated serials (default: every camera in both)")
    parser.add_argument("--clip-u8", type=int, default=250)
    parser.add_argument("--min-area-px", type=int, default=200)
    parser.add_argument("--profile-margin-px", type=int, default=40,
                        help="profile radius = typical dot radius + this")
    parser.add_argument("--background-window-px", type=int, default=200,
                        help="grey-opening window for dot detection; must exceed the dot diameter")
    parser.add_argument("--min-dots", type=int, default=10,
                        help="a capture with fewer measured dots fails the comparison")
    parser.add_argument("--max-ratio", type=float,
                        help="exit 1 if any camera's screen/reference edge FWHM ratio exceeds this")
    parser.add_argument("--json", type=Path)
    args = parser.parse_args(argv)

    reference = find_captures(args.reference, args.reference_purpose)
    screen = find_captures(args.screen, args.screen_purpose)
    wanted = args.cameras.split(",") if args.cameras else sorted(set(reference) | set(screen))
    results: dict[str, Any] = {
        "tool": "projected_dot_edge_width",
        "reference_session": str(args.reference.resolve()),
        "screen_session": str(args.screen.resolve()),
        "parameters": {k: getattr(args, k) for k in (
            "reference_purpose", "screen_purpose", "clip_u8", "min_area_px",
            "profile_margin_px", "background_window_px", "min_dots", "max_ratio")},
        "cameras": {},
    }
    failed = False
    compared = 0
    for serial in wanted:
        if serial not in reference or serial not in screen:
            where = "reference" if serial not in reference else "screen"
            print(f"{serial} skipped: no {where} capture")
            results["cameras"][serial] = {"status": f"missing_{where}"}
            continue
        ref = measure_image(reference[serial], args.clip_u8, args.min_area_px, args.profile_margin_px,
                            args.background_window_px)
        scr = measure_image(screen[serial], args.clip_u8, args.min_area_px, args.profile_margin_px,
                            args.background_window_px)
        ratio = scr["edge_fwhm_px_median"] / ref["edge_fwhm_px_median"]
        compared += 1
        too_few = min(ref["dots_measured"], scr["dots_measured"]) < args.min_dots
        if too_few or (args.max_ratio is not None and ratio > args.max_ratio):
            failed = True
        results["cameras"][serial] = {"status": "too_few_dots" if too_few else "compared",
                                      "reference": ref, "screen": scr,
                                      "edge_fwhm_ratio": round(ratio, 3)}
        print(f"{serial} edge FWHM ref {ref['edge_fwhm_px_median']:.1f} px ({ref['dots_measured']} dots)"
              f"  screen {scr['edge_fwhm_px_median']:.1f} px ({scr['dots_measured']} dots)"
              f"  ratio {ratio:.3f}   10-90 ref {ref['rise_10_90_px_median']:.1f}"
              f" screen {scr['rise_10_90_px_median']:.1f}"
              + (f"   TOO FEW DOTS (< {args.min_dots})" if too_few else ""))
    if compared == 0:
        print("FAIL: no camera has captures in both sessions")
        failed = True
    if args.json:
        args.json.write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    if args.max_ratio is not None or failed:
        print("PASS" if not failed else "FAIL")
        return 1 if failed else 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
