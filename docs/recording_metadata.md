# Recording Metadata (Producer -> Consumer)

This document describes where the producer writes recording metadata and how
consumers should parse it.

For a full current-runtime artifact and schema contract (including CSV, video
sidecars, IPC payloads, and known caveats), see:

- `docs/output_artifacts_contract.md`

For current and future `recording_session.json` structure, including the
single-video layout and planned rolling-clip layout, see:

- `docs/recording_session_manifest_contract.md`

For field-level spatial-calibration schema details, see:

- `docs/spatial_layout_schema.md`

## Where to look

The producer writes pointer files at recording start:

```
<base_folder>/.orange/latest_recording.json
```

and a canonical user-data pointer:

```
<canonical_pointer_root>/latest_recording.json
```

and a global pointer:

```
/run/orange/latest_recording.json
```

`<base_folder>` is the same save folder used by the recorder UI (the configured
output path, e.g. `encoder_config->folder_name` or `input_folder`). If the user
changes the save folder in the UI, the pointer file location changes with it.

`<canonical_pointer_root>` is configured by app storage config and currently
defaults to `~/orange_data/.orange`.

The pointer file references the full snapshot file path for that recording.
The global pointer is written by the producer process (runs as root) and is
readable by all users. `/run` is tmpfs, so it resets on reboot.
The local, canonical, and global pointers are written atomically (temp file +
rename) after the snapshot file is successfully written, so consumers should
never see partial JSON.

## Pointer file schema

`latest_recording.json` fields:

```
{
  "recording_id": "YYYY_MM_DD_HH_MM_SS",
  "timestamp_utc": "YYYY-MM-DDTHH:MM:SSZ",
  "recording_folder": "/abs/path/to/<base_folder>/<recording_id>",
  "snapshot_path": "/abs/path/to/<base_folder>/<recording_id>/recording_snapshot.json"
}
```

The following notes concern the `nvidia_smi_dmon` GPU sidecar:
- `recording_id` uses local time formatting for folder naming.
- `timestamp_utc` is UTC ISO-8601.

## Snapshot file location

```
<recording_folder>/recording_snapshot.json
```

## PTP Sync Summary sidecar

Orange also writes a per-recording PTP summary sidecar:

```
<recording_folder>/ptp_sync_summary.json
```

This file is intended as a low-rate per-camera timing summary for the recording
session. It is not a per-frame event log. When camera sync is disabled, the
sidecar still exists and records `mode = "none"`.

## Snapshot schema

Top-level fields:

```
{
  "schema_version": 2,
  "recording_id": "...",
  "timestamp_utc": "...",
  "producer_version": "...",
  "source_version": { ... },
  "recording_outputs": { ... },
  "sync": { ... },
  "cameras": { ... },
  "camera_runtime": { ... },
  "recording_geometry_contract": { ... },
  "calibrations": { ... },
  "gpu_inventory": { ... },
  "gpu_monitoring": { ... },
  "system_monitoring": { ... },
  "encoders": { ... },
  "pipeline_metrics": { ... },
  "models": { ... }
}
```

`producer_version` is the short git commit when Orange can resolve its source
worktree at recording start, otherwise `"unknown"`. `source_version` is a
schema-1 provenance block with `vcs = "git"`, `worktree`, `branch`, `commit`,
`commit_short`, `describe`, `git_command_user`, `git_command_available`,
`dirty_tracked_available`, `dirty_tracked`, and `status_porcelain_tracked` when
available. In sudo/root GUI runs, Orange runs git provenance commands in a
forked child after dropping to `SUDO_UID`/`SUDO_GID`; that lets git evaluate the
worktree as the invoking user instead of root. Orange still reads `.git/HEAD`
directly as a fallback so the commit is captured even if git itself is not
available. This is intended to make performance comparisons, especially YOLO
queue/regression comparisons, traceable to the exact Orange checkout that
produced the recording.

`cameras` is a dictionary keyed by camera serial number (as a string), where each
value is the original camera config JSON loaded at recording start (or `null` if missing).

`recording_outputs` is a schema-2 dictionary keyed by camera serial, then output
kind. `full` describes the ingest-authoritative full-frame MP4 path and sidecars;
`crop` describes the optional runtime-derived acquisition crop-video stream.
Legacy locations such as
`encoders[serial]`, `camera_artifacts`, and `crop_outputs[serial]` are still
emitted for compatibility, but schema-2 consumers should prefer
`recording_outputs` when it is present.

Every newly finalized encoded `full` or `crop` descriptor also carries
`encoding_budget` (`schema_id = "orange.recording_encoding_budget"`, version
1). This is deliberately a recording-level average contract:

- `target.average_bits_per_frame = target.average_bitrate_bps /
  nominal_frame_rate_fps`;
- `achieved.average_bits_per_frame = encoded_payload_bytes * 8 /
  encoded_frame_count` when exact payload bytes are available;
- otherwise the achieved calculation uses the authoritative MP4 container file
  size and declares `average_basis = "mp4_container_bytes"`;
- both target and achieved sections also expose bits per pixel per frame; and
- `semantics.per_frame_allocation_is_uniform = false`, because keyframes and
  difficult frames can consume substantially more bits than easy predicted
  frames.

Lossless and constant-QP streams use `target.status = "not_applicable"` rather
than inventing a bitrate target, while still recording their achieved averages.
Unavailable evidence is represented as `null`, not zero. This contract is
written per encoded stream for full-frame and crop output, in single-clip and
rolling-clip recordings. Historical output descriptors without it remain
valid legacy metadata.

`camera_runtime` is an optional dictionary keyed by camera serial number (as a
string). It records the resolved runtime camera config actually used for that
run, including runtime placement overrides such as a different `gpu_id` than
the one stored in `config/local/...`. New schema-2 snapshots also include
`camera_runtime[serial].coordinate_frame`, a per-camera raster coordinate
contract that does not depend on spatial calibration artifacts.

`gpu_inventory` is an optional dictionary keyed by GPU id string. It records the
resolved runtime device identity for the GPUs used in that recording, so a later
consumer can tell that `gpu_id = 0` mapped to a concrete device such as
`NVIDIA RTX A6000` on that host.

`gpu_monitoring` is an optional dictionary keyed by monitor name. It currently
records best-effort host-level GPU sidecars such as `nvidia-smi dmon` for
headless benchmark runs.

`system_monitoring` is an optional dictionary keyed by monitor name. Current
GUI and headless recordings use `system_monitoring.nic_thermal` to reference a
recording-scoped helper process and its `nic_thermal_monitor.csv`,
`nic_thermal_monitor_summary.json`, and stderr artifacts. The helper samples
Linux mlx5 hwmon sysfs directly every five seconds by default. mlx5 zero input
values are explicitly classified as unavailable rather than valid 0 C
measurements. This first contract is evidence-only and does not gate recording.
The same helper writes `nic_port_counters.json`: the camera NIC ports' ethtool
loss counters over the recording (see `docs/output_artifacts_contract.md`).

When pre-encoder reference capture is enabled, the recording folder may also
contain:

```text
Cam<serial>_preenc_ref.bin
Cam<serial>_preenc_ref_index.csv
Cam<serial>_preenc_ref.json
```

These are bounded benchmark artifacts representing the prepared NV12 surface
after preprocess and before encode submission. They are not sensor-native raw
recordings.

`sync` is an optional session-level synchronization snapshot captured when the
recording starts. It is intended to capture durable run provenance, not every
internal synchronization flag transition.

`calibrations` is an optional dictionary keyed by camera serial number (as a
string). It carries resolved per-recording spatial calibration outputs such as
`dish_mask`, canonical `arena_layout` references, registration metadata, and
resolved camera-pixel zone overlays. GUI recordings now emit this block when a
per-camera saved spatial artifact directory is supplied with
`ORANGE_SPATIAL_CALIBRATION_ARTIFACT_<serial>`.

When a selected Citrus daily registration resolves at recording start, Orange
also writes
`calibrations[serial].dish_top_rim_observation` without requiring a separate
spatial-artifact environment variable. That entry contains the accepted
physical inner-rim circle and the distinct outward
`valid_detection_region`/`accepted_mask` in `camera_native_pixels`, plus the
exact source checksum and recording-local asset paths. It explicitly says
whether Citrus reported the same registration as applied and does not claim
that Orange's live detector used the gate.

`recording_geometry_contract` is an always-attempted reference to the immutable
`recording_geometry_contract.json` sidecar. The sidecar snapshots an optionally
selected Citrus rig/canvas, its validated commissioning authority, per-camera
homography and projected-surface scale, selected experimental area and tank
design, plus any configured Orange spatial artifact. Its status is explicitly
non-blocking. See `docs/recording_geometry_contract.md` for selection,
inheritance, status, and plane rules.

New geometry contracts include `materialized_assets`, a checksummed reference
to `recording_geometry_assets/manifest.json`. That recording-local bundle
preserves exact accepted-pointer, candidate, observation, tank, and Orange
spatial-artifact bytes for the participating cameras. Large calibration images
remain opt-in through `ORANGE_RECORDING_GEOMETRY_COPY_IMAGES=1`.

For selected daily registration, the compact bundle always attempts to retain
the runtime-selection receipt, accepted registration, candidate, schema-v2 rim
observation, observation manifest/image set, and both machine-readable dish-mask
exports. Optional image mode additionally retains the source frame and all rim
review overlays. Citrus H5 receives the complete numerical entry through the
exact `/recording_geometry_contract/contract_json` mirror, while its separate
runtime geometry datasets describe what Citrus actually applied.

Current emitted `sync` shape:

```json
{
  "schema_version": 1,
  "captured_at_utc": "YYYY-MM-DDTHH:MM:SSZ",
  "camera_sync_enabled": true,
  "mode": "none|ptp_local|ptp_network",
  "network_sync": false,
  "num_cameras_expected": 4,
  "gate_times": {
    "start_ns": 1234567890123,
    "stop_ns": 1234567999999
  },
  "barriers": {
    "start": {
      "participants_reached": 4,
      "all_reached": true
    },
    "stop": {
      "participants_reached": 0,
      "all_reached": false
    }
  },
  "signals": {
    "start_observed": false,
    "stop_observed": false
  }
}
```

Current headless `gpu_monitoring` shape:

