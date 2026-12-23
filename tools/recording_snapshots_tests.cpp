#include "spatial_mask_arm_record.h"
#include "dish_top_rim_observation_schema.h"
#include "citrus_recording_geometry.h"
#include "gui/recording_snapshots.h"

#include "camera.h"
#include "crop_and_encode_worker.h"
#include "crop_producer.h"
#include "fnv1a64_fingerprint.h"
#include "gui/spatial_layout/sha256.h"
#include "project.h"
#include "session/recording_observation_identity.h"
#include "video_capture.h"
#include "yolo_runtime_flags.h"
#include "camera_detect_path.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

// recording_snapshots.cpp references CropAndEncodeWorker::SanitizeCropSize, whose
// production definition lives in crop_and_encode_worker.cpp next to the full
// NVENC/FFmpeg pipeline. Linking that here would drag the encoder stack into a
// pure-metadata test, so provide the same definition (the production one is a
// one-line call to the shared inline sanitizer in camera.h).
int CropAndEncodeWorker::SanitizeCropSize(int requested_size_px)
{
    return sanitize_camera_crop_size_px(requested_size_px);
}

namespace {

void require(const bool condition, const std::string& message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void write_exact_fixture(const std::filesystem::path& path,
                         const std::string& bytes)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        throw std::runtime_error("could not write fixture " + path.string());
    }
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string read_exact_fixture(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::runtime_error("could not read fixture " + path.string());
    }
    return std::string(
        std::istreambuf_iterator<char>(input),
        std::istreambuf_iterator<char>());
}

std::string sha256_fixture(const std::filesystem::path& path)
{
    std::string checksum;
    std::string error;
    require(
        orange::gui::spatial_layout::checksum::file_sha256(
            path, &checksum, &error),
        "could not checksum fixture " + path.string() + ": " + error);
    return checksum;
}

std::string fnv1a64_fixture(const std::filesystem::path& path)
{
    const std::string bytes = read_exact_fixture(path);
    std::uint64_t hash = UINT64_C(14695981039346656037);
    for (const unsigned char byte : bytes) {
        hash ^= static_cast<std::uint64_t>(byte);
        hash *= UINT64_C(1099511628211);
    }
    return orange::calibration::format_fnv1a64_fingerprint(hash);
}

class ScopedEnv {
public:
    explicit ScopedEnv(std::string name) : name_(std::move(name))
    {
        if (const char* value = std::getenv(name_.c_str())) {
            had_original_ = true;
            original_ = value;
        }
        unsetenv(name_.c_str());
    }

    ~ScopedEnv()
    {
        if (had_original_) {
            setenv(name_.c_str(), original_.c_str(), 1);
        } else {
            unsetenv(name_.c_str());
        }
    }

    void Set(const std::string& value)
    {
        setenv(name_.c_str(), value.c_str(), 1);
    }

    void Unset()
    {
        unsetenv(name_.c_str());
    }

private:
    std::string name_;
    bool had_original_ = false;
    std::string original_;
};

CameraParams make_camera_params()
{
    CameraParams camera_params{};
    camera_params.camera_id = 3;
    camera_params.camera_serial = "700123";
    camera_params.config_path = "/configs/cam700123.json";
    camera_params.gpu_id = 1;
    camera_params.frame_rate = 250;
    return camera_params;
}

void test_detect_model_snapshot_enabled()
{
    const CameraParams camera_params = make_camera_params();
    CameraEachSelect camera_select;
    camera_select.yolo = true;
    camera_select.yolo_model = nullptr;

    const nlohmann::json snapshot = build_gui_detect_model_snapshot(
        camera_params, camera_select, "/models/global.engine");

    require(snapshot.at("enabled").get<bool>(), "detect snapshot should be enabled");
    require(snapshot.at("source").at("ui_selected").get<bool>(),
            "detect snapshot should record ui selection");
    require(snapshot.at("source").at("camera_config_path").get<std::string>() ==
                "/configs/cam700123.json",
            "detect snapshot should propagate camera config path");
    const nlohmann::json& runtime = snapshot.at("runtime");
    require(runtime.at("worker").get<std::string>() == "YoloWorker",
            "detect snapshot should name YoloWorker");
    require(runtime.at("backend").get<std::string>() == "tensorrt",
            "enabled detect snapshot should use tensorrt backend");
    require(runtime.at("engine_path").get<std::string>() == "/models/global.engine",
            "detect snapshot should propagate the selected engine path");
    require(runtime.at("model_id").get<std::string>() ==
                build_model_id_from_path("/models/global.engine"),
            "detect snapshot model_id should match build_model_id_from_path");
    require(runtime.at("gpu_id").get<int>() == 1,
            "detect snapshot should propagate gpu_id");
}

void test_detect_model_snapshot_per_camera_override_and_disabled()
{
    const CameraParams camera_params = make_camera_params();
    CameraEachSelect camera_select;
    camera_select.yolo = true;
    camera_select.yolo_model = "/models/override.engine";

    const nlohmann::json overridden = build_gui_detect_model_snapshot(
        camera_params, camera_select, "/models/global.engine");
    require(overridden.at("runtime").at("engine_path").get<std::string>() ==
                "/models/override.engine",
            "per-camera yolo model should override the global selection");

    camera_select.yolo = false;
    const nlohmann::json disabled = build_gui_detect_model_snapshot(
        camera_params, camera_select, "/models/global.engine");
    require(!disabled.at("enabled").get<bool>(), "detect snapshot should be disabled");
    require(disabled.at("runtime").at("backend").get<std::string>() == "none",
            "disabled detect snapshot should have backend none");
    require(disabled.at("runtime").at("engine_path").get<std::string>().empty(),
            "disabled detect snapshot should have empty engine path");
    require(disabled.at("runtime").at("model_id").get<std::string>() == "none",
            "disabled detect snapshot should have model_id none");
}

void test_crop_output_snapshot_enabled()
{
    ScopedEnv pool_env("ORANGE_CROP_FRAME_POOL_SIZE");
    ScopedEnv preview_env("ORANGE_CROP_PREVIEW_MAX_FPS");
    pool_env.Set("48");
    preview_env.Set("17");

    const CameraParams camera_params = make_camera_params();
    CameraEachSelect camera_select;
    camera_select.crop_and_encode = true;

    const nlohmann::json snapshot =
        build_gui_crop_output_snapshot(camera_params, camera_select, 512);

    require(snapshot.at("schema_version").get<int>() == 1,
            "crop snapshot schema_version should be 1");
    require(snapshot.at("enabled").get<bool>(), "crop snapshot should be enabled");
    require(snapshot.at("mode").get<std::string>() == "yolo_centered_square",
            "enabled crop snapshot mode should be yolo_centered_square");
    const nlohmann::json& runtime = snapshot.at("runtime");
    require(runtime.at("worker").get<std::string>() == "CropAndEncodeWorker",
            "crop snapshot should name CropAndEncodeWorker");
    require(runtime.at("crop_size_px").get<int>() == sanitize_camera_crop_size_px(512),
            "crop snapshot should sanitize crop size");
    require(runtime.at("crop_frame_pool_size").get<int>() == 48,
            "crop snapshot should resolve pool size from environment");
    require(runtime.at("preview_max_fps").get<int>() ==
                sanitize_camera_crop_preview_max_fps(17),
            "crop snapshot should resolve preview max fps from environment");
    require(runtime.at("frame_rate").get<unsigned int>() == 250u,
            "crop snapshot should propagate frame rate");
    const nlohmann::json& files = runtime.at("files");
    require(files.at("video").get<std::string>() == "Cam700123_crop.mp4",
            "crop snapshot should derive video file name from serial");
    require(files.at("metadata").get<std::string>() == "Cam700123_crop_meta.csv",
            "crop snapshot should derive metadata file name from serial");
    require(files.at("keyframes").get<std::string>() == "Cam700123_crop_keyframe.json",
            "crop snapshot should derive keyframe file name from serial");
}

void test_crop_output_snapshot_pool_size_fallback_and_disabled()
{
    ScopedEnv pool_env("ORANGE_CROP_FRAME_POOL_SIZE");
    ScopedEnv preview_env("ORANGE_CROP_PREVIEW_MAX_FPS");
    pool_env.Set("not-a-number");

    const CameraParams camera_params = make_camera_params();
    CameraEachSelect camera_select;
    camera_select.crop_and_encode = true;

    const nlohmann::json enabled =
        build_gui_crop_output_snapshot(camera_params, camera_select, 512);
    require(enabled.at("runtime").at("crop_frame_pool_size").get<int>() ==
                CropProducer::kDefaultCropFramePoolSize,
            "invalid pool size env should fall back to the default");

    camera_select.crop_and_encode = false;
    const nlohmann::json disabled =
        build_gui_crop_output_snapshot(camera_params, camera_select, 512);
    require(!disabled.at("enabled").get<bool>(), "crop snapshot should be disabled");
    require(disabled.at("mode").get<std::string>() == "disabled",
            "disabled crop snapshot mode should be disabled");
    require(disabled.at("runtime").at("width").get<int>() == 0,
            "disabled crop snapshot width should be 0");
    require(disabled.at("runtime").at("files").is_object() &&
                disabled.at("runtime").at("files").empty(),
            "disabled crop snapshot should have no files");
}

void test_pose_model_snapshot()
{
    ScopedEnv engine_env("ORANGE_POSE_ENGINE_PATH");
    ScopedEnv skeleton_id_env("ORANGE_POSE_SKELETON_ID");
    ScopedEnv skeleton_path_env("ORANGE_POSE_SKELETON_PATH");
    engine_env.Set("/models/pose.engine");
    skeleton_id_env.Set("mouse20");
    skeleton_path_env.Set("/models/mouse20.json");

    const CameraParams camera_params = make_camera_params();
    CameraEachSelect camera_select;
    camera_select.pose = true;

    const nlohmann::json snapshot =
        build_gui_pose_model_snapshot(camera_params, camera_select);

    require(snapshot.at("enabled").get<bool>(), "pose snapshot should be enabled");
    const nlohmann::json& runtime = snapshot.at("runtime");
    require(runtime.at("worker").get<std::string>() == "PoseWorker",
            "pose snapshot should name PoseWorker");
    require(runtime.at("engine_path").get<std::string>() == "/models/pose.engine",
            "pose snapshot should propagate engine path from environment");
    require(runtime.at("model_id").get<std::string>() ==
                build_model_id_from_path("/models/pose.engine"),
            "pose snapshot model_id should match build_model_id_from_path");
    require(runtime.at("skeleton_id").get<std::string>() == "mouse20",
            "pose snapshot should propagate skeleton id from environment");
    require(runtime.at("skeleton_path").get<std::string>() == "/models/mouse20.json",
            "pose snapshot should propagate skeleton path from environment");
    require(runtime.at("files").at("perf").get<std::string>() ==
                "Cam700123_pose_perf.csv",
            "pose snapshot should derive perf file name from serial");

    camera_select.pose = false;
    const nlohmann::json disabled =
        build_gui_pose_model_snapshot(camera_params, camera_select);
    require(!disabled.at("enabled").get<bool>(), "pose snapshot should be disabled");
    require(disabled.at("runtime").at("skeleton_id").get<std::string>() == "none",
            "disabled pose snapshot skeleton_id should be none");
}

