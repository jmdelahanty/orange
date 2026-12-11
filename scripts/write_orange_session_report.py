#!/usr/bin/env python3
"""Write the Orange session report files of one bound run for orchard's run record.

  write_orange_session_report.py --run-dir <out-dir> --phase start  [operator words] [--backfilled]
  write_orange_session_report.py --run-dir <out-dir> --phase result [--skip-hash] [--backfilled]
  write_orange_session_report.py --run-dir <out-dir> --phase note --spec-id ... --kind ... --summary ...

Contract: docs/orange_orchard_session_report_contract.md. Schemas:
docs/schemas/orange_orchard_session_{start,result}_v1.schema.json and orange_orchard_note_drafts_v1.

Reads only what is on disk: the bound runner's summary.json (scripts/orange_citrus_orchestrator.py),
the declaration folder's sealed plan copy, the recording's snapshots, recorder summaries, Citrus
receipts and H5s, the GUI validator's result and the Orange YOLO event logs. Writes only into the
run dir, atomically, and never overwrites: start and result are write-once; --revision N writes
orange_session_<phase>.rN.json with "replaces" naming the previous file. Every file is validated
against its schema before it is written.

What the runner does not record (the operator's words, preview look and count) comes from the
command line; leave them out and they are null. H5 hashing runs at nice 19 on cores 20-31; run the
result phase only while nothing records.
"""
from __future__ import annotations

import argparse
import datetime as dt
import glob
import hashlib
import json
import os
import re
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SCHEMAS = REPO / "docs" / "schemas"
CAMERA_TAI_MINUS_UTC_S = 37  # camera timestamp (PTP, TAI) - 37 s = host UTC (AGENTS.md)
HOUSEKEEPING_CORES = "20-31"


def utc_now() -> str:
    return dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def whole_seconds(t: str | None) -> str | None:
    """'2026-12-10T18:48:03.507Z' -> '2026-12-10T18:48:03Z'."""
    if not t:
        return None
    m = re.match(r"^(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2})(\.\d+)?Z$", t)
    if not m:
        raise SystemExit(f"unexpected UTC time {t!r}")
    return m.group(1) + "Z"


def sha256_file(path: Path, low_priority: bool = False) -> str:
    if low_priority:
        out = subprocess.run(["taskset", "-c", HOUSEKEEPING_CORES, "nice", "-n", "19", "sha256sum", str(path)],
                             check=True, capture_output=True, text=True).stdout
        return "sha256:" + out.split()[0]
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return "sha256:" + h.hexdigest()


def load(path: Path):
    return json.loads(path.read_text(encoding="utf-8"))


def validate(doc: dict, schema_file: str) -> None:
    import jsonschema
    schema = load(SCHEMAS / schema_file)
    errors = sorted(jsonschema.Draft202012Validator(schema).iter_errors(doc), key=lambda e: list(e.path))
    if errors:
        for e in errors[:20]:
            print(f"schema: /{'/'.join(map(str, e.path))}: {e.message}", file=sys.stderr)
        raise SystemExit(f"refusing to write: {len(errors)} schema error(s) against {schema_file}")


def write_once(path: Path, doc: dict) -> None:
    if path.exists():
        raise SystemExit(f"{path} exists; files are write-once (use --revision N for a correction)")
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, path)


def out_path(run_dir: Path, phase: str, revision: int) -> tuple[Path, dict | None]:
    base = run_dir / f"orange_session_{phase}.json"
    if revision <= 1:
        return base, None
    prev = base if revision == 2 else run_dir / f"orange_session_{phase}.r{revision - 1}.json"
    if not prev.exists():
        raise SystemExit(f"--revision {revision} needs {prev}")
    return run_dir / f"orange_session_{phase}.r{revision}.json", {"path": str(prev), "sha256": sha256_file(prev)}


