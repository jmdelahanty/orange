#include "project.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include <unistd.h>

namespace {

void require(const bool condition, const std::string& message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

class ScopedEnv {
public:
    explicit ScopedEnv(std::string name) : name_(std::move(name))
    {
        if (const char* value = std::getenv(name_.c_str())) {
            had_original_ = true;
            original_ = value;
        }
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

std::filesystem::path make_temp_dir()
{
    std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("orange_app_storage_config_tests_" + std::to_string(static_cast<long long>(getpid())));
    std::filesystem::remove_all(path);
    std::filesystem::create_directories(path);
    return path;
}

void write_text(const std::filesystem::path& path, const std::string& text)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path);
    if (!out.is_open()) {
        throw std::runtime_error("failed to open " + path.string());
    }
    out << text;
}

nlohmann::json read_json(const std::filesystem::path& path)
{
    std::ifstream in(path);
    if (!in.is_open()) {
        throw std::runtime_error("failed to open " + path.string());
    }
    nlohmann::json value;
    in >> value;
    return value;
}

AppStorageConfig load_from_path(const std::filesystem::path& path, std::string* error_out = nullptr)
{
    ScopedEnv app_config("ORANGE_APP_CONFIG_PATH");
    ScopedEnv gui_app_config("ORANGE_GUI_APP_CONFIG_PATH");
    app_config.Set(path.string());
    gui_app_config.Unset();

    AppStorageConfig config;
    std::string error;
    const bool ok = load_app_storage_config("/tmp/orange_data_for_app_config_tests", &config, &error);
    if (error_out) {
        *error_out = error;
    }
    if (!ok) {
        throw std::runtime_error(error.empty() ? "load_app_storage_config failed" : error);
    }
    return config;
}

void require_load_fails(const std::filesystem::path& path, const std::string& expected_error)
{
    ScopedEnv app_config("ORANGE_APP_CONFIG_PATH");
    ScopedEnv gui_app_config("ORANGE_GUI_APP_CONFIG_PATH");
    app_config.Set(path.string());
    gui_app_config.Unset();

    AppStorageConfig config;
    std::string error;
    const bool ok = load_app_storage_config("/tmp/orange_data_for_app_config_tests", &config, &error);
    require(!ok, "app config load should fail");
    require(
        error.find(expected_error) != std::string::npos,
        "error should contain '" + expected_error + "', got: " + error);
}

void test_missing_config_uses_defaults()
{
    const std::filesystem::path root = make_temp_dir();
    const AppStorageConfig config = load_from_path(root / "missing.json");

    require(config.gui_recording_sink_mode == "real", "default full-frame sink mode");
    require(
        !config.gui_recording_sink_mode_configured,
        "default full-frame sink mode should not count as app-configured");
    require(config.gui_recording_record_for_seconds == 0, "default record_for_seconds");
    require(config.gui_recording_clip_seconds == 0, "default clip_seconds");
    require(!config.gui_incremental_clip_shadow, "default incremental clip shadow disabled");
    require(config.gui_crop_recording_sink_mode == "in_process", "default crop sink mode");
    require(config.gui_crop_external_encode_queue_depth == -1, "default crop queue unset");
    require(config.gui_crop_external_qp == -1, "default crop QP unset (lossless)");
    require(config.gui_crop_external_recorder_gpu_id == -1, "default crop recorder GPU unset");
    require(
        config.gui_crop_external_recorder_gpu_ids_by_serial.empty() &&
            !config.gui_external_ipc_owner_push_configured &&
            !config.gui_require_external_ipc &&
            config.gui_external_ipc_owner_push_slots == -1 &&
            config.gui_external_ipc_full_frame_extra_output_delay == -1 &&
            config.gui_external_ipc_owner_push_chunk_bytes == -1 &&
            config.gui_external_ipc_mp4_writeback_pace_bytes == -1 &&
            config.gui_external_ipc_recorder_tool_path.empty() &&
            config.gui_analytics_device_roi == -1 && config.gui_analytics_early_owned_frame == -1 &&
            config.gui_analytics_yolo_prewarm_iterations == -1 && config.gui_analytics_pose_device_stage == -1 &&
            config.gui_analytics_pose_queue_depth == -1,
        "default per-camera crop recorder GPU map unset");
    require(config.gui_crop_frame_pool_size == -1, "default crop frame pool unset");
    require(config.gui_ptp_register_read_decimate == 1, "default PTP decimate");
    require(config.gui_stream_downsample == -1, "default stream downsample unset");
    require(!config.gui_show_speed_graphs, "default speed graphs disabled");
    require(
        !config.gui_local_control_recording_start_enabled,
        "default local-control recording start disabled");
    require(
        !config.gui_local_control_recording_stop_enabled,
        "default local-control recording stop disabled");
    require(
        !config.gui_local_control_citrus_completion_stop_enabled,
        "default Citrus completion stop disabled");
    require(
        !config.gui_local_control_exit_after_finalize,
        "default local-control exit-after-finalize disabled");
    require(
        config.gui_local_control_drain_timeout_seconds == -1,
        "default local-control drain timeout unset");

    std::filesystem::remove_all(root);
}

void test_clip_seconds_without_record_for_loads()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "default.json";
    write_text(
        config_path,
        R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "recording": {
    "sink_mode": "external_ipc",
    "recording_control": { "clip_seconds": 900 }
  }
})json");
    const AppStorageConfig config = load_from_path(config_path);
    require(config.gui_recording_clip_seconds == 900, "clip_seconds should load without record_for_seconds");
    require(config.gui_recording_record_for_seconds == 0, "record_for_seconds stays 0 (open-ended)");
    std::filesystem::remove_all(root);
}