void test_spatial_calibration_artifact_resolution()
{
    require(spatial_calibration_artifact_env_name("700123") ==
                "ORANGE_SPATIAL_CALIBRATION_ARTIFACT_700123",
            "artifact env name should append the camera serial");

    ScopedEnv artifact_env("ORANGE_SPATIAL_CALIBRATION_ARTIFACT_700123");
    require(resolve_gui_spatial_calibration_artifact_path("700123").empty(),
            "unset artifact env should resolve to an empty path");

    artifact_env.Set("/artifacts/cam700123_calibration.json");
    require(resolve_gui_spatial_calibration_artifact_path("700123") ==
                "/artifacts/cam700123_calibration.json",
            "set artifact env should resolve to its value");

    require(resolve_gui_spatial_calibration_artifact_path("").empty(),
            "empty serial should resolve to an empty path");
}

void test_source_version_snapshot_v2()
{
    const nlohmann::json source = orange_source_version_snapshot();
    require(source.value("schema_version", 0) == 2, "source_version is v2");
    require(source.contains("build") && source["build"].is_object(), "build stamp block present");
    const nlohmann::json& build = source["build"];
    // The test binary is built from a git checkout, so the stamp is available.
    require(build.value("available", false), "build stamp available in a git build");
    require(build.value("commit", std::string()).size() == 40, "build commit is a full sha");
    require(source.value("provenance", std::string()) == "build_stamp", "provenance is the build stamp");
    require(source.value("commit", std::string()) == build.value("commit", std::string()),
            "top-level commit describes the binary");
    require(source.value("commit_short", std::string()) == build.value("commit_short", std::string()),
            "top-level commit_short describes the binary");
    require(source.contains("worktree_state"), "worktree_state present");
    // Run from targets/release inside the tree, so the worktree is found through the executable.
    require(source["worktree_state"].contains("path"), "worktree found from the executable");
    require(source["worktree_state"].contains("matches_build"), "matches_build reported");
    require(source.contains("install") && source["install"].is_null(),
            "not an /opt release: install is null");
}

void test_gui_camera_has_acquisition_work()
{
    CameraEachSelect camera_select;
    camera_select.stream_on = false;
    require(!gui_camera_has_acquisition_work(camera_select),
            "idle camera should have no acquisition work");

    camera_select.stream_on = true;
    require(gui_camera_has_acquisition_work(camera_select),
            "streaming camera should have acquisition work");

    camera_select.stream_on = false;
    camera_select.record = true;
    require(gui_camera_has_acquisition_work(camera_select),
            "recording camera should have acquisition work");

    camera_select.record = false;
    camera_select.frame_save_state = State_Write_New_Frame;
    require(gui_camera_has_acquisition_work(camera_select),
            "frame-saving camera should have acquisition work");
}

void test_citrus_runtime_geometry_unavailable_is_nonblocking()
{
    ScopedEnv socket_env("ORANGE_CITRUS_PROJECTION_SNAPSHOT_SOCKET");
    const std::string unique_suffix = std::to_string(static_cast<long long>(getpid()));
    socket_env.Set("/tmp/orange_missing_citrus_daily_" + unique_suffix + ".sock");

    const std::filesystem::path recording_folder =
        std::filesystem::temp_directory_path() /
        ("orange_recording_snapshot_daily_" + unique_suffix);
    std::filesystem::remove_all(recording_folder);
    std::filesystem::create_directories(recording_folder);
    {
        std::ofstream output(recording_folder / "recording_snapshot.json");
        output << nlohmann::json{{"schema_version", 2}}.dump(2) << '\n';
    }

    update_gui_citrus_runtime_geometry_snapshot(recording_folder.string());

    nlohmann::json snapshot;
    {
        std::ifstream input(recording_folder / "recording_snapshot.json");
        input >> snapshot;
    }
    const auto& citrus = snapshot.at("citrus_runtime_geometry");
    require(citrus.at("capture_status").get<std::string>() == "unavailable",
            "missing Citrus must be recorded explicitly as unavailable");
    require(!citrus.at("recording_blocked_by_capture_failure").get<bool>(),
            "missing Citrus must not block recording");
    require(citrus.at("daily_registration_optional").get<bool>(),
            "daily registration must remain optional");
    require(citrus.at("mode").get<std::string>() == "unknown",
            "unavailable Citrus must not fabricate a runtime mode");
    require(citrus.at("daily_registration_status").get<std::string>() ==
                "unavailable",
            "unavailable Citrus must use the unavailable daily status");

    std::filesystem::remove_all(recording_folder);
}