```json
{
  "gpu_monitoring": {
    "nvidia_smi_dmon": {
      "schema_version": 1,
      "tool": "nvidia-smi dmon",
      "status": "running|completed|failed_to_start|stopped_with_signal|killed|exited_with_error",
      "sample_period_seconds": 1,
      "gpu_ids": [0],
      "artifact_path": "/abs/path/to/recording/nvidia_smi_dmon.csv",
      "stderr_path": "/abs/path/to/recording/nvidia_smi_dmon.stderr.log",
      "started_at_utc": "YYYY-MM-DDTHH:MM:SSZ",
      "stopped_at_utc": "YYYY-MM-DDTHH:MM:SSZ",
      "command": [
        "nvidia-smi",
        "dmon",
        "-i",
        "0",
        "-s",
        "putcm",
        "-d",
        "1",
        "-o",
        "DT"
      ]
    }
  }
}
```

Current GUI/headless `system_monitoring` process shape:

```json
{
  "system_monitoring": {
    "nic_thermal": {
      "schema_id": "orange.nic_thermal_monitor_process",
      "schema_version": 1,
      "enabled": true,
      "status": "running|completed|failed_to_start|exited_with_error|stopped_with_signal",
      "isolation": "helper_process",
      "sensor_backend": "linux_hwmon_sysfs",
      "driver_name": "mlx5",
      "sample_period_seconds": 5,
      "csv_path": "/abs/path/to/recording/nic_thermal_monitor.csv",
      "summary_path": "/abs/path/to/recording/nic_thermal_monitor_summary.json",
      "stderr_path": "/abs/path/to/recording/nic_thermal_monitor.stderr.log"
    }
  }
}
```

The CSV stores both monotonic elapsed time and host POSIX realtime nanoseconds.
Temperatures remain raw integer millidegrees in the CSV. The atomically
published summary includes Celsius convenience values only for valid readings,
and preserves `unavailable_zero`, `read_error`, or `no_mlx5_hwmon` counts when
telemetry cannot be trusted.

Notes:
- This sidecar is host-level, not Orange-process-only.
- It is currently emitted by the headless recording path used for experiments.
- On older `nvidia-smi` versions, the captured file is `dmon`'s native
  whitespace-delimited text output even though the artifact filename currently
  ends in `.csv`.
- `artifact_path` and `stderr_path` are useful even when the monitor fails to
  start, because the stderr log often explains driver or CLI issues.

Current encoder snapshot extension for pre-encoder reference capture:

```json
{
  "encoders": {
    "2010096": {
      "pre_encoder_reference_capture": {
        "capture_mode": "pre_encoder_reference",
        "enabled": true,
        "max_frames": 120,
        "max_seconds": 0,
        "status": "budget_reached|completed|error",
        "frames_captured": 120,
        "bytes_written": 1469660160,
        "budget_reached": true,
        "artifacts": {
          "raw_dump": "/abs/path/Cam2010096_preenc_ref.bin",
          "index": "/abs/path/Cam2010096_preenc_ref_index.csv",
          "metadata": "/abs/path/Cam2010096_preenc_ref.json"
        }
      }
    }
  }
}
```

Notes:
- `path_type` inside this block reflects whether the capture ran on the current
  copy path or a future direct-input path.
- Consumers should verify that the three artifact paths actually exist before
  treating a reference-capture run as valid.

Current `camera_runtime` shape:

```json
{
  "camera_runtime": {
    "02010093": {
      "source": {
        "camera_config_path": "/abs/path/config/local/default/02010093.json",
        "configured_gpu_id": 0,
        "gpu_id_runtime_overridden": true
      },
      "coordinate_frame": {
        "schema_version": 1,
        "coordinate_space": "camera_native_pixels",
        "units": "pixels",
        "origin": {
          "name": "top_left_pixel",
          "x_px": 0,
          "y_px": 0
        },
        "axes": {
          "x": {
            "positive_direction": "right",
            "index_role": "column"
          },
          "y": {
            "positive_direction": "down",
            "index_role": "row"
          }
        },
        "point_order": "xy",
        "pixel_indexing": {
          "index_base": 0,
          "valid_x_index_min": 0,
          "valid_y_index_min": 0,
          "valid_x_index_max": 2255,
          "valid_y_index_max": 2255
        },
        "extent": {
          "width_px": 2256,
          "height_px": 2256,
          "x_min_px": 0,
          "y_min_px": 0,
          "x_max_exclusive_px": 2256,
          "y_max_exclusive_px": 2256
        },
        "image_shape": {
          "height": 2256,
          "width": 2256
        },
        "orientation_reference": "orange_live_stream"
      },
      "runtime": {
        "name": "cam02010093",
        "width": 2256,
        "height": 2256,
        "frame_rate": 400,
        "pixel_format": "BayerRG8",
        "gpu_id": 8,
        "gpu_direct": true
      }
    }
  }
}
```

Notes:
- `coordinate_frame` is emitted from the resolved camera dimensions and raster
  convention, not from `calibrations`. Consumers should use it even when
  `calibrations` is absent.
- `coordinate_frame.coordinate_space = "camera_native_pixels"` is defined
  once, below, in "The `camera_native_pixels` space". Every other Orange
  document and schema that names it refers to that definition.
- `coordinate_frame.extent.x_max_exclusive_px` and
  `coordinate_frame.extent.y_max_exclusive_px` give the half-open continuous
  image extent. `pixel_indexing.valid_*_index_max` gives the largest valid
  integer pixel address.
- `mode` reflects the current recording-time sync mode:
  - `none`: no camera-side synchronized acquisition was enabled.
  - `ptp_local`: camera-side PTP sync enabled without network-managed gate state.
  - `ptp_network`: network-managed gate state present.
- `gate_times.start_ns` / `gate_times.stop_ns` are only present when the
  corresponding PTP gate times were populated at snapshot time.
- `barriers` and `signals` are a best-effort capture of current synchronization
  state at recording start; they are not a complete event log.

### The `camera_native_pixels` space

This is the one definition of `camera_native_pixels`. The names
`full_frame_pixels` and `source_frame_pixels` in older outputs mean the same
space.

- **Raster.** The camera's stream raster: `Width` x `Height` pixels at
  `OffsetX`, `OffsetY` on the sensor, as configured in the camera JSON
  (`width`, `height`, `offset_x`, `offset_y`) and applied by the camera. This
  is the area of interest (AOI), not the sensor: the sensor is larger when the
  AOI is offset or smaller than `X_RES` x `Y_RES`. On pancake0 the AOI is the
  whole 4512 x 4512 sensor at offset 0. Orange assumes the camera is unbinned
  (`Bin = 1x1`); a 2x2 binning halves the raster and invalidates every
  calibration fitted in this space. Between the camera and everything Orange
  writes (full-frame video, crops, detections, pose, masks, registrations)
  there is no flip, rotation, binning, decimation or resampling, so a recorded
  video pixel `(x, y)` is stream pixel `(x, y)`.
- **Origin and axes.** `(0, 0)` is the top-left pixel of the stream raster.
  `x` increases to the right (column index), `y` increases downward (row
  index). Indices are 0-based and points are ordered `[x, y]`. The visual
  reference for this orientation is the Orange live stream
  (`coordinate_frame.orientation_reference = "orange_live_stream"`).