class Run:
    """The facts of one bound run dir, read from the runner's summary.json and what it names."""

    def __init__(self, run_dir: Path):
        self.dir = run_dir.resolve()
        self.summary = load(self.dir / "summary.json")
        s = self.summary
        self.steps: dict[str, list[dict]] = {}
        for step in s.get("steps", []):
            self.steps.setdefault(step["name"], []).append(step)
        p = s.get("plan") or {}
        self.plan_id, self.plan_revision = p.get("plan_id"), p.get("plan_revision")
        self.session_id, self.plan_sha256 = p.get("plan_session_id"), p.get("plan_sha256")
        self.declaration_dir = Path(p["declaration_files_root"]) if p.get("declaration_files_root") else None
        self.plan_orange = p.get("orange") or {}
        self.recording = Path(s["orange"]["recording_folder"]) if (s.get("orange") or {}).get("recording_folder") else None
        self.sealed_plan_path = (self.declaration_dir / "run_plan" / f"{self.plan_sha256}.json"
                                 if self.declaration_dir and self.plan_sha256 else None)
        self.sealed_plan = load(self.sealed_plan_path) if self.sealed_plan_path and self.sealed_plan_path.exists() else None
        self.plan_session = None
        if self.sealed_plan:
            self.plan_session = next((x for x in self.sealed_plan["sessions"] if x.get("session_id") == self.session_id), None)

    def step(self, name: str, last: bool = True) -> dict | None:
        found = self.steps.get(name) or []
        return (found[-1] if last else found[0]) if found else None

    def snapshot(self, name: str = "recording_snapshot_start.json") -> dict | None:
        if self.recording and (self.recording / name).exists():
            return load(self.recording / name)
        return None

    def plan_block(self) -> dict:
        return {"plan_id": self.plan_id, "revision": self.plan_revision,
                "plan_sha256": f"sha256:{self.plan_sha256}", "session_id": self.session_id,
                "declaration_dir": str(self.declaration_dir)}

    def plan_arenas(self) -> list[dict]:
        return sorted((self.plan_session or {}).get("arenas", []), key=lambda a: a["arena_id"])


def tri(value: str | None) -> bool | None:
    if value is None:
        return None
    return {"yes": True, "no": False}[value]


def loaded_check(run: Run, frames: int, count_said: str | None) -> list[dict]:
    """Per plan arena: did Orange's detector find a larva in the first `frames` recorded frames?"""
    rows = []
    for arena in run.plan_arenas():
        serial = arena["camera_serial"]
        log = run.recording / f"Cam{serial}_yolo_events.jsonl" if run.recording else None
        row = {"arena_id": arena["arena_id"], "camera_serial": serial, "larva_detected": None,
               "detection_window": None, "operator_count_said": count_said}
        if log and log.exists():
            seen = hits = 0
            first_ts = last_ts = None
            with log.open() as fh:
                for line in fh:
                    try:
                        o = json.loads(line)
                    except ValueError:
                        continue
                    if o.get("event_kind") != "yolo_result" or not (o.get("frame") or {}).get("record_active"):
                        continue
                    seen += 1
                    hits += bool(o.get("detections"))
                    ts = (o.get("timestamps") or {}).get("camera_timestamp")
                    first_ts = first_ts if first_ts is not None else ts
                    last_ts = ts
                    if seen >= frames:
                        break

            def utc(ts):
                if not ts:
                    return None
                t = dt.datetime.fromtimestamp(ts / 1e9 - CAMERA_TAI_MINUS_UTC_S, dt.timezone.utc)
                return t.strftime("%Y-%m-%dT%H:%M:%SZ")
            if seen:
                row["larva_detected"] = hits > 0
                row["detection_window"] = {"frames": seen, "frames_with_detection": hits,
                                           "relative_to_recording_start": "after",
                                           "first_frame_utc": utc(first_ts), "last_frame_utc": utc(last_ts)}
        rows.append(row)
    return rows