void test_recording_geometry_assets_materialize_exact_scoped_sources()
{
    ScopedEnv image_copy_env("ORANGE_RECORDING_GEOMETRY_COPY_IMAGES");
    const std::string suffix = std::to_string(static_cast<long long>(getpid()));
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() /
        ("orange_recording_geometry_assets_" + suffix);
    std::filesystem::remove_all(root);
    const std::filesystem::path sources = root / "sources";
    const std::filesystem::path recording = root / "recording";
    const std::filesystem::path recording_with_images =
        root / "recording_with_images";
    std::filesystem::create_directories(recording);
    std::filesystem::create_directories(recording_with_images);
    write_exact_fixture(
        recording / "recording_snapshot.json",
        nlohmann::json{{"schema_version", 2}}.dump(2) + "\n");
    write_exact_fixture(
        recording_with_images / "recording_snapshot.json",
        nlohmann::json{{"schema_version", 2}}.dump(2) + "\n");

    const std::filesystem::path homography_candidate =
        sources / "homography" / "candidate.json";
    const std::filesystem::path homography_yaml =
        sources / "homography" / "homography.yml";
    const std::filesystem::path homography_overlay =
        sources / "homography" / "detection_overlay.png";
    const std::filesystem::path homography_capture =
        sources / "homography_capture.png";
    write_exact_fixture(homography_overlay, "fake homography overlay\n");
    write_exact_fixture(homography_capture, "fake homography capture\n");
    write_exact_fixture(
        homography_candidate,
        nlohmann::json{
            {"schema_id", "citrus.calibration.homography_candidate"},
            {"debug_outputs", {{"detection_overlay", "detection_overlay.png"}}},
            {"source", {{"image_path", homography_capture.string()}}},
        }.dump(2) + "\n");
    write_exact_fixture(homography_yaml, "homography_matrix: [1, 0, 0]\n");
    const std::filesystem::path homography_active =
        sources / "homography_active.json";
    const nlohmann::json homography_active_json = {
        {"schema_id", "citrus.calibration.active_homography"},
        {"schema_version", 1},
        {"status", "accepted"},
        {"candidate_json_path", homography_candidate.string()},
        {"candidate_json_checksum", sha256_fixture(homography_candidate)},
        {"homography_yaml_path", homography_yaml.string()},
        {"homography_yaml_checksum", sha256_fixture(homography_yaml)},
    };
    write_exact_fixture(
        homography_active, homography_active_json.dump(2) + "  \n");

    const std::filesystem::path scale_candidate =
        sources / "scale" / "candidate.json";
    const std::filesystem::path scale_overlay =
        sources / "scale" / "overlay.png";
    const std::filesystem::path scale_capture =
        sources / "scale_capture.png";
    const std::filesystem::path scale_observation =
        sources / "scale" / "observation.json";
    write_exact_fixture(scale_candidate, nlohmann::json{
        {"schema_id", "citrus.calibration.projected_surface_scale_candidate"},
    }.dump(2) + "\n");
    write_exact_fixture(scale_overlay, "fake scale overlay\n");
    write_exact_fixture(scale_capture, "fake scale capture\n");
    write_exact_fixture(
        scale_observation,
        nlohmann::json{
            {"schema_id", "orange.calibration.projected_surface_scale_observation"},
            {"artifact_paths", {{"overlay_png", scale_overlay.string()}}},
            {"source_capture", {{"image_path", scale_capture.string()}}},
        }.dump(2) + "\n");
    const std::filesystem::path scale_active = sources / "scale_active.json";
    const nlohmann::json scale_active_json = {
        {"schema_id", "citrus.calibration.active_projected_surface_scale"},
        {"schema_version", 1},
        {"status", "accepted"},
        {"candidate_json_path", scale_candidate.string()},
        {"candidate_json_checksum", sha256_fixture(scale_candidate)},
        {"source_observation", {
            {"path", scale_observation.string()},
            {"sha256", sha256_fixture(scale_observation)},
        }},
    };
    write_exact_fixture(scale_active, scale_active_json.dump(2) + "\n");

    const std::filesystem::path spatial = sources / "spatial_cam1";
    write_exact_fixture(
        spatial / "manifest.json",
        nlohmann::json{
            {"schema_id", "orange.calibration.manifest"},
            {"summary", {
                {"camera_serial", "cam1"},
                {"arena_id", "arena_1"},
            }},
        }.dump(2) + "\n");
    write_exact_fixture(spatial / "measurement.json", "{\"measurement\":1}\n");
    write_exact_fixture(
        spatial / "arena_layout_runtime.json", "{\"arena_runtime\":1}\n");
    write_exact_fixture(
        spatial / "dish_mask_runtime.json", "{\"dish_runtime\":1}\n");
    write_exact_fixture(spatial / "accepted_overlay.png", "fake rim overlay\n");

    const std::filesystem::path tank_design = sources / "palm1.json";
    write_exact_fixture(
        tank_design,
        nlohmann::json{
            {"schema_id", "citrus.tank_design_spec"},
            {"schema_version", 1},
            {"tank_design_id", "palm1"},
            {"dimensions", {{"inner_diameter_mm", 80.0}}},
        }.dump(2) + "\n");

    const std::filesystem::path daily_selection =
        sources / "daily_registration" / "runtime_selection.json";
    const std::filesystem::path daily_registration =
        sources / "daily_registration" / "registration.json";
    const std::filesystem::path daily_candidate =
        sources / "daily_registration" / "candidate.json";
    const std::filesystem::path rim_root =
        sources / "daily_registration" / "rim_cam1";
    const std::filesystem::path rim_observation = rim_root / "observation.json";
    const std::filesystem::path rim_manifest = rim_root / "manifest.json";
    const std::filesystem::path rim_image_set = rim_root / "image_set.json";
    const std::filesystem::path rim_spatial_export =
        rim_root / "exports" / "spatial_dish_mask_runtime_v1.json";
    const std::filesystem::path rim_palette_export =
        rim_root / "exports" / "palette_dish_mask_v2.json";
    const std::filesystem::path rim_review =
        rim_root / "overlays" / "top_rim_fit.png";
    const std::filesystem::path rim_valid =
        rim_root / "overlays" / "valid_detection_region.png";
    const std::filesystem::path rim_hough =
        rim_root / "overlays" / "registration_hough_overlay.png";
    const std::filesystem::path rim_source =
        rim_root / "captures" / "source_frame.png";
    write_exact_fixture(daily_selection, "{\"mode\":\"selected_daily_registration\"}\n");
    write_exact_fixture(daily_registration, "{\"registration_id\":\"dailyreg1\"}\n");
    write_exact_fixture(daily_candidate, "{\"candidate_id\":\"dailycandidate1\"}\n");
    const nlohmann::json accepted_inner_rim = {
        {"coordinate_space", "camera_native_pixels"},
        {"target_plane", "dish_top_rim"},
        {"geometry", {
            {"type", "circle"},
            {"center_px", {{"x", 2200.5}, {"y", 2210.25}}},
            {"radius_px", 2100.0}}}};
    const nlohmann::json accepted_mask = {
        {"shape", "circle"},
        {"coordinate_space", "camera_native_pixels"},
        {"center_px", {{"x", 2200.5}, {"y", 2210.25}}},
        {"radius_px", 2117.0}};
    const nlohmann::json valid_detection_region = {
        {"coordinate_space", "camera_native_pixels"},
        {"purpose", "bounding_box_centroid_detection_gating"},
        {"offset_direction", "outward"},
        {"geometry", {
            {"type", "circle"},
            {"center_px", {{"x", 2200.5}, {"y", 2210.25}}},
            {"radius_px", 2117.0}}}};
    write_exact_fixture(rim_observation, nlohmann::json{
        {"schema_id", "orange.calibration.dish_top_rim_observation"},
        {"schema_version", orange::calibration::kDishTopRimObservationSchemaVersion},
        {"artifact_id", "dishrim_cam1"},
        {"camera", {{"serial", "cam1"}, {"width", 4512}, {"height", 4512}}},
        {"accepted_inner_rim_boundary", accepted_inner_rim},
        {"accepted_mask", accepted_mask},
        {"valid_detection_region", valid_detection_region},
        {"operator_review", {{"accepted", true}}},
    }.dump(2) + "\n");
    write_exact_fixture(rim_image_set, "{\"purpose\":\"dish_top_rim_observation\"}\n");
    write_exact_fixture(rim_spatial_export, "{\"enabled\":true,\"schema_version\":1}\n");
    write_exact_fixture(rim_palette_export, "{\"version\":\"2.0\",\"shape\":\"circle\"}\n");
    write_exact_fixture(rim_review, "fake top rim review\n");
    write_exact_fixture(rim_valid, "fake valid detection overlay\n");
    write_exact_fixture(rim_hough, "fake hough overlay\n");
    write_exact_fixture(rim_source, "fake source frame\n");
    write_exact_fixture(rim_manifest, nlohmann::json{
        {"schema_id", "orange.calibration.manifest"},
        {"artifact_id", "dishrim_cam1"},
        {"files", {
            {"image_set_json", "image_set.json"},
            {"spatial_dish_mask_runtime_v1",
             "exports/spatial_dish_mask_runtime_v1.json"},
            {"palette_dish_mask_v2", "exports/palette_dish_mask_v2.json"}}},
    }.dump(2) + "\n");
    write_exact_fixture(sources / "unrelated.json", "{\"must_not_copy\":true}\n");

    const nlohmann::json daily_camera_contract = {
        {"camera_serial", "cam1"},
        {"arena_id", "arena_1"},
        {"status", "resolved"},
        {"rim_observation", {
            {"source_path", rim_observation.string()},
            {"sha256", sha256_fixture(rim_observation)}}},
        {"compact_artifacts", {
            {"manifest", {
                {"source_path", rim_manifest.string()},
                {"sha256", sha256_fixture(rim_manifest)}}},
            {"image_set", {
                {"source_path", rim_image_set.string()},
                {"sha256", sha256_fixture(rim_image_set)}}},
            {"spatial_dish_mask_runtime_v1", {
                {"source_path", rim_spatial_export.string()},
                {"sha256", sha256_fixture(rim_spatial_export)}}},
            {"palette_dish_mask_v2", {
                {"source_path", rim_palette_export.string()},
                {"sha256", sha256_fixture(rim_palette_export)}}}}},
        {"optional_evidence", {
            {"review_overlay", {
                {"source_path", rim_review.string()},
                {"declared_checksum", fnv1a64_fixture(rim_review)}}},
            {"valid_detection_overlay", {
                {"source_path", rim_valid.string()},
                {"declared_checksum", fnv1a64_fixture(rim_valid)}}},
            {"registration_hough_overlay", {
                {"source_path", rim_hough.string()},
                {"declared_checksum", fnv1a64_fixture(rim_hough)}}},
            {"source_frame", {
                {"source_path", rim_source.string()},
                {"declared_checksum", fnv1a64_fixture(rim_source)}}}}},
        {"recording_snapshot_entry", {
            {"artifact_id", "dishrim_cam1"},
            {"artifact_schema_id",
             "orange.calibration.dish_top_rim_observation"},
            {"artifact_schema_version", 2},
            {"camera_serial", "cam1"},
            {"arena_id", "arena_1"},
            {"coordinate_space", "camera_native_pixels"},
            {"accepted_inner_rim_boundary", accepted_inner_rim},
            {"accepted_mask", accepted_mask},
            {"valid_detection_region", valid_detection_region},
            {"source", {
                {"path", rim_observation.string()},
                {"sha256", sha256_fixture(rim_observation)}}},
            {"available_for_downstream_detection_gating", true},
            {"active_in_orange_live_detection_pipeline", false},
            {"gating_semantics",
             "bounding_box_centroid_inside_valid_detection_region"}}}};
    const nlohmann::json daily_geometry_contract = {
        {"schema_id", "orange.recording.daily_registration_geometry"},
        {"schema_version", 2},
        {"status", "selected_resolved"},
        {"mode", "selected_daily_registration"},
        {"registration_id", "dailyreg1"},
        {"runtime_selection", {
            {"source_path", daily_selection.string()},
            {"sha256", sha256_fixture(daily_selection)}}},
        {"registration", {
            {"source_path", daily_registration.string()},
            {"sha256", sha256_fixture(daily_registration)}}},
        {"candidate", {
            {"source_path", daily_candidate.string()},
            {"sha256", sha256_fixture(daily_candidate)}}},
        {"cameras", {{"cam1", daily_camera_contract}}}};

    const nlohmann::json contract = {
        {"schema_id", "orange.recording.geometry_contract"},
        {"schema_version", orange::recording_geometry::kRecordingGeometryContractSchemaVersion},
        {"captured_at_utc", "2026-07-21T12:00:00Z"},
        {"status", "resolved"},
        {"recording_policy", {{"recording_blocked", false}}},
        {"selection", {{"selected_canvas_name", "shadow"}}},
        {"sources", nlohmann::json::object()},
        {"daily_registration_geometry", daily_geometry_contract},
        {"cameras", {{"cam1", {
            {"camera_serial", "cam1"},
            {"arena_id", "arena_1"},
            {"status", "resolved"},
            {"tank_design", {{"tank_design_id", "palm1"}}},
            {"projection_geometry", {
                {"status", "resolved"},
                {"homography", {
                    {"source_path", homography_active.string()},
                    {"source_sha256", sha256_fixture(homography_active)},
                    {"active_pointer_snapshot", homography_active_json},
                }},
                {"scale_models", {{"projected_surface", {
                    {"source_path", scale_active.string()},
                    {"source_sha256", sha256_fixture(scale_active)},
                    {"active_pointer_snapshot", scale_active_json},
                }}}},
            }},
            {"orange_spatial_calibration", {
                {"status", "resolved"},
                {"source_artifact_dir", spatial.string()},
                {"runtime", {{"dish_mask", {{"status", "resolved"}}}}},
            }},
        }}}},
        {"tank_designs", {{"palm1", {
            {"status", "resolved"},
            {"artifact", {
                {"source_path", tank_design.string()},
                {"sha256", sha256_fixture(tank_design)},
                {"snapshot", nlohmann::json::object()},
            }},
        }}}},
        {"warnings", nlohmann::json::array()},
        {"errors", nlohmann::json::array()},
    };

    std::string write_error;
    require(
        write_recording_geometry_contract(
            recording.string(), contract, &write_error),
        "compact geometry asset materialization should succeed: " + write_error);
    const nlohmann::json written_contract = nlohmann::json::parse(
        read_exact_fixture(recording / "recording_geometry_contract.json"));
    const nlohmann::json compact_reference =
        written_contract.at("materialized_assets");
    require(compact_reference.at("status") == "complete",
            "all compact geometry assets should materialize completely");
    const nlohmann::json compact_manifest = nlohmann::json::parse(
        read_exact_fixture(recording / "recording_geometry_assets" / "manifest.json"));
    require(compact_manifest.at("materialized_file_count") == 19,
            "compact bundle should contain static geometry plus eight daily-registration files");
    require(compact_manifest.at("optional_image_evidence_status") == "not_requested",
            "large image evidence should be off by default");
    require(!std::filesystem::exists(
                recording / "recording_geometry_assets" / "cameras" /
                "Camcam1" / "spatial" / "evidence"),
            "default materialization should not copy optional image evidence");
    require(
        read_exact_fixture(
            recording / "recording_geometry_assets" / "cameras" /
            "Camcam1" / "projection" / "homography_active.json") ==
            read_exact_fixture(homography_active),
        "materialized homography pointer must preserve exact source bytes");
    require(read_exact_fixture(
                recording / "recording_geometry_assets" / "tank_designs" /
                "palm1.json") == read_exact_fixture(tank_design),
            "materialized tank definition must preserve exact source bytes");
    require(read_exact_fixture(
                recording / "recording_geometry_assets" / "cameras" /
                "Camcam1" / "daily_registration" / "rim_observation" /
                "observation.json") == read_exact_fixture(rim_observation),
            "recording must retain exact schema-v2 daily rim observation bytes");
    for (const auto& file : compact_manifest.at("files")) {
        require(file.at("source_path") !=
                    (sources / "unrelated.json").string(),
                "unreferenced source files must not enter the recording bundle");
    }
    nlohmann::json snapshot = nlohmann::json::parse(
        read_exact_fixture(recording / "recording_snapshot.json"));
    require(snapshot.at("recording_geometry_contract").at(
                "materialized_assets").at("sha256") ==
                compact_reference.at("sha256"),
            "recording snapshot should carry the exact asset-manifest reference");
    const auto& snapshot_rim = snapshot.at("calibrations").at("cam1").at(
        "dish_top_rim_observation");
    require(snapshot_rim.at("valid_detection_region").at("geometry").at(
                "radius_px") == 2117.0,
            "recording snapshot must directly expose the outward centroid gate");
    require(snapshot_rim.at("recording_local_assets").at(
                "observation_relative_path") ==
                "recording_geometry_assets/cameras/Camcam1/daily_registration/rim_observation/observation.json",
            "snapshot mask must point to its recording-local exact-byte observation");
    const std::string first_contract_bytes = read_exact_fixture(
        recording / "recording_geometry_contract.json");
    require(write_recording_geometry_contract(
                recording.string(), contract, &write_error),
            "an identical retry should safely reuse the verified asset bundle");
    require(read_exact_fixture(recording / "recording_geometry_contract.json") ==
                first_contract_bytes,
            "an identical retry must preserve the immutable contract bytes");

    image_copy_env.Set("1");
    require(write_recording_geometry_contract(
                recording_with_images.string(), contract, &write_error),
            "opt-in image evidence materialization should succeed: " + write_error);
    const nlohmann::json image_manifest = nlohmann::json::parse(
        read_exact_fixture(
            recording_with_images / "recording_geometry_assets" / "manifest.json"));
    require(image_manifest.at("optional_image_evidence_status") == "complete",
            "all requested image evidence should materialize");
    require(image_manifest.at("optional_requested_file_count").get<int>() >= 5,
            "image evidence should include calibration captures and overlays");
    require(std::filesystem::exists(
                recording_with_images / "recording_geometry_assets" /
                "cameras" / "Camcam1" / "spatial" / "evidence" /
                "accepted_overlay.png"),
            "opt-in materialization should copy the spatial evidence image");
    require(std::filesystem::exists(
                recording_with_images / "recording_geometry_assets" /
                "cameras" / "Camcam1" / "daily_registration" /
                "rim_observation" / "evidence" /
                "valid_detection_region.png"),
            "opt-in materialization should copy daily mask review evidence");
    bool found_fnv_verified_daily_overlay = false;
    for (const auto& file : image_manifest.at("files")) {
        if (file.at("role") == "daily_rim_valid_detection_overlay") {
            found_fnv_verified_daily_overlay =
                file.at("declared_checksum_algorithm") == "fnv1a64" &&
                file.at("declared_checksum_verified").get<bool>();
        }
    }
    require(found_fnv_verified_daily_overlay,
            "daily review evidence must verify its declared FNV-1a checksum");

    const nlohmann::json live_targets = nlohmann::json::array({{
        {"camera_id", "cam1"}, {"arena_id", "arena_1"},
        {"registration_path", daily_registration.string()},
        {"registration_sha256", sha256_fixture(daily_registration)},
        {"applied", true}}});
    const nlohmann::json live_daily_runtime = {
        {"mode", "selected_daily_registration"},
        {"daily_registration_status", "selected_valid"},
        {"targets", live_targets}};
    const nlohmann::json live_runtime = {
        {"schema_id", "orange.recording.citrus_runtime_geometry"},
        {"schema_version", 1},
        {"capture_status", "captured"},
        {"daily_registration", {{"runtime", live_daily_runtime}}}};
    require(update_recording_snapshot_citrus_runtime_geometry(
                recording.string(), live_runtime),
            "runtime geometry should update the direct registered-mask view");
    snapshot = nlohmann::json::parse(
        read_exact_fixture(recording / "recording_snapshot.json"));
    require(snapshot.at("calibrations").at("cam1").at(
                "dish_top_rim_observation").at(
                "citrus_runtime_application").at(
                "selected_daily_registration_applied_by_citrus").get<bool>(),
            "exact live registration identity must mark the persisted mask applied");
    require(snapshot.at("citrus_runtime_geometry").at(
                "registered_dish_masks").at("cam1").at(
                "valid_detection_region").at("geometry").at(
                "radius_px") == 2117.0,
            "runtime snapshot must expose the exact per-camera registered mask");

    std::filesystem::remove_all(root);
}

