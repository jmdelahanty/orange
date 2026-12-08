#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ORIGINAL_ARGS=("$@")
EXECUTE=0
RECORD_DIR="${ORANGE_COMMISSIONING_RECORD:-}"
RECORD_STEP_NAME=""
RECORD_DONE=0
INTENSITY_AUTHORITY_JSON=""
INTENSITY_AUTHORITY_TEXT=""
PHYSICAL_TARGET_STAGE=""
PHYSICAL_TARGET_PLANE_Z_MM=""
PHYSICAL_TARGET_PLANE_Z_UNCERTAINTY_MM=""
PHYSICAL_TARGET_PLANE_Z_SOURCE=""
PROJECTOR_LIGHT_BLOCKED=0
STATIC_DOTS_SCENES=""
PROFILE=""
RECIPE="black_reference"
RECIPE_EXPLICIT=0
RECIPE_SEQUENCE=""
FIXTURE_APERTURE_SHAPE="circle"
FIXTURE_STATE=""
PURPOSE=""
PURPOSE_EXPLICIT=0
CAMERAS="2010093,2010094,2010095,2010096"
FRAME_COUNT=1
APPLY_CALIBRATION_PREFLIGHT=1
CALIBRATION_FRAME_RATE_HZ=5
CALIBRATION_EXPOSURE_US=100000
CAMERA_IRIS_OVERRIDES=""
CAMERA_CONFIG_EXPECTED_SHA256=""
CAMERA_CONFIG_RECORD_JSON=""
FOREGROUND_GRAY_U8=255
FOREGROUND_GRAY_EXPLICIT=0
SWEEP_FOREGROUND_GRAYS_U8=""
SWEEP_REPEATS=1
INCLUDE_ARENA_OUTLINE_REFERENCE=0
SAVE=0
TIMEOUT_SECONDS=180
TIMEOUT_EXPLICIT=0
DISPLAY_VALUE="${DISPLAY:-:1}"
XAUTHORITY_VALUE="${XAUTHORITY:-/run/user/1000/gdm/Xauthority}"
XDG_RUNTIME_DIR_VALUE="${XDG_RUNTIME_DIR:-/run/user/1000}"
RESULT_JSON=""
CITRUS_ROOT="${CITRUS_ROOT:-/home/jeremy/citrus}"
CITRUS_RIG="omnifin0"
CANVAS=""
CITRUS_CONFIG=""   # default: $CITRUS_ROOT/targets/rigs/<rig>/<canvas>/<canvas>.json
CITRUS_BIN="${CITRUS_BIN:-/home/jeremy/citrus/targets/citrus}"
CITRUS_PROTOCOL="/home/jeremy/citrus/protocols/good_cop_bad_cop_demo.json"
CITRUS_SOCKET="/tmp/citrus_local_control.sock"
ORANGE_SOCKET="/tmp/orange_local_control.sock"
ORANGE_CONFIG_SOURCE="/home/jeremy/orange_data/config/local/100_cam4_ptp_fourcam"
ORANGE_CONFIG_DIR="${ORANGE_CONFIG_SOURCE}"
START_AT_CALIBRATION_TIMING=1
PROJECTED_SURFACE_TARGETS_READY=0
ACCEPT_PROJECTED_SURFACE_SCALES=0
FIT_HOMOGRAPHIES=0
TIMING_CONFIG_DIR=""
TIMING_OVERRIDE_ARGS=()