- **Pixel convention.** Continuous pixel edge: integer coordinate `i` is the
  left (top) edge of pixel `i`, which spans `[i, i + 1)`, and its centre is
  `i + 0.5`. The image extent is half-open, `[0, Width) x [0, Height)`.
  Detection boxes are float top-left `x, y, w, h` clamped to this extent,
  keypoints are float positions in the same convention, and crop origins are
  integers (the crop's top-left edge). Orange adds no half-pixel term
  anywhere. A consumer that fits a pixel-centre model (for example a
  homography fitted to pixel-centre coordinates) converts with
  `x_centre = x_edge - 0.5` and must say so in its own artifact.
- **Where it is declared and checked.** The space is declared per camera in
  `camera_runtime.<serial>.coordinate_frame`, built from the configured
  `width` and `height` (`src/project.cpp`,
  `build_camera_coordinate_frame_snapshot`). The camera's applied values are
  read back separately into `camera_runtime.<serial>.sensor_pipeline`
  (schema `orange.camera.sensor_pipeline_state` version 3), whose
  `raster_geometry` block relates the sensor to the AOI (`bin`, sensor
  extent, AOI offset and size, `aoi_is_full_sensor`, flip and subsampling node
  presence), declares `raster_transform: "none"` (version 3: Orange never
  flips, mirrors, rotates or transposes a frame; `src/raster_transform.h`) and whose `requested_readbacks.Bin` compares the unbinned
  assumption with the camera. Today the readback is evidence only: a
  configured-versus-applied difference is recorded, not refused.
- **Not yet declared.** Orange declares only its own link in the orientation
  chain (`raster_transform`, above, with the camera's ReverseX/ReverseY
  readback in `flip_nodes`). The viewing side of the camera (dorsal or ventral),
  mirrors in the optical path and the camera's physical rotation are not in
  any Orange output; they are rig facts owned by the pancakebatter rig
  document (`rigs/<rig_id>/rig.yml`), which Orange pins at record start
  (`session.rig_config`, below) without interpreting.

### Detect path (`session.yolo_worker`)

Both snapshots; `schema_id` `orange.recording.yolo_worker_runtime`,
`schema_version` 3 since 2026-12-23 (2 had no `detect_path` and no `schema_id`).
There is no published schema for this block.

- `affinity.per_camera.<serial>`: the CPU affinity asked for.
- `runtime_flags`: the detect path as the process-wide settings decide it, one
  set for the recording (`src/yolo_runtime_flags.h`).
- `detect_path`: what each camera's workers run, read from the workers just
  before the start snapshot is sealed (`src/camera_detect_path.h`). A camera
  falls back on its own at stream start and the start goes on, so `runtime_flags`
  can say `true` where a camera says `false`; the camera's value is the one that
  ran. `null` means the state was not captured (for example a synthetic bundle).
  - `source`: `workers_at_record_start`.
  - `per_camera.<serial>`: an entry for every camera of `affinity.per_camera`.
    Booleans `detector` (a YOLO worker gets the camera's frames),
    `pose_device_stage`, `device_crop`, `fused_frame` (graph captured and used)
    and `late_owned_copy`, and `off_reasons`, which has one word for each of the
    last four that is `false` and is empty when all are on. A camera without a
    detector has an entry with `detector: false`.
  - Reasons: `off_for_recording` (off for every camera, see `runtime_flags`),
    `no_detector`, `no_pose_worker`, `color_camera`, `device_stage_refused`,
    `no_device_roi`, `graph_capture_failed`, `graph_not_captured`,
    `no_gpu_direct`, `force_ring_copy`, `no_full_frame_recording`.
  - Single frames that fall back (all pose slots busy) are not here; the
    `device_crop` column of `Cam*_yolo_perf.csv` has them (5 = fused).

### Rig documents (`session.rig_config`)

`recording_snapshot_start.json` `session.rig_config` (schema
`orange.recording.rig_config` v3,
`docs/schemas/orange_recording_rig_config_v3.schema.json`, closed; v1 until
2026-11-12, v2 until 2026-11-16) pins the
pancakebatter rig documents in effect when the recording started, so a
recording says which rig description and which open part conditions it was
made under (for example the shelf scratches at arenas 2 and 3 on omnifin0).
Written by `BuildRigConfigPin` (`src/rig_config_pin.cpp`) in the GUI and the
headless client just before the start snapshot is sealed.

- **Resolution.** `$PANCAKEBATTER_RIG_CONFIG` (a rig file path; the sudo
  wrappers do not pass it, so production uses the installed copy), else
  `/etc/pancakebatter/rigs/<rig_id>.yml` for the recording's Citrus rig id
  (geometry contract `selection.rig_id`). The ledger sits beside it
  (`<rig_id>.events.yml`, or `events.yml` next to a repository `rig.yml`), the
  installer's `.source` sidecar names the commit. There is no default: a
  missing file is `not_installed`. `resolution` names the source used and the
  rig id resolved for, so an override shows in the record.
- **Pins.** Path, sha256 and size of both files, `rig_id`,
  `rig_geometry_revision`, and from the sidecar the commit, install time,
  whether each sha256 still equals the installed one, the installed rig's
  `orientation_sha256` and pancakebatter's verdict `current_attestations`
  (field -> event ids, from the sidecar's `current_attestations.<field>`
  lines; null when an older sidecar has none).
- **Digest form (v3).** Every digest is a digest_form_v1 token
  `sha256:<64 hex>`: the file digests Orange computes, and the orientation
  digests copied from the sidecar and the ledger, which pancakebatter writes as
  bare hex (the same 64 digits behind the prefix; strip it to compare with the
  source documents, whose bytes stay pinned by the file digests). A copied
  value that is not a 64-hex digest is null with a warning. v2 wrote bare hex
  throughout.
- **Conditions.** Every `condition_observed` event with corrections applied
  and no later `condition_cleared`, copied in full as the ledger has it (a
  port of `rig_events.active_conditions`, tested against `rig_events.py`
  results in `tools/fixtures/rig_config`).
- **Attestations.** Every `attested` event no correction voided (event id,
  fields, revision, orientation sha256, scene id) with
  `current_per_pancakebatter`: pancakebatter's own verdict
  (`rig_events.current_attestations`: the attestation's orientation sha256
  equals the installed rig.yml's orientation digest), copied from the
  sidecar, never recomputed. `true` when the verdict lists the event under any
  of its fields, `false` when every one of its fields has a verdict line and
  none lists it, `null` when a field has no line or the sidecar's sha256 or
  events_sha256 does not match the pinned files. A rig revision bump for
  picture-only settings (brightness, colour) keeps an attestation current. v1
  carried `attestation_revision_matches` (revision equality) instead, which
  read false after every such bump.
- **Status** (closed): `pinned`, `rig_id_unknown`, `not_installed`,
  `unreadable`, `invalid`, `rig_id_mismatch`, `events_missing`,
  `sidecar_mismatch` (meanings in the schema). Anything but `pinned` logs a
  warning; no status blocks a start.

## Spatial Calibration Extension

This section documents the `recording_snapshot.json` surface for per-recording
spatial calibration outputs consumed by Citrus and other downstream tools. The
first implemented slice loads Orange spatial layout artifacts saved under a
session-scoped artifact root,
`calibrations/sessions/<session_id>/artifacts/`, and writes the
single-circle-compatible `dish_mask` plus `arena_layout` runtime subset
described below. Arena-layout artifacts are still addressed by an artifact
directory such as
`calibrations/sessions/<session_id>/artifacts/<artifact_id>/`. Generic
calibration image sets are normally camera/arena aggregates such as
`artifacts/Cam2010093_arena_1/`, and top-rim observations may live beneath
that aggregate in `top_rim_observations/<artifact_id>/`.

For newly started recordings, `recording_snapshot.json` remains the mutable
session document and carries an `immutable_recording_start_snapshot` reference
to `recording_snapshot_start.json`. Orange creates that second file exactly
once after recording-start geometry and runtime selections are frozen but
before camera acquisition can record a frame. Its bytes are an exact copy of
the mutable snapshot at that boundary, are written read-only, and are never
patched by monitoring or finalization. The reference contains:

```json
{
  "schema_id": "orange.recording.immutable_start_snapshot_reference",
  "schema_version": 1,
  "role": "immutable_recording_start_snapshot",
  "relative_path": "recording_snapshot_start.json",
  "sha256": "sha256:<exact-file-bytes>",
  "byte_size": 12345,
  "source_relative_path": "recording_snapshot.json",
  "immutability_policy": "create_once_exact_bytes_v1"
}
```

Repeated sealing verifies the existing bytes, digest reference, recording ID,
and read-only permissions. It never replaces the artifact. Missing, writable,
or contradictory evidence fails recording activation closed. Future
Orange/Citrus binding requests use the immutable file's path and digest rather
than binding to the later mutable `recording_snapshot.json` bytes.

Before that seal, Orange independently resolves each participating camera's
active physical dish-registration pointer from
`$HOME/orange_data/calibrations/active/physical_dish_registration/` (or the
base selected by `ORANGE_CALIBRATION_BASE_DIR`). It revalidates the exact
schema-v2 observation, completion manifest, required source/review files,
compact mask exports, camera serial, native raster, pixel format, operator
acceptance, and circle semantics. The result is embedded as
`physical_registration` on the camera edge and as
`physical_registration_geometry` at contract scope. Citrus projection state
remains a separate `projection_registration` member and is `not_applicable`
when no canvas participates.

The selected pointer, observation, manifest, image-set JSON, spatial mask
export, and Palette mask export are copied byte-for-byte beneath
`recording_geometry_assets/cameras/Cam<serial>/physical_registration/`; their
recording-time SHA-256 values are recorded in the bundle manifest. A missing
selection is explicitly non-blocking for ordinary full-frame recording. When
the configured live YOLO spatial-mask mode is not `off`, however, a missing
selection is classified `missing_required`, an invalid exact selection is
classified `invalid_selected`, and incomplete recording-local evidence rejects
arm. Orange never falls back from an invalid selected pointer to a nearby
artifact or to a Citrus mask.

After sealing the start snapshot, Orange materializes one read-only
`recording_observation_bindings/requests/obsctx_<sha256>.json` request for each
recording-bound source-camera-to-arena edge. The sealed
`source_camera_streams` inventory is authoritative for edge participation;
full-frame and crop videos are media products of that source rather than new
observation identities. The create-once
`recording_observation_bindings/request_collection.json` inventories the exact
observation identity, request ID/contract digest, relative path, file SHA-256,
and byte size for every request. Mutable `recording_snapshot.json` stores only
the collection reference and an explicit `materialized` or `unavailable`
status. Absence of a selected compatible Citrus canvas does not fabricate a
request and does not block an optional Orange recording; contradictory or
tampered recording-bound evidence fails activation closed.

Orange then performs one bounded, atomic pre-arm transaction for the complete
request collection. Its policy follows the recording intent (2026-11-02):
`stimulus_experiment` is `required`, which rejects arm unless Citrus accepts
every selected edge; `recording_only` is `not_applicable`, which skips all
Citrus communication. A session with no declared intent is refused. There is
no `optional` mode and no environment override. The socket defaults to the
normal Citrus local-control socket and can be overridden with
`ORANGE_CITRUS_OBSERVATION_BINDING_SOCKET`; the bounded timeout defaults to
1500 ms and can be changed with
`ORANGE_CITRUS_OBSERVATION_BINDING_TIMEOUT_MS`.

Exact acceptance/rejection envelopes are stored read-only under
`recording_observation_bindings/acceptances/`. The create-once
`recording_observation_bindings/pre_arm_decision.json` (bound modes) or `recording_observation_pre_arm_decision.json` at the recording root (binding mode `not_applicable`, which `recording_intent = recording_only` forces; keeps `recording_observation_bindings/` absent for Citrus transfer-v2) records the binding
mode, lifecycle (`accepted_pending_finalization`, `unbound`, or
`not_applicable`), arm decision, request collection, and acceptance references.
The mutable recording snapshot contains only digest-bound references to these
artifacts. A Citrus H5 for an accepted edge embeds the exact request and
acceptance under `/recording_observation_binding` and obtains the frozen Orange
snapshot/geometry from that request rather than rereading the mutable latest
pointer. Final `bound` status requires the post-close H5 receipt and Orange
final-manifest verification.

After Citrus closes every accepted H5, it returns a sealed receipt containing
the exact H5 recording-relative path, byte size, SHA-256, terminal session
status, protocol semantic digest or explicit unsupported digest, and runtime
geometry digest. Orange independently verifies the H5 bytes and reciprocal
chain, then writes create-once artifacts under
`recording_observation_bindings/receipts/` plus
`recording_observation_bindings/finalized_collection.json`. The finalized
`recording_session.json` copies that collection under
`recording_observation_bindings` and exposes its edge rows as
`observation_contexts`. If the ordinary recording manifest is written before
the receipts arrive, Orange atomically refreshes only this projection after
receipt acceptance. Missing or invalid finalization evidence is represented
as explicit `unbound`, never inferred as `bound`.

GUI recording hook:

```bash
ORANGE_SPATIAL_CALIBRATION_ARTIFACT_2010095=/home/jeremy/orange_data/calibrations/sessions/<session_id>/artifacts/<artifact_id>
ORANGE_SPATIAL_CALIBRATION_ARTIFACT_2010096=/home/jeremy/orange_data/calibrations/sessions/<session_id>/artifacts/<artifact_id>
./scripts/run_gui_aq_off_validation.sh
```

The artifact directory must contain `measurement.json`,
`arena_layout_runtime.json`, and `dish_mask_runtime.json` as written by the
Spatial Layout Registration UI. `measurement.json` supplies the canonical
`arena_layout` calibration ref. The current saved artifact does not yet include
a standalone canonical `dish_mask` artifact file, so Orange records a stable
runtime-derived `dish_mask` ref whose artifact id is
`<arena_artifact_id>.dish_mask_runtime`.

Recommended top-level placement:

```json
{
  "calibrations": {
    "02010093": {
      "dish_mask": { "...": "resolved per-recording dish geometry" },
      "arena_layout": { "...": "canonical ref plus resolved per-recording overlays" }
    }
  }
}
```

Recommended rules:

- key by camera serial string, matching `cameras`, `encoders`, and `models`
- keep canonical identity in artifact refs, not only in runtime geometry
- keep resolved runtime overlay geometry in `camera_native_pixels`
- allow `dish_mask` without `arena_layout`
- treat `layout_id` + `zone_id` as authoritative identity when `arena_layout` is
  present

Immediate single-circle Citrus-fed slice:

- Citrus remains the canonical owner of the selected experimental-area template
- Orange imports the selected Citrus config for the selected camera serial
- Orange should emit the observed circular fit as `dish_mask.runtime`
- Orange may also emit a trivial one-zone `arena_layout.runtime` with
  `zone_id = "z0"` so downstream Citrus/H5 consumers can already use the
  general runtime contract shape
- if a Citrus homography seed was accepted, `registration.source` should be
  `imported`

Suggested shape:

```json
{
  "calibrations": {
    "02010093": {
      "dish_mask": {
        "calibration_ref": {
          "artifact_id": "dishmask_...",
          "artifact_schema_id": "orange.calibration.dish_mask",
          "artifact_schema_version": 1,
          "fingerprint": "fnv1a64:..."
        },
        "runtime": {
          "schema_version": 1,
          "enabled": true,
          "geometry": {
            "coordinate_space": "camera_native_pixels",
            "outer_geometry": {
              "type": "circle",
              "cx": 2254.0,
              "cy": 2256.0,
              "r": 2060.0
            },
            "valid_geometry": {
              "type": "circle",
              "cx": 2254.0,
              "cy": 2256.0,
              "r": 1920.0
            },
            "edge_margin_px": 140.0
          },
          "source": "manual"
        }
      },
      "arena_layout": {
        "calibration_ref": {
          "artifact_id": "arenalayout_...",
          "artifact_schema_id": "orange.calibration.arena_layout",
          "artifact_schema_version": 1,
          "fingerprint": "fnv1a64:..."
        },
        "runtime": {
          "schema_version": 1,
          "enabled": true,
          "layout_id": "bank4_circle_v1",
          "coordinate_space": "camera_native_pixels",
          "registration": {
            "type": "similarity",
            "layout_coordinate_space": "layout_mm",
            "source": "manual_fit",
            "layout_to_camera_matrix": [
              52.0, 0.0, 100.0,
              0.0, 52.0, 120.0,
              0.0, 0.0, 1.0
            ],
            "camera_to_layout_matrix": [
              0.0192307692, 0.0, -1.9230769231,
              0.0, 0.0192307692, -2.3076923077,
              0.0, 0.0, 1.0
            ],
            "fit_point_count": 8,
            "residual_px": 1.8
          },
          "visible_zone_ids": ["z0", "z1", "z2", "z3"],
          "zones": [
            {
              "zone_id": "z0",
              "zone_index": 0,
              "visibility_status": "full",
              "geometry": {
                "type": "circle",
                "cx": 1120.0,
                "cy": 1120.0,
                "r": 420.0
              }
            },
            {
              "zone_id": "z1",
              "zone_index": 1,
              "visibility_status": "full",
              "geometry": {
                "type": "circle",
                "cx": 3392.0,
                "cy": 1120.0,
                "r": 420.0
              }
            }
          ]
        }
      }
    }
  }
}
```

Notes:

- `dish_mask` and `arena_layout` runtime payloads are convenience outputs for
  this recording; the corresponding `calibration_ref` objects identify the
  canonical calibration artifacts.
- `registration.layout_to_camera_matrix` maps canonical layout coordinates into
  camera pixels. If `camera_to_layout_matrix` is emitted, it should be the
  inverse convenience transform for mapping detections back into canonical
  layout space.
- Consumers may draw or log `runtime.zones[*].geometry` directly, but should use
  `layout_id` + `zone_id` as the stable identity.
- For the immediate single-circle Citrus-fed path, `layout_id` may be
  synthesized from the imported Citrus canvas/config pair, and `zone_id` should
  remain the trivial stable identity `z0`.
- The current schema does not yet define an explicit `citrus_template_ref`. If
  downstream Citrus/H5 consumers need exact config/homography provenance in the
  snapshot, add that field before freezing the contract.
- For the broader design rationale and canonical artifact contract, see
  `docs/spatial_layout_contract.md`.
- For field-by-field spatial payload definitions, see
  `docs/spatial_layout_schema.md`.

Suggested single-circle Citrus-fed example:

```json
{
  "calibrations": {
    "2010093": {
      "dish_mask": {
        "calibration_ref": {
          "artifact_id": "dishmask_...",
          "artifact_schema_id": "orange.calibration.dish_mask",
          "artifact_schema_version": 1,
          "fingerprint": "fnv1a64:..."
        },
        "runtime": {
          "schema_version": 1,
          "enabled": true,
          "source": "imported",
          "geometry": {
            "coordinate_space": "camera_native_pixels",
            "outer_geometry": {
              "type": "circle",
              "cx": 1128.0,
              "cy": 1125.0,
              "r": 1004.0
            },
            "valid_geometry": {
              "type": "circle",
              "cx": 1128.0,
              "cy": 1125.0,
              "r": 992.0
            },
            "edge_margin_px": 12.0
          }
        }
      },
      "arena_layout": {
        "calibration_ref": {
          "artifact_id": "arenalayout_...",
          "artifact_schema_id": "orange.calibration.arena_layout",
          "artifact_schema_version": 1,
          "fingerprint": "fnv1a64:..."
        },
        "runtime": {
          "schema_version": 1,
          "enabled": true,
          "layout_id": "citrus_casper_arena_1",
          "coordinate_space": "camera_native_pixels",
          "registration": {
            "type": "similarity",
            "layout_coordinate_space": "layout_units",
            "source": "imported",
            "fit_point_count": 96,
            "residual_px": 2.1,
            "layout_to_camera_matrix": [
              0.893, 0.0, 121.4,
              0.0, 0.893, 118.2,
              0.0, 0.0, 1.0
            ]
          },
          "visible_zone_ids": ["z0"],
          "zones": [
            {
              "zone_id": "z0",
              "zone_index": 0,
              "visibility_status": "full",
              "geometry": {
                "type": "circle",
                "cx": 1128.0,
                "cy": 1125.0,
                "r": 1004.0
              }
            }
          ]
        }
      }
    }
  }
}
```

## PTP Sync Summary schema

Current emitted `ptp_sync_summary.json` shape:

```json
{
  "schema_version": 1,
  "recording_id": "YYYY_MM_DD_HH_MM_SS",
  "recording_folder": "/abs/path/to/recording",
  "created_at_utc": "YYYY-MM-DDTHH:MM:SSZ",
  "updated_at_utc": "YYYY-MM-DDTHH:MM:SSZ",
  "sync": { "...": "same session-level sync snapshot shape as recording_snapshot.json" },
  "host_ptp_management_evidence": {
    "schema_id": "orange.host_ptp.management_evidence",
    "schema_version": 1,
    "available": true,
    "capture_method": "linuxptp_pmc_management_socket",
    "captured_at_utc": "YYYY-MM-DDTHH:MM:SSZ",
    "raw_sha256": "sha256:...",
    "time_properties": {
      "currentUtcOffset": 37,
      "currentUtcOffsetValid": false,
      "ptpTimescale": true,
      "timeTraceable": false
    },
    "parent": {"grandmasterIdentity": "a088c2.fffe.69119e"},
    "default": {"twoStepFlag": true, "domainNumber": 0},
    "classification": {
      "ptp_timescale_advertised": true,
      "utc_offset_authoritative": false,
      "result": "ptp_timescale_utc_offset_unvalidated"
    }
  },
  "cameras": {
    "02010093": {
      "camera_serial": "02010093",
      "camera_id": 0,
      "gpu_id": 1,
      "sync_camera_enabled": true,
      "finalized": true,
      "updated_at_utc": "YYYY-MM-DDTHH:MM:SSZ",
      "frame_count": 12345,
      "frame_count_semantics": "legacy_alias_for_acquisition_frames_received_total",
      "acquisition_frames_received_total": 12345,
      "sync_observed_frames_total": 12345,
      "sync_observed_frame_count_source": "successful_EVT_CameraGetFrame",
      "recording_frames_assigned_total": 12000,
      "last_recording_frame_id": 12000,
      "recording_ingress_submitted_frames": 12000,
      "encoded_frames_total": null,
      "encoded_frame_count_source": "not_available_in_ptp_sync_summary",
      "encoded_frame_count_authoritative_artifacts": {
        "metadata_csv": "Cam02010093_meta.csv",
        "keyframe_json": "Cam02010093_keyframe.json",
        "recording_session_json": "recording_session.json"
      },
      "frames_received": 12345,
      "dropped_frames": 0,
      "last_frame_timestamp_ns": 1234567890,
      "last_latched_ptp_time_ns": 1234567999,
      "ptp_offset_ns": {"samples": 20, "min": 500, "max": 900, "last": 700, "mean": 710.5},
      "latch_minus_frame_ns": {"samples": 20, "min": 9000000, "max": 9300000, "last": 9123456, "mean": 9160000.0},
      "frame_delta_ns": {"samples": 20, "min": 16666650, "max": 16666680, "last": 16666665, "mean": 16666665.2},
      "latch_delta_ns": {"samples": 20, "min": 16500000, "max": 16800000, "last": 16670000, "mean": 16666670.1},
      "recording_camera_minus_realtime_ns": {"samples": 12000, "min": 36980000000, "max": 36995000000, "last": 36990000000, "mean": 36990000000.0},
      "recording_timestamp_pair_source": {
        "camera": "Emergent::CEmergentFrame.timestamp",
        "host": "clock_gettime(CLOCK_REALTIME)",
        "population": "frames_with_recording_frame_id"
      },
      "ptp_mode_readback": {"samples": 20, "first": "TwoStep", "last": "TwoStep", "changes": 0},
      "ptp_status_readback": {"samples": 20, "first": "Slave", "last": "Slave", "changes": 0},
      "ptp_readback_observations": [
        {
          "sampled_at_utc": "YYYY-MM-DDTHH:MM:SSZ",
          "first_sampled_at_utc": "YYYY-MM-DDTHH:MM:SSZ",
          "last_sampled_at_utc": "YYYY-MM-DDTHH:MM:SSZ",
          "local_frame_id": 100,
          "recording_frame_id": 50,
          "first_local_frame_id": 100,
          "last_local_frame_id": 500,
          "first_recording_frame_id": 50,
          "last_recording_frame_id": 450,
          "samples": 5,
          "ptp_mode": "TwoStep",
          "ptp_status": "Slave"
        }
      ],
      "delta_samples": 12344,
      "avg_frame_delta_ns_running": 16666665,
      "avg_latch_delta_ns_running": 16666670
    }
  }
}
```

Notes:
- Per-camera stat blocks are updated at low rate from the live acquisition loop.
- `finalized=true` indicates the last update written for that camera during the
  active recording folder lifetime.
- `frame_count` is a legacy alias for
  `acquisition_frames_received_total`. It is the count of successful
  `EVT_CameraGetFrame` returns observed by the acquisition loop for that camera
  stream, not an encoded-video frame count.
- `sync_observed_frames_total` is the same acquisition-frame population when
  camera sync/PTP is enabled. It can include frames outside the recording-local
  encoded video interval, such as stream pre-roll before recording is toggled on
  or frames observed while recording is stopping/finalizing.
- `recording_frames_assigned_total` / `last_recording_frame_id` are the
  recording-local IDs assigned while `record_video` is active. They are closer
  to the recording interval but still are not the authoritative encoded count.
- `encoded_frames_total` is intentionally `null` in this sidecar. Use
  `recording_session.json` camera artifacts, `Cam*_meta.csv` row count, or
  `Cam*_keyframe.json.total_frames` for encoded/video ingest counts.
- The summary is intended for session-level diagnostics and cross-camera timing
  comparisons, not for reconstructing exact per-frame order.
- `recording_camera_minus_realtime_ns` summarizes the exact paired timestamp
  fields carried by frames assigned a recording-local ID. It makes the
  camera/host epoch relationship machine-checkable without changing the
  per-frame CSV contract.
- PTP mode/status readbacks are sampled at recording-folder activation and at
  the existing low-rate diagnostics cadence. They are not polled for every
  frame. Consecutive samples with the same mode/status are compacted into one
  observation with first/last frame bounds; the array grows only when the
  observed state changes.
- `scripts/ptp_stack.sh start` and `status` capture the three LinuxPTP
  management datasets into `/tmp/ptp-stack/management_evidence.txt`. Orange
  snapshots the parsed fields, raw response, and SHA-256 into each recording's
  PTP summary. If the file or any dataset is unavailable, recording continues
  and the evidence block says so explicitly.
- `status` uses non-interactive sudo so an unattended evidence refresh cannot
  block waiting for a password. Run `sudo -v` first when an operator refresh is
  needed. A failed refresh does not replace the last valid evidence file.
- `ptpTimescale=true` does not by itself establish a valid UTC relationship.
  `currentUtcOffsetValid=false` or `timeTraceable=false` is preserved rather
  than promoted to authoritative TAI/UTC evidence. For example, a host acting
  as its own clock-class-248 grandmaster may advertise offset `37` while also
  declaring that offset invalid.

## Headless Experiment Run Metrics

Current headless experiment outputs (`runs.json` / `runs.csv`) also export
main-video artifact metrics derived from `Cam<serial>.mp4`:

- `importance_map_mode`
- `importance_map_roi_size_px`
- `importance_map_enabled`
- `importance_map_active_mode`
- `importance_map_block_size`
- `importance_map_grid_width`
- `importance_map_grid_height`
- `video_present`
- `video_path`
- `video_file_size_bytes`
- `video_duration_s`
- `video_achieved_bitrate_bps`
- `video_content_checked`
- `video_content_valid`
- `video_content_status`
- `video_first_frame_luma_mean`
- `video_first_frame_luma_stddev`
- `video_first_frame_black_fraction`
- `video_first_frame_decoded_bytes`

Notes:

- `importance_map_mode` is the requested headless mode; `static_roi` is the
  current plumbing-validation mode that emits a synthetic centered square
  delta-QP map.
- `importance_map_roi_size_px` is the requested square ROI size in pixels for
  `static_roi`; the current default is `512`.
- `importance_map_active_mode` reflects what the encoder snapshot actually used
  after initialization and should match the requested mode on a successful run.
- `video_duration_s` reflects the actual container duration, not the scored
  post-warmup window.
- In current headless runs, recorded file duration includes warmup because
  recording starts immediately and warmup is applied only during evaluation.
- `video_achieved_bitrate_bps` reflects the written MP4 output and may differ
  from requested bitrate overrides or resolved NVENC target bitrate settings.
- `video_content_*` fields summarize the first decoded full-frame video frame.
  They are intended to catch invalid black/blank output that can otherwise pass
  throughput counters.

## Finalized Timestamp Clock Contract

The shared recording-session writer adds a top-level
`timestamp_clock_contract` object to `recording_session.json`. Orange does not
write Zarr; this record is intended to give downstream converters such as
Palette a stable, machine-readable interpretation of the unchanged timestamp
CSV columns.

The contract uses schema `orange.recording.timestamp_clocks` version `1` and
contains:

- `timestamp_fields`: maps `timestamp` to per-camera clock IDs and
  `timestamp_sys` to `host_realtime`.
- `clocks.host_realtime`: declares nanoseconds, POSIX epoch/time semantics,
  `CLOCK_REALTIME`, the host clock domain, and producer-declared authority.
- `clocks.camera_<serial>`: records the camera SDK source and either an inferred
  `ieee1588_tai` interpretation or the fail-safe `device_defined` /
  epoch-unspecified interpretation.
- `camera_assignments`: maps each camera's two CSV timestamp fields to their
  clock IDs.
- `clock_state_intervals`: binds the frozen classification to recording-frame
  ranges.
- `evidence.ptp_sync_summary`: records availability and a SHA-256 fingerprint
  of the PTP summary used by the classifier.

Each camera clock embeds the PTP evidence snapshot and the complete versioned
classification result, including individual checks and thresholds. Rule v2
uses a valid LinuxPTP `currentUtcOffset` when the management dataset declares
both `ptpTimescale=true` and `currentUtcOffsetValid=true`. It still requires
bounded camera PTP/latch evidence, stable camera PTP readbacks, and matching
recording-frame camera-minus-host statistics. When direct management evidence
is absent, v2 retains the prior 37-second evidence-inference fallback. When the
PTP timescale is advertised but the UTC offset is invalid, the result is
`ieee1588_ptp_timescale_untraceable`, with `timescale=PTP`; it is not promoted
to authoritative TAI. Missing or insufficient evidence produces
`device_defined`, `origin=null`, and an unspecified epoch.

Once a valid version-1 clock contract has `status = "finalized"`, later shared
manifest updates preserve it verbatim. For example, copying a local-control
event log into `recording_session.json` does not silently reclassify clocks or
change the PTP-summary fingerprint.

## Finalized Frame Identity Contract

The shared session writer also adds `frame_identity_contract` using schema
`orange.recording.frame_identity` version `1`. The canonical field is
`recording_frame_id`, scoped to one recording session and camera stream.
`frame_id` remains a legacy CSV alias and must equal the canonical value.

For external full-frame recording, Orange passes `recording_frame_id` to NVENC
as `inputTimeStamp`. The authoritative output coordinator accepts an encoded
packet only after NVENC returns the same ID through `outputTimeStamp`. Metadata
is written when that identity-bound GOP is complete, including packets returned
during delayed output and final encoder flush. The recorder summary contains
`orange.external_recorder.frame_identity_proof` with submitted, returned,
mismatched, outstanding, packet, metadata-row, and encoded-frame counts.

Newly materialized external-recorder contracts set
`require_frame_identity_proof=true`. Finalization and the external-session
verifier require all submitted identities to be returned exactly once, no
unknown or duplicate identities, zero outstanding identities, and equality of
metadata rows, packets, and encoded frames. A configured frame-rate cap may
produce gaps because the continuity policy is `encoded_subset`; every encoded
frame must still have exactly one row. Historical contracts without the new
requirement remain inspectable and are labeled `legacy_unproven` rather than
silently acquiring evidence they never recorded.

Once the session-level frame identity contract reaches `status=finalized`,
later manifest rewrites preserve its per-camera recorder-summary checksum and
proof verbatim.

The narrower dense acquisition authority used by the future Citrus/Palette
schema-v5 finalizer is documented in
[`palette_stimulus_v5_producer_compliance.md`](palette_stimulus_v5_producer_compliance.md).
Orange resolves that authority only from the finalized, digest-sealed mapping;
camera-frame identifiers are never reinterpreted as acquisition indices.

## Headless Recording Session Manifest

Headless experiment specs that use `fixed.recording_control` write:

```text
<recording_folder>/recording_session.json
```

Current schema:

```json
{
  "schema_id": "orange.recording_session",
  "schema_version": 1,
  "producer": "orange_headless",
  "mode": "single_clip",
  "status": "completed",
  "recording_folder": "/abs/path/to/run",
  "cameras": ["2010096"],
  "camera_artifacts": {
    "2010096": {
      "video": "Cam2010096.mp4",
      "metadata": "Cam2010096_meta.csv",
      "keyframes": "Cam2010096_keyframe.json",
      "frame_count": 600,
      "first_recording_frame_id": 1,
      "last_recording_frame_id": 600,
      "recording_frame_id_gaps": 0,
      "packet_count": 600,
      "packet_count_source": "ffprobe_nb_read_packets"
    }
  },
  "recording_outputs": {
    "2010096": {
      "full": {
        "schema_version": 1,
        "camera_serial": "2010096",
        "output_kind": "full",
        "role": "ingest_authoritative",
        "backend": "in_process",
        "status": "completed",
        "video": "Cam2010096.mp4",
        "metadata": "Cam2010096_meta.csv",
        "keyframes": "Cam2010096_keyframe.json",
        "container": "mp4",
        "coordinate_space": "full_frame_pixels",
        "frame_count": 600,
        "packet_count": 600,
        "packet_count_source": "ffprobe_nb_read_packets"
      }
    }
  },
  "stream": {
    "requested_duration_seconds": 20,
    "actual_elapsed_s": 20.1
  },
  "recording_control": {
    "record_for_seconds": 6,
    "clip_seconds": 0
  },
  "recording": {
    "started": true,
    "stop_reason": "record_for_seconds_elapsed",
    "control": {
      "source": "orange_gui_local_control",
      "method": "stop_recording",
      "request_id": "run-42:orange:stop_recording",
      "operation_id": "run-42"
    },
    "drain_completed": true,
    "actual_recording_duration_s": 6.0,
    "drain_duration_s": 0.1
  },
  "clips": [
    {
      "clip_index": 0,
      "clip_id": "clip_0000",
      "requested_duration_s": 6,
      "actual_duration_s": 6.0,
      "timed_stop_hit": true,
      "drain_completed": true,
      "artifacts": {
        "videos": {
          "2010096": "Cam2010096.mp4"
        },
        "metadata": {
          "2010096": "Cam2010096_meta.csv"
        },
        "keyframes": {
          "2010096": "Cam2010096_keyframe.json"
        }
      },
      "recording_outputs": {
        "2010096": {
          "full": {
            "...": "same descriptor shape as session-level recording_outputs"
          }
        }
      }
    }
  ]
}
```

Notes:

- The broader session/clip contract is documented in
  `docs/recording_session_manifest_contract.md`.
- The manifest is built by the shared `src/session/recording_session.*` helper
  so headless, GUI/session, and future external-recorder paths can converge on
  one `orange.recording_session` contract.
- GUI in-process recordings now use the shared helper too. After the recording
  drain completes, the GUI writes `recording_session.json` with
  `producer = "orange_gui"` and updates `recording_snapshot.json` with
  `session.recording_mode = "single_clip"` plus
  `session.recording_session_manifest_path`.
- GUI external IPC recordings use the same `single_clip` manifest shape with
  `producer = "orange_gui_external_ipc"` and
  `recording_backend.mode = "external_ipc"`. In that layout,
  `camera_artifacts.<serial>.video` points at
  `external_recorder/Cam<serial>_external.mp4`, and
  `camera_artifacts.<serial>.metadata` points at
  `external_recorder/Cam<serial>_external_meta.csv`. That CSV is the
  authoritative one-row-per-encoded-frame clock join and includes
  `recording_frame_id`, `timestamp`, and `timestamp_sys`. Finalization requires
  its row count to equal `frames_encoded`, requires continuous recording frame
  IDs, and rejects zero values for either timestamp clock. The external
  summary JSON remains recorder telemetry and records the same path/counts; it
  is not the frame-clock table.
- If the supervised GUI full-frame external recorder contract requests
  `clip_seconds > 0`, GUI finalization writes an
  `orange_gui_external_ipc` `rolling_clips` manifest instead of the single-clip
  shape. Those clips are the only production video writes: no flat merged MP4
  or shard MP4 is written unless diagnostic shard preservation was explicitly
  requested. The GUI mirrors external `rolling_output.clips[]` into per-clip
  `clip_manifest.json`, `recording_clip_index.json/csv`, and
  `recording_snapshot.json` session pointers. The external recorder summaries
  remain the per-stream truth for encoded clip counts and packet counts.
- GUI external crop recordings add `recording_backend.crop_recording` and keep
  the crop output under `recording_outputs[serial].crop`. The crop backend
  block includes per-camera maps for recorder `stream_config`,
  `frames_received`, `frames_encoded`, `encode_dropped`,
  `external_frames_dropped`, `encode_queue_depth`, `encode_queue_high_water`,
  and `enqueue_age_p95_ms`, copied from the supervised external crop recorder
  plan and summaries. In `stream_config`, `camera_serial` is the real source
  camera serial, `stream_id` and `env_key` are crop-suffixed, `stream_kind` is
  `crop`, and `output_kind` is `crop`. `analytics_gpu_id` is the
  source/crop-production GPU and `recorder_gpu_id` is the external process
  encode GPU; they can differ when crop recorder GPU placement is intentionally
  overridden for NVENC load-routing diagnostics.
- Newly written crop output descriptors use descriptor `schema_version = 2`,
  `role = "runtime_derived_acquisition_input"`,
  `video_pixel_coordinate_space = "crop_frame_pixels"`, and
  `source_geometry_coordinate_space = "full_frame_pixels"`. The retained
  `coordinate_space = "full_frame_pixels"` value is a deprecated alias for
  source/placement geometry only. Historical schema-v1 descriptors with
  `role = "sidecar"` remain readable.
- GUI external crop recorder contracts now declare `require_status = true` and
  `require_status_runtime = true`, matching the full-frame supervised external
  recorder health contract. Strict GUI validation checks the crop recorder
  status sidecar, parsed supervisor runtime status, and summary count agreement.
- GUI external crop recorder artifacts also declare their current rollover
  state explicitly. With `clip_seconds = 0`, crop outputs remain single-clip
  sidecars with `rollover.status = "not_requested"`. When GUI external
  full-frame rolling is active, crop external IPC receives the same
  `recording_control`, declares
  `rollover.implementation =
  "external_recorder_gop_boundary_writer_rotation"`, keeps crop GOP size `1`,
  and uses a terminal-tail coalesce window matched to the full-frame GOP so
  crop clips do not create orphan final-tail clips. GUI finalization splits the
  root Orange-written
  `Cam*_crop_meta.csv` and `Cam*_crop_perf.csv` into per-clip crop sidecars by
  continuous `recording_frame_id` ranges, rewriting `crop_video_frame_index` so
  each clip-local crop metadata CSV starts at `0` while preserving the appended
  session-global `session_crop_video_frame_index` column verbatim when
  present, and records those paths under
  `recording_backend.crop_recording.rolling_clips` and each rolling clip's crop
  `recording_outputs` entry. The splitter rejects clip ranges with internal
  gaps (consecutive ranges must satisfy `next.first_recording_frame_id ==
  previous.last_recording_frame_id + 1`) and fails the crop metadata split
  when any root metadata row falls outside every clip range, naming the orphan
  row count and the first orphaned `recording_frame_id`. Crop perf rows
  outside every clip range are counted and logged loudly but are not fatal,
  because perf rows are also written for frames dropped before external
  submission and those frames never reach any clip. The top-level
  `recording_outputs[serial].crop` descriptor is also finalized as an
  external-IPC session aggregate for the merged crop MP4 and root crop CSVs,
  with `details.scope = "session_aggregate"` and the recorder `stream_id`,
  `stream_kind`, `output_kind`, real `camera_serial`, `env_key`, socket, GPU
  placement, queue depth, summary, and status paths. Offline GUI validation now
  checks the per-clip crop sidecars and encoded crop videos; live GUI soak
  coverage is still pending.
- GUI recordings also update `recording_snapshot.json`
  `session.gui_display_frame_rate` after finalization. This is GUI display
  telemetry from ImGui delta time, split into `overall`,
  `crop_preview_visible`, and `crop_preview_hidden` buckets with
  `sample_count`, `min_fps`, `p05_fps`, `p50_fps`, `p95_fps`, `max_fps`, and
  `mean_fps`. It is intended to prove whether crop preview windows affected UI
  refresh during a recording; it is not camera acquisition FPS. Newer snapshots
  also include `session.gui_display_frame_rate.timings` for frame-total,
  texture-upload, camera/crop-window draw, speed-graph draw, and render/present
  timing buckets. `scripts/validate_gui_ptp_recording.py --json-out` and
  `scripts/summarize_gui_validation.py --json` derive a dominant-p95 GUI timing
  diagnosis from those buckets; that diagnosis is script output, not a persisted
  snapshot field. Runs after the ImGui GLFW size-cache shim also include
  `session.gui_display_frame_rate.imgui_glfw_size_cache` with recording-scoped
  cache-hit, fallback, and null-window counters for the backend display-size
  path.
- Current GUI recordings also write recording-root `gui_timing_windows.csv`.
  `session.gui_display_frame_rate.timing_windows` binds that chronological
  schema-1 sidecar by path, byte size, and SHA-256 and records offered,
  written, and dropped window/sample counts plus bounded-queue high-water.
  Rows are exact per-second aggregates rather than per-frame telemetry: this
  preserves when UI degradation occurred while keeping GUI memory fixed and
  all disk I/O on a background writer. Whole-recording exact count/mean/min/max
  and bounded-reservoir percentiles remain in the adjacent aggregate buckets.
- `clip_seconds = 0` means no rollover and keeps the current flat folder
  layout.
- `clip_seconds > 0` is implemented for headless experimental specs as
  seamless GOP-boundary rolling clips. Each clip writes a
  `clip_manifest.json` plus per-camera MP4/metadata/keyframe files under
  `clips/clip_000000`, `clips/clip_000001`, etc.
- The next clip writer is preopened and the active writer switches at a GOP
  first-frame boundary. Each new clip starts with an IDR/SPS/PPS picture and
  keyframe frame `0`.
- Rolling clip metadata keeps `frame_id` session-continuous across clips, while
  each MP4 uses a clip-local timeline starting at zero.
- Rolling sessions also write `recording_clip_index.json` and
  `recording_clip_index.csv` in the parent recording folder. These are
  session-level `(clip, camera)` indexes with status, rollover reason, frame
  range/count, artifact paths, and `clip_manifest.json` pointers, so consumers
  do not need to walk every clip directory.
- Native in-process rolling indexes include real packet counts measured after
  finalization with ffprobe (`ffprobe_nb_read_packets`). Supervised external
  IPC rolling indexes use recorder summary `packets_written`
  (`external_recorder_summary.packets_written`).
- `recording_snapshot.json` records `session.recording_mode =
  "rolling_clips"`, `session.recording_session_manifest_path`, and
  `session.recording_session_index` with absolute paths to the index JSON/CSV.
  The latest-recording pointer also includes `recording_session_manifest_path`.
- For `fixed.recording_control`, the recording-duration clock is anchored to
  the first observed recording frame, not camera-thread launch. This keeps PTP
  gate startup countdown time from shortening the requested video duration.
- GOP-boundary alignment can make individual clip durations vary by up to one
  GOP; consumers should use continuous `frame_id` coverage and total ffprobe
  duration for whole-recording validation.
- The manifest records the control-plane timing of the requested stop/drain.
  Consumers should use each `Cam<serial>.mp4` container duration when they need
  exact encoded media duration.
- Use `scripts/verify_timed_recording.py <experiment_root>` to check the
  current timed-recording contract against `recording_session.json`,
  `recording_clip_index.{json,csv}`, `recording_snapshot.json`, `runs.json`,
  and `ffprobe`.

`encoders` is a dictionary keyed by camera serial number (as a string). Each value
captures resolved runtime encoder parameters for one or more outputs for that
camera.

Preferred multi-output shape (full + crop):

```json
{
  "encoders": {
    "02010093": {
      "schema_version": 2,
      "outputs": {
        "full": { "...": "encoder_info" },
        "crop": { "...": "encoder_info" }
      }
    }
  }
}
```

Output key semantics:

- `full`: full-frame recording encoder.
- `crop`: crop recording encoder (for example configurable square
  detection/pose-driven ROI path).

Compatibility rule:

- During migration, producers may still emit legacy shape:
  - `encoders[serial] = <encoder_info>`
- Consumers should support both shapes:
  - if `encoders[serial].outputs` exists, use that;
  - otherwise treat `encoders[serial]` as the `full` encoder entry.

`pipeline_metrics` is an optional dictionary keyed by camera serial number (as a
string). Each value captures a condensed per-recording summary of the live
pipeline telemetry written by acquisition, plus a link to the corresponding
per-camera periodic CSV artifact.

Current emitted shape:

```json
{
  "pipeline_metrics": {
    "02010093": {
      "schema_version": 1,
      "camera_serial": "02010093",
      "camera_id": 0,
      "gpu_id": 1,
      "gpu": {
        "id": 1,
        "name": "NVIDIA RTX A6000",
        "pci_bus_id": "0000:65:00.0"
      },
      "updated_at_utc": "YYYY-MM-DDTHH:MM:SSZ",
      "artifact_path": "/abs/path/to/recording/Cam02010093_pipeline_perf.csv",
      "period_seconds": 1,
      "samples": 57,
      "finalized": true,
      "last_sample_at_utc": "YYYY-MM-DDTHH:MM:SSZ",
      "last_frame_id": 12345,
      "last_recording_frame_id": 12000,
      "fps": {
        "acquisition": {"samples": 57, "min": 58.9, "max": 60.1, "last": 60.0, "mean": 59.8},
        "preprocess": {"samples": 57, "min": 58.1, "max": 60.0, "last": 59.7, "mean": 59.1},
        "encode": {"samples": 57, "min": 54.3, "max": 60.0, "last": 58.8, "mean": 57.9}
      },
      "queue_depth": {
        "display": {"samples": 57, "min": 0, "max": 2, "last": 0, "mean": 0.3},
        "yolo": {"samples": 57, "min": -1, "max": -1, "last": -1, "mean": -1.0},
        "preprocess": {"samples": 57, "min": 0, "max": 8, "last": 2, "mean": 2.1},
        "encode": {"samples": 57, "min": 0, "max": 4, "last": 1, "mean": 1.2},
        "pending_requeues": {"samples": 57, "min": 0, "max": 3, "last": 0, "mean": 0.1}
      },
      "resource_availability": {
        "acquire_entries": {"samples": 57, "min": 18, "max": 32, "last": 29, "mean": 27.6},
        "acquire_entries_low_watermark": {"samples": 57, "min": 12, "max": 30, "last": 21, "mean": 20.4},
        "acquire_events": {"samples": 57, "min": 20, "max": 64, "last": 59, "mean": 51.0},
        "acquire_events_low_watermark": {"samples": 57, "min": 14, "max": 60, "last": 42, "mean": 39.7},
        "yolo_events": {"samples": 57, "min": 64, "max": 64, "last": 64, "mean": 64.0},
        "yolo_events_low_watermark": {"samples": 57, "min": 64, "max": 64, "last": 64, "mean": 64.0},
        "preprocess_buffers": {"samples": 57, "min": 85, "max": 120, "last": 112, "mean": 108.7},
        "preprocess_events": {"samples": 57, "min": 85, "max": 120, "last": 112, "mean": 108.7}
      },
      "totals": {
        "acquisition_resource_starvations": 0,
        "preprocess_resource_waits": 0,
        "preprocess_frames_dropped": 0,
        "encode_failures": 0,
        "encode_slow_frames": 3,
        "gpu_direct_frames": 0,
        "gpu_ring_copy_frames": 57,
        "gpu_copy_frames": 0
      }
    }
  }
}
```

Notes:
- Stats objects use the same `{samples,min,max,last,mean}` shape already used by
  other summary sidecars.
- `artifact_path` points at the per-camera periodic CSV artifact for that
  recording.
- The summary is finalized when the acquisition worker rotates away from the
  recording folder or shuts down.

`models` is an optional dictionary keyed by camera serial number (as a string).
Each value captures resolved runtime model metadata (for example detect TRT model
and pose TRT model/skeleton) so downstream consumers can reproduce interpretation
of outputs.

Per-output `encoder_info` should include at least:

- current encoder fields (`backend`, `path`, `codec`, `preset`, `tuning`,
  `resolution`, `fps`, GOP/RC fields).
- source/output geometry detail:
  - `source_resolution`
  - `output.mode`
  - `output.resize_enabled`
  - `output.downsample_factor` or `output.requested_output_size`
- RC strategy detail for reproducibility:
  - `rc.strategy` such as `vbr`, `vbr_cq`, `cqp`, or `lossless`
  - optional `rc.target_quality` for VBR+CQ recordings
  - optional `rc.const_qp.{p,b,i}` for CONSTQP/lossless recordings
- output identity (`output` = `full|crop`).
- artifact linkage (for example `video_file`, `metadata_file`, `keyframe_file`
  basenames) so downstream systems can map encoder config to generated files.

## Model Metadata Source of Truth

Recommended source-of-truth split:

- Camera config JSON stores operator intent and defaults (for example model path,
  skeleton id, enable flags, UI defaults).
- Recording snapshot stores resolved runtime values actually used for that run.

Consumer rule:

- Consumers should read detect/pose model details from
  `recording_snapshot.json` first, not directly from static camera config files.

## Detect Model Metadata

`models[serial].detect` captures the resolved detect runtime when the GUI starts
a recording. Current GUI fields include:

- `enabled`
- source provenance (`camera_config_path` and/or UI-driven selection metadata)
- runtime identifiers:
  - `worker`, `backend`, `engine_path`, `model_id`, `gpu_id`

Future fields should add:

  - `engine_sha256`
  - optional class mapping identifiers (for example `classes_path`,
    `classes_sha256`, `label_space`)
  - input/output interpretation fields used by downstream consumers

Validation note:

- The GUI YOLO smoke artifact
  `/home/jeremy/orange_data/exp/unsorted/2026_04_22_15_07_45` confirmed that
  the snapshot records `models[2010096].detect.enabled=true` with worker
  `YoloWorker`, backend `tensorrt`, engine path, model id, and GPU id.
- The same snapshot records `models[2010095].detect.enabled=false` with backend
  `none`, which is useful for consumers distinguishing disabled model state from
  missing metadata.
- The GUI YOLO + crop smoke artifact
  `/home/jeremy/orange_data/exp/unsorted/2026_04_22_21_47_28` confirmed that
  `recording_snapshot.json` captured the runtime camera
  `crop_pipeline.crop_size_px = 328`, matching the persisted camera config and
  the `328x328` crop video dimensions.
- Current GUI crop recordings also write `crop_outputs[serial]` with crop
  enablement, effective geometry, codec/container, selection/blank-frame policy,
  and expected crop artifact file names. Consumers should use this block as the
  legacy crop-output contract and cross-check it against the crop video, crop
  metadata CSV, and crop perf CSV. Newer schema-2 snapshots also mirror the same
  crop output under `recording_outputs[serial].crop` and
  `encoders[serial].outputs.crop`.
- `Cam*_crop_meta.csv` is self-describing by header shape. The original
  geometry columns remain first, and appended fields define crop-video frame
  index, crop state, coordinate space, layout, rectangle semantics, detection
  source, and selection policy. Use `crop_x,crop_y,crop_w,crop_h` as canonical
  crop-window geometry and `detection_x,detection_y,detection_w,detection_h`
  only as the selected live detection used to center the crop.
- The GUI YOLO + crop observability smoke artifact
  `/home/jeremy/orange_data/exp/unsorted/2026_04_22_22_53_43` confirmed
  `crop_outputs[2010096]` matched the emitted crop artifacts, including
  `Cam2010096_crop_keyframe.json` and `Cam2010096_crop_perf.csv`.

Crop output snapshot shape:

```json
{
  "crop_outputs": {
    "02010093": {
      "schema_version": 1,
      "enabled": true,
      "mode": "yolo_centered_square",
      "source": {
        "ui_selected": true,
        "requires_yolo": true,
        "requires_recording": true,
        "camera_config_path": "/abs/path/config/local/02010093.json"
      },
      "runtime": {
        "worker": "CropAndEncodeWorker",
        "source_gpu_id": 5,
        "crop_size_px": 328,
        "preview_max_fps": 15,
        "crop_frame_pool_size": 128,
        "width": 328,
        "height": 328,
        "coordinate_space": "full_frame_pixels",
        "selection_policy": "largest_detection_by_confidence",
        "blank_frame_policy": "encode_black_frame_when_no_detection",
        "codec": "hevc",
        "container": "mp4",
        "tuning": "lossless",
        "frame_rate": 100,
        "files": {
          "video": "Cam02010093_crop.mp4",
          "metadata": "Cam02010093_crop_meta.csv",
          "keyframes": "Cam02010093_crop_keyframe.json",
          "perf": "Cam02010093_crop_perf.csv",
          "sidecar_perf": "Cam02010093_crop_sidecar_perf.csv"
        }
      }
    }
  }
}
```

`runtime.crop_frame_pool_size` records the effective crop-frame pool size used
by the GUI process for that run. It is the default crop producer pool unless
`ORANGE_CROP_FRAME_POOL_SIZE` is set by the launcher or operator; GUI external
crop IPC validation currently auto-sizes this above the external crop encode
queue depth.

Suggested snapshot shape:

```json
{
  "models": {
    "02010093": {
      "detect": {
        "enabled": true,
        "source": {
          "camera_config_path": "/abs/path/config/local/02010093.json",
          "ui_selected": true
        },
        "runtime": {
          "worker": "YoloWorker",
          "backend": "tensorrt",
          "engine_path": "/abs/path/models/fish_jinyao.engine",
          "model_id": "fish_jinyao",
          "gpu_id": 5,
          "engine_sha256": "123abc...",
          "classes_path": "/abs/path/models/fish_classes.txt",
          "classes_sha256": "789xyz...",
          "input": {"width": 640, "height": 640, "format": "rgb8"},
          "output": {
            "bbox_layout": "x,y,w,h",
            "score_field": "prob",
            "class_count": 1
          }
        }
      },
      "pose": {
        "enabled": true,
        "source": {
          "camera_config_path": "/abs/path/config/local/02010093.json"
        },
        "runtime": {
          "backend": "tensorrt",
          "engine_path": "/abs/path/models/rat_pose.engine",
          "engine_sha256": "abc123...",
          "skeleton_id": "rat_v1_8pt",
          "skeleton_path": "/abs/path/models/rat_v1_8pt.json",
          "skeleton_sha256": "def456...",
          "input": {"width": 256, "height": 256, "format": "mono8"},
          "output": {"kps_layout": "x,y,s", "max_kps_floats": 32},
          "execution": {
            "inference_path": "cuda_graph",
            "cuda_graph_requested": true,
            "cuda_graph_captured": true
          }
        }
      }
    }
  }
}
```

## Pose Model and Skeleton Metadata

`models[serial].pose` should capture the resolved pose runtime, including
model+skeleton identifiers and output interpretation fields.

## Pose Execution Metadata (CUDA Graph / Enqueue)

For reproducibility, pose runtime metadata should also include the effective
execution mode used during that recording run.

Recommended fields under `models[serial].pose.runtime.execution`:

- `inference_path`: `cuda_graph` or `enqueue`.
- `cuda_graph_requested`: whether graph mode was requested by runtime config.
- `cuda_graph_captured`: whether graph capture succeeded for this worker/model.
- `fallback_reason` (optional): one-line reason when requested graph mode falls
  back to enqueue path.

Notes:

- If runtime overrides are applied, snapshot must record the override result.
- If detect is disabled for a camera, either omit `models[serial].detect` or set
  `"enabled": false`.
- If pose is disabled for a camera, either omit `models[serial].pose` or set
  `"enabled": false`.
- If pose graph capture is disabled or fails, snapshot should still record
  execution mode (`enqueue`) and fallback reason when available.
- If detect model, pose model, or skeleton changes during a recording,
  append/update with an effective frame range marker.

## Embedded Playback Intent And Container Finalization

Every Orange MP4 now embeds this movie-level QuickTime metadata key:

```text
com.apple.quicktime.full-frame-rate-playback-intent = UInt8(1)
```

The value means that the configured acquisition rate is the intended playback
rate. It applies to full-frame and crop videos, including 120--700 fps modes;
it does not retime frames or change their timestamps. FFmpeg 4.x initially
writes arbitrary `mdta` values as UTF-8, so after a clean close Orange replaces
the same-sized UTF-8 `"1"` data atom with QuickTime unsigned-integer type `22`
and the one-byte value `1`. The edit is confined to the trailing `moov`; it does
not rewrite or hash `mdat` and its cost is independent of recording length.

Each MP4 has an adjacent lifecycle artifact:

```text
<video-path>.finalization.json
```

Orange schema version 2 adds a `packet_writes` proof. It separately records
packets accepted by the bounded asynchronous writer queue, rejected
submissions, calls attempted at the FFmpeg mux boundary, successful packet
writes, failed packet writes, the first FFmpeg error code, and muxer-flush
success. A terminal `complete` claim requires:

```text
submissions_accepted == write_attempts == packets_written
submissions_rejected == 0
write_failures == 0
writer_error_latched == false
muxer_flush_succeeded == true
```

This makes `packets_written` an observed mux success count rather than a queue
submission count. Historical Orange and current Citrus schema-version-1
sidecars remain inspectable by the validator.

The schema is
[`orange_video_container_finalization.schema.json`](schemas/orange_video_container_finalization.schema.json).
The writer atomically advances the sidecar through `recording_open`,
`finalizing`, and one terminal state:

- `complete`: trailer, close, typed playback-intent patch, and byte-for-byte
  patch verification all succeeded;
- `degraded_playback_intent_unpatched`: the MP4 container finalized, but the
  Apple compatibility value was not patched or verified;
- `container_finalization_failed`: Orange cannot claim that the MP4 trailer and
  close completed.

An interrupted process leaves a nonterminal sidecar rather than stale
`complete` evidence. The embedded MP4 value controls player behavior; the JSON
sidecar only records whether finalization produced and verified that value.

For a newly recorded file or complete recording folder, independently validate
the typed MP4 atom, lifecycle sidecar, and bounded sync-sample evidence with:

```bash
scripts/validate_video_container_finalization.py /path/to/video.mp4
scripts/validate_video_container_finalization.py --recursive /path/to/recording
```

The sync check reports `stss=present` for ordinary inter-frame video. When an
all-I crop omits `stss`, it requires every sampled demuxed packet to be a sync
sample and cross-checks the same prefix against Orange's packet-level IDR
sidecar. The default bound is 4096 packets so validation remains practical for
high-rate and long-duration recordings.

Camera schema-4 `recording.encode` may also declare explicit rate-control
values:

- `target_bitrate_bps`: positive integer average target, or `"auto"`;
- `max_bitrate_bps`: positive integer VBR ceiling, or `"auto"`; and
- `vbv_buffer_size`: positive integer NVENC VBV size, or `"auto"`.

When both bitrate fields are explicit, `max_bitrate_bps` must be greater than
or equal to `target_bitrate_bps`. These values become part of the frozen
resolved recording authority and materialize into the external-recorder
contract. Omitted/automatic fields preserve the historical 150 Mbps external
recorder fallback. A stream-specific external contract can still override the
camera default for an isolated experiment matrix.

## Keyframe And Sync-Sample Semantics

Each recording also writes a keyframe index sidecar alongside the video:

```
Cam<serial>_keyframe.json
```

This file is emitted by the writer and contains:

```
{
  "codec": "hevc",
  "fps": 60,
  "total_frames": 12345,
  "keyframe_frames": [0, 60, 120, 180, ...]
}
```

The writer sets `AV_PKT_FLAG_KEY` for H.264 IDR (NAL type 5) and HEVC IDR
(NAL types 19/20), and uses that to populate the keyframe list.

For an inter-frame stream, FFmpeg writes those flags into the MP4 `stss`
sync-sample table. Crop video currently uses lossless HEVC with `GOP=1`, so
every packet is an independently decodable key/sync sample. MP4 permits `stss`
to be absent when every sample is a sync sample; absence in that all-I case is
therefore correct. Validation requires every crop packet to carry the demuxed
key flag. If crop encoding later uses a GOP greater than one, its MP4 must carry
a truthful `stss` table instead.

Important: these camera configs are read from the static JSON config files at
recording start. The snapshot does not query live camera state from the SDK, and
does not reflect any runtime UI tweaks applied after recording starts.

Legacy single-output example (currently emitted for full-frame HW encoder):

```
{
  "cameras": {
    "02010093": { ... },
    "02010094": { ... },
    "02010095": null
  },
  "encoders": {
    "02010093": {
      "backend": "nvenc",
      "path": "hw",
      "codec": "hevc",
      "preset": "p1",
      "tuning": "ll",
      "gpu_id": 0,
      "gpu": {
        "id": 0,
        "name": "NVIDIA RTX A6000",
        "pci_bus_id": "0000:65:00.0"
      },
      "color": true,
      "resolution": {"width": 2256, "height": 2256},
      "source_resolution": {"width": 4512, "height": 4512},
      "output": {
        "mode": "factor",
        "resize_enabled": true,
        "resolved_resolution": {"width": 2256, "height": 2256},
        "downsample_factor": 2
      },
      "fps": 60,
      "gop_length": 120,
      "frame_interval_p": 1,
      "idr_period": 120,
      "refs": {"max_num_ref_frames_in_dpb": 1},
      "rc": {
        "mode": "vbr",
        "mode_value": 1,
        "average_bitrate": 244297728,
        "max_bitrate": 250000000,
        "vbv_buffer_size": 250000000,
        "qp_map_mode": {"value": 2, "name": "delta"},
        "multi_pass": {"value": 0, "name": "disabled"}
      },
      "aq": {"enable_aq": 1, "enable_temporal_aq": 1},
      "requested_overrides": {
        "aq": -1,
        "temporal_aq": -1,
        "lookahead": -1,
        "lookahead_depth": -1,
        "target_bitrate_bps": -1,
        "max_bitrate_bps": -1,
        "vbv_buffer_size": -1,
        "importance_map_mode": "static_roi",
        "importance_map_roi_size_px": 512
      },
      "importance_map": {
        "requested_mode": "static_roi",
        "active_mode": "static_roi",
        "enabled": true,
        "shape": "square",
        "roi_size_px": 512,
        "block_size": 32,
        "grid_width": 71,
        "grid_height": 71,
        "inside_delta_qp": -3,
        "outside_delta_qp": 3,
        "qp_map_size_bytes": 5041
      },
      "lookahead": {"enable": 0, "depth": 0},
      "low_delay_keyframe_scale": 1,
      "strict_gop_target": 0,
      "enable_non_ref_p": 0,
      "repeat_sps_pps": 1,
      "enable_ptd": 1,
      "resolved_config": {
        "initialize": {
          "frame_rate_num": 60,
          "frame_rate_den": 1,
          "enable_ptd": 1,
          "enable_weighted_prediction": 0,
          "enable_output_in_vidmem": 0,
          "max_encode_width": 2256,
          "max_encode_height": 2256,
          "tuning_info": {"value": 2, "name": "low_latency"}
        },
        "buffers": {
          "encoder_buffer_count": 4,
          "encoder_input_pitch": 2304,
          "direct_input_enabled": false
        },
        "common": {
          "gop_length": 120,
          "frame_interval_p": 1,
          "mono_chrome_encoding": 0
        },
        "rc": {
          "mode": "vbr",
          "mode_value": 1,
          "average_bitrate": 244297728,
          "max_bitrate": 250000000,
          "vbv_buffer_size": 250000000,
          "target_quality": 0,
          "target_quality_lsb": 0,
          "enable_aq": 1,
          "enable_temporal_aq": 1,
          "enable_lookahead": 0,
          "lookahead_depth": 0,
          "multi_pass": {"value": 0, "name": "disabled"},
          "low_delay_keyframe_scale": 1
        },
        "codec": {
          "name": "hevc",
          "idr_period": 120,
          "max_num_ref_frames_in_dpb": 1,
          "repeat_sps_pps": 1
        }
      }
    }
  }
}
```

For camera config schema 4 and newer, `recording.encode.aq` and
`recording.encode.temporal_aq` are persistent tri-state encoder config fields:
`auto`, `off`, or `on`. The resolved values are reflected in the encoder
snapshot under `aq.enable_aq` and `aq.enable_temporal_aq`; `requested_overrides`
records the effective request after combining camera config and runtime
experiment overrides.

Target multi-output example (full + crop):

```json
{
  "encoders": {
    "02010093": {
      "schema_version": 2,
      "outputs": {
        "full": {
          "output": "full",
          "backend": "nvenc",
          "path": "hw",
          "codec": "hevc",
          "resolution": {"width": 4512, "height": 4512}
        },
        "crop": {
          "output": "crop",
          "backend": "nvenc",
          "path": "crop",
          "codec": "hevc",
          "resolution": {"width": 256, "height": 256},
          "video_file": "Cam02010093_crop.mp4",
          "metadata_file": "Cam02010093_crop_meta.csv",
          "keyframe_file": "Cam02010093_crop_keyframe.json"
        }
      }
    }
  }
}
```