void test_recording_geometry_asset_failure_is_nonblocking()
{
    ScopedEnv image_copy_env("ORANGE_RECORDING_GEOMETRY_COPY_IMAGES");
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() /
        ("orange_recording_geometry_asset_failure_" +
         std::to_string(static_cast<long long>(getpid())));
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "recording");
    write_exact_fixture(
        root / "recording" / "recording_snapshot.json",
        nlohmann::json{{"schema_version", 2}}.dump(2) + "\n");
    const std::filesystem::path tank = root / "palm1.json";
    write_exact_fixture(tank, "{\"tank_design_id\":\"palm1\"}\n");
    const nlohmann::json contract = {
        {"schema_id", "orange.recording.geometry_contract"},
        {"schema_version", orange::recording_geometry::kRecordingGeometryContractSchemaVersion},
        {"status", "resolved"},
        {"recording_policy", {{"recording_blocked", false}}},
        {"cameras", nlohmann::json::object()},
        {"tank_designs", {{"palm1", {
            {"status", "resolved"},
            {"artifact", {
                {"source_path", tank.string()},
                {"sha256", "sha256:" + std::string(64, '0')},
            }},
        }}}},
        {"warnings", nlohmann::json::array()},
    };
    std::string error;
    require(write_recording_geometry_contract(
                (root / "recording").string(), contract, &error),
            "asset checksum failure must not block contract persistence: " + error);
    const nlohmann::json written = nlohmann::json::parse(read_exact_fixture(
        root / "recording" / "recording_geometry_contract.json"));
    require(written.at("status") == "resolved",
            "asset-copy failure must not rewrite numerical geometry status");
    require(written.at("materialized_assets").at("status") == "partial",
            "asset-copy failure should be explicit as a partial bundle");
    const nlohmann::json manifest = nlohmann::json::parse(read_exact_fixture(
        root / "recording" / "recording_geometry_assets" / "manifest.json"));
    require(manifest.at("required_failure_count") == 1,
            "checksum failure should be counted in the asset manifest");
    require(manifest.at("materialized_file_count") == 0,
            "checksum-mismatched source bytes must not be copied");
    require(!written.at("recording_policy").at("recording_blocked").get<bool>(),
            "optional geometry assets must preserve non-blocking recording policy");

    const std::filesystem::path malformed_recording = root / "malformed_recording";
    std::filesystem::create_directories(malformed_recording);
    write_exact_fixture(
        malformed_recording / "recording_snapshot.json",
        nlohmann::json{{"schema_version", 2}}.dump(2) + "\n");
    nlohmann::json malformed_contract = contract;
    malformed_contract["tank_designs"]["palm1"]["artifact"]["source_path"] = 17;
    require(write_recording_geometry_contract(
                malformed_recording.string(), malformed_contract, &error),
            "malformed optional asset metadata must not block contract persistence");
    const nlohmann::json malformed_written = nlohmann::json::parse(
        read_exact_fixture(
            malformed_recording / "recording_geometry_contract.json"));
    require(malformed_written.at("materialized_assets").at("status") ==
                "unavailable",
            "materialization exceptions should become explicit unavailable status");
    require(malformed_written.at("materialized_assets").at("reason") ==
                "materialization_exception",
            "materialization exception status should retain its reason");
    std::filesystem::remove_all(root);
}