usage() {
  cat <<'EOF'
Usage: scripts/run_gui_guided_capture_smoke.sh [options]

Runs a real Orange GUI + Citrus guided grouped-capture smoke. Dry-run by
default; pass --execute to control the real display and cameras.

Options:
  --execute
  --profile <unobstructed_canvas_commissioning|holder_installed_projected_surface|wet_tank_projected_surface|installed_tank_registration>
  --recipe <black_reference|uniform_gray|arena_outline|experimental_area_center_and_outline|homography_grid|homography_rings|verification_dots>
  --recipe-sequence <comma-separated recipes>
  --fixture-aperture-shape <circle|rectangle|rounded_rectangle|polygon|unknown>
  --fixture-state <holder_installed_dish_absent|dish_screen_on_solid_shelf>
                            installed fixture the holder_installed_projected_surface
                            profile declares (only with that profile; default
                            holder_installed_dish_absent, the GUI's own default)
  --purpose <purpose>
  --cameras <comma-separated serials>
  --frame-count <count>
  --foreground-gray-u8 <0-255>
  --targets-ready
  --accept-projected-surface-scales
  --fit-homographies
  --sweep-foreground-grays-u8 <comma-separated 0-255 values>
  --sweep-repeats <count>
  --include-arena-outline-reference
  --calibration-frame-rate-hz <hz>
  --calibration-exposure-us <microseconds>
  --camera-iris-overrides <serial=value[,serial=value...]>
  --camera-config-dir <dir> Orange camera preset the capture opens the cameras
                            with (focus, iris, exposure base; default
                            100_cam4_ptp_fourcam). Must sit directly in
                            orange_data/config/local. Its digest is written
                            beside the result and attached to the record.
  --camera-config-sha256 <sha256:hex>
                            refuse to start unless the preset folder has this
                            digest (scripts/camera_config_dir_digest.py)
  --no-start-at-calibration-timing
  --no-calibration-preflight
  --save
  --result-json <path>
  --timeout-seconds <seconds>
  --display <display>
  --xauthority <path>
  --canvas <name>           Citrus canvas the launched Citrus loads (default: the
                            --citrus-config folder name, else shadow)
  --citrus-config <path>    canvas file Orange reads (default:
                            $CITRUS_ROOT/targets/rigs/omnifin0/<canvas>/<canvas>.json);
                            its folder name must equal --canvas
  --physical-target-stage <camera_physical_projected_surface|camera_physical_dish_base_inner_surface|camera_physical_fish_height>
                            the 3 mm hole target lies at this plane, lit from
                            below by the projected uniform gray (recipe
                            uniform_gray; purpose defaults to
                            camera_only_physical_target_calibration)
  --physical-target-plane-z-mm <mm>              target bottom face above the projection surface
  --physical-target-plane-z-uncertainty-mm <mm>
  --physical-target-plane-z-source <text>        where the height comes from (rig geometry record and commit)
  --projector-light-blocked dark frame: Citrus shows black_reference, the operator
                            blocks the projector output (recipe sequence of
                            black_reference only)
  --static-dots-scenes <file> Citrus static_dots scenes ({"scenes": [{"label", "scene_options"}]});
                            without --recipe-sequence the sequence is black_reference then one
                            static_dots per scene; needs --save
  --record <dir>            commissioning record to append this run to
                            (default: $ORANGE_COMMISSIONING_RECORD)
  --record-step-name <name> step name in the record (default from profile/recipe)
  --help

A uniform-gray physical-target capture (projected_surface_scale_calibration)
without --foreground-gray-u8 uses the commissioned gray
(scripts/projector_intensity_authority.py) and refuses when there is none.

Environment:
  CITRUS_BIN  Citrus executable (default: /home/jeremy/citrus/targets/citrus).
  ORANGE_COMMISSIONING_RECORD  default for --record.
EOF
}

require_value() {
  local option="$1"
  local count="$2"
  if (( count == 0 )); then
    echo "${option} requires a value" >&2
    exit 2
  fi
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --execute)
      EXECUTE=1
      shift
      ;;
    --profile)
      shift
      require_value --profile "$#"
      PROFILE="$1"
      shift
      ;;
    --recipe)
      shift
      require_value --recipe "$#"
      RECIPE="$1"
      RECIPE_EXPLICIT=1
      shift
      ;;
    --recipe-sequence)
      shift
      require_value --recipe-sequence "$#"
      RECIPE_SEQUENCE="$1"
      shift
      ;;
    --fixture-aperture-shape)
      shift
      require_value --fixture-aperture-shape "$#"
      FIXTURE_APERTURE_SHAPE="$1"
      shift
      ;;
    --fixture-state)
      shift
      require_value --fixture-state "$#"
      FIXTURE_STATE="$1"
      shift
      ;;
    --purpose)
      shift
      require_value --purpose "$#"
      PURPOSE="$1"
      PURPOSE_EXPLICIT=1
      shift
      ;;
    --cameras)
      shift
      require_value --cameras "$#"
      CAMERAS="$1"
      shift
      ;;
    --frame-count)
      shift
      require_value --frame-count "$#"
      FRAME_COUNT="$1"
      shift
      ;;
    --foreground-gray-u8)
      shift
      require_value --foreground-gray-u8 "$#"
      FOREGROUND_GRAY_U8="$1"
      FOREGROUND_GRAY_EXPLICIT=1
      shift
      ;;
    --targets-ready)
      PROJECTED_SURFACE_TARGETS_READY=1
      shift
      ;;
    --accept-projected-surface-scales)
      ACCEPT_PROJECTED_SURFACE_SCALES=1
      shift
      ;;
    --fit-homographies)
      FIT_HOMOGRAPHIES=1
      shift
      ;;
    --sweep-foreground-grays-u8)
      shift
      require_value --sweep-foreground-grays-u8 "$#"
      SWEEP_FOREGROUND_GRAYS_U8="$1"
      shift
      ;;
    --sweep-repeats)
      shift
      require_value --sweep-repeats "$#"
      SWEEP_REPEATS="$1"
      shift
      ;;
    --include-arena-outline-reference)
      INCLUDE_ARENA_OUTLINE_REFERENCE=1
      shift
      ;;
    --calibration-frame-rate-hz)
      shift
      require_value --calibration-frame-rate-hz "$#"
      CALIBRATION_FRAME_RATE_HZ="$1"
      shift
      ;;
    --calibration-exposure-us)
      shift
      require_value --calibration-exposure-us "$#"
      CALIBRATION_EXPOSURE_US="$1"
      shift
      ;;
    --camera-iris-overrides)
      shift
      require_value --camera-iris-overrides "$#"
      CAMERA_IRIS_OVERRIDES="$1"
      shift
      ;;
    --camera-config-dir)
      shift
      require_value --camera-config-dir "$#"
      ORANGE_CONFIG_SOURCE="$1"
      shift
      ;;
    --camera-config-sha256)
      shift
      require_value --camera-config-sha256 "$#"
      CAMERA_CONFIG_EXPECTED_SHA256="$1"
      shift
      ;;
    --no-calibration-preflight)
      APPLY_CALIBRATION_PREFLIGHT=0
      shift
      ;;
    --no-start-at-calibration-timing)
      START_AT_CALIBRATION_TIMING=0
      shift
      ;;
    --save)
      SAVE=1
      shift
      ;;
    --result-json)
      shift
      require_value --result-json "$#"
      RESULT_JSON="$1"
      shift
      ;;
    --timeout-seconds)
      shift
      require_value --timeout-seconds "$#"
      TIMEOUT_SECONDS="$1"
      TIMEOUT_EXPLICIT=1
      shift
      ;;
    --display)
      shift
      require_value --display "$#"
      DISPLAY_VALUE="$1"
      shift
      ;;
    --xauthority)
      shift
      require_value --xauthority "$#"
      XAUTHORITY_VALUE="$1"
      shift
      ;;
    --canvas)
      shift
      require_value --canvas "$#"
      CANVAS="$1"
      shift
      ;;
    --citrus-config)
      shift
      require_value --citrus-config "$#"
      CITRUS_CONFIG="$1"
      shift
      ;;
    --physical-target-stage)
      shift
      require_value --physical-target-stage "$#"
      PHYSICAL_TARGET_STAGE="$1"
      shift
      ;;
    --physical-target-plane-z-mm)
      shift
      require_value --physical-target-plane-z-mm "$#"
      PHYSICAL_TARGET_PLANE_Z_MM="$1"
      shift
      ;;
    --physical-target-plane-z-uncertainty-mm)
      shift
      require_value --physical-target-plane-z-uncertainty-mm "$#"
      PHYSICAL_TARGET_PLANE_Z_UNCERTAINTY_MM="$1"
      shift
      ;;
    --physical-target-plane-z-source)
      shift
      require_value --physical-target-plane-z-source "$#"
      PHYSICAL_TARGET_PLANE_Z_SOURCE="$1"
      shift
      ;;
    --projector-light-blocked)
      PROJECTOR_LIGHT_BLOCKED=1
      shift
      ;;
    --static-dots-scenes)
      shift
      require_value --static-dots-scenes "$#"
      STATIC_DOTS_SCENES="$1"
      shift
      ;;
    --record)
      shift
      require_value --record "$#"
      RECORD_DIR="$1"
      shift
      ;;
    --record-step-name)
      shift
      require_value --record-step-name "$#"
      RECORD_STEP_NAME="$1"
      shift
      ;;
    --help|-h)
      usage
      exit 0
      ;;
    *)
      echo "Unsupported argument: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