void test_loads_gui_and_crop_defaults()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "default.json";
    write_text(
        config_path,
        R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "models": {
    "default_detect_engine": "/tmp/detect.engine"
  },
  "recording": {
    "sink_mode": "external_ipc",
    "incremental_clip_shadow": true,
    "recording_control": {
      "record_for_seconds": 6,
      "clip_seconds": 2
    },
    "crop": {
      "sink_mode": "external_ipc",
      "frame_pool_size": 256,
      "external_ipc": {
        "encode_queue_depth": 128,
        "qp": 26,
        "recorder_gpu_id": 4,
        "recorder_gpu_ids_by_serial": {
          "2010095": 8,
          "2010096": 6
        },
        "interleave": true
      }
    },
    "ptp_register_read_decimate": 100,
    "require_external_ipc": true,
    "citrus_binding_request_version": 2,
    "external_ipc": {
      "owner_push": true,
      "owner_push_slots": 16,
      "owner_push_chunk_bytes": 2097152,
      "full_frame_extra_output_delay": 8,
      "native_local_input": true,
      "mp4_writeback_pace_bytes": 33554432,
      "native_kernel_ptx": "",
      "recorder_tool_path": "/opt/orange/bin/external_recorder_ipc_probe_native"
    }
  },
  "analytics": {
    "device_roi": true, "device_crop": true, "fused_frame": true, "copy_after_pose": true,
    "early_owned_frame": true, "copy_stream": false,
    "yolo": { "prewarm_iterations": 3, "decimate": 1, "sync_event": true, "gpu_timing": true,
              "detach_input": true, "ready_event_fastpath": true },
    "pose": { "device_stage": true, "prewarm_iterations": 3, "device_graph": true,
              "device_slots": 8, "queue_depth": 32 }
  },
  "gui": {
    "stream": {
      "downsample": 4
    },
    "display": {
      "profile": "citrus_safe"
    },
    "telemetry": {
      "show_speed_graphs": true
    },
    "local_control": {
      "recording_start_enabled": true,
      "recording_stop_enabled": false,
      "citrus_completion_stop_enabled": true,
      "exit_after_finalize": false,
      "drain_timeout_seconds": 75
    }
  }
})json");

    const AppStorageConfig config = load_from_path(config_path);
    require(config.default_detect_engine == "/tmp/detect.engine", "detect engine should load");
    require(config.gui_recording_sink_mode == "external_ipc", "full-frame sink mode should load");
    require(config.gui_recording_sink_mode_configured, "full-frame sink mode should be app-configured");
    require(config.gui_recording_record_for_seconds == 6, "record_for_seconds should load");
    require(config.gui_recording_clip_seconds == 2, "clip_seconds should load");
    require(config.gui_incremental_clip_shadow, "incremental_clip_shadow should load");
    require(config.gui_crop_recording_sink_mode == "external_ipc", "crop sink mode should load");
    require(config.gui_crop_external_encode_queue_depth == 128, "crop queue depth should load");
    require(config.gui_crop_external_qp == 26, "crop QP should load");
    require(config.gui_crop_external_recorder_gpu_id == 4, "crop recorder GPU should load");
    require(
        config.gui_crop_external_recorder_gpu_ids_by_serial.size() == 2,
        "per-camera crop recorder GPU map should load");
    require(
        config.gui_crop_external_recorder_gpu_ids_by_serial.at("2010095") == 8,
        "per-camera crop recorder GPU should load for 2010095");
    require(
        config.gui_crop_external_recorder_gpu_ids_by_serial.at("2010096") == 6,
        "per-camera crop recorder GPU should load for 2010096");
    require(config.gui_crop_frame_pool_size == 256, "crop frame pool should load");
    require(config.gui_crop_external_interleave == 1, "crop external interleave should load");
    require(config.gui_external_ipc_owner_push && config.gui_external_ipc_owner_push_configured,
            "recording.external_ipc.owner_push should load");
    require(config.gui_external_ipc_owner_push_slots == 16, "owner_push_slots should load");
    require(config.gui_external_ipc_full_frame_extra_output_delay == 8,
            "full_frame_extra_output_delay should load");
    require(config.gui_external_ipc_owner_push_chunk_bytes == 2097152, "owner_push_chunk_bytes should load");
    require(config.gui_require_external_ipc, "recording.require_external_ipc should load");
    require(config.gui_external_ipc_mp4_writeback_pace_bytes == 33554432, "mp4_writeback_pace_bytes should load");
    require(config.gui_external_ipc_native_kernel_ptx.empty(), "empty native_kernel_ptx stays empty");
    require(config.gui_external_ipc_recorder_tool_path ==
                "/opt/orange/bin/external_recorder_ipc_probe_native",
            "recorder_tool_path should load");
    require(config.gui_ptp_register_read_decimate == 100, "PTP decimate should load");
    require(config.gui_analytics_device_roi == 1 && config.gui_analytics_device_crop == 1 &&
                config.gui_analytics_fused_frame == 1 && config.gui_analytics_copy_after_pose == 1,
            "analytics flags should load as 1");
    require(config.gui_analytics_early_owned_frame == 1 && config.gui_analytics_copy_stream == 0,
            "analytics early_owned_frame/copy_stream should load (false as 0)");
    require(config.gui_analytics_yolo_prewarm_iterations == 3 && config.gui_analytics_yolo_decimate == 1,
            "analytics.yolo ints should load");
    require(config.gui_analytics_yolo_sync_event == 1 && config.gui_analytics_yolo_gpu_timing == 1 &&
                config.gui_analytics_yolo_detach_input == 1 && config.gui_analytics_yolo_ready_event_fastpath == 1,
            "analytics.yolo flags should load");
    require(config.gui_analytics_pose_device_stage == 1 && config.gui_analytics_pose_prewarm_iterations == 3 &&
                config.gui_analytics_pose_device_graph == 1 && config.gui_analytics_pose_device_slots == 8 &&
                config.gui_analytics_pose_queue_depth == 32,
            "analytics.pose keys should load");
    require(config.gui_stream_downsample == 4, "GUI stream downsample should load");
    require(config.gui_display_profile == "citrus_safe", "display profile should normalize");
    require(config.gui_display_preview_max_fps == 10, "citrus-safe preview cap should apply");
    require(config.gui_swap_interval == 1, "citrus-safe swap interval should apply");
    require(config.gui_frame_max_fps == 30, "citrus-safe frame cap should apply");
    require(config.gui_show_speed_graphs, "speed graph flag should load");
    require(config.gui_local_control_recording_start_enabled, "local-control start should load");
    require(
        !config.gui_local_control_recording_stop_enabled,
        "explicit local-control stop false should load");
    require(
        config.gui_local_control_citrus_completion_stop_enabled,
        "Citrus completion stop should load");
    require(
        !config.gui_local_control_exit_after_finalize,
        "exit-after-finalize false should load");
    require(
        config.gui_local_control_drain_timeout_seconds == 75,
        "local-control drain timeout should load");

    std::filesystem::remove_all(root);
}