void test_standalone_physical_registration_recording_materialization()
{
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() /
        ("orange_recording_physical_materialization_" +
         std::to_string(static_cast<long long>(getpid())));
    std::filesystem::remove_all(root);
    const std::filesystem::path sources = root / "sources";
    const std::filesystem::path recording = root / "recording";
    std::filesystem::create_directories(recording);
    write_exact_fixture(
        recording / "recording_snapshot.json",
        nlohmann::json{{"schema_version", 2}}.dump(2) + "\n");
    const std::filesystem::path pointer = sources / "active.json";
    const std::filesystem::path observation = sources / "observation.json";
    const std::filesystem::path manifest = sources / "manifest.json";
    const std::filesystem::path image_set = sources / "image_set.json";
    const std::filesystem::path spatial_export =
        sources / "spatial_dish_mask_runtime_v1.json";
    const std::filesystem::path palette_export =
        sources / "palette_dish_mask_v2.json";
    write_exact_fixture(pointer, "{\"status\":\"selected\"}\n");
    write_exact_fixture(observation, "{\"artifact_id\":\"rim_physical\"}\n");
    write_exact_fixture(manifest, "{\"status\":\"complete\"}\n");
    write_exact_fixture(image_set, "{\"schema_version\":2}\n");
    write_exact_fixture(spatial_export, "{\"schema_version\":1}\n");
    write_exact_fixture(palette_export, "{\"schema_version\":2}\n");

    const nlohmann::json snapshot_entry = {
        {"artifact_id", "rim_physical"},
        {"artifact_schema_id", "orange.calibration.dish_top_rim_observation"},
        {"artifact_schema_version", 2},
        {"camera_serial", "cam1"},
        {"arena_id", ""},
        {"coordinate_space", "camera_native_pixels"},
        {"accepted_inner_rim_boundary", {
            {"coordinate_space", "camera_native_pixels"},
            {"target_plane", "dish_top_rim"},
            {"geometry", {
                {"type", "circle"},
                {"center_px", {{"x", 2250.0}, {"y", 2255.0}}},
                {"radius_px", 2100.0},
            }},
        }},
        {"accepted_mask", {
            {"shape", "circle"},
            {"coordinate_space", "camera_native_pixels"},
            {"center_px", {{"x", 2250.0}, {"y", 2255.0}}},
            {"radius_px", 2105.0},
        }},
        {"valid_detection_region", {
            {"coordinate_space", "camera_native_pixels"},
            {"purpose", "bounding_box_centroid_detection_gating"},
            {"offset_direction", "outward"},
            {"geometry", {
                {"type", "circle"},
                {"center_px", {{"x", 2250.0}, {"y", 2255.0}}},
                {"radius_px", 2105.0},
            }},
        }},
        {"operator_review", {{"accepted", true}}},
        {"source", {
            {"path", observation.string()},
            {"sha256", sha256_fixture(observation)},
            {"intended_recording_relative_path",
             "recording_geometry_assets/cameras/Camcam1/physical_registration/observation.json"},
        }},
        {"available_for_downstream_detection_gating", true},
        {"active_in_orange_live_detection_pipeline", true},
        {"orange_live_detection_pipeline_mode", "gate_and_input_mask"},
        {"active_in_orange_neural_input_mask", true},
        {"gating_semantics",
         "bounding_box_centroid_inside_valid_detection_region"},
    };
    const auto source = [](const std::filesystem::path& path) {
        return nlohmann::json{
            {"source_path", path.string()},
            {"sha256", sha256_fixture(path)},
        };
    };
    const nlohmann::json camera_physical = {
        {"camera_serial", "cam1"},
        {"status", "selected_resolved"},
        {"mode", "selected_physical_registration"},
        {"recording_blocked", false},
        {"artifact_id", "rim_physical"},
        {"active_pointer", source(pointer)},
        {"observation", source(observation)},
        {"manifest", source(manifest)},
        {"compact_artifacts", {
            {"image_set", source(image_set)},
            {"spatial_dish_mask_runtime_v1", source(spatial_export)},
            {"palette_dish_mask_v2", source(palette_export)},
        }},
        {"recording_snapshot_entry", snapshot_entry},
    };
    nlohmann::json contract = {
        {"schema_id", "orange.recording.geometry_contract"},
        {"schema_version", orange::recording_geometry::kRecordingGeometryContractSchemaVersion},
        {"status", "orange_only"},
        {"recording_policy", {{"recording_blocked", false}}},
        {"cameras", {{"cam1", {
            {"camera_serial", "cam1"},
            {"status", "not_configured"},
            {"physical_registration", camera_physical},
            {"projection_registration", {{"status", "not_applicable"}}},
        }}}},
        {"physical_registration_geometry", {
            {"status", "selected_resolved"},
            {"cameras", {{"cam1", camera_physical}}},
        }},
        {"warnings", nlohmann::json::array()},
    };
    // An armed gate_and_input_mask record, as the GUI writes it (spatial_mask_arm_record.h).
    {
        orange::analytics_mask::ArmRecord arm = orange::analytics_mask::gui_arm_record(
            orange::analytics_mask::Mode::kGateAndInputMask, "gui", 0.0f, 750);
        arm.status = "armed";
        arm.armed_camera_count = 0;
        orange::analytics_mask::store_arm_record(&contract, arm);
    }
    std::string error;
    const bool persisted = write_recording_geometry_contract(recording.string(), contract, &error);
    require(persisted, "complete selected physical evidence must persist: " + error);
    require(read_exact_fixture(
                recording / "recording_geometry_assets" / "cameras" /
                "Camcam1" / "physical_registration" / "observation.json") ==
                read_exact_fixture(observation),
            "physical observation must be copied byte-exactly");
    const nlohmann::json snapshot = nlohmann::json::parse(
        read_exact_fixture(recording / "recording_snapshot.json"));
    const auto& recorded = snapshot.at("calibrations").at("cam1").at(
        "dish_top_rim_observation");
    require(recorded.at("physical_registration").at("selection_status") ==
                "selected_resolved",
            "snapshot must expose standalone physical selection authority");
    require(recorded.at("recording_local_assets").at(
                "observation_relative_path") ==
                "recording_geometry_assets/cameras/Camcam1/physical_registration/observation.json",
            "snapshot must point to the standalone recording-local observation");

    const std::filesystem::path failed_recording = root / "failed_recording";
    std::filesystem::create_directories(failed_recording);
    write_exact_fixture(
        failed_recording / "recording_snapshot.json",
        nlohmann::json{{"schema_version", 2}}.dump(2) + "\n");
    std::filesystem::remove(spatial_export);
    require(!write_recording_geometry_contract(
                failed_recording.string(), contract, &error),
            "enabled live masking must fail closed on incomplete copied evidence");
    require(error.find("requires complete") != std::string::npos,
            "live mask evidence failure must explain the required bundle");

    contract["analytics_runtime"]["yolo_spatial_mask"]["mode"] = "off";
    const std::filesystem::path optional_recording = root / "optional_recording";
    std::filesystem::create_directories(optional_recording);
    write_exact_fixture(
        optional_recording / "recording_snapshot.json",
        nlohmann::json{{"schema_version", 2}}.dump(2) + "\n");
    require(write_recording_geometry_contract(
                optional_recording.string(), contract, &error),
            "mask-off full-frame recording must remain valid with partial optional evidence");
    contract["analytics_runtime"]["yolo_spatial_mask"] = {{"status", "armed"}, {"mode", "gate_only"}};
    const bool refused = !write_recording_geometry_contract(optional_recording.string(), contract, &error);
    require(refused && error.find("does not match orange.analytics.spatial_mask_recording_arm v1") != std::string::npos,
            "an arm record that does not match its schema is refused: " + error);
    std::filesystem::remove_all(root);
}

void test_recording_geometry_contract_is_always_written()
{
    ScopedEnv explicit_canvas("ORANGE_CITRUS_RECORDING_CANVAS_CONFIG_PATH");
    ScopedEnv guided_canvas("ORANGE_GUI_GUIDED_CAPTURE_CITRUS_CONFIG_PATH");
    ScopedEnv centering_canvas("ORANGE_GUI_ARENA_CENTERING_CITRUS_CONFIG_PATH");
    ScopedEnv calibration_base("ORANGE_CALIBRATION_BASE_DIR");
    const std::string unique_suffix = std::to_string(static_cast<long long>(getpid()));
    const std::filesystem::path recording_folder =
        std::filesystem::temp_directory_path() /
        ("orange_recording_geometry_" + unique_suffix);
    std::filesystem::remove_all(recording_folder);
    std::filesystem::create_directories(recording_folder);
    calibration_base.Set((recording_folder / "isolated_calibrations").string());
    {
        std::ofstream output(recording_folder / "recording_snapshot.json");
        output << nlohmann::json{{"schema_version", 2}}.dump(2) << '\n';
    }
    CameraParams camera = make_camera_params();
    CameraEachSelect selection;
    selection.stream_on = true;
    update_gui_recording_geometry_contract(
        recording_folder.string(), "", &camera, &selection, 1);

    nlohmann::json contract;
    {
        std::ifstream input(recording_folder / "recording_geometry_contract.json");
        input >> contract;
    }
    require(contract.at("schema_id") == "orange.recording.geometry_contract",
            "recording geometry contract should use its stable schema id");
    require(contract.at("status") == "not_configured",
            "Orange-only run should explicitly record missing optional Citrus selection");
    require(!contract.at("recording_policy").at("recording_blocked").get<bool>(),
            "missing optional Citrus selection must never block recording");

    nlohmann::json snapshot;
    {
        std::ifstream input(recording_folder / "recording_snapshot.json");
        input >> snapshot;
    }
    const auto& reference = snapshot.at("recording_geometry_contract");
    require(reference.at("relative_path") == "recording_geometry_contract.json",
            "recording snapshot should reference the local immutable contract");
    require(reference.at("sha256").get<std::string>().rfind("sha256:", 0) == 0,
            "recording snapshot should checksum the exact contract bytes");
    require(contract.at("materialized_assets").at("status") == "empty",
            "a recording without geometry sources should publish an empty asset manifest");
    require(std::filesystem::exists(
                recording_folder / "recording_geometry_assets" / "manifest.json"),
            "the recording-local geometry asset manifest should always be discoverable");
    std::filesystem::remove_all(recording_folder);
}

void test_immutable_recording_start_snapshot_is_exact_and_create_once()
{
    const std::filesystem::path recording_folder =
        std::filesystem::temp_directory_path() /
        ("orange_recording_start_snapshot_" +
         std::to_string(static_cast<long long>(getpid())));
    std::filesystem::remove_all(recording_folder);
    std::filesystem::create_directories(recording_folder);

    const std::filesystem::path mutable_path =
        recording_folder / "recording_snapshot.json";
    const std::filesystem::path immutable_path =
        recording_folder / "recording_snapshot_start.json";
    const std::string start_bytes =
        "{\n  \"schema_version\": 2,\n  \"recording_id\": \"run_start\",\n"
        "  \"recording_geometry_contract\": {\"sha256\": \"sha256:geometry\"}\n}\n";
    write_exact_fixture(mutable_path, start_bytes);

    nlohmann::json reference;
    std::string error;
    require(
        seal_immutable_recording_start_snapshot(
            recording_folder.string(), &reference, &error),
        "first immutable snapshot seal should pass: " + error);
    require(read_exact_fixture(immutable_path) == start_bytes,
            "immutable start artifact must preserve the exact source bytes");
    require(reference.at("role") == "immutable_recording_start_snapshot",
            "immutable start artifact role");
    require(reference.at("relative_path") == "recording_snapshot_start.json",
            "immutable start artifact relative path");
    require(reference.at("byte_size").get<std::uint64_t>() == start_bytes.size(),
            "immutable start artifact byte size");
    require(reference.at("sha256") == "sha256:" +
                orange::gui::spatial_layout::checksum::sha256_hex(start_bytes),
            "immutable start artifact exact-byte checksum");

    const nlohmann::json mutable_after_seal =
        nlohmann::json::parse(read_exact_fixture(mutable_path));
    require(mutable_after_seal.at("immutable_recording_start_snapshot") == reference,
            "mutable snapshot must reference the sealed artifact");

    std::error_code permission_error;
    const auto immutable_permissions =
        std::filesystem::status(immutable_path, permission_error).permissions();
    require(!permission_error,
            "immutable start artifact permissions must be inspectable");
    require((immutable_permissions & std::filesystem::perms::owner_write) ==
                std::filesystem::perms::none,
            "immutable start artifact must not be owner-writable");

    require(update_recording_snapshot_session_artifacts(
                recording_folder.string(), {{"finalized", true}}),
            "mutable recording snapshot should remain enrichable after sealing");
    require(read_exact_fixture(immutable_path) == start_bytes,
            "later mutable-snapshot enrichment must not change start evidence");

    nlohmann::json repeated_reference;
    require(
        seal_immutable_recording_start_snapshot(
            recording_folder.string(), &repeated_reference, &error),
        "idempotent immutable snapshot verification should pass: " + error);
    require(repeated_reference == reference,
            "repeated seal should return the original exact reference");

    std::filesystem::permissions(
        immutable_path,
        std::filesystem::perms::owner_write,
        std::filesystem::perm_options::add,
        permission_error);
    require(!permission_error, "test must be able to simulate artifact tampering");
    require(
        !seal_immutable_recording_start_snapshot(
            recording_folder.string(), nullptr, &error),
        "writable immutable start evidence must fail closed");
    require(error.find("writable") != std::string::npos,
            "writable immutable start evidence should report its policy violation");
    write_exact_fixture(
        immutable_path,
        "{\"recording_id\":\"run_start\",\"tampered\":true}\n");
    std::filesystem::permissions(
        immutable_path,
        std::filesystem::perms::owner_read |
            std::filesystem::perms::group_read |
            std::filesystem::perms::others_read,
        std::filesystem::perm_options::replace,
        permission_error);
    require(!permission_error,
            "test must restore read-only permissions after byte tampering");
    require(
        !seal_immutable_recording_start_snapshot(
            recording_folder.string(), nullptr, &error),
        "tampered immutable start evidence must fail closed");
    require(error.find("does not match") != std::string::npos,
            "tampered immutable start evidence should report a digest/reference mismatch");

    std::filesystem::remove_all(recording_folder);
}