# One canvas for both sides: the Citrus this launcher starts loads CANVAS and
# Orange reads CITRUS_CONFIG; the config's folder must be the canvas
# (targets/rigs/<rig>/<canvas>/<canvas>.json). Until 2026-12-05 the Citrus
# canvas was hard-coded to shadow whatever the config said.
if [[ -z "${CANVAS}" ]]; then
  if [[ -n "${CITRUS_CONFIG}" ]]; then
    CANVAS="$(basename "$(dirname "${CITRUS_CONFIG}")")"
  else
    CANVAS="shadow"
  fi
fi
[[ "${CANVAS}" =~ ^[A-Za-z0-9_.-]+$ ]] || { echo "--canvas must be a plain canvas name: ${CANVAS}" >&2; exit 2; }
if [[ -z "${CITRUS_CONFIG}" ]]; then
  CITRUS_CONFIG="${CITRUS_ROOT}/targets/rigs/${CITRUS_RIG}/${CANVAS}/${CANVAS}.json"
fi
if [[ "$(basename "$(dirname "${CITRUS_CONFIG}")")" != "${CANVAS}" ]]; then
  echo "--citrus-config ${CITRUS_CONFIG} is not canvas ${CANVAS}'s file (folder must be ${CANVAS})" >&2
  exit 2
fi

case "${PROFILE}" in
  ""|unobstructed_canvas_commissioning|holder_installed_projected_surface|wet_tank_projected_surface|installed_tank_registration)
    ;;
  *)
    echo "Unsupported workflow profile: ${PROFILE}" >&2
    exit 2
    ;;
esac
if [[ -n "${PROFILE}" && ${RECIPE_EXPLICIT} -eq 0 ]]; then
  case "${PROFILE}" in
    unobstructed_canvas_commissioning) RECIPE="homography_grid" ;;
    holder_installed_projected_surface|wet_tank_projected_surface) RECIPE="homography_rings" ;;
    installed_tank_registration) RECIPE="experimental_area_center_and_outline" ;;
  esac
fi
if [[ -n "${PHYSICAL_TARGET_STAGE}" && ${PURPOSE_EXPLICIT} -eq 0 ]]; then
  PURPOSE="camera_only_physical_target_calibration"
  PURPOSE_EXPLICIT=1
fi
if [[ -n "${PHYSICAL_TARGET_STAGE}" ]]; then
  case "${PHYSICAL_TARGET_STAGE}" in
    camera_physical_projected_surface|camera_physical_dish_base_inner_surface|camera_physical_fish_height) ;;
    *) echo "Unsupported --physical-target-stage: ${PHYSICAL_TARGET_STAGE}" >&2; exit 2 ;;
  esac
  [[ "${RECIPE}" == "uniform_gray" && -z "${RECIPE_SEQUENCE}" ]] || {
    echo "--physical-target-stage needs --recipe uniform_gray (one backlit sample)" >&2; exit 2; }
  [[ "${PHYSICAL_TARGET_PLANE_Z_MM}" =~ ^[0-9]+(\.[0-9]+)?$ &&
     "${PHYSICAL_TARGET_PLANE_Z_UNCERTAINTY_MM}" =~ ^[0-9]+(\.[0-9]+)?$ &&
     -n "${PHYSICAL_TARGET_PLANE_Z_SOURCE}" ]] || {
    echo "--physical-target-stage needs --physical-target-plane-z-mm, -uncertainty-mm and -source" >&2; exit 2; }
  (( SAVE && PROJECTED_SURFACE_TARGETS_READY )) || {
    echo "--physical-target-stage needs --save and --targets-ready" >&2; exit 2; }
fi
if (( PROJECTOR_LIGHT_BLOCKED )); then
  [[ "${RECIPE_SEQUENCE}" =~ ^black_reference(,black_reference)*$ ]] || {
    echo "--projector-light-blocked needs --recipe-sequence black_reference" >&2; exit 2; }
  [[ -z "${PHYSICAL_TARGET_STAGE}" ]] || {
    echo "--projector-light-blocked cannot be combined with --physical-target-stage" >&2; exit 2; }
fi
if [[ -n "${STATIC_DOTS_SCENES}" ]]; then
  STATIC_DOTS_SCENES="$(realpath -e "${STATIC_DOTS_SCENES}")" || {
    echo "--static-dots-scenes file not found" >&2; exit 2; }
  static_dots_count="$(python3 -c '
import json, sys
scenes = json.load(open(sys.argv[1]))["scenes"]
assert isinstance(scenes, list) and scenes
print(len(scenes))' "${STATIC_DOTS_SCENES}")" || {
    echo "--static-dots-scenes must be JSON with a non-empty \"scenes\" list" >&2; exit 2; }
  if [[ -z "${RECIPE_SEQUENCE}" ]]; then
    RECIPE_SEQUENCE="black_reference"
    for ((i = 0; i < static_dots_count; ++i)); do RECIPE_SEQUENCE+=",static_dots"; done
  fi
  (( PROJECTOR_LIGHT_BLOCKED == 0 )) && [[ -z "${PHYSICAL_TARGET_STAGE}" ]] || {
    echo "--static-dots-scenes cannot be combined with a dark frame or a physical target" >&2; exit 2; }
fi
if [[ ${PURPOSE_EXPLICIT} -eq 0 ]]; then
  case "${RECIPE}" in
    arena_outline) PURPOSE="arena_projection" ;;
    experimental_area_center_and_outline) PURPOSE="crosshair_alignment" ;;
    homography_grid|homography_rings) PURPOSE="homography_grid" ;;
    verification_dots) PURPOSE="verification_dots" ;;
    uniform_gray) PURPOSE="projected_surface_scale_calibration" ;;
    black_reference) PURPOSE="diagnostic_black_reference" ;;
  esac
fi
if [[ "${RECIPE}" == "uniform_gray" && ${FOREGROUND_GRAY_EXPLICIT} -eq 0 ]]; then
  if [[ "${PURPOSE}" == "projected_surface_scale_calibration" || -n "${PHYSICAL_TARGET_STAGE}" ]]; then
    # The physical target is lit by the projector: use the commissioned gray
    # (2026-11-13 the scale step ran at the old default 76 instead of 24).
    if ! authority_text="$(python3 "${REPO_ROOT}/scripts/projector_intensity_authority.py" \
          --citrus-config "${CITRUS_CONFIG}" --cameras "${CAMERAS}")"; then
      echo "No commissioned projector gray for cameras ${CAMERAS}; pass --foreground-gray-u8 explicitly" >&2
      exit 2
    fi
    FOREGROUND_GRAY_U8="$(python3 -c 'import json,sys; print(json.load(sys.stdin)["foreground_gray_u8"])' <<<"${authority_text}")"
    INTENSITY_AUTHORITY_TEXT="${authority_text}"
  else
    FOREGROUND_GRAY_U8=76
  fi