def phase_start(run: Run, args) -> dict:
    s = run.summary
    snap = run.snapshot()
    if snap is None:
        raise SystemExit("no recording_snapshot_start.json: the start report needs a started recording")
    sv = snap.get("source_version") or {}
    install = sv.get("install") or {}
    preset = s.get("camera_config") or {}
    eb = s.get("empty_background") or {}
    cap = eb.get("capture_record") or eb.get("capture") or {}
    conf = ((eb.get("scene_confirmation") or {}).get("content")) or {}
    targets = (((snap.get("citrus_runtime_geometry") or {}).get("daily_registration") or {}).get("runtime") or {}).get("targets") or []
    reg = targets[0] if targets else {}
    reg_path = Path(reg["registration_path"]) if reg.get("registration_path") else None
    canvas_env = ((run.step("start_citrus_process") or {}).get("detail") or {}).get("env_overlay") or {}
    cstart = run.step("citrus_start_experiment") or {}
    rec_session = load(run.recording / "recording_session.json") if (run.recording / "recording_session.json").exists() else {}

    checks = []
    plan_preset = (run.plan_orange.get("preset") or {}).get("sha256")
    checks.append({"check": "preset_digest_matches_plan", "ok": bool(plan_preset) and plan_preset == preset.get("sha256")})
    checks.append({"check": "plan_sha256_matches_declaration",
                   "ok": bool(run.sealed_plan_path) and run.sealed_plan_path.exists()
                   and sha256_file(run.sealed_plan_path) == f"sha256:{run.plan_sha256}"})
    reg_sha = sha256_file(reg_path) if reg_path and reg_path.exists() else None
    reg_doc = load(reg_path) if reg_sha else {}
    checks.append({"check": "daily_registration_file_matches_snapshot", "ok": reg_sha is not None and reg_sha == reg.get("registration_sha256")})
    checks.append({"check": "same_registration_all_cameras",
                   "ok": len({t.get("registration_sha256") for t in targets}) == 1 and bool(targets)})
    checks.append({"check": "background_capture_matches_scene_confirmation",
                   "ok": conf.get("capture_id") == cap.get("capture_id") and conf.get("descriptor_sha256") == cap.get("descriptor_sha256")})

    return {
        "schema_id": "orange.orchard_session_start", "schema_version": 1,
        "written_at_utc": utc_now(), "backfilled": args.backfilled,
        "plan": run.plan_block(),
        "orange": {"release": install.get("release"), "commit": sv.get("commit"),
                   "camera_preset": {"name": preset.get("name"), "path": preset.get("path"), "sha256": preset.get("sha256")},
                   "canvas": canvas_env.get("CITRUS_GUI_AUTORUN_CANVAS"),
                   "daily_registration": {"id": reg.get("registration_id"), "transaction_id": reg_doc.get("transaction_id"),
                                          "registration_json": str(reg_path) if reg_path else None,
                                          "registration_json_sha256": reg_sha}},
        "run_dir": str(run.dir),
        "recording_id": snap.get("recording_id"),
        "empty_background": {"capture_id": cap.get("capture_id"), "sha256": cap.get("descriptor_sha256"),
                             "sha256_of": "the capture's background.json descriptor as Orange reports it (empty_background_capture.json descriptor_sha256); the value the START messages carried",
                             "started_at_utc": whole_seconds(cap.get("started_at_utc")),
                             "finished_at_utc": whole_seconds(cap.get("finished_at_utc"))},
        "scene_confirmation": {"confirmed_at_utc": conf.get("confirmed_at_utc"), "confirmed_by": conf.get("confirmed_by"),
                               "statement": conf.get("decision"), "operator_words": args.operator_words,
                               "operator_preview_look": {"looked": tri(args.preview_looked), "before_start": tri(args.preview_before_start),
                                                         "words": args.preview_words, "said_to": args.preview_said_to,
                                                         "said_at_utc": args.preview_said_at_utc}},
        "recording_started_at_utc": (rec_session.get("recording") or {}).get("started_at_utc"),
        "citrus_start": {"operation_id": ((cstart.get("detail") or {}).get("response") or {}).get("operation_id"),
                         "queued_at_utc": cstart.get("finished_at_utc")},
        "loaded_check": loaded_check(run, args.loaded_check_frames, args.count_said),
        "checks": checks,
    }