void test_recording_snapshot_source_streams_follow_record_selection()
{
    const std::filesystem::path recording_folder =
        std::filesystem::temp_directory_path() /
        ("orange_source_stream_snapshot_" +
         std::to_string(static_cast<long long>(getpid())));
    std::filesystem::remove_all(recording_folder);
    std::filesystem::create_directories(recording_folder);

    CameraParams cameras[2]{};
    cameras[0].camera_serial = "2010095";
    cameras[0].camera_id = 0;
    cameras[0].width = 4512;
    cameras[0].height = 4512;
    cameras[0].frame_rate = 100;
    cameras[1].camera_serial = "2010096";
    cameras[1].camera_id = 1;
    cameras[1].width = 4512;
    cameras[1].height = 4512;
    cameras[1].frame_rate = 100;
    CameraEachSelect selection[2]{};
    selection[0].record = true;
    selection[1].record = false;
    selection[1].yolo = true;

    require(write_recording_snapshot(
                recording_folder.string(),
                "source_stream_run",
                cameras,
                2,
                recording_folder.parent_path().string(),
                false,
                false,
                nullptr,
                "external_ipc",
                nullptr,
                0,
                selection),
            "recording snapshot with record selection should write");
    const nlohmann::json snapshot = nlohmann::json::parse(read_exact_fixture(
        recording_folder / "recording_snapshot.json"));
    require(snapshot.at("source_camera_streams").size() == 1 &&
                snapshot.at("source_camera_streams").contains("2010095"),
            "only record-selected cameras should become canonical source streams");
    require(!snapshot.at("source_camera_streams").contains("2010096"),
            "analytics-only camera must not become a recording observation source");
    const auto& source = snapshot.at("source_camera_streams").at("2010095");
    require(source.at("source_camera_stream_id") == "2010095" &&
                source.at("source_camera_stream_identity_policy") ==
                    orange::session::
                        kCameraSerialSourceFrameStreamIdentityPolicy,
            "source stream must freeze the camera-serial identity policy");
    require(snapshot.at("recording_outputs").size() == 1 &&
                snapshot.at("recording_outputs").contains("2010095"),
            "initial recording outputs should follow the same record selection");
    std::filesystem::remove_all(recording_folder);
}

// session.yolo_worker.runtime_flags must state what the detector runs with:
// the detector stream (YOLOv8::make_pipe) and the perf log (YoloWorker).
void test_yolo_runtime_flags_match_detector()
{
    ScopedEnv priority_env("ORANGE_YOLO_STREAM_PRIORITY");
    ScopedEnv nonblocking_env("ORANGE_YOLO_STREAM_NONBLOCKING");
    ScopedEnv fused_env("ORANGE_ANALYTICS_FUSED_FRAME");
    ScopedEnv perf_log_env("ORANGE_YOLO_PERF_LOG");
    ScopedEnv perf_sample_env("ORANGE_YOLO_PERF_SAMPLE");

    const std::filesystem::path recording_folder =
        std::filesystem::temp_directory_path() /
        ("orange_yolo_runtime_flags_" +
         std::to_string(static_cast<long long>(getpid())));
    const auto sealed_flags = [&]() {
        std::filesystem::remove_all(recording_folder);
        std::filesystem::create_directories(recording_folder);
        CameraParams camera{};
        camera.camera_serial = "2010095";
        camera.width = 4512;
        camera.height = 4512;
        camera.frame_rate = 100;
        CameraEachSelect selection{};
        selection.record = true;
        require(write_recording_snapshot(
                    recording_folder.string(), "yolo_runtime_flags", &camera, 1,
                    recording_folder.parent_path().string(), false, false,
                    nullptr, "external_ipc", nullptr, 0, &selection),
                "recording snapshot should write");
        const nlohmann::json snapshot = nlohmann::json::parse(
            read_exact_fixture(recording_folder / "recording_snapshot.json"));
        std::filesystem::remove_all(recording_folder);
        return snapshot.at("session").at("yolo_worker").at("runtime_flags");
    };
    const auto apply = [](ScopedEnv& env, const char* value) {
        if (value) env.Set(value); else env.Unset();
    };
    const auto text = [](const char* value) {
        return value ? "'" + std::string(value) + "'" : std::string("unset");
    };

    struct StreamCase {
        const char* priority;     // nullptr = unset
        const char* nonblocking;
        const char* fused;
        const char* sealed_priority;
        bool sealed_nonblocking;
        int stream_priority;      // on a device with range -5 (greatest) .. 0
    };
    const StreamCase stream_cases[] = {
        {nullptr, nullptr, "1", "0", true, 0},  // production, GUI and headless
        {nullptr, nullptr, nullptr, "0", false, 0},
        {nullptr, nullptr, "0", "0", false, 0},
        {nullptr, "1", "0", "0", true, 0},
        {nullptr, "0", "0", "0", false, 0},
        {nullptr, "0", "1", "0", true, 0},  // the fused graph forces it on
        {nullptr, "off", "0", "0", true, 0},  // only "0" is off here
        {"", "", "", "0", false, 0},
        {"high", nullptr, "1", "high", true, -5},
        {"low", nullptr, "1", "low", true, 0},
        {"-3", nullptr, "1", "-3", true, -3},
        {"-99", nullptr, "1", "-99", true, -5},
        {"7", nullptr, "1", "7", true, 0},
        {"HIGH", nullptr, "1", "0", true, 0},  // not recognised
        {"3x", nullptr, "1", "0", true, 0},
    };
    for (const StreamCase& c : stream_cases) {
        apply(priority_env, c.priority);
        apply(nonblocking_env, c.nonblocking);
        apply(fused_env, c.fused);
        const std::string label = "priority " + text(c.priority) + ", nonblocking " +
            text(c.nonblocking) + ", fused " + text(c.fused);
        const nlohmann::json flags = sealed_flags();
        require(flags.at("stream_priority") == c.sealed_priority,
                label + ": sealed stream_priority is " + flags.at("stream_priority").dump());
        require(flags.at("stream_nonblocking") == c.sealed_nonblocking,
                label + ": sealed stream_nonblocking is " + flags.at("stream_nonblocking").dump());
        // What YOLOv8::make_pipe creates the stream with.
        const auto stream = orange::yolo_flags::ResolveDetectorStream();
        require(stream.priority == flags.at("stream_priority") &&
                    stream.nonblocking == flags.at("stream_nonblocking"),
                label + ": the detector and the snapshot disagree");
        require(orange::yolo_flags::DetectorStreamPriorityValue(stream.priority, 0, -5) ==
                    c.stream_priority,
                label + ": wrong CUDA stream priority");
    }

    struct PerfCase {
        const char* log;
        const char* sample;
        bool enabled;
        int rate;
    };
    const PerfCase perf_cases[] = {
        {"1", "1", true, 1},  // production, GUI and headless
        {nullptr, nullptr, true, 1},
        {"0", nullptr, false, 1},
        {"on", nullptr, false, 1},  // parsed as a number
        {"1", "5", true, 5},
        {"1", "-2", true, 1},
    };
    for (const PerfCase& c : perf_cases) {
        apply(perf_log_env, c.log);
        apply(perf_sample_env, c.sample);
        const std::string label = "perf log " + text(c.log) + ", sample " + text(c.sample);
        const nlohmann::json flags = sealed_flags();
        require(flags.at("perf_log") == c.enabled,
                label + ": sealed perf_log is " + flags.at("perf_log").dump());
        require(flags.at("perf_sample") == c.rate,
                label + ": sealed perf_sample is " + flags.at("perf_sample").dump());
        const auto perf = orange::yolo_flags::ResolvePerfLog();
        require(perf.enabled == flags.at("perf_log") &&
                    perf.sample_rate == flags.at("perf_sample"),
                label + ": the worker and the snapshot disagree");
    }
}