void test_loads_manual_gui_citrus_completion_profile()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "default.json";
    write_text(
        config_path,
        R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "gui": {
    "local_control": {
      "recording_start_enabled": false,
      "recording_stop_enabled": false,
      "citrus_completion_stop_enabled": true,
      "exit_after_finalize": false,
      "drain_timeout_seconds": 60
    }
  }
})json");

    const AppStorageConfig config = load_from_path(config_path);
    require(
        !config.gui_local_control_recording_start_enabled,
        "manual GUI profile should keep socket start disabled");
    require(
        !config.gui_local_control_recording_stop_enabled,
        "manual GUI profile should keep generic socket stop disabled");
    require(
        config.gui_local_control_citrus_completion_stop_enabled,
        "manual GUI profile should accept Citrus completion stop");
    require(
        !config.gui_local_control_exit_after_finalize,
        "manual GUI profile should keep GUI open after finalization");
    require(
        config.gui_local_control_drain_timeout_seconds == 60,
        "manual GUI profile should load bounded local-control drain timeout");

    std::filesystem::remove_all(root);
}

void test_real_crop_sink_aliases_in_process()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "default.json";
    write_text(
        config_path,
        R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "recording": {
    "crop": {
      "sink_mode": "real"
    }
  }
})json");

    const AppStorageConfig config = load_from_path(config_path);
    require(config.gui_crop_recording_sink_mode == "in_process", "real should alias in_process");

    write_text(
        config_path,
        R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "recording": {
    "crop": {
      "sink_mode": "inprocess"
    }
  }
})json");

    const AppStorageConfig inprocess_config = load_from_path(config_path);
    require(
        inprocess_config.gui_crop_recording_sink_mode == "in_process",
        "inprocess should alias in_process");

    std::filesystem::remove_all(root);
}

void test_empty_app_sink_mode_is_not_configured()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "default.json";
    write_text(
        config_path,
        R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "recording": {
    "sink_mode": ""
  }
})json");

    const AppStorageConfig config = load_from_path(config_path);
    require(config.gui_recording_sink_mode == "real", "empty app sink should fall back to real");
    require(
        !config.gui_recording_sink_mode_configured,
        "empty app sink should allow camera preferred_sink_mode to resolve the session");

    std::filesystem::remove_all(root);
}

void test_camera_config_scan_ignores_editor_and_temp_files()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_dir = root / "Fred";
    std::filesystem::create_directories(config_dir);
    write_text(config_dir / "2012632.json", R"json({"device_serial_number":"2012632"})json");
    write_text(config_dir / ".2012632.json.swp", "not json");
    write_text(config_dir / ".hidden.json", R"json({"device_serial_number":"hidden"})json");
    write_text(config_dir / "2012632.json.tmp", "not json");
    write_text(config_dir / "notes.txt", "not json");
    std::filesystem::create_directories(config_dir / "nested.json");

    std::vector<std::string> camera_config_files;
    update_camera_configs(camera_config_files, config_dir.string());

    require(camera_config_files.size() == 1, "scanner should only include visible regular .json files");
    require(
        std::filesystem::path(camera_config_files[0]).filename() == "2012632.json",
        "scanner should include the Fred camera config");

    std::filesystem::remove_all(root);
}

