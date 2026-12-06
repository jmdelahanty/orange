#!/usr/bin/env python3
"""Checks for scripts/fish_plane_scale.py (system python3, stdlib only).

Two-plane mode on synthetic fit reports (k recovered from s_gel/s_floor), then the
single-plane mode (omnifin0 kenji 2026-12-06: the fish floor is the projection surface)
taking k from that result: same schema and the fields the daily rim fit reads, refusals
for a missing camera, an unaccepted --k-from and mixed modes.
"""

from __future__ import annotations

import contextlib
import io
import json
import math
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

import fish_plane_scale as tool  # noqa: E402

K = 40000.0  # px; 1/s(z) = 1/s0 - z/K


def report(path: Path, camera: str, scale: float, quality: bool = True) -> str:
    path.write_text(json.dumps({
        "schema_id": "orange.calibration.physical_target_fit_report",
        "camera_id": camera,
        "quality_pass": quality,
        "camera_px_per_mm": scale,
        "camera_px_per_mm_orange_analysis": scale + 0.01,
        "fit_rms_mm": 0.05,
        "target": {"target_id": "acrylic_hole_target_78mm_pitch5_margin3_v002"},
    }))
    return str(path)


def scale_at(z: float, s0: float = 52.8) -> float:
    return 1.0 / (1.0 / s0 - z / K)


def run(args: list[str]) -> tuple[int, dict | None]:
    out = io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
        try:
            code = tool.main(args)
        except SystemExit as exit_:
            return int(exit_.code or 0), None
    text = out.getvalue()
    return code, (json.loads(text) if text.strip() else None)


def two_plane(tmp: Path) -> Path:
    args = ["--p-floor-mm", "8.13", "--p-floor-unc-mm", "0.3", "--p-floor-source", "test"]
    for serial in ("2010093", "2010094"):
        gel = report(tmp / f"gel_{serial}.json", serial, scale_at(1.5))
        floor = report(tmp / f"floor_{serial}.json", serial, scale_at(8.13 + 1.5))
        args += ["--pair", f"{serial},{gel},{floor}"]
    out = tmp / "two_plane.json"
    code, result = run(args + ["--scale-sigma-px-per-mm", "0.01", "--out", str(out)])
    assert code == 0, (code, result)
    for camera in result["cameras"].values():
        assert abs(camera["k_px"] - K) / K < 1e-6, camera["k_px"]
    return out


def test_single_plane_uses_prior_k() -> None:
    with tempfile.TemporaryDirectory() as name:
        tmp = Path(name)
        prior = two_plane(tmp)
        s_screen = 53.08
        floor = report(tmp / "kenji_93.json", "2010093", s_screen)
        code, result = run([
            "--single", f"2010093,{floor}", "--k-from", str(prior),
            "--p-floor-mm", "0", "--p-floor-unc-mm", "0.3", "--p-floor-source", "disc top",
            "--water-over-fish-mm", "1.5", "--scale-sigma-px-per-mm", "0.01",
        ])
        assert code == 0, (code, result)
        assert result["schema_id"] == tool.SCHEMA_ID and result["accepted"] is True
        assert result["mode"] == "single_plane_k_from_prior"
        camera = result["cameras"]["2010093"]
        # The fields known_radius_from_scale_file (src/daily_rim_fit.cpp) reads.
        assert camera["s_floor_px_per_mm"] == s_screen
        assert abs(camera["k_px"] - K) / K < 1e-6
        assert result["parameters"]["p_floor_mm"] == 0.0 and result["parameters"]["e_mm"] == 1.5
        # Fish at 1.5 mm (disc top + half the 3 mm target) + 1.5 * (1 - 1/1.333) water.
        z = 1.5 + 1.5 * (1 - 1 / 1.333)
        expected = 1.0 / (1.0 / s_screen - (z - 0.0 - 1.5) / K)
        assert math.isclose(camera["s_fish_px_per_mm"], expected, rel_tol=1e-12)
        assert camera["inputs"]["k_from"]["sha256"].startswith("sha256:")


def test_single_plane_refusals() -> None:
    with tempfile.TemporaryDirectory() as name:
        tmp = Path(name)
        prior = two_plane(tmp)
        floor = report(tmp / "kenji_95.json", "2010095", 53.1)
        common = ["--p-floor-mm", "0", "--p-floor-unc-mm", "0.3", "--p-floor-source", "x"]
        # camera not in the prior
        code, _ = run(["--single", f"2010095,{floor}", "--k-from", str(prior)] + common)
        assert code == 2
        # prior not accepted
        bad = json.loads(prior.read_text())
        bad["accepted"] = False
        bad_path = tmp / "bad.json"
        bad_path.write_text(json.dumps(bad))
        floor93 = report(tmp / "kenji_93.json", "2010093", 53.1)
        code, _ = run(["--single", f"2010093,{floor93}", "--k-from", str(bad_path)] + common)
        assert code == 2
        # --single without --k-from, and both modes at once
        code, _ = run(["--single", f"2010093,{floor93}"] + common)
        assert code == 2
        gel = report(tmp / "g.json", "2010093", 52.8)
        code, _ = run(["--single", f"2010093,{floor93}", "--k-from", str(prior),
                       "--pair", f"2010093,{gel},{floor93}"] + common)
        assert code == 2
        # a failing floor fit is not accepted
        weak = report(tmp / "weak.json", "2010093", 53.1, quality=False)
        code, result = run(["--single", f"2010093,{weak}", "--k-from", str(prior),
                            "--scale-sigma-px-per-mm", "0.01"] + common)
        assert code == 3 and result["accepted"] is False


def test_rim_edge_diameter_override() -> None:
    with tempfile.TemporaryDirectory() as name:
        tmp = Path(name)
        prior = two_plane(tmp)
        floor = report(tmp / "kenji_94.json", "2010094", 53.1)
        common = ["--single", f"2010094,{floor}", "--k-from", str(prior), "--p-floor-mm", "0",
                  "--p-floor-unc-mm", "0.3", "--p-floor-source", "x", "--scale-sigma-px-per-mm", "0.01"]
        code, result = run(common + ["--rim-edge-diameter", "2010094,80.86,0.1",
                                     "--rim-edge-diameter-source", "image"])
        assert code == 0, result
        assert result["cameras"]["2010094"]["rim_fit_edge_diameter"] == {
            "mm": 80.86, "uncertainty_mm": 0.1, "source": "image"}
        code, _ = run(common + ["--rim-edge-diameter", "2010094,80.86,0.1"])  # no source
        assert code == 2
        code, _ = run(common + ["--rim-edge-diameter", "2010093,80.86,0.1",
                                "--rim-edge-diameter-source", "image"])  # camera not present
        assert code == 2


def test_two_plane_still_needs_positive_floor() -> None:
    with tempfile.TemporaryDirectory() as name:
        tmp = Path(name)
        gel = report(tmp / "g.json", "2010093", 52.8)
        floor = report(tmp / "f.json", "2010093", 53.3)
        code, _ = run(["--pair", f"2010093,{gel},{floor}", "--p-floor-mm", "0",
                       "--p-floor-unc-mm", "0.3", "--p-floor-source", "x"])
        assert code == 2


def main() -> int:
    for test in (test_single_plane_uses_prior_k, test_single_plane_refusals,
                 test_rim_edge_diameter_override, test_two_plane_still_needs_positive_floor):
        test()
        print(f"ok {test.__name__}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