// session.yolo_worker.runtime_flags must state the detect path the settings
// lead to, not the requests: a path that lacks something it needs is off.
void test_yolo_runtime_flags_state_what_runs()
{
    // In the order of Case::env below.
    const char* names[] = {
        "ORANGE_ANALYTICS_DEVICE_ROI", "ORANGE_ANALYTICS_DEVICE_CROP",
        "ORANGE_ANALYTICS_FUSED_FRAME", "ORANGE_YOLO_SYNC_EVENT",
        "ORANGE_ANALYTICS_COPY_AFTER_POSE", "ORANGE_ANALYTICS_COPY_STREAM",
        "ORANGE_ANALYTICS_EARLY_OWNED_FRAME", "ORANGE_POSE_MODE",
        "ORANGE_POSE_ENGINE_PATH", "ORANGE_POSE_DEVICE_STAGE",
        "ORANGE_YOLO_PREWARM_ITERATIONS", "ORANGE_YOLO_SKIP_CPU_RESULTS",
        "ORANGE_HEADLESS_POSE_SYNTHETIC_RUNTIME_DETECTIONS",
        "ORANGE_YOLO_STREAM_NONBLOCKING",
    };
    constexpr std::size_t kNames = sizeof(names) / sizeof(names[0]);
    std::vector<std::unique_ptr<ScopedEnv>> scoped;
    for (const char* name : names) {
        scoped.push_back(std::make_unique<ScopedEnv>(name));
    }
    const std::filesystem::path recording_folder =
        std::filesystem::temp_directory_path() /
        ("orange_yolo_flags_state_what_runs_" +
         std::to_string(static_cast<long long>(getpid())));
    using Settings = orange::yolo_flags::DevicePathSettings;
    const auto sealed_flags = [&](const char* sink, const Settings* settings) {
        std::filesystem::remove_all(recording_folder);
        std::filesystem::create_directories(recording_folder);
        CameraParams camera{};
        camera.camera_serial = "2010095";
        camera.width = 4512;
        camera.height = 4512;
        camera.frame_rate = 100;
        require(write_recording_snapshot(
                    recording_folder.string(), "yolo_runtime_flags", &camera, 1,
                    recording_folder.parent_path().string(), false, false,
                    nullptr, sink, nullptr, 0, nullptr, settings),
                "recording snapshot should write");
        const nlohmann::json snapshot = nlohmann::json::parse(
            read_exact_fixture(recording_folder / "recording_snapshot.json"));
        std::filesystem::remove_all(recording_folder);
        return snapshot.at("session").at("yolo_worker").at("runtime_flags");
    };

    struct Case {
        const char* label;
        std::map<std::string, const char*> env;  // on top of the production settings
        const char* sink;
        bool roi, crop, fused, event, owned, after_pose, copy_stream;
    };
    const std::map<std::string, const char*> production = {
        {"ORANGE_ANALYTICS_DEVICE_ROI", "1"}, {"ORANGE_ANALYTICS_DEVICE_CROP", "1"},
        {"ORANGE_ANALYTICS_FUSED_FRAME", "1"}, {"ORANGE_YOLO_SYNC_EVENT", "1"},
        {"ORANGE_ANALYTICS_COPY_AFTER_POSE", "1"}, {"ORANGE_ANALYTICS_COPY_STREAM", "0"},
        {"ORANGE_ANALYTICS_EARLY_OWNED_FRAME", "1"}, {"ORANGE_POSE_MODE", "real"},
        {"ORANGE_POSE_ENGINE_PATH", "/engine"}, {"ORANGE_POSE_DEVICE_STAGE", "1"},
        {"ORANGE_YOLO_PREWARM_ITERATIONS", "3"},
    };
    const char* const kRoi = "ORANGE_ANALYTICS_DEVICE_ROI";
    const char* const kCrop = "ORANGE_ANALYTICS_DEVICE_CROP";
    const char* const kFused = "ORANGE_ANALYTICS_FUSED_FRAME";
    const char* const kSync = "ORANGE_YOLO_SYNC_EVENT";
    const char* const kAfterPose = "ORANGE_ANALYTICS_COPY_AFTER_POSE";
    const char* const kCopyStream = "ORANGE_ANALYTICS_COPY_STREAM";
    const char* const kOwned = "ORANGE_ANALYTICS_EARLY_OWNED_FRAME";
    const char* const kIpc = "external_ipc";
    const char* const kRecycle = "immediate_recycle";
    const Case cases[] = {
        //                                               roi    crop   fused  event  owned  after  stream
        {"production", {}, kIpc,                         true,  true,  true,  true,  true,  true,  false},
        {"sync 0, fused", {{kSync, "0"}}, kIpc,          true,  true,  true,  true,  true,  true,  false},
        {"sync 0, fused off", {{kSync, "0"}, {kFused, "0"}}, kIpc,
                                                         true,  true,  false, false, true,  true,  false},
        {"sync 0, fused 'off'", {{kSync, "0"}, {kFused, "off"}}, kIpc,
                                                         true,  true,  false, false, true,  true,  false},
        {"owned 0, recorder needs it", {{kOwned, "0"}}, kIpc,
                                                         true,  true,  true,  true,  true,  true,  false},
        {"owned 0, no recorder", {{kOwned, "0"}, {kCopyStream, "1"}}, kRecycle,
                                                         true,  true,  true,  true,  false, false, false},
        {"owned 1, no recorder", {}, kRecycle,           true,  true,  true,  true,  true,  true,  false},
        {"after pose 0, fused", {{kAfterPose, "0"}}, kIpc,
                                                         true,  true,  true,  true,  true,  true,  false},
        {"after pose 0, device crop", {{kAfterPose, "0"}, {kFused, "0"}}, kIpc,
                                                         true,  true,  false, true,  true,  false, false},
        {"after pose 1, no device crop", {{kCrop, "0"}}, kIpc,
                                                         true,  false, false, true,  true,  false, false},
        {"copy stream, fused", {{kCopyStream, "1"}}, kIpc,
                                                         true,  true,  true,  true,  true,  true,  true},
        {"copy stream, fused off", {{kCopyStream, "1"}, {kFused, "0"}}, kIpc,
                                                         true,  true,  false, true,  true,  true,  false},
        {"device ROI off", {{kRoi, "0"}}, kIpc,          false, false, false, true,  true,  false, false},
        {"pose device stage off", {{"ORANGE_POSE_DEVICE_STAGE", "0"}, {kSync, "0"}}, kIpc,
                                                         true,  false, false, false, true,  false, false},
        {"pose noop", {{"ORANGE_POSE_MODE", "noop"}}, kIpc,
                                                         true,  false, false, true,  true,  false, false},
        {"pose mode from the engine path", {{"ORANGE_POSE_MODE", nullptr}}, kIpc,
                                                         true,  true,  true,  true,  true,  true,  false},
        {"no pose engine", {{"ORANGE_POSE_MODE", nullptr}, {"ORANGE_POSE_ENGINE_PATH", nullptr}}, kIpc,
                                                         true,  false, false, true,  true,  false, false},
        {"no prewarm, no capture", {{"ORANGE_YOLO_PREWARM_ITERATIONS", "0"}}, kIpc,
                                                         true,  true,  false, true,  true,  true,  false},
        {"CPU results skipped", {{"ORANGE_YOLO_SKIP_CPU_RESULTS", "1"}}, kIpc,
                                                         false, false, false, true,  true,  false, false},
        {"synthetic detections", {{"ORANGE_HEADLESS_POSE_SYNTHETIC_RUNTIME_DETECTIONS", "1"}}, kIpc,
                                                         true,  false, false, true,  true,  false, false},
    };
    const auto apply = [&](const std::map<std::string, const char*>& overrides) {
        for (std::size_t i = 0; i < kNames; ++i) {
            const char* value = nullptr;
            if (const auto it = production.find(names[i]); it != production.end()) value = it->second;
            if (const auto it = overrides.find(names[i]); it != overrides.end()) value = it->second;
            if (value) scoped[i]->Set(value); else scoped[i]->Unset();
        }
    };
    std::string wrong;  // every difference, not only the first
    const auto check = [&](const std::string& label, const nlohmann::json& flags,
                           const char* key, const nlohmann::json& expected) {
        const nlohmann::json sealed = flags.value(key, nlohmann::json("(not sealed)"));
        if (sealed != expected) {
            wrong += "\n  " + label + ": " + key + " is " + sealed.dump() +
                     ", the worker does " + expected.dump();
        }
    };
    for (const Case& c : cases) {
        apply(c.env);
        const nlohmann::json flags = sealed_flags(c.sink, nullptr);
        check(c.label, flags, "device_roi", c.roi);
        check(c.label, flags, "device_crop", c.crop);
        check(c.label, flags, "fused_frame", c.fused);
        check(c.label, flags, "sync_event", c.event);
        check(c.label, flags, "sync_mode", c.event ? "event" : "poll");
        check(c.label, flags, "late_owned_copy", c.owned);
        check(c.label, flags, "copy_after_pose", c.after_pose);
        check(c.label, flags, "copy_stream", c.copy_stream);
        // The detector's stream and the worker read ORANGE_ANALYTICS_FUSED_FRAME
        // alike: "off" is off for both.
        const auto fused = c.env.find(kFused);
        check(c.label, flags, "stream_nonblocking", fused == c.env.end());
    }

    // orange_client passes its own settings; the GUI's variables do not count.
    apply({{"ORANGE_POSE_DEVICE_STAGE", "0"}, {"ORANGE_YOLO_PREWARM_ITERATIONS", "0"}});
    const Settings headless{true, 3};
    check("headless", sealed_flags(kIpc, &headless), "fused_frame", true);
    apply({});
    const Settings headless_no_prewarm{true, 0};
    check("headless, no prewarm", sealed_flags(kIpc, &headless_no_prewarm), "fused_frame", false);
    require(wrong.empty(), "runtime_flags do not state what runs:" + wrong);

    // The per-frame rules the workers call.
    using namespace orange::yolo_flags;
    require(WaitsOnEvent(false, true) && WaitsOnEvent(true, false) && !WaitsOnEvent(false, false),
            "a fused frame waits on its event whatever the sync setting");
    require(OwnedCopyRequested(false, true) && OwnedCopyRequested(true, false) &&
                !OwnedCopyRequested(false, false),
            "a recorder that needs an owned source overrides early owned frame 0");

    // Every combination of the first seven switches keeps the paths consistent.
    const char* values[] = {nullptr, "0", "1"};
    for (int combination = 0; combination < 2187; ++combination) {
        for (int i = 0, rest = combination; i < 7; ++i, rest /= 3) {
            const char* value = values[rest % 3];
            if (value) scoped[i]->Set(value); else scoped[i]->Unset();
        }
        for (const bool recorder : {false, true}) {
            const ResolvedFlags f = Resolve(recorder, headless);
            require((!f.fused_frame || (f.device_crop && f.sync_event && f.stream_nonblocking)) &&
                        (!f.device_crop || f.device_roi) &&
                        (!f.copy_stream || (f.fused_frame && f.copy_after_pose)) &&
                        (!f.copy_after_pose || (f.device_crop && f.late_owned_copy)) &&
                        (!recorder || f.late_owned_copy),
                    "inconsistent flags in combination " + std::to_string(combination));
        }
    }
}