void test_save_camera_configs_to_folder_writes_schema_four_files()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_dir = root / "local" / "new_config";

    CameraParams cameras[2] = {};
    cameras[0].camera_name = "left";
    cameras[0].camera_serial = "2010095";
    cameras[0].device_model = "HB-7000SM";
    cameras[0].camera_scan_type = "area_scan";
    cameras[0].gpio_connector_variant = "area_scan_12_pin";
    cameras[0].gpio_pinout_access = "not_exposed";
    cameras[0].width = 3208;
    cameras[0].height = 2200;
    cameras[0].frame_rate = 100;
    cameras[0].gain = 1000;
    cameras[0].exposure = 3000;
    cameras[0].pixel_format = "Mono8";
    cameras[0].color_temp = "CT_Off";
    cameras[0].gpu_id = 5;
    cameras[0].configured_gpu_id = 5;
    cameras[0].gpu_direct = true;
    cameras[0].lens_control_enabled = true;
    cameras[0].crop_pipeline.crop_size_px = 320;
    cameras[0].crop_pipeline.preview_max_fps = 12;

    cameras[1] = cameras[0];
    cameras[1].camera_name = "right";
    cameras[1].camera_serial = "2010096";
    cameras[1].gpu_id = 7;
    cameras[1].configured_gpu_id = 7;
    cameras[1].crop_pipeline.crop_size_px = 384;

    std::string error;
    require(
        save_camera_json_configs_to_folder(cameras, 2, config_dir.string(), &error),
        "batch save should create camera config files: " + error);

    require(
        cameras[0].config_path == (config_dir / "2010095.json").string(),
        "first camera should use canonical serial filename");
    require(
        cameras[1].config_path == (config_dir / "2010096.json").string(),
        "second camera should use canonical serial filename");

    const nlohmann::json left = read_json(config_dir / "2010095.json");
    const nlohmann::json right = read_json(config_dir / "2010096.json");
    require(left.value("schema_id", std::string()) == "orange.camera.config", "schema id should be current");
    require(left.value("schema_version", 0) == 4, "schema version should be 4");
    require(left.value("device_serial_number", std::string()) == "2010095", "left serial should be saved");
    require(left.value("source_gpu_id", -1) == 5, "left source GPU should be saved");
    require(left["crop_pipeline"].value("crop_size_px", 0) == 320, "left crop size should be saved");
    require(right.value("device_serial_number", std::string()) == "2010096", "right serial should be saved");
    require(right.value("source_gpu_id", -1) == 7, "right source GPU should be saved");
    require(right["crop_pipeline"].value("crop_size_px", 0) == 384, "right crop size should be saved");

    std::vector<std::string> camera_config_files;
    update_camera_configs(camera_config_files, config_dir.string());
    require(camera_config_files.size() == 2, "new folder should scan both generated camera configs");

    std::filesystem::remove_all(root);
}

void test_camera_config_loads_lens_control_flag()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "2012632.json";
    write_text(
        config_path,
        R"json({
  "schema_id": "orange.camera.config",
  "schema_version": 4,
  "device_serial_number": "2012632",
  "camera_scan_type": "area_scan",
  "gpio_connector_variant": "area_scan_12_pin",
  "gpio_recipe": "",
  "name": "Cam2012632",
  "width": 2464,
  "height": 2064,
  "frame_rate": 250,
  "gain": 256,
  "exposure": 300,
  "pixel_format": "BayerRG8",
  "color_temp": "CT_Off",
  "source_gpu_id": 0,
  "gpu_direct": true,
  "focus_uart_bootstrap": false,
  "lens_control_enabled": false,
  "optics": {
    "schema_id": "orange.camera.optics",
    "schema_version": 1,
    "lens": {
      "present": false,
      "focus_control": "none",
      "iris_control": "none",
      "notes": "Color camera has no controllable lens attached"
    },
    "filter_stack": [
      {
        "id": "hoya_r72_67mm",
        "manufacturer": "HOYA / Kenko Tokina Co., Ltd.",
        "model": "Creative Filter Infrared R72",
        "label": "67",
        "type": "infrared_longpass_filter",
        "thread_size": "67 mm",
        "state": "installed",
        "runtime_role": "normal_experiment_filter",
        "cutoff_wavelength_nm": 720.0
      }
    ]
  },
  "color": true,
  "focus": 0,
  "iris": 0,
  "recording": {
    "preferred_sink_mode": "external_ipc"
  },
  "sync_mode": "free_run",
  "trigger": {
    "enabled": false,
    "selector": "AcquisitionStart",
    "source": "Software",
    "activation": "RisingEdge"
  },
  "ptp": {
    "enabled": false
  },
  "gpio": {
    "nodes": []
  }
})json");

    CameraParams params{};
    load_camera_json_config_files(config_path.string(), &params, 0, 1);
    require(!params.lens_control_enabled, "lens_control_enabled=false should load");
    require(params.optics.lens.configured, "optics.lens should load");
    require(!params.optics.lens.present, "optics.lens.present=false should load");
    require(params.optics.lens.focus_control == "none", "lens focus_control should load");
    require(params.optics.filter_stack.size() == 1, "optics filter stack should load");
    require(params.optics.filter_stack.front().id == "hoya_r72_67mm", "filter id should load");
    require(
        params.optics.filter_stack.front().state == "installed",
        "runtime filter state should load");
    require(
        params.recording.preferred_sink_mode == "external_ipc",
        "recording.preferred_sink_mode should load");

    std::filesystem::remove_all(root);
}

void test_camera_config_lens_control_defaults_enabled()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "2012632.json";
    write_text(
        config_path,
        R"json({
  "name": "Cam2012632",
  "width": 2464,
  "height": 2064,
  "frame_rate": 250,
  "gain": 256,
  "exposure": 300,
  "pixel_format": "BayerRG8",
  "color_temp": "CT_Off",
  "source_gpu_id": 0,
  "gpu_direct": true,
  "color": true,
  "focus": 0,
  "iris": 0
})json");

    CameraParams params{};
    load_camera_json_config_files(config_path.string(), &params, 0, 1);
    require(params.lens_control_enabled, "legacy camera config should default lens control on");

    std::filesystem::remove_all(root);
}

