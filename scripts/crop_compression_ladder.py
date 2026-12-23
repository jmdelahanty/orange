#!/usr/bin/env python3
"""Crop compression ladder: re-encode a recording's lossless crops at a ladder of QPs and measure the loss.

For one camera of one recording whose crop video is LOSSLESS (crop recorder `--tuning lossless`):

1. decode a window of the crop video to raw 8-bit luma (the reference; bit-exact to what the
   camera pipeline wrote, since the source is lossless);
2. re-encode the reference with the installed recorder's offline mode, using the production crop
   encoder settings (HEVC, preset p7, `--output-kind crop`, `--tuning hq --rate-control cqp
   --quality <QP>`; QP 0 = `--tuning lossless`), so every variant is what Orange would have written
   at that QP. Production crop video is ALL-INTRA: the recorder encodes a stream marked
   `--output-kind crop` with GOP 1, whatever `--gop` says (for crops `--gop` is only the shards'
   routing period). The script checks every variant's picture types and stops if one holds
   anything but I pictures. Until 2026-12-23 this script left out `--output-kind crop`, so its
   lossy variants were GOP 25 (I-P-P-P) and smaller than what production writes; a metrics.json
   with schema_version 1 comes from that version (its lossless variant is not affected);
3. decode each variant and compare it with the reference, frame by frame: PSNR, mean / p99 / max
   absolute error, bytes per frame, Mbit/s at the recording's frame rate and compression ratio.

Outputs, all under --out/<recording>_<serial>/:
  reference_lossless.hevc   the window, losslessly re-encoded (the raw reference is not kept)
  qp<N>.hevc + qp<N>.mp4    each variant (Annex B as written, and an MP4 remux for players)
  metrics.json              per-variant summary, the exact encoder argv and the source digests
  frames.csv                per-frame metrics per variant

Read-only on the recording. Heavy (decode + NVENC + per-frame numpy): run it only when nothing
records on the rig, at low priority (the script pins itself to nice 19 and cores 20-31 when it can).
Python: an environment with numpy (e.g. ~/miniforge3/envs/juicebox/bin/python).
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
import shutil
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path

import numpy as np

DEFAULT_RECORDER = "/opt/orange/current/bin/external_recorder_ipc_probe_native"
DEFAULT_FFMPEG = "/opt/orange/lib/ffmpeg-nvidia/bin/ffmpeg"


def utc_now() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 22), b""):
            h.update(chunk)
    return "sha256:" + h.hexdigest()


def ffmpeg_bin(explicit: str | None) -> str:
    if explicit:
        return explicit
    if Path(DEFAULT_FFMPEG).exists():
        return DEFAULT_FFMPEG
    found = shutil.which("ffmpeg")
    if not found:
        sys.exit("ffmpeg not found")
    return found


def probe(ffmpeg: str, video: Path) -> dict:
    ffprobe = str(Path(ffmpeg).with_name("ffprobe")) if Path(ffmpeg).with_name("ffprobe").exists() else "ffprobe"
    out = subprocess.run(
        [ffprobe, "-v", "error", "-select_streams", "v:0", "-show_entries",
         "stream=width,height,r_frame_rate,nb_frames,pix_fmt,color_range", "-of", "json", str(video)],
        check=True, capture_output=True, text=True).stdout
    s = json.loads(out)["streams"][0]
    num, den = s["r_frame_rate"].split("/")
    s["fps"] = float(num) / float(den)
    return s


def decode_luma(ffmpeg: str, video: Path, out_raw: Path, start_frame: int | None = None,
                frames: int | None = None, fps: float | None = None) -> None:
    """Decode the luma plane only (extractplanes=y keeps full-range values untouched)."""
    cmd = [ffmpeg, "-v", "error", "-y"]
    vf = "extractplanes=y"
    if start_frame is not None:
        # frame-accurate selection on the decoded stream, not a keyframe seek
        vf = f"select='between(n\\,{start_frame}\\,{start_frame + frames - 1})',setpts=N/{fps}/TB,extractplanes=y"
    # -vsync passthrough (the older spelling of -fps_mode; the release's ffmpeg build has only this one)
    cmd += ["-i", str(video), "-vf", vf, "-vsync", "passthrough", "-f", "rawvideo", "-pix_fmt", "gray", str(out_raw)]
    subprocess.run(cmd, check=True)


def encode_variant(recorder: str, gpu_id: int, raw: Path, out_hevc: Path, width: int, height: int,
                   fps: int, qp: int) -> list[str]:
    if qp == 0:
        enc = ["--tuning", "lossless", "--rate-control", "cqp", "--quality", "0"]
    else:
        enc = ["--tuning", "hq", "--rate-control", "cqp", "--quality", str(qp)]
    # --output-kind crop is what makes the encoder all-intra, as in a recording
    # (encoder_runs_all_intra in tools/external_recorder_ipc_probe.cpp); --gop 25 stays because the
    # production crop contract passes it too (routing period only).
    argv = [recorder, "--gpu-id", str(gpu_id), "--codec", "hevc", "--preset", "p7", "--gop", "25",
            "--output-kind", "crop", "--fps", str(fps), *enc,
            "--offline-reencode-input", str(raw), "--offline-reencode-output", str(out_hevc),
            "--offline-width", str(width), "--offline-height", str(height), "--offline-input-format", "gray"]
    subprocess.run(argv, check=True, stdout=subprocess.DEVNULL)
    return argv


def picture_types(ffmpeg: str, video: Path) -> dict[str, int]:
    """Count the coded picture types (I, P, B) of a stream."""
    ffprobe = str(Path(ffmpeg).with_name("ffprobe")) if Path(ffmpeg).with_name("ffprobe").exists() else "ffprobe"
    out = subprocess.run(
        [ffprobe, "-v", "error", "-select_streams", "v:0", "-show_entries", "frame=pict_type",
         "-of", "csv=p=0", str(video)], check=True, capture_output=True, text=True).stdout
    counts: dict[str, int] = {}
    for line in out.split():
        kind = line.strip().strip(",")
        if kind:
            counts[kind] = counts.get(kind, 0) + 1
    return counts


def remux_mp4(ffmpeg: str, hevc: Path, mp4: Path, fps: float) -> None:
    subprocess.run([ffmpeg, "-v", "error", "-y", "-r", f"{fps:g}", "-f", "hevc", "-i", str(hevc),
                    "-c", "copy", "-tag:v", "hvc1", str(mp4)], check=True)


def frame_bytes(hevc: Path) -> list[int] | None:
    sidecar = Path(str(hevc) + ".frames.csv")
    if not sidecar.exists():
        return None
    with sidecar.open() as fh:
        rows = list(csv.DictReader(fh))
    key = next((k for k in rows[0].keys() if "byte" in k.lower()), None) if rows else None
    return [int(r[key]) for r in rows] if key else None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--recording", required=True, type=Path, help="recording folder (…/exp/unsorted/<id>)")
    ap.add_argument("--serial", required=True, help="camera serial, e.g. 2010095")
    ap.add_argument("--start-s", type=float, default=30.0, help="window start, seconds into the crop video")
    ap.add_argument("--seconds", type=float, default=10.0, help="window length")
    ap.add_argument("--qps", default="0,18,22,26,29,30", help="comma list; 0 = lossless")
    ap.add_argument("--out", required=True, type=Path, help="comparison folder")
    ap.add_argument("--recorder", default=DEFAULT_RECORDER)
    ap.add_argument("--ffmpeg", default=None)
    ap.add_argument("--gpu-id", type=int, default=0)
    ap.add_argument("--keep-raw", action="store_true", help="keep the raw luma reference (large)")
    args = ap.parse_args()

    try:
        os.nice(19)
        os.sched_setaffinity(0, set(range(20, 32)) & os.sched_getaffinity(0) or os.sched_getaffinity(0))
    except (AttributeError, OSError):
        pass

    ffmpeg = ffmpeg_bin(args.ffmpeg)
    rec = args.recording.resolve()
    crop_mp4 = rec / "external_crop_recorder" / f"Cam{args.serial}_crop_external.mp4"
    plan_path = rec / "external_crop_recorder" / "external_recorder_supervisor_plan.json"
    if not crop_mp4.exists():
        sys.exit(f"no crop video {crop_mp4}")
    plan = json.loads(plan_path.read_text()) if plan_path.exists() else {}
    stream = next((s for s in plan.get("streams", []) if str(s.get("camera_serial", s.get("stream_id"))) == args.serial), {})
    source_tuning = stream.get("tuning")
    if source_tuning and source_tuning != "lossless":
        sys.exit(f"crop video was written with tuning {source_tuning!r}, not lossless: no clean reference")

    info = probe(ffmpeg, crop_mp4)
    w, h, fps = int(info["width"]), int(info["height"]), info["fps"]
    start_frame = int(round(args.start_s * fps))
    nframes = int(round(args.seconds * fps))
    qps = [int(q) for q in args.qps.split(",")]

    out = args.out.resolve() / f"{rec.name}_{args.serial}"
    out.mkdir(parents=True, exist_ok=True)
    raw = out / "reference.gray"
    decode_luma(ffmpeg, crop_mp4, raw, start_frame, nframes, fps)
    frame_size = w * h
    ref = np.memmap(raw, dtype=np.uint8, mode="r").reshape(-1, h, w)
    n = ref.shape[0]
    if n != nframes:
        print(f"warning: window holds {n} frames, asked for {nframes}", file=sys.stderr)
    black = int((ref.reshape(n, -1).max(axis=1) == 0).sum())

    variants = []
    per_frame: dict[str, dict] = {}
    for qp in qps:
        name = "lossless" if qp == 0 else f"qp{qp}"
        hevc = out / ("reference_lossless.hevc" if qp == 0 else f"{name}.hevc")
        argv = encode_variant(args.recorder, args.gpu_id, raw, hevc, w, h, int(round(fps)), qp)
        types = picture_types(ffmpeg, hevc)
        if set(types) != {"I"}:
            sys.exit(f"{hevc.name}: picture types {types}, expected only I pictures (production crop video is "
                     f"all-intra); does this recorder honour --output-kind crop in offline mode?")
        mp4 = hevc.with_suffix(".mp4")
        remux_mp4(ffmpeg, hevc, mp4, fps)
        dec = out / f"{name}.decoded.gray"
        decode_luma(ffmpeg, hevc, dec)
        got = np.memmap(dec, dtype=np.uint8, mode="r").reshape(-1, h, w)
        m = min(n, got.shape[0])
        diff = np.abs(got[:m].astype(np.int16) - ref[:m].astype(np.int16))
        mse = (diff.astype(np.float64) ** 2).reshape(m, -1).mean(axis=1)
        with np.errstate(divide="ignore"):
            psnr = np.where(mse > 0, 10 * np.log10(255.0 ** 2 / np.maximum(mse, 1e-12)), np.inf)
        mae = diff.reshape(m, -1).mean(axis=1)
        mx = diff.reshape(m, -1).max(axis=1)
        fb = frame_bytes(hevc)
        total_bytes = hevc.stat().st_size
        finite = psnr[np.isfinite(psnr)]
        v = {
            "variant": name, "qp": qp, "frames_compared": int(m),
            "bit_exact": bool((diff == 0).all()),
            "picture_types": types,
            "psnr_db_median": None if finite.size == 0 else round(float(np.median(finite)), 2),
            "psnr_db_min": None if finite.size == 0 else round(float(finite.min()), 2),
            "mean_abs_error": round(float(mae.mean()), 4),
            "p99_abs_error": int(np.percentile(diff, 99)),
            "max_abs_error": int(mx.max()),
            "bytes_total": int(total_bytes),
            "bytes_per_frame_mean": round(total_bytes / m, 1),
            "mbit_per_s": round(total_bytes * 8 / (m / fps) / 1e6, 2),
            "compression_ratio_vs_raw": round(frame_size * m / total_bytes, 2),
            "hevc": hevc.name, "mp4": mp4.name, "hevc_sha256": sha256_file(hevc),
            "encoder_argv": [a if not a.startswith("/") else a for a in argv],
        }
        variants.append(v)
        per_frame[name] = {"psnr": psnr[:m], "mae": mae, "max": mx, "bytes": fb}
        print(f"{rec.name} {args.serial} {name:>9}: {v['mbit_per_s']:7.2f} Mbit/s  ratio {v['compression_ratio_vs_raw']:6.2f}  "
              f"PSNR med {v['psnr_db_median']}  MAE {v['mean_abs_error']}  max {v['max_abs_error']}  exact {v['bit_exact']}")
        del got
        dec.unlink()

    with (out / "frames.csv").open("w", newline="") as fh:
        wr = csv.writer(fh)
        wr.writerow(["frame_in_window", "source_frame_index", "variant", "psnr_db", "mean_abs_error", "max_abs_error", "bytes"])
        for name, d in per_frame.items():
            for i in range(len(d["mae"])):
                b = d["bytes"][i] if d["bytes"] and i < len(d["bytes"]) else ""
                p = d["psnr"][i]
                wr.writerow([i, start_frame + i, name, "inf" if not np.isfinite(p) else f"{p:.3f}",
                             f"{d['mae'][i]:.4f}", int(d["max"][i]), b])

    metrics = {
        "schema_id": "orange.crop_compression_ladder", "schema_version": 2,
        "encoder_gop": "all_intra",
        "written_at_utc": utc_now(),
        "recording": str(rec), "recording_id": rec.name, "camera_serial": args.serial,
        "source_crop_video": str(crop_mp4), "source_crop_video_sha256": sha256_file(crop_mp4),
        "source_tuning": source_tuning, "width": w, "height": h, "fps": fps,
        "window": {"start_frame": start_frame, "frames": int(n), "start_s": args.start_s, "seconds": n / fps,
                   "black_frames_in_window": black},
        "recorder": args.recorder, "recorder_sha256": sha256_file(Path(args.recorder)),
        "variants": variants,
    }
    (out / "metrics.json").write_text(json.dumps(metrics, indent=2) + "\n")
    if not args.keep_raw:
        del ref
        raw.unlink()
    if black:
        print(f"note: {black} all-black crop frames in the window (no detection); metrics include them", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