// session.yolo_worker.detect_path must state each camera's own detect path,
// with a reason for every path that is off.
void test_yolo_detect_path_states_each_camera()
{
    using orange::yolo_flags::CameraDetectPathJson;
    using orange::yolo_flags::CameraDetectPathState;
    using orange::yolo_flags::ResolvedFlags;
    using Json = nlohmann::json;

    CameraDetectPathState running;  // a production camera
    running.camera = "2010093";
    running.detector = running.pose_worker = running.pose_device_stage = true;
    running.device_crop = running.fused_frame = true;
    running.recorder_needs_owned_source = running.gpu_direct = true;
    ResolvedFlags all_on;
    all_on.pose_device_stage = all_on.device_roi = all_on.device_crop = true;
    all_on.fused_frame = all_on.late_owned_copy = true;
    const auto no_stage = [](CameraDetectPathState& s) {
        s.pose_device_stage = s.device_crop = s.fused_frame = false;
    };
    const auto all_reasons = [](const char* stage, const char* rest) {
        return Json{{"pose_device_stage", stage}, {"device_crop", rest},
                    {"fused_frame", rest}, {"late_owned_copy", rest}};
    };
    const auto stage_reasons = [](const char* reason) {
        return Json{{"pose_device_stage", reason}, {"device_crop", reason}, {"fused_frame", reason}};
    };

    struct Case {
        const char* label;
        std::function<void(CameraDetectPathState&, ResolvedFlags&)> change;
        bool detector, stage, crop, fused, owned;
        Json reasons;
    };
    const Case cases[] = {
        {"all on", [](auto&, auto&) {}, true, true, true, true, true, Json::object()},
        {"no pose worker", [&](auto& s, auto&) { no_stage(s); s.pose_worker = false; },
         true, false, false, false, true, stage_reasons("no_pose_worker")},
        {"colour camera", [&](auto& s, auto&) { no_stage(s); s.color = true; },
         true, false, false, false, true, stage_reasons("color_camera")},
        {"stage refused", [&](auto& s, auto&) { no_stage(s); },
         true, false, false, false, true, stage_reasons("device_stage_refused")},
        {"capture failed", [](auto& s, auto&) { s.fused_frame = false; s.fused_capture_failed = true; },
         true, true, true, false, true, {{"fused_frame", "graph_capture_failed"}}},
        {"warmup threw", [](auto& s, auto&) { s.fused_frame = false; },
         true, true, true, false, true, {{"fused_frame", "graph_not_captured"}}},
        {"no device ROI in the worker", [](auto& s, auto&) { s.device_crop = false; },
         true, true, false, true, true, {{"device_crop", "no_device_roi"}}},
        {"no detector", [&](auto& s, auto&) { no_stage(s); s.detector = s.pose_worker = false; },
         false, false, false, false, false, all_reasons("no_pose_worker", "no_detector")},
        {"detector not selected, workers there", [](auto& s, auto&) { s.detector = false; },
         false, true, false, false, false,
         {{"device_crop", "no_detector"}, {"fused_frame", "no_detector"}, {"late_owned_copy", "no_detector"}}},
        {"ring copy", [](auto& s, auto&) { s.force_ring_copy = true; },
         true, true, true, true, false, {{"late_owned_copy", "force_ring_copy"}}},
        {"no GPUDirect", [](auto& s, auto&) { s.gpu_direct = false; },
         true, true, true, true, false, {{"late_owned_copy", "no_gpu_direct"}}},
        {"early owned 0, full frame recorded", [](auto& s, auto&) { s.early_owned_frame = false; },
         true, true, true, true, true, Json::object()},
        {"early owned 0, no full frame",
         [](auto& s, auto&) { s.early_owned_frame = s.recorder_needs_owned_source = false; },
         true, true, true, true, false, {{"late_owned_copy", "no_full_frame_recording"}}},
        {"early owned 1, no full frame", [](auto& s, auto&) { s.recorder_needs_owned_source = false; },
         true, true, true, true, true, Json::object()},
        {"fused off for the recording", [](auto& s, auto& f) { s.fused_frame = f.fused_frame = false; },
         true, true, true, false, true, {{"fused_frame", "off_for_recording"}}},
        {"everything off for the recording",
         [&](auto& s, auto& f) {
             no_stage(s);
             s.early_owned_frame = s.recorder_needs_owned_source = false;
             f = ResolvedFlags{};
             f.late_owned_copy = false;
         },
         true, false, false, false, false, all_reasons("off_for_recording", "off_for_recording")},
    };
    std::string wrong;
    for (const Case& c : cases) {
        CameraDetectPathState state = running;
        ResolvedFlags flags = all_on;
        c.change(state, flags);
        const Json expected = {
            {"detector", c.detector}, {"pose_device_stage", c.stage}, {"device_crop", c.crop},
            {"fused_frame", c.fused}, {"late_owned_copy", c.owned}, {"off_reasons", c.reasons}};
        const Json entry = CameraDetectPathJson(state, flags);
        if (entry != expected) {
            wrong += std::string("\n  ") + c.label + ": " + entry.dump() + ", expected " + expected.dump();
        }
    }
    require(wrong.empty(), "detect_path does not state what a camera runs:" + wrong);

    // Every combination: exactly the paths that are off have a reason.
    for (int bits = 0; bits < (1 << 15); ++bits) {
        const auto bit = [bits](int i) { return ((bits >> i) & 1) != 0; };
        CameraDetectPathState s;
        s.detector = bit(0); s.pose_worker = bit(1); s.color = bit(2);
        s.pose_device_stage = bit(3); s.device_crop = bit(4); s.fused_frame = bit(5);
        s.fused_capture_failed = bit(6); s.early_owned_frame = bit(7);
        s.recorder_needs_owned_source = bit(8); s.gpu_direct = bit(9); s.force_ring_copy = bit(10);
        ResolvedFlags f;
        f.pose_device_stage = bit(11); f.device_crop = bit(12);
        f.fused_frame = bit(13); f.late_owned_copy = bit(14);
        const Json entry = CameraDetectPathJson(s, f);
        for (const char* key : {"pose_device_stage", "device_crop", "fused_frame", "late_owned_copy"}) {
            require(entry.at(key).get<bool>() != entry.at("off_reasons").contains(key),
                    std::string(key) + ": a reason must go with off, in " + entry.dump());
        }
    }

    // In the snapshot: null until the workers' state is written, then sealed.
    // Production settings, so runtime_flags calls every path on.
    std::vector<std::unique_ptr<ScopedEnv>> scoped;
    const std::pair<const char*, const char*> settings[] = {
        {"ORANGE_ANALYTICS_DEVICE_ROI", "1"}, {"ORANGE_ANALYTICS_DEVICE_CROP", "1"},
        {"ORANGE_ANALYTICS_FUSED_FRAME", "1"}, {"ORANGE_ANALYTICS_EARLY_OWNED_FRAME", "1"},
        {"ORANGE_POSE_MODE", "real"}, {"ORANGE_POSE_DEVICE_STAGE", "1"},
        {"ORANGE_YOLO_PREWARM_ITERATIONS", "3"}, {"ORANGE_YOLO_SKIP_CPU_RESULTS", "0"},
        {"ORANGE_HEADLESS_POSE_SYNTHETIC_RUNTIME_DETECTIONS", "0"}};
    for (const auto& [name, value] : settings) {
        scoped.push_back(std::make_unique<ScopedEnv>(name));
        scoped.back()->Set(value);
    }
    const std::filesystem::path folder = std::filesystem::temp_directory_path() /
        ("orange_yolo_detect_path_" + std::to_string(static_cast<long long>(getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    CameraParams cameras[2]{};
    cameras[0].camera_serial = "2010093";
    cameras[1].camera_serial = "2010094";
    require(write_recording_snapshot(folder.string(), "yolo_detect_path", cameras, 2,
                                     folder.parent_path().string(), false, false, nullptr,
                                     "external_ipc"),
            "recording snapshot should write");
    const auto yolo_block = [&](const char* file) {
        return Json::parse(read_exact_fixture(folder / file)).at("session").at("yolo_worker");
    };
    const Json before = yolo_block("recording_snapshot.json");
    require(before.at("schema_id") == "orange.recording.yolo_worker_runtime" &&
                before.at("schema_version") == 3 && before.at("detect_path").is_null(),
            "detect_path is null while the workers' state is not known");
    CameraDetectPathState fell_back = running;
    fell_back.camera = "2010094";
    fell_back.fused_frame = false;
    fell_back.fused_capture_failed = true;
    require(update_recording_snapshot_detect_path(folder.string(), {running, fell_back}),
            "detect path should update");
    require(seal_immutable_recording_start_snapshot(folder.string()), "snapshot should seal");
    const Json sealed = yolo_block("recording_snapshot_start.json");
    const Json& path = sealed.at("detect_path");
    require(path.at("source") == "workers_at_record_start" && path.at("per_camera").size() == 2,
            "one entry per camera");
    for (const auto& [serial, entry] : path.at("per_camera").items()) {
        require(sealed.at("affinity").at("per_camera").contains(serial), "keyed as affinity is");
        const bool ok = serial == "2010093";
        require(entry.at("fused_frame") == ok && entry.at("device_crop") == true, serial + ": wrong path");
        require(entry.at("off_reasons") == (ok ? Json::object() : Json{{"fused_frame", "graph_capture_failed"}}),
                serial + ": wrong reasons " + entry.dump());
    }
    require(sealed.at("runtime_flags") == before.at("runtime_flags") &&
                sealed.at("affinity") == before.at("affinity"),
            "the rest of the block is untouched");
    std::filesystem::remove_all(folder);
}

}  // namespace

int main()
{
    struct NamedTest {
        const char* name;
        void (*fn)();
    };

    const NamedTest tests[] = {
        {"detect_model_snapshot_enabled", &test_detect_model_snapshot_enabled},
        {"detect_model_snapshot_per_camera_override_and_disabled",
         &test_detect_model_snapshot_per_camera_override_and_disabled},
        {"crop_output_snapshot_enabled", &test_crop_output_snapshot_enabled},
        {"crop_output_snapshot_pool_size_fallback_and_disabled",
         &test_crop_output_snapshot_pool_size_fallback_and_disabled},
        {"pose_model_snapshot", &test_pose_model_snapshot},
        {"spatial_calibration_artifact_resolution",
         &test_spatial_calibration_artifact_resolution},
        {"source_version_snapshot_v2", &test_source_version_snapshot_v2},
        {"gui_camera_has_acquisition_work", &test_gui_camera_has_acquisition_work},
        {"citrus_runtime_geometry_unavailable_is_nonblocking",
         &test_citrus_runtime_geometry_unavailable_is_nonblocking},
        {"recording_geometry_assets_materialize_exact_scoped_sources",
         &test_recording_geometry_assets_materialize_exact_scoped_sources},
        {"recording_geometry_asset_failure_is_nonblocking",
         &test_recording_geometry_asset_failure_is_nonblocking},
        {"standalone_physical_registration_recording_materialization",
         &test_standalone_physical_registration_recording_materialization},
        {"recording_geometry_contract_is_always_written",
         &test_recording_geometry_contract_is_always_written},
        {"immutable_recording_start_snapshot_is_exact_and_create_once",
         &test_immutable_recording_start_snapshot_is_exact_and_create_once},
        {"recording_snapshot_source_streams_follow_record_selection",
         &test_recording_snapshot_source_streams_follow_record_selection},
        {"yolo_runtime_flags_match_detector", &test_yolo_runtime_flags_match_detector},
        {"yolo_runtime_flags_state_what_runs", &test_yolo_runtime_flags_state_what_runs},
        {"yolo_detect_path_states_each_camera", &test_yolo_detect_path_states_each_camera},
    };

    for (const auto& test : tests) {
        try {
            test.fn();
            std::cout << "[PASS] " << test.name << "\n";
        } catch (const std::exception& e) {
            std::cerr << "[FAIL] " << test.name << ": " << e.what() << "\n";
            return EXIT_FAILURE;
        }
    }

    std::cout << "All recording snapshot tests passed.\n";
    return EXIT_SUCCESS;
}