void test_recording_fail_on_drop_flag_parsing()
{
    // Default OFF when absent.
    CameraRecordingConfig defaults;
    require(
        parse_camera_recording_json(nlohmann::json::object(), &defaults),
        "empty recording config should parse");
    require(!defaults.fail_on_drop, "fail_on_drop should default to false");

    // Opt-in true parses.
    CameraRecordingConfig enabled;
    require(
        parse_camera_recording_json(
            nlohmann::json{{"fail_on_drop", true}}, &enabled),
        "fail_on_drop=true should parse");
    require(enabled.fail_on_drop, "fail_on_drop=true should load");

    // Explicit false parses.
    CameraRecordingConfig disabled;
    require(
        parse_camera_recording_json(
            nlohmann::json{{"fail_on_drop", false}}, &disabled),
        "fail_on_drop=false should parse");
    require(!disabled.fail_on_drop, "fail_on_drop=false should load");

    // Non-boolean is rejected with a clear error.
    CameraRecordingConfig invalid;
    std::string error;
    require(
        !parse_camera_recording_json(
            nlohmann::json{{"fail_on_drop", "yes"}}, &invalid, &error),
        "non-boolean fail_on_drop should be rejected");
    require(
        error.find("fail_on_drop") != std::string::npos,
        "fail_on_drop parse error should name the field");

    // Round-trips through serialization.
    const nlohmann::json serialized = build_camera_recording_json(enabled);
    require(
        serialized.contains("fail_on_drop") && serialized["fail_on_drop"].is_boolean() &&
            serialized["fail_on_drop"].get<bool>(),
        "fail_on_drop should serialize");
    CameraRecordingConfig round_tripped;
    require(
        parse_camera_recording_json(serialized, &round_tripped),
        "serialized recording config should re-parse");
    require(round_tripped.fail_on_drop, "fail_on_drop should round-trip");

    // Resolves into the runtime recording config (default env: no override).
    ScopedEnv fail_on_drop_env("ORANGE_RECORDING_FAIL_ON_DROP");
    fail_on_drop_env.Unset();
    CameraParams params{};
    params.recording = enabled;
    const ResolvedRecordingConfig resolved = build_resolved_recording_config(params);
    require(resolved.fail_on_drop, "fail_on_drop should resolve into ResolvedRecordingConfig");
}

void test_recording_encode_bitrate_parsing_and_resolution()
{
    const nlohmann::json configured = {
        {"encode", {
            {"codec", "hevc"},
            {"rate_control_mode", "vbr"},
            {"target_bitrate_bps", 45000000},
            {"max_bitrate_bps", 60000000},
            {"vbv_buffer_size", 60000000},
        }},
    };
    CameraRecordingConfig recording;
    std::string error;
    require(
        parse_camera_recording_json(configured, &recording, &error),
        "explicit bitrate recording config should parse: " + error);
    require(recording.encode.target_bitrate_bps == 45000000,
            "target bitrate should load");
    require(recording.encode.max_bitrate_bps == 60000000,
            "maximum bitrate should load");
    require(recording.encode.vbv_buffer_size == 60000000,
            "VBV buffer should load");

    const nlohmann::json serialized = build_camera_recording_json(recording);
    require(serialized["encode"]["target_bitrate_bps"] == 45000000,
            "target bitrate should serialize");
    require(serialized["encode"]["max_bitrate_bps"] == 60000000,
            "maximum bitrate should serialize");
    require(serialized["encode"]["vbv_buffer_size"] == 60000000,
            "VBV buffer should serialize");

    CameraRecordingConfig round_tripped;
    require(parse_camera_recording_json(serialized, &round_tripped, &error),
            "serialized bitrate config should re-parse: " + error);
    CameraParams params{};
    params.recording = round_tripped;
    const ResolvedRecordingConfig resolved = build_resolved_recording_config(params);
    require(resolved.encoder_control_overrides.target_bitrate_bps == 45000000,
            "target bitrate should resolve into the runtime encoder authority");
    require(resolved.encoder_control_overrides.max_bitrate_bps == 60000000,
            "maximum bitrate should resolve into the runtime encoder authority");
    require(resolved.encoder_control_overrides.vbv_buffer_size == 60000000,
            "VBV should resolve into the runtime encoder authority");

    CameraRecordingConfig automatic;
    require(
        parse_camera_recording_json(
            nlohmann::json{{"encode", {
                {"target_bitrate_bps", "auto"},
                {"max_bitrate_bps", "inherit"},
                {"vbv_buffer_size", "default"},
            }}},
            &automatic,
            &error),
        "automatic bitrate aliases should parse: " + error);
    require(automatic.encode.target_bitrate_bps == -1 &&
                automatic.encode.max_bitrate_bps == -1 &&
                automatic.encode.vbv_buffer_size == -1,
            "automatic bitrate aliases should preserve legacy behavior");

    CameraRecordingConfig invalid;
    require(
        !parse_camera_recording_json(
            nlohmann::json{{"encode", {
                {"target_bitrate_bps", 75000000},
                {"max_bitrate_bps", 60000000},
            }}},
            &invalid,
            &error),
        "maximum bitrate below target must fail closed");
    require(error.find("max_bitrate_bps") != std::string::npos,
            "invalid maximum bitrate error should name the field");
}