def phase_result(run: Run, args) -> dict:
    s = run.summary
    rec = run.recording
    start_file = run.dir / "orange_session_start.json"
    start_report = {"path": str(start_file), "sha256": sha256_file(start_file)} if start_file.exists() else None
    bound = s.get("bound_run") or {}
    terminal = bound.get("citrus_terminal_state")
    attention: list[str] = []

    started = rec is not None and (rec / "recording_session.json").exists()
    if not started:
        outcome = "refused" if bound.get("start_blockers") or bound.get("start_blockers_after_scene_confirmation") else "failed"
        reason = s.get("error") or json.dumps(bound.get("start_blockers") or bound.get("start_blockers_after_scene_confirmation"))
        attention.append(f"no recording: {reason}")
    elif s.get("result") == "pass" and terminal == "completed":
        outcome, reason = "completed", None
    elif terminal in ("aborted", "stopped"):
        outcome, reason = "aborted", f"Citrus terminal state {terminal} ({bound.get('citrus_terminal_reason')})"
    else:
        outcome, reason = "failed", s.get("error") or f"runner result {s.get('result')}, Citrus {terminal}"
    if outcome != "completed" and started:
        attention.append(f"outcome {outcome}: {reason}")

    session = load(rec / "recording_session.json") if started else {}
    final_snap = run.snapshot("recording_snapshot.json") if started else None
    metrics = (final_snap or {}).get("pipeline_metrics") or {}

    cameras = []
    if started:
        for serial in sorted({a["camera_serial"] for a in run.plan_arenas()} | set(metrics)):
            def counts(path: Path):
                if not path.exists():
                    return None
                d = load(path)
                return {"received": d.get("frames_received"), "encoded": d.get("frames_encoded"), "encode_dropped": d.get("encode_dropped")}
            full = counts(rec / "external_recorder" / f"Cam{serial}_external_summary.json")
            crop = counts(rec / "external_crop_recorder" / f"Cam{serial}_crop_external_summary.json")
            gaps = ((metrics.get(serial) or {}).get("totals") or {}).get("camera_frame_id_gaps")
            if full is None or gaps is None:
                attention.append(f"Cam{serial}: recorder summary or frame-gap count missing")
                continue
            cameras.append({"camera_serial": serial, "frames": full["received"], "frame_id_gaps": gaps,
                            "full_frame": full, "crop": crop})

    vpath = Path.home() / "orange_data" / "recording_validation" / f"{rec.name}.json" if started else None
    if vpath and vpath.exists():
        v = load(vpath)
        validator = {"status": "pass" if v.get("status") == "pass" else "fail", "failures": [str(x) for x in v.get("failures", [])],
                     "warnings": [str(x) for x in v.get("warnings", [])], "result": str(vpath)}
    else:
        validator = {"status": "not_run", "failures": [], "warnings": [], "result": None}

    # Citrus: one receipt per arena (obsctx_<hex>.json), its H5 citrus/citsess_<hex>_*.h5.
    receipts = {}
    if started:
        for f in sorted((rec / "recording_observation_bindings" / "receipts").glob("obsctx_*.json")):
            d = load(f)
            c = d.get("contract") or {}
            receipts[(c.get("target") or {}).get("arena_id")] = (f.stem.split("_", 1)[1], c)
    recordings = []
    for arena in run.plan_arenas() if started else []:
        aid = arena["arena_id"]
        if aid not in receipts:
            attention.append(f"{aid}: no Citrus receipt")
            continue
        hexid, c = receipts[aid]
        h5s = sorted(glob.glob(str(rec / "citrus" / f"citsess_{hexid}_*.h5")))
        h5 = Path(h5s[0]) if len(h5s) == 1 else None
        sref = c.get("subject_reference") or {}
        if sref.get("subject_type") == "individual" and sref.get("subject_id"):
            sealed = {"kind": "fish", "subject_id": sref["subject_id"]}
        elif sref.get("subject_type") == "group" and sref.get("member_ids"):
            sealed = {"kind": "group", "member_ids": list(sref["member_ids"])}
        else:
            sealed = {"kind": "none", "status": "not_collected",
                      "reason": sref.get("fish_reason") or sref.get("lookup_reason") or "no_subject_in_receipt"}
        recordings.append({
            "arena_id": aid, "recording_id": rec.name, "camera_serial": arena["camera_serial"],
            "citsess_id": f"citsess_{hexid}", "h5_path": str(h5) if h5 else None,
            "h5_sha256": (None if args.skip_hash or h5 is None else sha256_file(h5, low_priority=True)),
            "finalization_status": c.get("session_status"),
            "protocol_semantic_sha256": (c.get("protocol_semantic") or {}).get("semantic_sha256"),
            "sealed_subject": sealed})

    checks = []
    by_arena = {r["arena_id"]: r for r in recordings}
    for arena in run.plan_arenas() if started else []:
        r = by_arena.get(arena["arena_id"])
        members = arena.get("members") or []
        if r is None:
            checks.append({"check": "arena_recorded", "arena_id": arena["arena_id"], "ok": False})
            continue
        ss = r["sealed_subject"]
        got = [ss["subject_id"]] if ss["kind"] == "fish" else ss.get("member_ids", [])
        checks.append({"check": "fish_matches_plan", "arena_id": arena["arena_id"], "ok": sorted(got) == sorted(members)})
        checks.append({"check": "semantic_hash_matches_plan", "arena_id": arena["arena_id"],
                       "ok": r["protocol_semantic_sha256"] == (arena.get("protocol") or {}).get("protocol_semantic_hash")})
    if started:
        checks.append({"check": "all_h5_complete", "ok": bool(recordings) and all(r["finalization_status"] == "COMPLETE" and r["h5_path"] for r in recordings)})
        checks.append({"check": "no_frame_gaps", "ok": bool(cameras) and all(c["frame_id_gaps"] == 0 for c in cameras)})
        checks.append({"check": "no_encode_drops", "ok": bool(cameras) and all(
            c["full_frame"]["encode_dropped"] == 0 and (c["crop"] is None or c["crop"]["encode_dropped"] == 0) for c in cameras)})
        checks.append({"check": "validator_pass", "ok": validator["status"] == "pass"})
    for c in checks:
        if not c["ok"]:
            attention.append(f"check failed: {c['check']}" + (f" ({c['arena_id']})" if c.get("arena_id") else ""))

    receipts_step = run.step("wait_citrus_receipts_delivered")
    return {
        "schema_id": "orange.orchard_session_result", "schema_version": 1,
        "written_at_utc": utc_now(), "backfilled": args.backfilled, "replaces": None,
        "plan": {"plan_id": run.plan_id, "plan_sha256": f"sha256:{run.plan_sha256}", "session_id": run.session_id},
        "start_report": start_report,
        "outcome": outcome, "outcome_reason": reason,
        "started_at_utc": (session.get("recording") or {}).get("started_at_utc"),
        "ended_at_utc": (session.get("recording") or {}).get("stop_requested_at_utc"),
        "runner": {"result": s.get("result"), "summary": str(run.dir / "summary.json"),
                   "receipts_settled_at_utc": (receipts_step or {}).get("finished_at_utc")},
        "cameras": cameras, "validator": validator, "recordings": recordings,
        "hashing": {"status": "not_applicable" if not recordings else ("stopped_before_next_start" if args.skip_hash else "complete")},
        "checks": checks, "attention": attention,
    }


