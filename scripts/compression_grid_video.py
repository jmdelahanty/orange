#!/usr/bin/env python3
"""One labelled grid video of a crop-compression comparison folder: every take x camera, same window.

usage: compression_grid_video.py <comparison folder> --labels takes.tsv [--variant reference_lossless]
           [--every 1] [--fps 25] [--out <file.mp4>]

Columns = takes (in the labels file's order), rows = cameras. Each tile is that ladder folder's
<variant>.mp4 (the same frame window in every folder), decoded to 8-bit luma and drawn unchanged
(nearest pixels, no scaling). Output: H.264 (NVENC), yuv420p, LIMITED range so ordinary players
(VLC, PowerPoint, browsers) show the levels correctly. --every N keeps every Nth frame; --fps sets
playback rate (250 Hz source: --every 5 --fps 50 = real time; --every 1 --fps 25 = 10x slow).
Labels TSV: label<TAB>recording<TAB>...<TAB>per-camera notes ("95: focus ... iris 11 ...; 96: ...").
"""
import argparse
import json
import re
import subprocess
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFont

FFMPEG = "/opt/orange/lib/ffmpeg-nvidia/bin/ffmpeg"
FONT = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"
FONT_BOLD = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("folder", type=Path)
    ap.add_argument("--labels", type=Path, required=True)
    ap.add_argument("--variant", default="reference_lossless")
    ap.add_argument("--every", type=int, default=1)
    ap.add_argument("--fps", type=float, default=25.0)
    ap.add_argument("--title", default=None)
    ap.add_argument("--out", type=Path, default=None)
    ap.add_argument("--recordings-root", type=Path, default=None,
                    help="take the tiles from each recording's own crop video "
                         "(<root>/<recording>/external_crop_recorder/Cam<S>_crop_external.mp4) instead of "
                         "the ladder folders; window from --start-s / --seconds")
    ap.add_argument("--start-s", type=float, default=30.0)
    ap.add_argument("--seconds", type=float, default=60.0)
    a = ap.parse_args()

    takes = []
    for line in a.labels.read_text().splitlines():
        if line.strip():
            f = line.split("\t")
            takes.append((f[0], f[1], f[3] if len(f) > 3 else ""))
    serials = sorted({p.name.rsplit("_", 1)[1] for p in a.folder.iterdir()
                      if p.is_dir() and (p / f"{a.variant}.mp4").exists()})
    if not serials:
        raise SystemExit(f"no <recording>_<serial>/{a.variant}.mp4 under {a.folder}")

    def source(rec, s):
        if a.recordings_root:
            return a.recordings_root / rec / "external_crop_recorder" / f"Cam{s}_crop_external.mp4"
        return a.folder / f"{rec}_{s}" / f"{a.variant}.mp4"

    probe = subprocess.run(
        ["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
         "stream=width,height,r_frame_rate", "-of", "csv=p=0", str(source(takes[0][1], serials[0]))],
        capture_output=True, text=True, check=True).stdout.strip().split(",")
    W, H = int(probe[0]), int(probe[1])
    src_fps = int(probe[2].split("/")[0]) / int(probe[2].split("/")[1])  # "250/1"
    if a.recordings_root:
        first = int(round(a.start_s * src_fps))
        last = first + int(round(a.seconds * src_fps)) - 1
        window_txt = f"{a.seconds:g} s from {a.start_s:g} s into each recording (frames {first}-{last})"
    else:
        first = last = None
        m0 = json.loads((a.folder / f"{takes[0][1]}_{serials[0]}" / "metrics.json").read_text())["window"]
        window_txt = (f"{m0['seconds']:g} s from {m0['start_s']:g} s into each recording "
                      f"(frames {m0['start_frame']}-{m0['start_frame'] + m0['frames'] - 1})")

    def tile_stats(rec, s):
        """' · 4.7 Mbit/s · 34.2 dB' for a ladder variant, from its metrics.json; '' otherwise."""
        if a.recordings_root:
            return ""
        try:
            m = json.loads((a.folder / f"{rec}_{s}" / "metrics.json").read_text())
            v = next(v for v in m["variants"]
                     if v.get("variant") == a.variant or v.get("mp4") == f"{a.variant}.mp4")
        except (OSError, ValueError, StopIteration):
            return ""
        txt = f"{v['mbit_per_s']:g} Mbit/s"
        if v.get("psnr_db_median") is not None:
            txt += f" · {v['psnr_db_median']:.1f} dB"
        return txt

    font = ImageFont.truetype(FONT, 15)
    font_b = ImageFont.truetype(FONT_BOLD, 17)
    font_t = ImageFont.truetype(FONT_BOLD, 20)
    gap, lab_h, title_h, foot_h = 4, 44, 36, 26
    cols, rows = len(takes), len(serials)
    OW = cols * W + (cols + 1) * gap
    OH = title_h + rows * (lab_h + H) + (rows + 1) * gap + foot_h
    OW += OW % 2
    OH += OH % 2

    # Static background: title, per-tile labels, footer.
    base = Image.new("L", (OW, OH), 24)
    d = ImageDraw.Draw(base)
    variant_name = "lossless" if a.variant == "reference_lossless" else a.variant.upper().replace("QP", "QP ")
    title = a.title or f"Palm3 collimation films: crop video, {variant_name}, {window_txt}"
    d.text((gap + 4, 8), title, fill=235, font=font_t)
    origins = {}
    for c, (label, rec, notes) in enumerate(takes):
        per_cam = {m.group(1): m.group(2).strip() for m in re.finditer(r"(\d+):\s*([^;]+)", notes)}
        for r, s in enumerate(serials):
            x = gap + c * (W + gap)
            y = title_h + gap + r * (lab_h + H + gap)
            d.text((x + 4, y + 2), f"{label}  ·  cam {s[-2:]}", fill=240, font=font_b)
            stats = tile_stats(rec, s).strip(" ·")
            if stats:
                d.text((x + W - 4, y + 4), stats, fill=225, font=font, anchor="ra")
            d.text((x + 4, y + 23), per_cam.get(s[-2:], rec), fill=170, font=font)
            origins[(c, r)] = (x, y + lab_h)
    speed = src_fps / a.every / a.fps
    speed_txt = "real time" if abs(speed - 1) < 1e-6 else f"{1 / speed:g}x slow motion"
    d.text((gap + 4, OH - foot_h + 4),
           f"source {src_fps:g} Hz, {W}x{H} px crops, native pixels; {speed_txt}. Iris differs between "
           "takes: compare within a take, not brightness across takes."
           + ("" if a.recordings_root or a.variant == "reference_lossless" else
              f" Per tile: crop stream Mbit/s at {variant_name} · median PSNR vs lossless."),
           fill=150, font=font)
    base_np = np.asarray(base).copy()

    decoders = {}
    for c, (_, rec, _) in enumerate(takes):
        for r, s in enumerate(serials):
            # Frame-accurate selection on the decoded stream (no keyframe seek), every Nth frame,
            # luma plane untouched (full range).
            if first is None:
                sel = f"select='not(mod(n\\,{a.every}))'"
            else:
                sel = f"select='between(n\\,{first}\\,{last})*not(mod(n-{first}\\,{a.every}))'"
            decoders[(c, r)] = subprocess.Popen(
                [FFMPEG, "-v", "error", "-i", str(source(rec, s)), "-vf", f"{sel},extractplanes=y",
                 "-vsync", "passthrough", "-f", "rawvideo", "-pix_fmt", "gray", "-"],
                stdout=subprocess.PIPE)

    tag = "realtime" if abs(speed - 1) < 1e-6 else "slow"
    if a.recordings_root:
        tag = f"{a.seconds:g}s_{tag}"
    out = a.out or a.folder / f"grid_{a.variant}_{tag}.mp4"
    enc = subprocess.Popen(
        [FFMPEG, "-v", "error", "-y", "-f", "rawvideo", "-pix_fmt", "gray", "-s", f"{OW}x{OH}",
         "-r", f"{a.fps:g}", "-i", "-",
         "-vf", "scale=in_range=pc:out_range=tv,format=yuv420p",
         "-c:v", "h264_nvenc", "-preset", "p7", "-tune", "hq", "-rc", "vbr", "-cq", "19",
         "-b:v", "0", "-profile:v", "high", "-color_range", "tv", "-movflags", "+faststart",
         str(out)], stdin=subprocess.PIPE)

    n = 0
    written = 0
    frame_bytes = W * H
    while True:
        canvas = base_np.copy()
        done = False
        for key, p in decoders.items():
            buf = p.stdout.read(frame_bytes)
            if len(buf) < frame_bytes:
                done = True
                break
            x, y = origins[key]
            canvas[y:y + H, x:x + W] = np.frombuffer(buf, np.uint8).reshape(H, W)
        if done:
            break
        enc.stdin.write(canvas.tobytes())
        written += 1
        n += a.every
    enc.stdin.close()
    rc = enc.wait()
    for p in decoders.values():
        p.kill()
    if rc != 0:
        raise SystemExit(f"encoder exit {rc}")
    print(f"{out}: {written} frames ({n} source frames per tile), {OW}x{OH}, {a.fps:g} fps, {speed_txt}")


if __name__ == "__main__":
    main()