void test_recording_snapshot_includes_camera_coordinate_frame()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path recording_folder = root / "recording";
    const std::filesystem::path config_path = root / "2010096.json";
    std::filesystem::create_directories(recording_folder);
    write_text(config_path, R"json({"device_serial_number":"2010096"})json");

    CameraParams params{};
    params.width = 4512;
    params.height = 4512;
    params.frame_rate = 100;
    params.gpu_id = 5;
    params.configured_gpu_id = 5;
    params.camera_id = 0;
    params.camera_serial = "2010096";
    params.camera_name = "Cam2010096";
    params.pixel_format = "Mono8";
    params.gpu_direct = true;
    params.config_path = config_path.string();
    params.sensor_pipeline_state = {
        {"schema_id", "orange.camera.sensor_pipeline_state"},
        {"schema_version", 1},
        {"capture_stage", "post_configuration_pre_stream"},
        {"applied_state_status", "confirmed"},
        {"features", {
            {"Gain", {
                {"status", "readable"},
                {"value", 256},
            }},
        }},
    };

    require(
        write_recording_snapshot(
            recording_folder.string(),
            "coord_frame_test",
            &params,
            1,
            root.string(),
            false),
        "recording snapshot should write");

    const nlohmann::json snapshot = read_json(recording_folder / "recording_snapshot.json");
    const nlohmann::json& frame =
        snapshot.at("camera_runtime").at("2010096").at("coordinate_frame");
    const nlohmann::json& sensor_pipeline =
        snapshot.at("camera_runtime").at("2010096").at("sensor_pipeline");

    require(
        sensor_pipeline.value("schema_id", "") ==
            "orange.camera.sensor_pipeline_state",
        "recording snapshot embeds sensor-pipeline state");
    require(
        sensor_pipeline.value("capture_stage", "") ==
            "post_configuration_pre_stream",
        "recording snapshot preserves sensor-pipeline capture stage");
    require(
        sensor_pipeline.at("features").at("Gain").value("value", 0) == 256,
        "recording snapshot preserves applied Gain readback");

    require(frame.value("schema_version", 0) == 1, "coordinate frame schema version");
    require(
        frame.value("coordinate_space", "") == "camera_native_pixels",
        "coordinate frame names camera_native_pixels");
    require(frame.value("units", "") == "pixels", "coordinate frame units");
    require(frame.at("origin").value("name", "") == "top_left_pixel", "coordinate origin");
    require(
        frame.at("axes").at("x").value("positive_direction", "") == "right",
        "x axis direction");
    require(
        frame.at("axes").at("y").value("positive_direction", "") == "down",
        "y axis direction");
    require(frame.value("point_order", "") == "xy", "point order");
    require(frame.at("pixel_indexing").value("index_base", -1) == 0, "zero-based pixel indexing");
    require(
        frame.at("pixel_indexing").value("valid_x_index_max", 0) == 4511,
        "x index max follows width");
    require(
        frame.at("pixel_indexing").value("valid_y_index_max", 0) == 4511,
        "y index max follows height");
    require(frame.at("extent").value("width_px", 0) == 4512, "extent width");
    require(frame.at("extent").value("height_px", 0) == 4512, "extent height");
    require(
        frame.at("extent").value("x_max_exclusive_px", 0) == 4512,
        "exclusive x extent");
    require(
        frame.at("extent").value("y_max_exclusive_px", 0) == 4512,
        "exclusive y extent");

    std::filesystem::remove_all(root);
}

void test_citrus_binding_request_version_key_is_ignored()
{
    // The request version is the protocol's, the same in both binaries: the
    // key loads (old configs carry it) and changes nothing, whatever it says.
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "ignored_version.json";
    for (const char* body : {R"({"recording": {"citrus_binding_request_version": 1}})",
                             R"({"recording": {"citrus_binding_request_version": "3"}})"}) {
        {
            std::ofstream out(config_path);
            out << body;
        }
        ScopedEnv app_config("ORANGE_APP_CONFIG_PATH");
        ScopedEnv gui_app_config("ORANGE_GUI_APP_CONFIG_PATH");
        app_config.Set(config_path.string());
        gui_app_config.Unset();
        AppStorageConfig config;
        std::string error;
        require(load_app_storage_config("/tmp/orange_data_for_app_config_tests", &config, &error),
                "a config with citrus_binding_request_version still loads: " + error);
    }
    std::filesystem::remove_all(root);
}

void test_invalid_crop_sink_fails()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "default.json";
    write_text(
        config_path,
        R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "recording": {
    "crop": {
      "sink_mode": "banana"
    }
  }
})json");

    require_load_fails(config_path, "recording.crop.sink_mode must be real, in_process, or external_ipc");
    std::filesystem::remove_all(root);
}

void test_spatial_mask_keys()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "default.json";
    write_text(config_path, R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "analytics": { "spatial_mask": { "mode": "gate_and_input_mask",
                                   "input_context_outset_px": 40, "gate_outset_px": 25 } }
})json");
    const AppStorageConfig config = load_from_path(config_path);
    require(config.gui_analytics_spatial_mask_mode == "gate_and_input_mask",
            "analytics.spatial_mask.mode should load");
    require(config.gui_analytics_spatial_mask_input_context_outset_px == 40 &&
                config.gui_analytics_spatial_mask_gate_outset_px == 25,
            "analytics.spatial_mask outsets should load");
    write_text(config_path, R"json({
  "schema_id": "orange.app.config", "schema_version": 1,
  "analytics": { "spatial_mask": { "mode": "masked" } }
})json");
    require_load_fails(config_path, "analytics.spatial_mask.mode must be");
    write_text(config_path, R"json({
  "schema_id": "orange.app.config", "schema_version": 1,
  "analytics": { "spatial_mask": { "gate_outset_px": 501 } }
})json");
    require_load_fails(config_path, "gate_outset_px");
    std::filesystem::remove_all(root);
}

void test_target_filter_keys()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "default.json";
    write_text(config_path, R"json({
  "schema_id": "orange.app.config", "schema_version": 1,
  "analytics": { "target_filter": { "mode": "audit", "acquire_persist_ms": 100, "hold_ms": 0 } }
})json");
    const AppStorageConfig config = load_from_path(config_path);
    require(config.gui_analytics_target_filter_mode == "audit", "analytics.target_filter.mode should load");
    require(config.gui_analytics_target_filter_ints.at("acquire_persist_ms") == 100 &&
                config.gui_analytics_target_filter_ints.at("hold_ms") == 0 &&
                config.gui_analytics_target_filter_ints.count("gate_min_mm") == 0,
            "analytics.target_filter integers should load, absent keys stay absent");
    write_text(config_path, R"json({
  "schema_id": "orange.app.config", "schema_version": 1,
  "analytics": { "target_filter": { "mode": "sometimes" } }
})json");
    require_load_fails(config_path, "analytics.target_filter.mode must be");
    write_text(config_path, R"json({
  "schema_id": "orange.app.config", "schema_version": 1,
  "analytics": { "target_filter": { "hold_ms": 60001 } }
})json");
    require_load_fails(config_path, "hold_ms");
    write_text(config_path, R"json({
  "schema_id": "orange.app.config", "schema_version": 1,
  "analytics": { "target_filter": { "gate_mm": 3 } }
})json");
    require_load_fails(config_path, "unknown key gate_mm");
    std::filesystem::remove_all(root);
}