fi

case "${RECIPE}" in
  black_reference|uniform_gray|arena_outline|experimental_area_center_and_outline|homography_grid|homography_rings|verification_dots)
    ;;
  *)
    echo "Unsupported recipe: ${RECIPE}" >&2
    exit 2
    ;;
esac
case "${FIXTURE_APERTURE_SHAPE}" in
  circle|rectangle|rounded_rectangle|polygon|unknown) ;;
  *)
    echo "Unsupported fixture aperture shape: ${FIXTURE_APERTURE_SHAPE}" >&2
    exit 2
    ;;
esac
if [[ -n "${FIXTURE_STATE}" ]]; then
  case "${FIXTURE_STATE}" in
    holder_installed_dish_absent|dish_screen_on_solid_shelf) ;;
    *)
      echo "Unsupported fixture state: ${FIXTURE_STATE}" >&2
      exit 2
      ;;
  esac
  if [[ "${PROFILE}" != "holder_installed_projected_surface" ]]; then
    echo "--fixture-state is only valid with --profile holder_installed_projected_surface" >&2
    exit 2
  fi
fi
if [[ -n "${RECIPE_SEQUENCE}" ]]; then
  [[ "${RECIPE_SEQUENCE}" =~ ^[a-z_]+(,[a-z_]+)*$ ]] || {
    echo "--recipe-sequence must be a comma-separated recipe list without spaces" >&2
    exit 2
  }
  IFS=',' read -r -a sequence_recipes <<<"${RECIPE_SEQUENCE}"
  for sequence_recipe in "${sequence_recipes[@]}"; do
    case "${sequence_recipe}" in
      black_reference|uniform_gray|arena_outline|experimental_area_center_and_outline|homography_grid|homography_rings|verification_dots|static_dots) ;;
      *)
        echo "Unsupported recipe in sequence: ${sequence_recipe}" >&2
        exit 2
        ;;
    esac
  done
  if [[ -n "${SWEEP_FOREGROUND_GRAYS_U8}" || ${SWEEP_REPEATS} -ne 1 || ${INCLUDE_ARENA_OUTLINE_REFERENCE} -ne 0 ]]; then
    echo "--recipe-sequence cannot be combined with sweep options or --include-arena-outline-reference" >&2
    exit 2
  fi
fi
if [[ "${PURPOSE}" == "projected_surface_scale_calibration" ]]; then
  if (( ! TIMEOUT_EXPLICIT )); then
    TIMEOUT_SECONDS=1800
  fi
  if (( ! SAVE )); then
    echo "projected_surface_scale_calibration requires --save" >&2
    exit 2
  fi
  if (( ! PROJECTED_SURFACE_TARGETS_READY )); then
    echo "projected_surface_scale_calibration requires --targets-ready after one 3 mm target is placed in every camera view" >&2
    exit 2
  fi
  if [[ -n "${SWEEP_FOREGROUND_GRAYS_U8}" || ${SWEEP_REPEATS} -ne 1 || ${INCLUDE_ARENA_OUTLINE_REFERENCE} -ne 0 ]]; then
    echo "projected_surface_scale_calibration requires one uniform-gray grouped sample without a sweep or arena-outline reference" >&2
    exit 2
  fi
fi
if (( FIT_HOMOGRAPHIES )); then
  if [[ "${PROFILE}" != "holder_installed_projected_surface" || ${SAVE} -ne 1 ||
        "${RECIPE_SEQUENCE}" != *verification_dots* ]]; then
    echo "--fit-homographies requires the holder-installed profile, --save, and a recipe sequence containing verification_dots" >&2
    exit 2
  fi
fi
[[ "${CAMERAS}" =~ ^[0-9]+(,[0-9]+)*$ ]] || {
  echo "--cameras must be a comma-separated list of numeric serials" >&2
  exit 2
}
# The GUI discovers presets only as direct children of orange_data/config/local,
# and the timing copy is made beside the source.
ORANGE_CONFIG_SOURCE="$(realpath -e "${ORANGE_CONFIG_SOURCE}" 2>/dev/null)" || {
  echo "--camera-config-dir: folder not found" >&2
  exit 2
}
[[ "$(dirname "${ORANGE_CONFIG_SOURCE}")" == "$(realpath -m /home/jeremy/orange_data/config/local)" ]] || {
  echo "--camera-config-dir must be a folder directly in /home/jeremy/orange_data/config/local: ${ORANGE_CONFIG_SOURCE}" >&2
  exit 2
}
ORANGE_CONFIG_DIR="${ORANGE_CONFIG_SOURCE}"
CAMERA_CONFIG_SHA256="$(python3 "${REPO_ROOT}/scripts/camera_config_dir_digest.py" "${ORANGE_CONFIG_SOURCE}")" || {
  echo "--camera-config-dir: cannot digest ${ORANGE_CONFIG_SOURCE}" >&2
  exit 2
}
if [[ -n "${CAMERA_CONFIG_EXPECTED_SHA256}" && "${CAMERA_CONFIG_SHA256}" != "${CAMERA_CONFIG_EXPECTED_SHA256}" ]]; then
  echo "camera preset ${ORANGE_CONFIG_SOURCE} has digest ${CAMERA_CONFIG_SHA256}, not the expected ${CAMERA_CONFIG_EXPECTED_SHA256}" >&2
  exit 3
fi
[[ "${FRAME_COUNT}" =~ ^[1-9][0-9]*$ ]] || {
  echo "--frame-count must be a positive integer" >&2
  exit 2
}
[[ "${FOREGROUND_GRAY_U8}" =~ ^[0-9]+$ ]] &&
  (( FOREGROUND_GRAY_U8 >= 0 && FOREGROUND_GRAY_U8 <= 255 )) || {
  echo "--foreground-gray-u8 must be an integer from 0 through 255" >&2
  exit 2
}
if [[ -n "${SWEEP_FOREGROUND_GRAYS_U8}" ]]; then
  [[ "${SWEEP_FOREGROUND_GRAYS_U8}" =~ ^[0-9]+(,[0-9]+)*$ ]] || {
    echo "--sweep-foreground-grays-u8 must be comma-separated integers" >&2
    exit 2
  }
  IFS=',' read -r -a sweep_grays <<<"${SWEEP_FOREGROUND_GRAYS_U8}"
  for gray in "${sweep_grays[@]}"; do
    (( gray >= 0 && gray <= 255 )) || {
      echo "--sweep-foreground-grays-u8 values must be from 0 through 255" >&2
      exit 2
    }
  done
