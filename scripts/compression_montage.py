#!/usr/bin/env python3
"""Montages of a crop compression ladder (scripts/crop_compression_ladder.py output).

For one ladder folder (<comparison>/<recording>_<serial>/) it writes three PNGs, rows = variants
(lossless first, then rising QP), columns = the same few frames of the window:

  montage_full.png    whole crops at native resolution
  montage_zoom.png    the crop centre (the detected larva) enlarged with nearest-neighbour pixels
  montage_error.png   |variant - lossless| of the zoomed region, amplified (scale printed on it)

Each row label carries the variant, its Mbit/s and median PSNR from metrics.json. Frames that are
all black (no detection, Orange writes a black crop) are skipped when choosing columns.
Read-only on the ladder's video files. Python with numpy and Pillow (e.g. juicebox).
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFont

DEFAULT_FFMPEG = "/opt/orange/lib/ffmpeg-nvidia/bin/ffmpeg"


def font(size: int):
    for p in ("/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
              "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf"):
        if Path(p).exists():
            return ImageFont.truetype(p, size)
    return ImageFont.load_default()


def decode_frames(ffmpeg: str, video: Path, idx: list[int], w: int, h: int) -> np.ndarray:
    sel = "+".join(f"eq(n\\,{i})" for i in idx)
    out = subprocess.run([ffmpeg, "-v", "error", "-i", str(video), "-vf", f"select='{sel}',extractplanes=y",
                          "-vsync", "passthrough", "-f", "rawvideo", "-pix_fmt", "gray", "-"],
                         check=True, capture_output=True).stdout
    return np.frombuffer(out, dtype=np.uint8).reshape(-1, h, w)


def label(img: Image.Image, text: str, size: int = 16) -> None:
    d = ImageDraw.Draw(img)
    f = font(size)
    box = d.textbbox((0, 0), text, font=f)
    d.rectangle((0, 0, box[2] + 10, box[3] + 8), fill=0)
    d.text((5, 3), text, fill=255, font=f)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("ladder_dir", type=Path)
    ap.add_argument("--columns", type=int, default=4)
    ap.add_argument("--zoom-px", type=int, default=128, help="side of the centre region to enlarge")
    ap.add_argument("--zoom", type=int, default=3)
    ap.add_argument("--error-gain", type=int, default=8)
    ap.add_argument("--ffmpeg", default=DEFAULT_FFMPEG)
    args = ap.parse_args()

    d = args.ladder_dir.resolve()
    m = json.loads((d / "metrics.json").read_text())
    w, h, fps = m["width"], m["height"], m["fps"]
    variants = sorted(m["variants"], key=lambda v: v["qp"])
    ref_v = next(v for v in variants if v["qp"] == 0)
    n = m["window"]["frames"]

    # choose columns: evenly spaced, skipping all-black frames
    probe_idx = list(np.linspace(0, n - 1, args.columns * 4).astype(int))
    probe = decode_frames(args.ffmpeg, d / ref_v["hevc"], probe_idx, w, h)
    lit = [i for i, f in zip(probe_idx, probe) if f.max() > 0]
    cols = [lit[int(k)] for k in np.linspace(0, len(lit) - 1, args.columns)] if lit else probe_idx[:args.columns]
    cols = sorted(set(cols))

    frames = {v["variant"]: decode_frames(args.ffmpeg, d / v["hevc"], cols, w, h) for v in variants}
    ref = frames[ref_v["variant"]].astype(np.int16)

    z, zp = args.zoom, args.zoom_px
    y0, x0 = (h - zp) // 2, (w - zp) // 2
    gap, head = 6, 28

    def row_label(v):
        if v["qp"] == 0:
            return f"lossless  {v['mbit_per_s']:.0f} Mbit/s  bit-exact={v['bit_exact']}"
        return f"QP {v['qp']}  {v['mbit_per_s']:.1f} Mbit/s  PSNR {v['psnr_db_median']} dB  max err {v['max_abs_error']}"

    def sheet(tile_w, tile_h, make_tile, title):
        rows = len(variants)
        W = len(cols) * (tile_w + gap) + gap
        H = head + rows * (tile_h + gap + 22) + gap
        img = Image.new("L", (W, H), 40)
        dr = ImageDraw.Draw(img)
        dr.text((gap, 6), title, fill=255, font=font(16))
        for r, v in enumerate(variants):
            ytop = head + r * (tile_h + gap + 22)
            dr.text((gap, ytop + 2), row_label(v), fill=230, font=font(14))
            for c, fi in enumerate(cols):
                tile = make_tile(v, c)
                im = Image.fromarray(tile)
                if r == 0:
                    label(im, f"frame {m['window']['start_frame'] + fi}", 13)
                img.paste(im, (gap + c * (tile_w + gap), ytop + 20))
        return img

    title = f"{m['recording_id']}  Cam{m['camera_serial']}  crops {w}x{h} @ {fps:g} Hz"
    sheet(w, h, lambda v, c: frames[v["variant"]][c], title + "  (native pixels)").save(d / "montage_full.png")

    def zoom_tile(v, c):
        a = frames[v["variant"]][c][y0:y0 + zp, x0:x0 + zp]
        return np.kron(a, np.ones((z, z), dtype=np.uint8))
    sheet(zp * z, zp * z, zoom_tile, title + f"  (centre {zp}px x{z}, nearest)").save(d / "montage_zoom.png")

    def err_tile(v, c):
        e = np.abs(frames[v["variant"]][c].astype(np.int16) - ref[c])[y0:y0 + zp, x0:x0 + zp]
        e = np.clip(e * args.error_gain, 0, 255).astype(np.uint8)
        return np.kron(e, np.ones((z, z), dtype=np.uint8))
    sheet(zp * z, zp * z, err_tile,
          title + f"  |variant - lossless| x{args.error_gain} (white = {255 // args.error_gain}+ grey levels)").save(d / "montage_error.png")

    print(f"{d.name}: montage_full.png montage_zoom.png montage_error.png (frames {[m['window']['start_frame'] + c for c in cols]})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