def phase_note(run: Run, args) -> None:
    path = run.dir / "orange_session_notes.json"
    doc = load(path) if path.exists() else {"schema_id": "orange.orchard_note_drafts", "schema_version": 1, "drafts": []}
    draft = {"draft_id": f"orange-{run.dir.name}-{len(doc['drafts']) + 1}", "written_at_utc": utc_now(),
             "spec_id": args.spec_id, "kind": args.kind, "by": "orange", "summary": args.summary}
    for key in ("source", "detail", "applies_to", "at", "corrects", "session", "recording", "arena", "citsess", "h5", "fish"):
        if getattr(args, key) is not None:
            draft[key] = getattr(args, key)
    if run.plan_id:
        draft.setdefault("plan", run.plan_id)
    doc["drafts"].append(draft)
    validate(doc, "orange_orchard_note_drafts_v1.schema.json")
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, path)
    print(f"{path}: draft {draft['draft_id']}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--run-dir", type=Path, required=True)
    ap.add_argument("--phase", choices=["start", "result", "note"], required=True)
    ap.add_argument("--backfilled", action="store_true", help="written after the fact from the logs")
    ap.add_argument("--revision", type=int, default=1, help="2+ writes a correcting .rN.json with replaces")
    ap.add_argument("--dry-run", action="store_true", help="print the document, write nothing")
    g = ap.add_argument_group("start: the operator's own words (not on disk)")
    g.add_argument("--operator-words")
    g.add_argument("--preview-looked", choices=["yes", "no"])
    g.add_argument("--preview-before-start", choices=["yes", "no"])
    g.add_argument("--preview-words")
    g.add_argument("--preview-said-to", help="where the words were said, when not at the scene confirmation (e.g. experiment-spec)")
    g.add_argument("--preview-said-at-utc", help="when they were said, YYYY-MM-DDTHH:MM:SSZ, with --preview-said-to")
    g.add_argument("--count-said")
    g.add_argument("--loaded-check-frames", type=int, default=500)
    ap.add_argument("--skip-hash", action="store_true", help="result: leave h5_sha256 null (hashing stopped before the next START)")
    n = ap.add_argument_group("note")
    n.add_argument("--spec-id")
    n.add_argument("--kind", choices=["deviation", "observation", "procedure", "decision"])
    n.add_argument("--summary")
    for key in ("source", "detail", "applies-to", "at", "corrects", "session", "recording", "arena", "citsess", "h5", "fish"):
        n.add_argument(f"--{key}")
    args = ap.parse_args()

    run = Run(args.run_dir)
    if run.sealed_plan is None or run.plan_session is None:
        raise SystemExit(f"no sealed plan copy for {run.plan_id} {run.session_id} under {run.declaration_dir}")
    if args.phase == "note":
        if not (args.spec_id and args.kind and args.summary):
            raise SystemExit("--phase note needs --spec-id, --kind and --summary")
        phase_note(run, args)
        return 0

    doc = phase_start(run, args) if args.phase == "start" else phase_result(run, args)
    path, replaces = out_path(run.dir, args.phase, args.revision)
    if args.phase == "result":
        doc["replaces"] = replaces
    elif replaces is not None:
        raise SystemExit("start reports have no revisions")
    validate(doc, f"orange_orchard_session_{args.phase}_v1.schema.json")
    if args.dry_run:
        print(json.dumps(doc, indent=2))
        return 0
    write_once(path, doc)
    print(f"{path} {sha256_file(path)}")
    if args.phase == "result":
        print(f"outcome {doc['outcome']}, attention: {doc['attention'] or 'none'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