void test_invalid_crop_qp_fails()
{
    for (const char* qp : {"0", "52"}) {
        const std::filesystem::path root = make_temp_dir();
        const std::filesystem::path config_path = root / "default.json";
        write_text(
            config_path,
            std::string(R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "recording": { "crop": { "external_ipc": { "qp": )json") + qp + R"json( } } }
})json");
        require_load_fails(config_path, "recording.crop.external_ipc.qp must be in [1,51]");
        std::filesystem::remove_all(root);
    }
}

void test_invalid_crop_queue_depth_fails()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "default.json";
    write_text(
        config_path,
        R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "recording": {
    "crop": {
      "external_ipc": {
        "encode_queue_depth": 0
      }
    }
  }
})json");

    require_load_fails(config_path, "recording.crop.external_ipc.encode_queue_depth must be in [1,4096]");
    std::filesystem::remove_all(root);
}

void test_invalid_crop_recorder_gpu_fails()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "default.json";
    write_text(
        config_path,
        R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "recording": {
    "crop": {
      "external_ipc": {
        "recorder_gpu_id": 256
      }
    }
  }
})json");

    require_load_fails(config_path, "recording.crop.external_ipc.recorder_gpu_id must be in [0,255]");
    std::filesystem::remove_all(root);
}

void test_invalid_crop_recorder_gpu_map_fails()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "default.json";
    write_text(
        config_path,
        R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "recording": {
    "crop": {
      "external_ipc": {
        "recorder_gpu_ids_by_serial": {
          "2010095": "gpu8"
        }
      }
    }
  }
})json");

    require_load_fails(
        config_path,
        "recording.crop.external_ipc.recorder_gpu_ids_by_serial.2010095 must be an integer");
    std::filesystem::remove_all(root);
}

void test_invalid_stream_downsample_fails()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "default.json";
    write_text(
        config_path,
        R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "gui": {
    "stream": {
      "downsample": 3
    }
  }
})json");

    require_load_fails(config_path, "gui.stream.downsample must be one of 1, 2, 4, 8, or 16");
    std::filesystem::remove_all(root);
}

void test_invalid_speed_graph_type_fails()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "default.json";
    write_text(
        config_path,
        R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "gui": {
    "telemetry": {
      "show_speed_graphs": 1
    }
  }
})json");

    require_load_fails(config_path, "gui.telemetry.show_speed_graphs must be a boolean");
    std::filesystem::remove_all(root);
}

void test_invalid_local_control_field_fails()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "default.json";
    write_text(
        config_path,
        R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "gui": {
    "local_control": {
      "citrus_completion_stop_enabled": "yes"
    }
  }
})json");

    require_load_fails(
        config_path,
        "gui.local_control.citrus_completion_stop_enabled must be a boolean");
    std::filesystem::remove_all(root);
}


const char* kImageLevelsCameraConfig = R"json({
  "schema_id": "orange.camera.config",
  "schema_version": 4,
  "device_serial_number": "2010095",
  "name": "Cam2010095",
  "width": 4512,
  "height": 1792,
  "offset_x": 0,
  "offset_y": 1360,
  "frame_rate": 250,
  "gain": 256,
  "exposure": 150,
  "pixel_format": "Mono8",
  "color_temp": "CT_3000K",
  "source_gpu_id": 7,
  "gpu_direct": true,
  "color": false,
  "focus": 3185,
  "iris": 19,
  "image_levels": IMAGE_LEVELS
})json";

// Writes the camera config through the GUI's save path and reads it back.
nlohmann::json saved_camera_config(CameraParams params, const std::filesystem::path& path)
{
    params.config_path = path.string();
    std::string error;
    require(save_camera_json_config(params, &error), "save_camera_json_config: " + error);
    std::ifstream in(path);
    return nlohmann::json::parse(in);
}

std::string camera_config_with_image_levels(const std::string& block)
{
    std::string text = kImageLevelsCameraConfig;
    text.replace(text.find("IMAGE_LEVELS"), std::string("IMAGE_LEVELS").size(), block);
    return text;
}

