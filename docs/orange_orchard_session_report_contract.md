# Orange session reports for orchard run records (draft v1, r2)

Status: draft, 2026-12-10, r3 2026-12-11. Jeremy approved building the Orange side ("you have go
for those components ... we should make this a spec too") and said the spec is this contract with
schemas ("the contract with schemas, no orchard spec needed for now"). experiment-spec owns the
orchard side; r2 took in its review of r1 (four answers, changes a-i); r3 adds the operator's
preview look (orchard N59/N68), the schemas, and the two digest-form names below.

## Why

On a plan-driven rig day Orange sends experiment-spec the facts of each session (START, RESULT,
findings) as chat messages, and experiment-spec retypes them into the run record and the spec's
notes. On 2026-12-10 that was eight sessions of hand-copied recording ids, times, 32 H5 digests,
fish ids and semantic hashes. Every copy is a chance to get one wrong, and nothing checks the copy
against the source.

This contract replaces the copying with files. Orange writes what it knows, already checked against
the plan, into the session's run folder; experiment-spec appends it to the record with one tool
call; the chat message carries only the path, the file's sha256 and a one-line summary. The run
record schema has a slot for it: `result.orange_report` (path), with a sibling
`result.orange_report_sha256` that experiment-spec adds to its schema.

## General rules

- **Where.** All files live in the bound runner's out-dir for the session attempt
  (`/home/jeremy/orange_data/orchestrator_runs/<run>/`), never inside the recording folder
  (recording folders are not modified after finalize; nothing is ever added under
  `recording_observation_bindings/`).
- **One attempt, one run dir.** A retry with the same larvae (S3 on 2026-12-09) is a new run dir
  with its own start and result. A session that spans several recordings needs no second file:
  every `recordings[]` row carries its `recording_id`.
- **Paths** are absolute on pancake0, never `~`.
- **Times** are UTC, whole seconds, ending in `Z` (`2026-12-10T18:50:05Z`). `written_at_utc` is when
  the file was written, never an event time; events have their own `*_at_utc` fields.
- **Write-once.** Start and result are written atomically (temp file + rename) and never edited. A
  correction is a new file `orange_session_result.r2.json` with
  `"replaces": {"path": "...", "sha256": "sha256:..."}`; the reader appends a correcting entry.
- **Backfill.** A file written after the fact from logs carries `"backfilled": true`; its
  `written_at_utc` is when it was written.
- **Hashing.** H5 hashing (nice 19, housekeeping cores 20-31) is finished, or stopped, before the
  next session's START. If stopped, the result file comes later and says so; experiment-spec closes
  from it when it arrives.
- **Schemas** live in Orange `docs/schemas/` (`orange_orchard_session_start_v1`,
  `orange_orchard_session_result_v1`, `orange_orchard_note_drafts_v1`, with examples in
  `docs/schemas/examples/`); orchard keeps a pinned copy whose sha256 a test checks. Not
  agent-contracts (Palette does not read these files).

| File | Written when | Schema id |
|---|---|---|
| `orange_session_start.json` | Orange is recording and Citrus has accepted start_experiment | `orange.orchard_session_start` v1 |
| `orange_session_result.json` | the runner has exited, receipts settled, validator finished, H5s hashed; also for a refused or failed start | `orange.orchard_session_result` v1 |
| `orange_session_notes.json` | whenever Orange finds something a data user must know (zero or more drafts, appended) | `orange.orchard_note_drafts` v1 |

## orange_session_start.json

```json
{
  "schema_id": "orange.orchard_session_start", "schema_version": 1,
  "written_at_utc": "2026-12-10T18:51:10Z", "backfilled": false,
  "plan": {"plan_id": "omnifin0-chaser-black-on-white-2026-12-10", "revision": 1,
           "plan_sha256": "sha256:6d316da1...", "session_id": "S1",
           "declaration_dir": "/home/jeremy/orchard_declarations/2026-12-10/.../S1"},
  "orange": {"release": "orange-v2026.12.09", "commit": "e1b4bcf7...",
             "camera_preset": {"name": "100_cam4_ptp_fourcam_frosted_20261208",
                               "path": "/home/jeremy/orange_data/config/local/...",
                               "sha256": "sha256:989a3554..."},
             "canvas": "frosted",
             "daily_registration": {"id": "dailyreg_dailyregtxn_...", "transaction_id": "dailyregtxn_...",
                                    "registration_json": "/home/jeremy/citrus/targets/rigs/.../registration.json",
                                    "registration_json_sha256": "sha256:c516bda2..."}},
  "run_dir": "/home/jeremy/orange_data/orchestrator_runs/...",
  "recording_id": "2026_12_10_13_50_00",
  "empty_background": {"capture_id": "2026_12_10_13_48_03",
                       "sha256": "sha256:71a6df1d...",
                       "sha256_of": "the capture's record as Orange reports it in empty_background_capture.json (field sha256); the same value the START messages carried",
                       "started_at_utc": "...", "finished_at_utc": "..."},
  "scene_confirmation": {"confirmed_at_utc": "2026-12-10T18:50:00Z", "confirmed_by": "delahantyj",
                         "statement": "fish_loaded_scene_unchanged",
                         "operator_words": "fish loaded, one per dish, scene unchanged, go",
                         "operator_preview_look": {"looked": true, "before_start": true,
                                                   "words": "I looked at the preview, one larva in each dish",
                                                   "said_to": null, "said_at_utc": null}},
  "recording_started_at_utc": "2026-12-10T18:50:05Z",
  "citrus_start": {"operation_id": "orange_citrus_...", "queued_at_utc": "..."},
  "loaded_check": [{"arena_id": "arena_1", "camera_serial": "2010093",
                    "larva_detected": true,
                    "detection_window": {"frames": 500, "frames_with_detection": 500,
                                         "relative_to_recording_start": "after",
                                         "first_frame_utc": "...", "last_frame_utc": "..."},
                    "operator_count_said": "one per dish"}],
  "checks": [{"check": "preset_digest_matches_plan", "ok": true},
             {"check": "plan_sha256_matches_declaration", "ok": true}]
}
```

- `operator_words` is what the operator told the Orange session, verbatim; the runner itself records
  only the statement code. The reader writes `load` entries from `scene_confirmation` only when the
  statement is `fish_loaded_scene_unchanged` (a fish-free session gets none).
- `loaded_check` (change c, as revised by experiment-spec) states only what each source can state,
  and claims no count nobody measured:
  - `larva_detected` (true / false / null): whether Orange's detector found a larva, with the
    frames it looked at and whether they lie before or after the recording start. The detector keeps
    one box per frame, so this is presence, not a count.
  - `operator_count_said`: the operator's own words about the count ("one per dish"), or null.
  - `scene_confirmation.operator_preview_look`: the operator's own look at the live preview before
    the go, asked by the Orange session at the scene confirmation and recorded in the operator's
    words. `looked` and `before_start` are true / false / null (null = not asked or not said); it is
    per session, since the operator looks at all cameras at once. It is the operator's check, not
    Orange's: the session report never says Orange looked. `said_to` and `said_at_utc` are null when
    the words were said at the scene confirmation; otherwise they say where and when (a backfill
    from words said later, e.g. in experiment-spec's session), so a later statement never reads as
    made at the rig.
  - `orange.daily_registration.id` is the registration's `registration_id`
    (`dailyreg_<transaction_id>`), the name snapshots and Citrus use; `transaction_id` is the same
    registration's folder name. Records carry `id`.
  The reader's load note then reads, for example, "the operator looked at the preview before START
  and said one per dish; Orange's detector found a larva in 500 of 500 frames after recording start".

## orange_session_result.json

```json
{
  "schema_id": "orange.orchard_session_result", "schema_version": 1,
  "written_at_utc": "...", "backfilled": false, "replaces": null,
  "plan": {"plan_id": "...", "plan_sha256": "...", "session_id": "S1"},
  "start_report": {"path": "/home/jeremy/orange_data/orchestrator_runs/.../orange_session_start.json",
                   "sha256": "sha256:..."},
  "outcome": "completed",
  "outcome_reason": null,
  "started_at_utc": "2026-12-10T18:50:05Z", "ended_at_utc": "2026-12-10T19:02:48Z",
  "runner": {"result": "pass", "summary": "/home/jeremy/.../summary.json",
             "receipts_settled_at_utc": "2026-12-10T19:03:08Z"},
  "cameras": [{"camera_serial": "2010093", "frames": 76234, "frame_id_gaps": 0,
               "full_frame": {"received": 76234, "encoded": 76234, "encode_dropped": 0},
               "crop": {"received": 76234, "encoded": 76234, "encode_dropped": 0}}],
  "validator": {"status": "pass", "failures": [], "warnings": ["..."],
                "result": "/home/jeremy/orange_data/recording_validation/<id>.json"},
  "recordings": [{"arena_id": "arena_1", "recording_id": "2026_12_10_13_50_00",
                  "camera_serial": "2010093", "citsess_id": "citsess_...",
                  "h5_path": "/mnt/Data2/orange_data/exp/unsorted/<id>/citrus/<file>.h5",
                  "h5_sha256": "sha256:...", "finalization_status": "COMPLETE",
                  "protocol_semantic_sha256": "sha256:...",
                  "sealed_subject": {"kind": "fish", "subject_id": "<fish uuid>"}}],
  "hashing": {"status": "complete"},
  "checks": [{"check": "fish_matches_plan", "arena_id": "arena_1", "ok": true},
             {"check": "semantic_hash_matches_plan", "arena_id": "arena_1", "ok": true},
             {"check": "all_h5_complete", "ok": true},
             {"check": "no_frame_gaps", "ok": true},
             {"check": "no_encode_drops", "ok": true}],
  "attention": []
}
```

- `outcome` (change a) uses the record's vocabulary: `completed`, `aborted`, `refused`, `failed`.
  Orange states it; the reader never infers it from `runner.result`. For `refused` or `failed`,
  `recordings` is empty and the reason is in `outcome_reason` and `attention`.
- `recordings[]` uses the run record's field names (`arena_id`, `recording_id`, `camera_serial`,
  `h5_sha256`, `finalization_status`) so the reader copies them without renaming. One exception:
  Orange's digest-form rule (every digest under a `sha256` / `*_sha256` name, as `sha256:<hex>`)
  names the semantic hash `protocol_semantic_sha256`; the reader writes it to the record's
  `protocol_semantic_hash`. For the same rule `plan.plan_sha256` is `sha256:<hex>`, and the reader
  strips the prefix for the record's bare-hex `plan_sha256`. `dpf_at_start` comes from the plan, not from Orange.
- `sealed_subject` (change d) says what Citrus sealed for the arena:
  - an individual: `{"kind": "fish", "subject_id": "<uuid>"}` (the record's `mzb_fish_id` after the
    reader checks it against the plan);
  - a group: `{"kind": "group", "member_ids": ["<uuid>", ...]}`;
  - a blank or undeclared arena: `{"kind": "none", "status": "not_collected",
    "reason": "no_dish_declared"}` (or `declared_blank`), as Orange's subject reference states it.
- `hashing.status` is `complete`, or `stopped_before_next_start` with the rows still missing their
  `h5_sha256`; a later file with `replaces` completes them.
- `attention` lists in plain words every failed check and anything experiment-spec must look at
  before appending (a FAILED H5, a fish mismatch, a refused start). The reader stops on it, and the
  RESULT message names it in its first line.

## orange_session_notes.json

Each draft (change i) carries exactly the keys `tools/spec_notes.py add` takes, and no others
besides `draft_id` and `written_at_utc`:

```json
{"schema_id": "orange.orchard_note_drafts", "schema_version": 1,
 "drafts": [{"draft_id": "orange-<run>-1", "written_at_utc": "...",
             "spec_id": "omnifin0-chaser-black-on-white", "kind": "observation",
             "by": "orange", "summary": "...", "detail": "...", "source": "...",
             "plan": "...", "session": "S3", "recording": "...", "arena": "arena_2",
             "citsess": "...", "h5": "...", "fish": "..."}]}
```

- `arena` requires `recording`.
- Never `statement` (Jeremy's own words, in his voice) and never `use` (only Jeremy marks data
  `exclude`; `use_with_note` is experiment-spec's call).
- experiment-spec decides per draft whether it is appended and tells Orange which `draft_id` became
  which note number. A declined draft stays in the file; nothing is deleted.

## Messages

START and RESULT messages become one line plus a short human summary:

```
RESULT S1 from orange: orange_session_result.json ready (sha256:…), outcome completed, no attention items.
/home/jeremy/orange_data/orchestrator_runs/<run>/
```

Answers to the statistician or citrus-agent still go by message; when one is a note for the data's
users, Orange also adds a draft.

## Writer (Orange)

`scripts/write_orange_session_report.py --run-dir <run> --phase start|result [--backfilled]`
reads only what is on disk: the runner's `summary.json`, `empty_background_capture.json`,
`scene_confirmation.json`, `camera_config.json`, the declaration folder's sealed plan copy, the
daily registration's `registration.json`, the recording's snapshots, recorder summaries, the
validator result and the Citrus H5s. It runs by hand first (today's eight sessions as backfilled
files); once proven, the bound runner calls it at both points. It never writes into the recording
folder.

## Reader (orchard, experiment-spec's)

`tools/run_record.py append-orange <result.json>` with a dry run that prints the entries. It
validates against the pinned schemas and the plan, appends `empty_background`, `load` and `result`
entries (with `orange_report` and `orange_report_sha256`), and stops with a message instead of
appending when `attention` is not empty. It does not re-hash: Orange's digests stand. It goes on a
new orchard branch after `black-on-white-1210` is merged.

## First test

Orange backfills today's eight sessions (`"backfilled": true`), not while anything records.
experiment-spec runs the reader on them in dry-run mode and diffs the entries against what it typed
by hand on 2026-12-10, which checks both sides.