fi
[[ "${SWEEP_REPEATS}" =~ ^[1-9][0-9]*$ ]] || {
  echo "--sweep-repeats must be a positive integer" >&2
  exit 2
}
[[ "${CALIBRATION_FRAME_RATE_HZ}" =~ ^[1-9][0-9]*$ ]] || {
  echo "--calibration-frame-rate-hz must be a positive integer" >&2
  exit 2
}
[[ "${CALIBRATION_EXPOSURE_US}" =~ ^[1-9][0-9]*$ ]] || {
  echo "--calibration-exposure-us must be a positive integer" >&2
  exit 2
}
[[ "${TIMEOUT_SECONDS}" =~ ^[1-9][0-9]*$ ]] || {
  echo "--timeout-seconds must be a positive integer" >&2
  exit 2
}
[[ -x "${CITRUS_BIN}" ]] || { echo "Missing Citrus binary: ${CITRUS_BIN}" >&2; exit 1; }
# shellcheck source=orange_bin_dir.sh
source "${REPO_ROOT}/scripts/orange_bin_dir.sh"
[[ -x "${ORANGE_BIN_DIR}/orange" ]] || {
  echo "Missing Orange GUI binary: ${ORANGE_BIN_DIR}/orange" >&2
  exit 1
}
[[ -f "${CITRUS_CONFIG}" ]] || { echo "Missing Citrus config: ${CITRUS_CONFIG}" >&2; exit 1; }
[[ -f "${CITRUS_PROTOCOL}" ]] || { echo "Missing Citrus protocol: ${CITRUS_PROTOCOL}" >&2; exit 1; }

STAMP="$(date -u +%Y%m%dT%H%M%SZ)"
if [[ -z "${RESULT_JSON}" ]]; then
  RESULT_JSON="/tmp/orange_gui_guided_capture_${STAMP}.json"
fi
CAMERA_CONFIG_RECORD_JSON="${RESULT_JSON%.json}_camera_config.json"
CITRUS_LOG="/tmp/orange_gui_guided_capture_${STAMP}_citrus.log"
ORANGE_LOG="/tmp/orange_gui_guided_capture_${STAMP}_orange.log"
if [[ -z "${RECORD_STEP_NAME}" ]]; then
  if (( PROJECTOR_LIGHT_BLOCKED )); then
    RECORD_STEP_NAME="dark_frame_${PROFILE:-no_profile}"
  elif [[ -n "${STATIC_DOTS_SCENES}" ]]; then
    scenes_stem="$(basename "${STATIC_DOTS_SCENES}" .json)"
    RECORD_STEP_NAME="static_dots_${PROFILE:-no_profile}_${scenes_stem//[^A-Za-z0-9_.-]/_}"
  elif [[ -n "${RECIPE_SEQUENCE}" ]]; then
    RECORD_STEP_NAME="guided_capture_${PROFILE:-no_profile}_${RECIPE_SEQUENCE//,/_}"
  else
    RECORD_STEP_NAME="guided_capture_${PROFILE:-no_profile}_${PURPOSE}"
  fi
fi

# Append this run to the commissioning record (launcher result, both logs,
# the intensity authority, the sessions it saved), passed or failed.
record_step() {
  local exit_code="$1"
  if [[ -z "${RECORD_DIR}" || ${EXECUTE} -ne 1 || ${RECORD_DONE} -ne 0 ]]; then
    return 0
  fi
  RECORD_DONE=1
  local step_status="passed"
  (( exit_code == 0 )) || step_status="failed"
  local record_args=(
    step --record "${RECORD_DIR}" --name "${RECORD_STEP_NAME}"
    --status "${step_status}" --exit-code "${exit_code}"
    --result-json "${RESULT_JSON}" --log "${ORANGE_LOG}" --log "${CITRUS_LOG}"
  )
  if [[ -n "${INTENSITY_AUTHORITY_JSON}" && -f "${INTENSITY_AUTHORITY_JSON}" ]]; then
    record_args+=(--file "projector_intensity_authority=${INTENSITY_AUTHORITY_JSON}")
  fi
  if [[ -n "${STATIC_DOTS_SCENES}" && -f "${STATIC_DOTS_SCENES}" ]]; then
    record_args+=(--file "static_dots_scenes=${STATIC_DOTS_SCENES}")
  fi
  if [[ -n "${CAMERA_CONFIG_RECORD_JSON:-}" && -f "${CAMERA_CONFIG_RECORD_JSON:-}" ]]; then
    record_args+=(--file "camera_config=${CAMERA_CONFIG_RECORD_JSON}")
  fi
  python3 "${REPO_ROOT}/scripts/commissioning_record.py" "${record_args[@]}" \
    -- "${BASH_SOURCE[0]}" "${ORIGINAL_ARGS[@]}" >/dev/null ||
    echo "WARNING: could not append this run to the commissioning record ${RECORD_DIR}" >&2
}

if (( START_AT_CALIBRATION_TIMING )); then
  # The GUI intentionally discovers selectable camera configurations only as
  # direct children of orange_data/config/local.  Keep the generated profile
  # ephemeral, but place it inside that discovery boundary so autorun can
  # select it before the cameras are opened and the shared PTP gate is formed.
  TIMING_CONFIG_DIR="$(dirname "${ORANGE_CONFIG_SOURCE}")/guided_calibration_runtime_${STAMP}_$$"
  if (( EXECUTE )); then
    if [[ -n "${CAMERA_IRIS_OVERRIDES}" ]]; then
      TIMING_OVERRIDE_ARGS=(--camera-iris-overrides "${CAMERA_IRIS_OVERRIDES}")
    fi
    python3 "${REPO_ROOT}/scripts/make_guided_calibration_timing_config.py" \
      "${ORANGE_CONFIG_SOURCE}" \
      "${TIMING_CONFIG_DIR}" \
      --frame-rate-hz "${CALIBRATION_FRAME_RATE_HZ}" \
      --exposure-us "${CALIBRATION_EXPOSURE_US}" \
      "${TIMING_OVERRIDE_ARGS[@]}" >/dev/null
    ORANGE_CONFIG_DIR="${TIMING_CONFIG_DIR}"
  fi
fi