void test_camera_config_image_levels_round_trip()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "2010095.json";
    const std::string block = R"json({
    "schema_id": "orange.camera.image_levels",
    "schema_version": 1,
    "expected_mean": 210.5,
    "mean_tolerance_fraction": 0.1,
    "max_saturated_fraction": 0.001,
    "basis": {"source": "gui_measurement", "settings": {"iris": 19}}
  })json";
    write_text(config_path, camera_config_with_image_levels(block));
    CameraParams params{};
    load_camera_json_config_files(config_path.string(), &params, 0, 1);
    require(params.image_levels.configured, "image_levels should load");
    require(params.image_levels.expected_mean && *params.image_levels.expected_mean == 210.5, "expected_mean loads");
    require(params.image_levels.max_saturated_fraction && *params.image_levels.max_saturated_fraction == 0.001,
            "max_saturated_fraction loads");
    const nlohmann::json saved = saved_camera_config(params, root / "saved.json");
    nlohmann::json as_v2 = nlohmann::json::parse(block);
    as_v2["schema_version"] = 2;
    as_v2["region"] = "whole_frame";
    require(saved.at("image_levels") == as_v2, "a v1 image_levels block is saved as v2, whole_frame");

    const std::string block_v2 = R"json({
    "schema_id": "orange.camera.image_levels",
    "schema_version": 2,
    "region": "dish_interior",
    "expected_mean": 150.0,
    "mean_tolerance_fraction": 0.1,
    "max_saturated_fraction": 0.002,
    "basis": {"source": "gui_measurement", "settings": {"iris": 19}}
  })json";
    write_text(config_path, camera_config_with_image_levels(block_v2));
    CameraParams params_v2{};
    load_camera_json_config_files(config_path.string(), &params_v2, 0, 1);
    require(params_v2.image_levels.region == orange::image_levels::LevelsRegion::kDishInterior,
            "v2 dish_interior loads");
    require(saved_camera_config(params_v2, root / "saved_v2.json").at("image_levels") ==
                nlohmann::json::parse(block_v2),
            "v2 image_levels round-trips through save");

    write_text(config_path, std::string(kImageLevelsCameraConfig).replace(
        std::string(kImageLevelsCameraConfig).find(",\n  \"image_levels\": IMAGE_LEVELS"),
        std::string(",\n  \"image_levels\": IMAGE_LEVELS").size(), ""));
    CameraParams without{};
    load_camera_json_config_files(config_path.string(), &without, 0, 1);
    require(!without.image_levels.configured, "no block, not configured");
    require(!saved_camera_config(without, root / "saved_without.json").contains("image_levels"), "no block is saved");

    write_text(config_path, camera_config_with_image_levels(
        R"json({"schema_id": "orange.camera.image_levels", "schema_version": 1, "max_saturated_fraction": 0.1, "typo": 1})json"));
    bool refused = false;
    try {
        CameraParams bad{};
        load_camera_json_config_files(config_path.string(), &bad, 0, 1);
    } catch (const std::runtime_error& ex) {
        refused = std::string(ex.what()).find("image_levels has an unknown field: typo") != std::string::npos;
    }
    require(refused, "an unknown image_levels field refuses the camera config");
    std::filesystem::remove_all(root);
}

void test_image_levels_check_app_config()
{
    const std::filesystem::path root = make_temp_dir();
    const std::filesystem::path config_path = root / "default.json";
    AppStorageConfig defaults = load_from_path(root / "missing.json");
    require(defaults.image_levels_check_enabled && defaults.image_levels_check_rehome_iris &&
                defaults.image_levels_check_housekeeping_cpu == -1,
            "image_levels_check defaults");
    write_text(config_path, R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "gui": {"exposure_check": {"enabled": true, "expected_preview_mean_by_serial": {"2010095": 179.0}}},
  "image_levels_check": {"enabled": false, "rehome_iris": false, "housekeeping_cpu": 3}
})json");
    const AppStorageConfig config = load_from_path(config_path);
    require(!config.image_levels_check_enabled && !config.image_levels_check_rehome_iris &&
                config.image_levels_check_housekeeping_cpu == 3,
            "image_levels_check loads; the old gui.exposure_check is ignored");
    write_text(config_path, R"json({
  "schema_id": "orange.app.config",
  "schema_version": 1,
  "image_levels_check": {"expected_mean": 3}
})json");
    require_load_fails(config_path, "image_levels_check has an unknown field `expected_mean`");
    std::filesystem::remove_all(root);
}

}  // namespace

int main()
{
    struct TestCase {
        const char* name;
        void (*fn)();
    };

    const TestCase tests[] = {
        {"missing_config_uses_defaults", &test_missing_config_uses_defaults},
        {"loads_gui_and_crop_defaults", &test_loads_gui_and_crop_defaults},
        {"clip_seconds_without_record_for_loads", &test_clip_seconds_without_record_for_loads},
        {"loads_manual_gui_citrus_completion_profile",
         &test_loads_manual_gui_citrus_completion_profile},
        {"real_crop_sink_aliases_in_process", &test_real_crop_sink_aliases_in_process},
        {"empty_app_sink_mode_is_not_configured",
         &test_empty_app_sink_mode_is_not_configured},
        {"camera_config_scan_ignores_editor_and_temp_files",
         &test_camera_config_scan_ignores_editor_and_temp_files},
        {"save_camera_configs_to_folder_writes_schema_four_files",
         &test_save_camera_configs_to_folder_writes_schema_four_files},
        {"camera_config_loads_lens_control_flag", &test_camera_config_loads_lens_control_flag},
        {"camera_config_lens_control_defaults_enabled",
         &test_camera_config_lens_control_defaults_enabled},
        {"recording_fail_on_drop_flag_parsing", &test_recording_fail_on_drop_flag_parsing},
        {"recording_encode_bitrate_parsing_and_resolution",
         &test_recording_encode_bitrate_parsing_and_resolution},
        {"recording_snapshot_includes_camera_coordinate_frame",
         &test_recording_snapshot_includes_camera_coordinate_frame},
        {"citrus_binding_request_version_key_is_ignored", &test_citrus_binding_request_version_key_is_ignored},
        {"invalid_crop_sink_fails", &test_invalid_crop_sink_fails},
        {"invalid_crop_queue_depth_fails", &test_invalid_crop_queue_depth_fails},
        {"invalid_crop_qp_fails", &test_invalid_crop_qp_fails},
        {"spatial_mask_keys", &test_spatial_mask_keys},
        {"target_filter_keys", &test_target_filter_keys},
        {"invalid_crop_recorder_gpu_fails", &test_invalid_crop_recorder_gpu_fails},
        {"invalid_crop_recorder_gpu_map_fails", &test_invalid_crop_recorder_gpu_map_fails},
        {"invalid_stream_downsample_fails", &test_invalid_stream_downsample_fails},
        {"invalid_speed_graph_type_fails", &test_invalid_speed_graph_type_fails},
        {"invalid_local_control_field_fails", &test_invalid_local_control_field_fails},
        {"camera_config_image_levels_round_trip", &test_camera_config_image_levels_round_trip},
        {"image_levels_check_app_config", &test_image_levels_check_app_config},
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

    std::cout << "All app storage config tests passed.\n";
    return EXIT_SUCCESS;
}
