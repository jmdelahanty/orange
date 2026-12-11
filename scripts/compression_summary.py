#!/usr/bin/env python3
"""One table over every crop compression ladder in a comparison folder.

usage: compression_summary.py <comparison folder> [--labels takes.tsv]

Reads <folder>/*/metrics.json (scripts/crop_compression_ladder.py) and writes
<folder>/summary.csv (one row per recording x camera x variant) and prints a compact table.
--labels: an optional TSV whose first two columns are <label> and <recording_id>
(e.g. the takes log of a film comparison); the label is carried into the table.
Read-only on the ladders.
"""
from __future__ import annotations

import argparse
import csv
import json
import sys
from pathlib import Path


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("folder", type=Path)
    ap.add_argument("--labels", type=Path)
    args = ap.parse_args()

    labels: dict[str, str] = {}
    if args.labels and args.labels.exists():
        for line in args.labels.read_text().splitlines():
            parts = line.split("\t")
            if len(parts) >= 2:
                labels[parts[1]] = parts[0]

    rows = []
    for mpath in sorted(args.folder.glob("*/metrics.json")):
        m = json.loads(mpath.read_text())
        for v in sorted(m["variants"], key=lambda x: x["qp"]):
            rows.append({
                "label": labels.get(m["recording_id"], ""),
                "recording_id": m["recording_id"], "camera_serial": m["camera_serial"],
                "variant": v["variant"], "qp": v["qp"],
                "mbit_per_s": v["mbit_per_s"], "compression_ratio_vs_raw": v["compression_ratio_vs_raw"],
                "psnr_db_median": v["psnr_db_median"], "psnr_db_min": v["psnr_db_min"],
                "mean_abs_error": v["mean_abs_error"], "p99_abs_error": v["p99_abs_error"],
                "max_abs_error": v["max_abs_error"], "bit_exact": v["bit_exact"],
                "frames": v["frames_compared"], "black_frames_in_window": m["window"]["black_frames_in_window"],
                "ladder_dir": mpath.parent.name,
            })
    if not rows:
        sys.exit(f"no */metrics.json under {args.folder}")
    out = args.folder / "summary.csv"
    with out.open("w", newline="") as fh:
        wr = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
        wr.writeheader()
        wr.writerows(rows)
    print(f"{'label':<9}{'recording':<21}{'cam':<9}{'variant':<10}{'Mbit/s':>8}{'ratio':>8}{'PSNR':>8}{'MAE':>7}{'max':>5}")
    for r in rows:
        print(f"{r['label']:<9}{r['recording_id']:<21}{r['camera_serial']:<9}{r['variant']:<10}"
              f"{r['mbit_per_s']:>8.2f}{r['compression_ratio_vs_raw']:>8.2f}{str(r['psnr_db_median']):>8}"
              f"{r['mean_abs_error']:>7.2f}{r['max_abs_error']:>5}")
    print(f"wrote {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