CITRUS_ENV=(
  "DISPLAY=${DISPLAY_VALUE}"
  "XAUTHORITY=${XAUTHORITY_VALUE}"
  "XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR_VALUE}"
  "XDG_SESSION_TYPE=x11"
  "CITRUS_GUI_LOCAL_CONTROL_SOCKET=${CITRUS_SOCKET}"
  "CITRUS_GUI_AUTORUN=1"
  "CITRUS_GUI_AUTORUN_RIG=omnifin0"
  "CITRUS_GUI_AUTORUN_CANVAS=${CANVAS}"
  "CITRUS_GUI_AUTORUN_PROTOCOL_PATH=${CITRUS_PROTOCOL}"
  "CITRUS_GUI_AUTORUN_START_DELAY_SECONDS=86400"
  "CITRUS_GUI_AUTORUN_EXIT_AFTER_COMPLETE=0"
  "CITRUS_ORANGE_COMPLETION_NOTIFY=0"
  "CITRUS_THREADING_SUMMARY_LOG=1"
)

ORANGE_ENV=(
  "DISPLAY=${DISPLAY_VALUE}"
  "XAUTHORITY=${XAUTHORITY_VALUE}"
  "XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR_VALUE}"
  "XDG_SESSION_TYPE=x11"
  "ORANGE_GUI_CONFIG_DIR=${ORANGE_CONFIG_DIR}"
  "ORANGE_GUI_EXPECT_CAMERAS=2010093,2010094,2010095,2010096"
  "ORANGE_GUI_AUTORUN=1"
  "ORANGE_GUI_AUTORUN_STREAM_WARMUP_SECONDS=2"
  "ORANGE_GUI_AUTORUN_EXIT_AFTER_FINALIZE=0"
  "ORANGE_GUI_AUTORUN_HIDE_CROP_PREVIEW=1"
  "ORANGE_GUI_AUTORUN_ENABLE_STREAM=1"
  "ORANGE_GUI_AUTORUN_ENABLE_RECORD=0"
  "ORANGE_GUI_AUTORUN_ENABLE_YOLO=0"
  "ORANGE_GUI_AUTORUN_ENABLE_CROP=0"
  "ORANGE_GUI_AUTORUN_ENABLE_POSE=0"
  "ORANGE_GUI_AUTORUN_START_RECORDING=0"
  "ORANGE_GUI_RECORDING_SINK_MODE=none"
  "ORANGE_CROP_RECORDING_SINK_MODE=none"
  "ORANGE_GUI_LOCAL_CONTROL_DISABLE=1"
  "ORANGE_GUI_GUIDED_CAPTURE_AUTORUN=1"
  "ORANGE_GUI_GUIDED_CAPTURE_CITRUS_CONFIG_PATH=${CITRUS_CONFIG}"
  "ORANGE_GUI_GUIDED_CAPTURE_RECIPE=${RECIPE}"
  "ORANGE_GUI_GUIDED_CAPTURE_PURPOSE=${PURPOSE}"
  "ORANGE_GUI_GUIDED_CAPTURE_CAMERAS=${CAMERAS}"
  "ORANGE_GUI_GUIDED_CAPTURE_FRAME_COUNT=${FRAME_COUNT}"
  "ORANGE_GUI_GUIDED_CAPTURE_APPLY_CALIBRATION_PREFLIGHT=${APPLY_CALIBRATION_PREFLIGHT}"
  "ORANGE_GUI_GUIDED_CAPTURE_FRAME_RATE_HZ=${CALIBRATION_FRAME_RATE_HZ}"
  "ORANGE_GUI_GUIDED_CAPTURE_EXPOSURE_US=${CALIBRATION_EXPOSURE_US}"
  "ORANGE_GUI_GUIDED_CAPTURE_FOREGROUND_GRAY_U8=${FOREGROUND_GRAY_U8}"
  "ORANGE_GUI_GUIDED_CAPTURE_RECIPE_SEQUENCE=${RECIPE_SEQUENCE}"
  "ORANGE_GUI_FIXTURE_APERTURE_SHAPE=${FIXTURE_APERTURE_SHAPE}"
  "ORANGE_GUI_GUIDED_CAPTURE_INCLUDE_ARENA_OUTLINE_REFERENCE=${INCLUDE_ARENA_OUTLINE_REFERENCE}"
  "ORANGE_GUI_PROJECTED_SURFACE_SCALE_TARGETS_READY=${PROJECTED_SURFACE_TARGETS_READY}"
  "ORANGE_GUI_ACCEPT_PROJECTED_SURFACE_SCALES_ARMED=${ACCEPT_PROJECTED_SURFACE_SCALES}"
  "ORANGE_GUI_GUIDED_CAPTURE_FIT_HOMOGRAPHIES=${FIT_HOMOGRAPHIES}"
  "ORANGE_GUI_GUIDED_CAPTURE_SAVE=${SAVE}"
  "ORANGE_GUI_GUIDED_CAPTURE_EXIT_AFTER_COMPLETION=1"
  "ORANGE_GUI_GUIDED_CAPTURE_STARTUP_TIMEOUT_SECONDS=120"
  "ORANGE_GUI_GUIDED_CAPTURE_WORKFLOW_TIMEOUT_SECONDS=${TIMEOUT_SECONDS}"
  "ORANGE_GUI_GUIDED_CAPTURE_RESULT_JSON=${RESULT_JSON}"
  "ORANGE_GUI_GUIDED_CAPTURE_PROJECTOR_LIGHT_BLOCKED=${PROJECTOR_LIGHT_BLOCKED}"
)
if [[ -n "${STATIC_DOTS_SCENES}" ]]; then
  ORANGE_ENV+=("ORANGE_GUI_GUIDED_CAPTURE_STATIC_DOTS_SCENES_PATH=${STATIC_DOTS_SCENES}")
fi
if [[ -n "${PHYSICAL_TARGET_STAGE}" ]]; then
  ORANGE_ENV+=(
    "ORANGE_GUI_GUIDED_CAPTURE_PHYSICAL_TARGET_STAGE=${PHYSICAL_TARGET_STAGE}"
    "ORANGE_GUI_GUIDED_CAPTURE_PHYSICAL_TARGET_PLANE_Z_MM=${PHYSICAL_TARGET_PLANE_Z_MM}"
    "ORANGE_GUI_GUIDED_CAPTURE_PHYSICAL_TARGET_PLANE_Z_UNCERTAINTY_MM=${PHYSICAL_TARGET_PLANE_Z_UNCERTAINTY_MM}"
    "ORANGE_GUI_GUIDED_CAPTURE_PHYSICAL_TARGET_PLANE_Z_SOURCE=${PHYSICAL_TARGET_PLANE_Z_SOURCE}"
  )
fi
if [[ -n "${SWEEP_FOREGROUND_GRAYS_U8}" ]]; then
  ORANGE_ENV+=(
    "ORANGE_GUI_GUIDED_CAPTURE_SWEEP_FOREGROUND_GRAYS_U8=${SWEEP_FOREGROUND_GRAYS_U8}"
    "ORANGE_GUI_GUIDED_CAPTURE_SWEEP_REPEATS=${SWEEP_REPEATS}"
  )
fi
if [[ -n "${PROFILE}" ]]; then
  ORANGE_ENV+=("ORANGE_GUI_GUIDED_CAPTURE_PROFILE=${PROFILE}")
fi
# Only when given: a wrapper installed before ORANGE_GUI_FIXTURE_STATE refuses the key.
if [[ -n "${FIXTURE_STATE}" ]]; then
  ORANGE_ENV+=("ORANGE_GUI_FIXTURE_STATE=${FIXTURE_STATE}")
fi

echo "Guided capture smoke plan:"
echo "  citrus_canvas=${CANVAS} citrus_config=${CITRUS_CONFIG}"
echo "  profile=${PROFILE:-none} recipe=${RECIPE} purpose=${PURPOSE} cameras=${CAMERAS} frame_count=${FRAME_COUNT} save=${SAVE}"
if [[ -n "${RECIPE_SEQUENCE}" ]]; then
  echo "  recipe_sequence=${RECIPE_SEQUENCE} fixture_aperture_shape=${FIXTURE_APERTURE_SHAPE} one_process=true one_session=true"
fi
if [[ "${PROFILE}" == "holder_installed_projected_surface" ]]; then
  echo "  fixture_state=${FIXTURE_STATE:-holder_installed_dish_absent (default)}"
fi
if [[ -n "${STATIC_DOTS_SCENES}" ]]; then
  echo "  static_dots_scenes=${STATIC_DOTS_SCENES}"
fi
echo "  projected_gray_u8=${FOREGROUND_GRAY_U8} preflight=${APPLY_CALIBRATION_PREFLIGHT} timing=${CALIBRATION_FRAME_RATE_HZ}fps/${CALIBRATION_EXPOSURE_US}us"
if [[ "${PURPOSE}" == "projected_surface_scale_calibration" ]]; then
  echo "  physical_targets_ready=${PROJECTED_SURFACE_TARGETS_READY} target_thickness_mm=3 operator_review=$((1-ACCEPT_PROJECTED_SURFACE_SCALES)) auto_accept=${ACCEPT_PROJECTED_SURFACE_SCALES}"
fi
if (( FIT_HOMOGRAPHIES )); then
  echo "  homography_fit=operational_candidate persist_for_external_review=true auto_promote=false"
fi
if [[ -n "${SWEEP_FOREGROUND_GRAYS_U8}" ]]; then
  echo "  sweep_grays_u8=${SWEEP_FOREGROUND_GRAYS_U8} sweep_repeats=${SWEEP_REPEATS} arena_outline_reference=${INCLUDE_ARENA_OUTLINE_REFERENCE} one_process=true one_session=true"
fi
echo "  ptp_gate_start_timing=${START_AT_CALIBRATION_TIMING} config=${ORANGE_CONFIG_DIR}"
echo "  camera_preset=${ORANGE_CONFIG_SOURCE} sha256=${CAMERA_CONFIG_SHA256}"
if [[ -n "${INTENSITY_AUTHORITY_TEXT}" ]]; then
  echo "  foreground_gray_source=commissioned (scripts/projector_intensity_authority.py)"
fi
if [[ -n "${PHYSICAL_TARGET_STAGE}" ]]; then
  echo "  physical_target_stage=${PHYSICAL_TARGET_STAGE} plane_z_mm=${PHYSICAL_TARGET_PLANE_Z_MM}+/-${PHYSICAL_TARGET_PLANE_Z_UNCERTAINTY_MM} source=${PHYSICAL_TARGET_PLANE_Z_SOURCE}"
fi
if (( PROJECTOR_LIGHT_BLOCKED )); then
  echo "  projector_light_blocked=1 (operator blocks the projector output: dark frame)"
fi
echo "  record=${RECORD_DIR:-none} step=${RECORD_STEP_NAME}"
echo "  result=${RESULT_JSON}"
echo "  citrus_log=${CITRUS_LOG}"
echo "  orange_log=${ORANGE_LOG}"
if (( ! EXECUTE )); then
  echo "  Citrus: env ${CITRUS_ENV[*]} ${CITRUS_BIN}"
  echo "  Orange: env ${ORANGE_ENV[*]} scripts/run_gui_fourcam_external_ipc_validation.sh --hidden-crop-preview --citrus-display-safe"
  echo "Dry-run only; add --execute to control the real display and cameras."
  exit 0
fi

if [[ -n "${RECORD_DIR}" ]]; then
  python3 "${REPO_ROOT}/scripts/commissioning_record.py" show --record "${RECORD_DIR}" |
    grep -q '"status": "open"' || {
      echo "Commissioning record is not an open record: ${RECORD_DIR}" >&2
      exit 2
    }
fi
if [[ -n "${INTENSITY_AUTHORITY_TEXT}" ]]; then
  INTENSITY_AUTHORITY_JSON="/tmp/orange_gui_guided_capture_${STAMP}_intensity_authority.json"
  printf '%s\n' "${INTENSITY_AUTHORITY_TEXT}" >"${INTENSITY_AUTHORITY_JSON}"
fi
# Which preset (lens focus, iris, exposure base) the cameras opened with.
CAMERA_CONFIG_WRITE_ARGS=(--write "${CAMERA_CONFIG_RECORD_JSON}")
if [[ -n "${CAMERA_CONFIG_EXPECTED_SHA256}" ]]; then
  CAMERA_CONFIG_WRITE_ARGS+=(--expect "${CAMERA_CONFIG_EXPECTED_SHA256}")
fi
python3 "${REPO_ROOT}/scripts/camera_config_dir_digest.py" "${ORANGE_CONFIG_SOURCE}" \
  "${CAMERA_CONFIG_WRITE_ARGS[@]}" >/dev/null
trap 'record_step $?' EXIT

if [[ -e "${CITRUS_SOCKET}" || -e "${ORANGE_SOCKET}" ]]; then
  echo "Refusing to start while a local-control socket already exists:" >&2
  ls -l "${CITRUS_SOCKET}" "${ORANGE_SOCKET}" 2>/dev/null || true
  if [[ -n "${TIMING_CONFIG_DIR}" && -d "${TIMING_CONFIG_DIR}" ]]; then
    rm -rf -- "${TIMING_CONFIG_DIR}"
  fi
  exit 1
fi

rm -f "${RESULT_JSON}" "${RESULT_JSON}.tmp"

citrus_pid=""
cleanup_citrus() {
  if [[ -n "${citrus_pid}" ]] && kill -0 "${citrus_pid}" 2>/dev/null; then
    kill -INT "${citrus_pid}" 2>/dev/null || true
    for _ in $(seq 1 50); do
      kill -0 "${citrus_pid}" 2>/dev/null || break
      sleep 0.1
    done
    if kill -0 "${citrus_pid}" 2>/dev/null; then
      kill -TERM "${citrus_pid}" 2>/dev/null || true
    fi
    wait "${citrus_pid}" 2>/dev/null || true
  fi
  rm -f "${CITRUS_SOCKET}"
  if [[ -n "${TIMING_CONFIG_DIR}" && -d "${TIMING_CONFIG_DIR}" ]]; then
    rm -rf -- "${TIMING_CONFIG_DIR}"
  fi
}
trap 'exit_code=$?; cleanup_citrus; record_step "${exit_code}"' EXIT
trap 'cleanup_citrus; record_step 130; exit 130' INT TERM

env "${CITRUS_ENV[@]}" "${CITRUS_BIN}" >"${CITRUS_LOG}" 2>&1 &
citrus_pid=$!
echo "Started Citrus pid=${citrus_pid}; waiting for ${CITRUS_SOCKET}"
for _ in $(seq 1 300); do
  [[ -S "${CITRUS_SOCKET}" ]] && break
  if ! kill -0 "${citrus_pid}" 2>/dev/null; then
    echo "Citrus exited before opening its control socket" >&2
    tail -n 80 "${CITRUS_LOG}" >&2 || true
    exit 1
  fi
  sleep 0.1
done
[[ -S "${CITRUS_SOCKET}" ]] || {
  echo "Timed out waiting for Citrus control socket" >&2
  tail -n 80 "${CITRUS_LOG}" >&2 || true
  exit 1
}

CANVAS_STATUS_JSON="${RESULT_JSON%.json}_citrus_canvas_status.json"
if ! python3 "${REPO_ROOT}/scripts/citrus_canvas_ready.py" --socket "${CITRUS_SOCKET}" \
      --rig-id "${CITRUS_RIG}" --canvas "${CANVAS}" --timeout-seconds 120 \
      --status-json "${CANVAS_STATUS_JSON}"; then
  echo "Citrus did not load canvas ${CANVAS}; refusing to capture (status: ${CANVAS_STATUS_JSON})" >&2
  exit 1
fi

echo "Citrus control socket is ready on canvas ${CANVAS}; starting Orange guided GUI capture"
set +e
timeout --signal=INT --kill-after=10s "${TIMEOUT_SECONDS}s" \
  env "${ORANGE_ENV[@]}" \
  "${REPO_ROOT}/scripts/run_gui_fourcam_external_ipc_validation.sh" \
    --hidden-crop-preview \
    --citrus-display-safe >"${ORANGE_LOG}" 2>&1
orange_status=$?
set -e

cleanup_citrus
trap 'record_step $?' EXIT
trap - INT TERM

if [[ ${orange_status} -ne 0 ]]; then
  echo "Orange guided GUI process failed with status ${orange_status}" >&2
  tail -n 120 "${ORANGE_LOG}" >&2 || true
  tail -n 80 "${CITRUS_LOG}" >&2 || true
  exit "${orange_status}"
fi
if [[ ! -f "${RESULT_JSON}" ]]; then
  echo "Orange exited without writing guided capture result: ${RESULT_JSON}" >&2
  tail -n 120 "${ORANGE_LOG}" >&2 || true
  exit 1
fi

VALIDATOR_ARGS=(
  "${RESULT_JSON}"
  "--expected-cameras" "${CAMERAS}"
  "--expected-recipe" "${RECIPE}"
  "--expected-foreground-gray-u8" "${FOREGROUND_GRAY_U8}"
)
if [[ -n "${RECIPE_SEQUENCE}" ]]; then
  VALIDATOR_ARGS+=(
    "--expected-recipe-sequence" "${RECIPE_SEQUENCE}"
    "--expected-fixture-aperture-shape" "${FIXTURE_APERTURE_SHAPE}"
  )
fi
if [[ -n "${FIXTURE_STATE}" ]]; then
  VALIDATOR_ARGS+=("--expected-fixture-state" "${FIXTURE_STATE}")
fi
if [[ -n "${SWEEP_FOREGROUND_GRAYS_U8}" ]]; then
  VALIDATOR_ARGS+=(
    "--expected-sweep-foreground-grays-u8" "${SWEEP_FOREGROUND_GRAYS_U8}"
    "--expected-sweep-repeats" "${SWEEP_REPEATS}"
  )
  if (( INCLUDE_ARENA_OUTLINE_REFERENCE )); then
    VALIDATOR_ARGS+=("--expect-arena-outline-reference")
  fi
fi
if (( APPLY_CALIBRATION_PREFLIGHT )); then
  VALIDATOR_ARGS+=(
    "--require-calibration-preflight"
    "--expected-frame-rate-hz" "${CALIBRATION_FRAME_RATE_HZ}"
    "--expected-exposure-us" "${CALIBRATION_EXPOSURE_US}"
  )
fi
if (( START_AT_CALIBRATION_TIMING )); then
  VALIDATOR_ARGS+=(
    "--require-ptp-gate"
    "--max-ptp-capture-span-ns" "100000"
  )
fi
if [[ -n "${PROFILE}" ]]; then
  VALIDATOR_ARGS+=("--expected-profile" "${PROFILE}")
fi
if (( SAVE )); then
  VALIDATOR_ARGS+=("--require-saved")
fi
if (( FIT_HOMOGRAPHIES )); then
  VALIDATOR_ARGS+=("--expect-persisted-homography-candidate")
fi
"${REPO_ROOT}/scripts/validate_gui_guided_capture_result.py" "${VALIDATOR_ARGS[@]}"
echo "Guided capture result: ${RESULT_JSON}"
echo "Orange log: ${ORANGE_LOG}"
echo "Citrus log: ${CITRUS_LOG}"
