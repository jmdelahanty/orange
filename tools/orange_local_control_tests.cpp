#include "orange_local_control.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using orange::control::LocalControlServer;
using orange::control::LocalControlServerOptions;
using orange::control::LocalControlStatusSnapshot;
using orange::control::ParseLocalControlRequest;
using orange::control::PendingLocalControlCommand;
using orange::control::RecorderReadinessSnapshot;
using orange::control::AppendLocalControlEventLog;

void require(const bool condition, const std::string& message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

std::filesystem::path temp_path(const std::string& name)
{
    return std::filesystem::path("/tmp") /
           ("orange_local_control_test_" + std::to_string(getpid()) + "_" + name);
}

nlohmann::json request_json(const std::string& method,
                            const std::string& request_id,
                            const std::string& operation_id = {},
                            nlohmann::json params = nlohmann::json::object())
{
    nlohmann::json request = {
        {"schema_id", orange::control::kLocalControlRequestSchemaId},
        {"schema_version", orange::control::kLocalControlSchemaVersion},
        {"method", method},
        {"request_id", request_id},
        {"source", "test"},
        {"params", std::move(params)},
    };
    if (!operation_id.empty()) {
        request["operation_id"] = operation_id;
    }
    return request;
}

nlohmann::json send_request(const std::filesystem::path& socket_path,
                            const nlohmann::json& request)
{
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    require(fd >= 0, "socket() failed");

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const std::string path = socket_path.string();
    require(path.size() < sizeof(addr.sun_path), "test socket path too long");
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

    const int deadline_ms = 2000;
    const auto start = std::chrono::steady_clock::now();
    while (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - start)
                                    .count();
        if (elapsed_ms > deadline_ms) {
            close(fd);
            throw std::runtime_error("connect() timed out");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    const std::string rendered = request.dump() + "\n";
    require(write(fd, rendered.data(), rendered.size()) == static_cast<ssize_t>(rendered.size()),
            "write() failed");
    shutdown(fd, SHUT_WR);

    std::string response_text;
    std::array<char, 4096> buffer{};
    for (;;) {
        const ssize_t bytes = read(fd, buffer.data(), buffer.size());
        if (bytes < 0) {
            close(fd);
            throw std::runtime_error("read() failed");
        }
        if (bytes == 0) {
            break;
        }
        response_text.append(buffer.data(), static_cast<std::size_t>(bytes));
    }
    close(fd);
    return nlohmann::json::parse(response_text);
}

LocalControlStatusSnapshot healthy_status()
{
    LocalControlStatusSnapshot status;
    status.updated_at_utc = "2026-05-28T00:00:00Z";
    status.autorun_stage = "recording";
    status.cameras_open = true;
    status.streaming_active = true;
    status.recording_active = true;
    status.recording_finalizing = false;
    status.active_recorders = 4;
    status.recording_folder = "/tmp/orange_control_test_recording";
    status.recording_sink_mode = "external_ipc";
    status.expected_camera_serials = {"2010093", "2010094"};
    status.open_camera_serials = {"2010093", "2010094"};
    status.stream_selected_camera_serials = {"2010093", "2010094"};
    status.record_selected_camera_serials = {"2010093", "2010094"};
    status.yolo_selected_camera_serials = {"2010093", "2010094"};
    status.crop_selected_camera_serials = {"2010093", "2010094"};
    status.full_frame_recorder = RecorderReadinessSnapshot{
        true,
        true,
        true,
        2,
        2,
        2,
    };
    status.crop_recorder = RecorderReadinessSnapshot{
        true,
        true,
        true,
        2,
        2,
        2,
    };
    return status;
}

LocalControlStatusSnapshot preflight_ready_status()
{
    LocalControlStatusSnapshot status = healthy_status();
    status.autorun_stage = "done";
    status.recording_active = false;
    status.recording_finalizing = false;
    status.recording_finalized = false;
    status.active_recorders = 0;
    return status;
}

nlohmann::json projected_center_preflight_params(
    const std::string& camera_serial = "2010096")
{
    return {
        {"camera_serial", camera_serial},
        {"capture_mode", "visible_projected_crosshair_verification"},
        {"projector_visible_to_camera", true},
        {"exposure_us_requested", 150000.0},
        {"exposure_us_readback", 150000.0},
        {"frame_rate_hz_requested", 2.0},
        {"frame_rate_hz_readback", 2.0},
        {"filter_state", "operator_confirmed_removed"},
    };
}

const nlohmann::json& preflight_effect(const nlohmann::json& response)
{
    return response["effect"]["preflight_projected_center_verification"];
}

void wait_until_running(LocalControlServer* server)
{
    const auto start = std::chrono::steady_clock::now();
    while (!server->running()) {
        const std::string error = server->last_error();
        require(error.empty(), "server failed before listening: " + error);
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - start)
                                    .count();
        require(elapsed_ms < 2000, "server did not report running");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void require_start_server(LocalControlServer* server,
                          const std::filesystem::path& socket_path,
                          const std::filesystem::path& log_path = {})
{
    std::string error;
    const bool started = server->Start({socket_path.string(), log_path.string()}, &error);
    if (!started && error.empty()) {
        error = server->last_error();
    }
    require(
        started,
        "server start failed for socket " + socket_path.string() + ": " + error);
    wait_until_running(server);
}

void test_parse_requires_operation_for_mutating_methods()
{
    std::string error;
    require(!ParseLocalControlRequest(
                request_json("citrus_completion", "req-1", "", {{"experiment_id", "exp-1"}}),
                nullptr,
                &error),
            "citrus_completion without operation_id should fail");
    require(error.find("operation_id") != std::string::npos,
            "failure should mention operation_id");

    require(ParseLocalControlRequest(
                request_json("status", "req-status"),
                nullptr,
                &error),
            "status without operation_id should parse");
}

void test_status_request_returns_readiness_snapshot()
{
    const auto socket_path = temp_path("status.sock");
    const auto log_path = temp_path("status.jsonl");
    std::filesystem::remove(socket_path);
    std::filesystem::remove(log_path);

    LocalControlServer server;
    require_start_server(&server, socket_path, log_path);
    server.UpdateStatus(healthy_status());

    const nlohmann::json response =
        send_request(socket_path, request_json("status", "status-req-1"));
    server.Stop();

    require(response["ok"].get<bool>(), "status response should be ok");
    require(response["accepted"].get<bool>(), "status response should be accepted");
    require(response["status"]["readiness"]["cameras_open"].get<bool>(),
            "status should report cameras open");
    require(response["status"]["readiness"]["selected_cameras_match_expected"].get<bool>(),
            "status should report selected cameras match expected");
    require(response["status"]["phase"].get<std::string>() == "recording",
            "status should expose derived recording phase");
    require(!response["status"]["readiness"]["ready_for_recording_request"].get<bool>(),
            "active recording should not be ready for another start request");
    require(response["status"]["readiness"]["ready_for_citrus_experiment"].get<bool>(),
            "active recording should be ready for Citrus experiment start");
    require(response["status"]["external_recorders"]["full_frame"]["supervisors_ready"].get<bool>(),
            "status should report full-frame recorder ready");
    require(!response["status"]["local_control"]["citrus_completion_stop"]["enabled"].get<bool>(),
            "status should report Citrus completion stop scheduler disabled by default");
    require(!response["status"]["local_control"]["recording_start"]["enabled"].get<bool>(),
            "status should report recording start request disabled by default");
    require(!response["status"]["local_control"]["recording_stop"]["enabled"].get<bool>(),
            "status should report recording stop scheduler disabled by default");
}

void test_status_readiness_matches_expected_camera_sets_without_order_sensitivity()
{
    LocalControlStatusSnapshot status = healthy_status();
    status.autorun_stage = "done";
    status.recording_active = false;
    status.active_recorders = 0;
    status.open_camera_serials = {"2010094", "2010093"};
    status.stream_selected_camera_serials = {"2010094", "2010093"};
    status.record_selected_camera_serials = {"2010094", "2010093"};
    status.yolo_selected_camera_serials = {"2010094", "2010093"};
    status.crop_selected_camera_serials.clear();
    const nlohmann::json json = orange::control::LocalControlStatusSnapshotToJson(status);

    require(json["phase"].get<std::string>() == "streaming", "phase should be streaming");
    require(json["readiness"]["open_cameras_match_expected"].get<bool>(),
            "open camera match should ignore order");
    require(json["readiness"]["selected_cameras_match_expected"].get<bool>(),
            "selection match should ignore order and allow unrequested crop");
    require(json["readiness"]["ready_for_recording_request"].get<bool>(),
            "streaming configured state should be ready for recording request");
    require(!json["readiness"]["ready_for_citrus_experiment"].get<bool>(),
            "Citrus should not start before Orange recording is active");

    status.autorun_stage = "stream_warmup";
    const nlohmann::json warming_up =
        orange::control::LocalControlStatusSnapshotToJson(status);
    require(!warming_up["readiness"]["recording_start_warmup_complete"].get<bool>(),
            "stream warmup should be explicit in local-control readiness");
    require(!warming_up["readiness"]["ready_for_recording_request"].get<bool>(),
            "recording start must remain blocked during stream warmup");

    status.autorun_stage = "done";

    status.record_selected_camera_serials = {"2010093"};
    const nlohmann::json mismatch =
        orange::control::LocalControlStatusSnapshotToJson(status);
    require(!mismatch["readiness"]["record_selection_matches_expected"].get<bool>(),
            "record selection mismatch should be explicit");
    require(!mismatch["readiness"]["ready_for_recording_request"].get<bool>(),
            "recording request should not be ready when record selection mismatches expected cameras");
}

void test_citrus_readiness_requires_external_recorders_when_enabled()
{
    LocalControlStatusSnapshot status = healthy_status();
    status.full_frame_recorder.supervisors_ready = false;
    nlohmann::json json = orange::control::LocalControlStatusSnapshotToJson(status);

    require(!json["readiness"]["ready_for_citrus_experiment"].get<bool>(),
            "Citrus should not start until full-frame external recorders are ready");
    require(!json["readiness"]["full_frame_external_recorders_ready"].get<bool>(),
            "full-frame recorder readiness should remain explicit");

    status.full_frame_recorder.supervisors_ready = true;
    status.crop_recorder.supervisors_ready = false;
    json = orange::control::LocalControlStatusSnapshotToJson(status);
    require(!json["readiness"]["ready_for_citrus_experiment"].get<bool>(),
            "Citrus should not start until crop external recorders are ready");
    require(!json["readiness"]["crop_external_recorders_ready"].get<bool>(),
            "crop recorder readiness should remain explicit");

    status.crop_selected_camera_serials.clear();
    json = orange::control::LocalControlStatusSnapshotToJson(status);
    require(json["readiness"]["ready_for_citrus_experiment"].get<bool>(),
            "unselected crop recording should not block Citrus readiness");
}

void test_status_reports_completed_recording_after_streaming_stop_path()
{
    LocalControlStatusSnapshot status = healthy_status();
    status.autorun_stage = "done";
    status.recording_active = false;
    status.recording_finalizing = false;
    status.recording_finalized = true;
    status.active_recorders = 0;
    status.recording_folder = "/tmp/orange_control_test_finalized";

    const nlohmann::json json = orange::control::LocalControlStatusSnapshotToJson(status);
    require(json["phase"].get<std::string>() == "streaming",
            "completed local-control recording should not force stream shutdown");
    require(json["readiness"]["recording_finalized"].get<bool>(),
            "completed recording should remain visible after finalization");
    require(json["recording"]["folder"].get<std::string>() == status.recording_folder,
            "completed recording folder should remain visible for orchestrator validation");
}

void test_status_recording_manifest_is_null_until_published()
{
    LocalControlStatusSnapshot status = healthy_status();
    status.recording_active = false;
    status.recording_folder = "/tmp/orange_control_test_finalized";
    // Inferred readiness.recording_finalized turns true here; the manifest
    // block must not follow it.
    nlohmann::json json = orange::control::LocalControlStatusSnapshotToJson(status);
    require(json["readiness"]["recording_finalized"].get<bool>(),
            "precondition: recording_finalized is inferred true");
    require(json["local_control"].contains("recording_manifest") &&
                json["local_control"]["recording_manifest"].is_null(),
            "recording_manifest must be present and null until the owner publishes it");

    status.recording_manifest = {
        {"folder", status.recording_folder},
        {"status", "completed"},
        {"written_at_utc", "2026-11-11T20:00:00Z"},
        {"acquisition_index_mapping_sha256", std::string(64, 'a')},
    };
    json = orange::control::LocalControlStatusSnapshotToJson(status);
    require(json["local_control"]["recording_manifest"] == status.recording_manifest,
            "a published recording_manifest must be reported verbatim");
}

void test_status_reports_launch_configuration()
{
    LocalControlStatusSnapshot status = healthy_status();
    nlohmann::json json = orange::control::LocalControlStatusSnapshotToJson(status);
    require(json.contains("configuration") && json["configuration"].is_null(),
            "status.configuration is present and null until the owner sets it");
    status.configuration = {
        {"camera_preset",
         {{"name", "100_cam4_ptp_fourcam"},
          {"path", "/home/x/orange_data/config/local/100_cam4_ptp_fourcam"},
          {"hash_rule", "orange_camera_config_dir_sha256_v1"},
          {"sha256", "sha256:" + std::string(64, 'a')},
          {"loaded_at_utc", "2026-11-21T08:00:00Z"},
          {"error", nullptr}}},
        {"app_config",
         {{"path", "/home/x/orange_data/config/app/default.json"},
          {"status", "loaded"},
          {"loaded_sha256", "sha256:" + std::string(64, 'b')},
          {"loaded_at_utc", "2026-11-21T07:59:00Z"},
          {"error", nullptr}}},
    };
    json = orange::control::LocalControlStatusSnapshotToJson(status);
    require(json["configuration"] == status.configuration, "status.configuration is reported verbatim");
}

void test_status_reports_separate_stop_and_citrus_completion_gates()
{
    LocalControlStatusSnapshot status = healthy_status();
    status.local_control_recording_stop.enabled = false;
    status.local_control_recording_stop.citrus_completion_enabled = true;

    const nlohmann::json json =
        orange::control::LocalControlStatusSnapshotToJson(status);
    require(
        !json["local_control"]["recording_stop"]["enabled"].get<bool>(),
        "generic stop_recording should stay disabled");
    require(
        json["local_control"]["citrus_completion_stop"]["enabled"].get<bool>(),
        "Citrus completion stop should be independently enabled");
}

void test_status_reports_local_control_drain_timeout_telemetry()
{
    LocalControlStatusSnapshot status = healthy_status();
    status.local_control_recording_stop.enabled = true;
    status.local_control_recording_stop.citrus_completion_enabled = true;
    status.local_control_recording_stop.stop_triggered = true;
    status.local_control_recording_stop.drain_active = true;
    status.local_control_recording_stop.drain_timed_out = true;
    status.local_control_recording_stop.forced_finalize_requested = true;
    status.local_control_recording_stop.forced_finalize_stream_stop_requested = true;
    status.local_control_recording_stop.drain_timeout_seconds = 60.0;
    status.local_control_recording_stop.drain_elapsed_seconds = 61.25;
    status.local_control_recording_stop.method = "stop_recording";
    status.local_control_recording_stop.request_id = "stop-req-1";
    status.local_control_recording_stop.operation_id = "stop-op-1";
    status.local_control_recording_stop.reason = "orchestrator_stop";
    status.local_control_recording_stop.stop_triggered_at_utc =
        "2026-05-29T00:00:01Z";
    status.local_control_recording_stop.drain_completed_at_utc.clear();
    status.local_control_recording_stop.forced_finalize_requested_at_utc =
        "2026-05-29T00:01:02Z";
    status.local_control_recording_stop.last_event = "drain_timeout";
    status.local_control_recording_stop.last_event_at_utc =
        "2026-05-29T00:01:02Z";

    const nlohmann::json json =
        orange::control::LocalControlStatusSnapshotToJson(status);
    const auto& stop = json["local_control"]["recording_stop"];
    require(stop["enabled"].get<bool>(), "recording stop control should be enabled");
    require(stop["state"].get<std::string>() == "drain_timeout",
            "active timed-out drain should report drain_timeout state");
    require(stop["health"].get<std::string>() == "critical",
            "active timed-out drain should report critical health");
    require(stop["ack_state"].get<std::string>() == "failed_timeout",
            "active timed-out drain should report failed-timeout ACK state");
    require(stop["error_code"].get<std::string>() == "drain_timeout",
            "timed-out drain should report drain_timeout error code");
    require(stop["stop_triggered"].get<bool>(), "stop should be marked triggered");
    require(stop["drain_active"].get<bool>(), "drain should be marked active");
    require(stop["drain_timed_out"].get<bool>(), "drain timeout should be visible");
    require(stop["forced_finalize_requested"].get<bool>(),
            "timed-out drain should report forced finalize request");
    require(stop["forced_finalize_stream_stop_requested"].get<bool>(),
            "timed-out drain should report forced stream-stop request");
    require(stop["drain_timeout_seconds"].get<double>() == 60.0,
            "drain timeout threshold should be visible");
    require(stop["drain_elapsed_seconds"].get<double>() == 61.25,
            "drain elapsed seconds should be visible");
    require(stop["stop_triggered_at_utc"].get<std::string>() ==
                "2026-05-29T00:00:01Z",
            "stop trigger timestamp should be visible");
    require(stop["drain_completed_at_utc"].get<std::string>().empty(),
            "unfinished drain should have no completion timestamp");
    require(stop["forced_finalize_requested_at_utc"].get<std::string>() ==
                "2026-05-29T00:01:02Z",
            "forced finalize request timestamp should be visible");
    require(stop["last_event"].get<std::string>() == "drain_timeout",
            "last scheduler event should report drain timeout");

    const auto& completion_alias =
        json["local_control"]["citrus_completion_stop"];
    require(completion_alias["drain_timed_out"].get<bool>(),
            "compatibility alias should expose drain timeout");
    require(completion_alias["forced_finalize_requested"].get<bool>(),
            "compatibility alias should expose forced finalize request");
    require(completion_alias["forced_finalize_stream_stop_requested"].get<bool>(),
            "compatibility alias should expose forced stream-stop request");
    require(completion_alias["health"].get<std::string>() == "critical",
            "compatibility alias should expose critical health");
    require(completion_alias["ack_state"].get<std::string>() == "failed_timeout",
            "compatibility alias should expose failed-timeout ACK state");
    require(completion_alias["request_id"].get<std::string>() == "stop-req-1",
            "compatibility alias should mirror stop request id");
}

void test_status_reports_finalized_after_drain_timeout_as_warning()
{
    LocalControlStatusSnapshot status = healthy_status();
    status.local_control_recording_stop.enabled = true;
    status.local_control_recording_stop.citrus_completion_enabled = true;
    status.local_control_recording_stop.stop_triggered = true;
    status.local_control_recording_stop.drain_active = false;
    status.local_control_recording_stop.drain_timed_out = true;
    status.local_control_recording_stop.forced_finalize_requested = true;
    status.local_control_recording_stop.forced_finalize_stream_stop_requested = true;
    status.local_control_recording_stop.drain_timeout_seconds = 60.0;
    status.local_control_recording_stop.drain_elapsed_seconds = 62.0;
    status.local_control_recording_stop.method = "stop_recording";
    status.local_control_recording_stop.request_id = "stop-req-2";
    status.local_control_recording_stop.operation_id = "stop-op-2";
    status.local_control_recording_stop.stop_triggered_at_utc =
        "2026-05-29T00:00:01Z";
    status.local_control_recording_stop.drain_completed_at_utc =
        "2026-05-29T00:01:03Z";
    status.local_control_recording_stop.forced_finalize_requested_at_utc =
        "2026-05-29T00:01:02Z";
    status.local_control_recording_stop.last_event =
        "finalized_after_drain_timeout";

    const nlohmann::json json =
        orange::control::LocalControlStatusSnapshotToJson(status);
    const auto& stop = json["local_control"]["recording_stop"];
    require(stop["state"].get<std::string>() == "finalized_after_drain_timeout",
            "completed timed-out drain should report finalized-after-timeout state");
    require(stop["health"].get<std::string>() == "warning",
            "completed timed-out drain should report warning health");
    require(stop["ack_state"].get<std::string>() == "failed_timeout",
            "completed timed-out drain should report failed-timeout ACK state");
    require(stop["error_code"].get<std::string>() == "drain_timeout",
            "completed timed-out drain should retain drain_timeout error code");
    require(stop["forced_finalize_requested"].get<bool>(),
            "completed timed-out drain should report forced finalize request");
    require(stop["forced_finalize_stream_stop_requested"].get<bool>(),
            "completed timed-out drain should report forced stream-stop request");
    require(stop["forced_finalize_requested_at_utc"].get<std::string>() ==
                "2026-05-29T00:01:02Z",
            "completed timed-out drain should retain forced finalize timestamp");
}

void test_status_reports_recording_stop_ack_states()
{
    LocalControlStatusSnapshot status = healthy_status();
    status.local_control_recording_stop.enabled = true;

    nlohmann::json json = orange::control::LocalControlStatusSnapshotToJson(status);
    require(
        json["local_control"]["recording_stop"]["ack_state"].get<std::string>() == "idle",
        "idle stop control should report idle ACK state");

    status.local_control_recording_stop.scheduled = true;
    json = orange::control::LocalControlStatusSnapshotToJson(status);
    require(
        json["local_control"]["recording_stop"]["ack_state"].get<std::string>() == "accepted",
        "scheduled stop control should report accepted ACK state");

    status.local_control_recording_stop.scheduled = false;
    status.local_control_recording_stop.stop_triggered = true;
    json = orange::control::LocalControlStatusSnapshotToJson(status);
    require(
        json["local_control"]["recording_stop"]["ack_state"].get<std::string>() == "executing",
        "triggered stop control should report executing ACK state");

    status.local_control_recording_stop.drain_completed_at_utc =
        "2026-05-29T00:00:02Z";
    json = orange::control::LocalControlStatusSnapshotToJson(status);
    require(
        json["local_control"]["recording_stop"]["ack_state"].get<std::string>() == "executed",
        "finalized stop control should report executed ACK state");

    status.local_control_recording_stop = {};
    status.local_control_recording_stop.enabled = true;
    status.local_control_recording_stop.last_event = "ignored_not_recording";
    json = orange::control::LocalControlStatusSnapshotToJson(status);
    require(
        json["local_control"]["recording_stop"]["ack_state"].get<std::string>() == "ignored",
        "ignored stop control should report ignored ACK state");
}

void test_append_local_control_event_log_creates_jsonl()
{
    const auto log_path = temp_path("nested/events.jsonl");
    std::filesystem::remove_all(log_path.parent_path());

    std::string error;
    require(
        AppendLocalControlEventLog(
            log_path.string(),
            {
                {"schema_id", "orange.local_control.gui_event"},
                {"schema_version", 1},
                {"event", "recording_stop_triggered"},
                {"event_at_utc", "2026-05-29T00:00:01Z"},
                {"request_id", "stop-req-1"},
            },
            &error),
        "event log append should succeed: " + error);
    require(
        AppendLocalControlEventLog(
            log_path.string(),
            {
                {"schema_id", "orange.local_control.gui_event"},
                {"schema_version", 1},
                {"event", "recording_drain_finalized"},
                {"event_at_utc", "2026-05-29T00:00:02Z"},
                {"request_id", "stop-req-1"},
            },
            &error),
        "second event log append should succeed: " + error);

    std::ifstream in(log_path);
    require(static_cast<bool>(in), "event log should exist");
    std::string line1;
    std::string line2;
    std::getline(in, line1);
    std::getline(in, line2);
    require(!line1.empty() && !line2.empty(), "event log should contain two lines");
    const nlohmann::json first = nlohmann::json::parse(line1);
    const nlohmann::json second = nlohmann::json::parse(line2);
    require(first["event"].get<std::string>() == "recording_stop_triggered",
            "first event should parse");
    require(second["event"].get<std::string>() == "recording_drain_finalized",
            "second event should parse");
    require(second["request_id"].get<std::string>() == "stop-req-1",
            "event log should preserve request id");
}

void test_server_start_truncates_local_control_event_log()
{
    const auto socket_path = temp_path("truncate_log.sock");
    const auto log_path = temp_path("truncate_log/events.jsonl");
    std::filesystem::remove(socket_path);
    std::filesystem::create_directories(log_path.parent_path());
    {
        std::ofstream out(log_path);
        out << "{\"stale\":true}\n";
    }

    LocalControlServer server;
    require_start_server(&server, socket_path, log_path);
    server.Stop();

    std::ifstream in(log_path);
    require(static_cast<bool>(in), "event log should exist after server start");
    const std::string contents(
        (std::istreambuf_iterator<char>(in)),
        std::istreambuf_iterator<char>());
    require(contents.empty(), "server start should truncate stale event log contents");
}

void test_server_start_refuses_live_socket_without_truncating_log()
{
    const auto socket_path = temp_path("live_socket_refusal.sock");
    const auto log_path = temp_path("live_socket_refusal/events.jsonl");
    std::filesystem::remove(socket_path);
    std::filesystem::remove_all(log_path.parent_path());

    LocalControlServer first_server;
    require_start_server(&first_server, socket_path, log_path);
    first_server.UpdateStatus(healthy_status());

    std::string append_error;
    require(
        AppendLocalControlEventLog(
            log_path.string(),
            {
                {"schema_id", "orange.local_control.gui_event"},
                {"schema_version", 1},
                {"event", "first_server_row"},
                {"event_at_utc", "2026-05-29T00:00:01Z"},
                {"request_id", "first-server"},
            },
            &append_error),
        "event log append should succeed before conflicting start: " + append_error);

    LocalControlServer second_server;
    std::string start_error;
    const bool second_started =
        second_server.Start({socket_path.string(), log_path.string()}, &start_error);
    if (second_started) {
        second_server.Stop();
    }
    require(!second_started, "second server start should refuse a live socket");
    require(
        start_error.find("already owned by another process") != std::string::npos,
        "second server error should report socket ownership lock, got: " + start_error);

    std::ifstream in(log_path);
    require(static_cast<bool>(in), "event log should remain readable after failed start");
    std::string line;
    std::getline(in, line);
    require(!line.empty(), "event log row should survive failed conflicting start");
    const nlohmann::json row = nlohmann::json::parse(line);
    require(
        row["event"].get<std::string>() == "first_server_row",
        "failed conflicting start must not truncate the running server log");

    const nlohmann::json status =
        send_request(socket_path, request_json("status", "status-after-conflict"));
    require(status["ok"].get<bool>(), "first server should still answer after conflict");
    first_server.Stop();
}

void test_server_start_refuses_lockless_live_socket_without_truncating_log()
{
    const auto socket_path = temp_path("lockless_live_socket.sock");
    const auto log_path = temp_path("lockless_live_socket/events.jsonl");
    std::filesystem::remove(socket_path);
    std::filesystem::remove_all(log_path.parent_path());
    std::filesystem::create_directories(log_path.parent_path());
    {
        std::ofstream out(log_path);
        out << "{\"event\":\"existing_row\"}\n";
    }

    const int listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    require(listen_fd >= 0, "raw socket() should succeed");
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const std::string socket_text = socket_path.string();
    std::strncpy(addr.sun_path, socket_text.c_str(), sizeof(addr.sun_path) - 1);
    require(
        bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
        "raw bind() should succeed");
    require(listen(listen_fd, 1) == 0, "raw listen() should succeed");

    LocalControlServer server;
    std::string error;
    const bool started = server.Start({socket_path.string(), log_path.string()}, &error);
    if (started) {
        server.Stop();
    }
    close(listen_fd);
    std::filesystem::remove(socket_path);

    require(!started, "server start should refuse a lockless live socket");
    require(
        error.find("already registered by another process") != std::string::npos,
        "server error should report registered live socket, got: " + error);

    std::ifstream in(log_path);
    require(static_cast<bool>(in), "event log should remain readable after lockless refusal");
    std::string line;
    std::getline(in, line);
    require(
        line.find("existing_row") != std::string::npos,
        "lockless live socket refusal must not truncate existing event log");
}

void test_server_start_removes_stale_socket_and_truncates_log()
{
    const auto socket_path = temp_path("stale_socket_recovery.sock");
    const auto log_path = temp_path("stale_socket_recovery/events.jsonl");
    std::filesystem::remove(socket_path);
    std::filesystem::remove_all(log_path.parent_path());
    std::filesystem::create_directories(log_path.parent_path());
    {
        std::ofstream out(log_path);
        out << "{\"event\":\"stale_row\"}\n";
    }

    const int stale_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    require(stale_fd >= 0, "raw stale socket() should succeed");
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const std::string socket_text = socket_path.string();
    std::strncpy(addr.sun_path, socket_text.c_str(), sizeof(addr.sun_path) - 1);
    require(
        bind(stale_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
        "raw stale bind() should succeed");
    close(stale_fd);
    require(
        std::filesystem::exists(socket_path),
        "closed raw socket should leave a filesystem socket path");

    LocalControlServer server;
    require_start_server(&server, socket_path, log_path);
    server.UpdateStatus(healthy_status());
    const nlohmann::json status =
        send_request(socket_path, request_json("status", "status-after-stale-recovery"));
    require(status["ok"].get<bool>(), "server should answer after stale socket recovery");
    server.Stop();

    std::ifstream in(log_path);
    require(static_cast<bool>(in), "event log should exist after stale socket recovery");
    const std::string contents(
        (std::istreambuf_iterator<char>(in)),
        std::istreambuf_iterator<char>());
    require(contents.empty(), "stale socket recovery should truncate stale event log contents");
}


// 2026-10-15: a log left by an earlier root-run Orange (unwritable for the
// invoker) is replaced, and the server starts. Simulated here with a read-only
// file owned by the test user.
void test_server_start_replaces_unwritable_event_log()
{
    const auto socket_path = temp_path("unwritable_log.sock");
    const auto log_path = temp_path("unwritable_log/events.jsonl");
    std::filesystem::remove(socket_path);
    std::filesystem::remove_all(log_path.parent_path());
    std::filesystem::create_directories(log_path.parent_path());
    {
        std::ofstream out(log_path);
        out << "{\"stale\":true}\n";
    }
    std::filesystem::permissions(log_path, std::filesystem::perms::owner_read |
                                               std::filesystem::perms::group_read |
                                               std::filesystem::perms::others_read);
    if (std::ofstream(log_path, std::ios::app)) {
        std::cout << "orange_local_control_tests: unwritable-log case skipped (running as root)\n";
        return;
    }

    LocalControlServer server;
    require_start_server(&server, socket_path, log_path);
    require(std::filesystem::is_socket(socket_path), "the control socket must exist");
    server.Stop();
    std::ifstream in(log_path);
    const std::string contents((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    require(static_cast<bool>(std::ofstream(log_path, std::ios::app)) && contents.empty(),
            "the stale event log must be replaced by a fresh writable one");
}

// The event log is diagnostic: when it cannot be created at all, the server
// still listens.
void test_server_start_listens_without_event_log()
{
    const auto socket_path = temp_path("no_event_log.sock");
    const auto blocker = temp_path("no_event_log_parent_file");
    const auto log_path = blocker / "events.jsonl";
    std::filesystem::remove(socket_path);
    std::filesystem::remove_all(blocker);
    {
        std::ofstream out(blocker);
        out << "not a directory\n";
    }
    LocalControlServer server;
    require_start_server(&server, socket_path, log_path);
    require(std::filesystem::is_socket(socket_path),
            "the control socket must exist although the event log cannot be created");
    server.Stop();
    std::filesystem::remove(blocker);
}

void test_server_start_fails_when_socket_parent_is_not_directory()
{
    const auto parent_path = temp_path("socket_parent_file");
    const auto socket_path = parent_path / "control.sock";
    const auto log_path = temp_path("socket_parent_file_log/events.jsonl");
    std::filesystem::remove_all(parent_path);
    std::filesystem::remove_all(log_path.parent_path());
    {
        std::ofstream out(parent_path);
        out << "not a directory\n";
    }

    LocalControlServer server;
    std::string error;
    const bool started = server.Start({socket_path.string(), log_path.string()}, &error);
    if (started) {
        server.Stop();
    }
    require(!started, "server start should fail when socket parent is not a directory");
    require(
        error.find("failed to create local control socket directory") != std::string::npos,
        "server error should name socket directory creation failure, got: " + error);
    require(
        !std::filesystem::exists(log_path),
        "event log should not be initialized when socket directory creation fails");
}

void test_projected_center_preflight_requires_operation_id()
{
    std::string error;
    require(!ParseLocalControlRequest(
                request_json(
                    "preflight_projected_center_verification",
                    "preflight-missing-operation",
                    "",
                    projected_center_preflight_params()),
                nullptr,
                &error),
            "preflight without operation_id should fail");
    require(
        error.find("operation_id") != std::string::npos,
        "preflight missing operation should mention operation_id");
}

void test_projected_center_preflight_2010096_fails_without_suppression()
{
    const auto socket_path = temp_path("preflight_2010096_missing_suppression.sock");
    std::filesystem::remove(socket_path);

    LocalControlServer server;
    require_start_server(&server, socket_path);
    server.UpdateStatus(preflight_ready_status());

    const nlohmann::json response = send_request(
        socket_path,
        request_json(
            "preflight_projected_center_verification",
            "preflight-req-1",
            "preflight-op-1",
            projected_center_preflight_params("2010096")));
    server.Stop();

    require(response["ok"].get<bool>(), "preflight validation request should be ok");
    require(!response["accepted"].get<bool>(), "missing suppression should fail preflight");
    require(response["diagnostic_only"].get<bool>(), "preflight should be diagnostic-only");
    require(!response["mutation_allowed"].get<bool>(), "preflight should disallow mutation");
    const nlohmann::json& effect = preflight_effect(response);
    require(effect["status"].get<std::string>() == "fail", "preflight effect should fail");
    require(
        effect["light_trigger_suppression"]["required"].get<bool>(),
        "2010096 should require light trigger suppression");
    require(
        effect["blocking_reasons"].dump().find("light_trigger_suppression") != std::string::npos,
        "blocking reasons should mention light trigger suppression");
}

void test_projected_center_preflight_2010096_passes_with_pinout_disabled()
{
    const auto socket_path = temp_path("preflight_2010096_pinout.sock");
    std::filesystem::remove(socket_path);

    nlohmann::json params = projected_center_preflight_params("2010096");
    params["light_trigger_suppression"] = {
        {"method", "pinout_disabled"},
        {"trigger_output_disabled_readback", true},
    };

    LocalControlServer server;
    require_start_server(&server, socket_path);
    server.UpdateStatus(preflight_ready_status());
    const nlohmann::json first = send_request(
        socket_path,
        request_json(
            "preflight_projected_center_verification",
            "preflight-pinout-req-1",
            "preflight-pinout-op",
            params));
    const nlohmann::json duplicate = send_request(
        socket_path,
        request_json(
            "preflight_projected_center_verification",
            "preflight-pinout-req-1",
            "preflight-pinout-op",
            params));
    const nlohmann::json same_operation_duplicate = send_request(
        socket_path,
        request_json(
            "preflight_projected_center_verification",
            "preflight-pinout-req-2",
            "preflight-pinout-op",
            params));
    const std::vector<PendingLocalControlCommand> pending = server.DrainPendingCommands();
    server.Stop();

    require(first["ok"].get<bool>(), "pinout preflight response should be ok");
    require(first["accepted"].get<bool>(), "pinout preflight should pass");
    require(!first["queued_for_gui_thread"].get<bool>(), "preflight should not queue GUI command");
    require(preflight_effect(first)["status"].get<std::string>() == "pass", "effect status pass");
    require(
        preflight_effect(first)["light_trigger_suppression"]["method"].get<std::string>() ==
            "pinout_disabled",
        "effect should preserve pinout method");
    require(duplicate["duplicate"].get<bool>(), "duplicate request_id should be marked duplicate");
    require(
        same_operation_duplicate["duplicate"].get<bool>(),
        "duplicate operation_id should be marked duplicate");
    require(pending.empty(), "preflight must not create pending commands");
}

void test_projected_center_preflight_2010096_passes_with_outlets_off()
{
    const auto socket_path = temp_path("preflight_2010096_outlets.sock");
    std::filesystem::remove(socket_path);

    nlohmann::json params = projected_center_preflight_params("2010096");
    params["light_trigger_suppression"] = {
        {"method", "pancake_batter_outlets_7_8_off"},
        {"outlets", nlohmann::json::array({7, 8})},
        {"outlets_confirmed_off", true},
    };

    LocalControlServer server;
    require_start_server(&server, socket_path);
    server.UpdateStatus(preflight_ready_status());
    const nlohmann::json response = send_request(
        socket_path,
        request_json(
            "preflight_projected_center_verification",
            "preflight-outlets-req",
            "preflight-outlets-op",
            params));
    server.Stop();

    require(response["accepted"].get<bool>(), "outlets preflight should pass");
    require(
        preflight_effect(response)["light_trigger_suppression"]["method"].get<std::string>() ==
            "pancake_batter_outlets_7_8_off",
        "effect should preserve outlet method");
    require(
        preflight_effect(response)["light_trigger_suppression"]["outlets"]["outlets_confirmed_off"].get<bool>(),
        "outlets confirmation should be visible");
}

void test_projected_center_preflight_fails_missing_filter_confirmation()
{
    const auto socket_path = temp_path("preflight_missing_filter.sock");
    std::filesystem::remove(socket_path);
    nlohmann::json params = projected_center_preflight_params("2010095");
    params["filter_state"] = "unknown";

    LocalControlServer server;
    require_start_server(&server, socket_path);
    server.UpdateStatus(preflight_ready_status());
    const nlohmann::json response = send_request(
        socket_path,
        request_json(
            "preflight_projected_center_verification",
            "preflight-filter-req",
            "preflight-filter-op",
            params));
    server.Stop();

    require(!response["accepted"].get<bool>(), "missing filter confirmation should fail");
    require(
        preflight_effect(response)["blocking_reasons"].dump().find("filter_not_operator_confirmed_removed") !=
            std::string::npos,
        "blocking reason should name missing filter confirmation");
    require(
        !preflight_effect(response)["light_trigger_suppression"]["required"].get<bool>(),
        "non-2010096 should not require suppression by default");
}

void test_projected_center_preflight_fails_exposure_and_frame_rate_thresholds()
{
    const auto socket_path = temp_path("preflight_thresholds.sock");
    std::filesystem::remove(socket_path);
    nlohmann::json params = projected_center_preflight_params("2010095");
    params["exposure_us_requested"] = 99999.0;
    params["exposure_us_readback"] = 50000.0;
    params["frame_rate_hz_requested"] = 6.0;
    params["frame_rate_hz_readback"] = 10.0;

    LocalControlServer server;
    require_start_server(&server, socket_path);
    server.UpdateStatus(preflight_ready_status());
    const nlohmann::json response = send_request(
        socket_path,
        request_json(
            "preflight_projected_center_verification",
            "preflight-thresholds-req",
            "preflight-thresholds-op",
            params));
    server.Stop();

    const nlohmann::json& effect = preflight_effect(response);
    require(!response["accepted"].get<bool>(), "threshold failures should fail preflight");
    require(effect["exposure_us_min_required"].get<double>() == 100000.0,
            "default min exposure should be visible");
    require(effect["frame_rate_hz_max_allowed"].get<double>() == 5.0,
            "default max frame rate should be visible");
    const std::string reasons = effect["blocking_reasons"].dump();
    require(reasons.find("exposure_us_requested_below_minimum") != std::string::npos,
            "requested exposure threshold reason");
    require(reasons.find("exposure_us_readback_below_minimum") != std::string::npos,
            "readback exposure threshold reason");
    require(reasons.find("frame_rate_hz_requested_above_maximum") != std::string::npos,
            "requested frame rate threshold reason");
    require(reasons.find("frame_rate_hz_readback_above_maximum") != std::string::npos,
            "readback frame rate threshold reason");
}

void test_projected_center_preflight_rejects_recording_active()
{
    const auto socket_path = temp_path("preflight_recording_active.sock");
    std::filesystem::remove(socket_path);

    nlohmann::json params = projected_center_preflight_params("2010095");
    LocalControlServer server;
    require_start_server(&server, socket_path);
    server.UpdateStatus(healthy_status());
    const nlohmann::json response = send_request(
        socket_path,
        request_json(
            "preflight_projected_center_verification",
            "preflight-recording-req",
            "preflight-recording-op",
            params));
    server.Stop();

    require(!response["accepted"].get<bool>(), "recording-active status should fail preflight");
    require(
        preflight_effect(response)["blocking_reasons"].dump().find("recording_active") != std::string::npos,
        "recording-active reason should be visible");
}

void test_citrus_completion_is_diagnostic_ack_and_logged()
{
    const auto socket_path = temp_path("completion.sock");
    const auto log_path = temp_path("completion.jsonl");
    std::filesystem::remove(socket_path);
    std::filesystem::remove(log_path);

    LocalControlServer server;
    require_start_server(&server, socket_path, log_path);
    server.UpdateStatus(healthy_status());

    const nlohmann::json request = request_json(
        "citrus_completion",
        "completion-req-1",
        "experiment-42",
        {{"experiment_id", "citrus-exp-42"},
         {"terminal_state", "completed"},
         {"grace_seconds", 10}});
    const nlohmann::json first = send_request(socket_path, request);
    const nlohmann::json duplicate = send_request(socket_path, request);
    const nlohmann::json same_operation_duplicate = send_request(
        socket_path,
        request_json(
            "citrus_completion",
            "completion-req-2",
            "experiment-42",
            {{"experiment_id", "citrus-exp-42"},
             {"terminal_state", "completed"},
             {"grace_seconds", 5}}));
    const std::vector<PendingLocalControlCommand> pending =
        server.DrainPendingCommands();
    const std::vector<PendingLocalControlCommand> second_drain =
        server.DrainPendingCommands();
    server.Stop();

    require(first["ok"].get<bool>(), "completion response should be ok");
    require(first["accepted"].get<bool>(), "completion response should be accepted");
    require(first["diagnostic_only"].get<bool>(), "completion should be diagnostic-only");
    require(first["queued_for_gui_thread"].get<bool>(),
            "first completion request should queue for GUI-thread handling");
    require(!first["effect"]["recording_lifecycle_mutated"].get<bool>(),
            "completion must not mutate recording lifecycle");
    require(duplicate["duplicate"].get<bool>(), "second completion request should be duplicate");
    require(duplicate["ok"].get<bool>(), "duplicate completion request should still be ok");
    require(duplicate["accepted"].get<bool>(),
            "duplicate completion request should still be accepted");
    require(!duplicate["queued_for_gui_thread"].get<bool>(),
            "duplicate completion request should not queue again");
    require(same_operation_duplicate["duplicate"].get<bool>(),
            "same method and operation_id should be duplicate with a new request_id");
    require(same_operation_duplicate["ok"].get<bool>(),
            "same-operation duplicate should still be ok");
    require(same_operation_duplicate["accepted"].get<bool>(),
            "same-operation duplicate should still be accepted");
    require(!same_operation_duplicate["queued_for_gui_thread"].get<bool>(),
            "same-operation duplicate should not queue again");
    require(pending.size() == 1, "completion should queue exactly one pending command");
    require(pending[0].method == "citrus_completion",
            "pending command should preserve method");
    require(pending[0].request_id == "completion-req-1",
            "pending command should preserve request_id");
    require(pending[0].operation_id == "experiment-42",
            "pending command should preserve operation_id");
    require(pending[0].params["experiment_id"].get<std::string>() == "citrus-exp-42",
            "pending command should preserve params");
    require(!pending[0].received_at_utc.empty(),
            "pending command should capture receive timestamp");
    require(second_drain.empty(), "pending command drain should be empty after first drain");

    const std::string log_text = std::filesystem::exists(log_path)
                                     ? std::filesystem::path(log_path).string()
                                     : "";
    require(!log_text.empty(), "event log path should exist");
    std::ifstream log_stream(log_path);
    const std::string contents{
        std::istreambuf_iterator<char>(log_stream),
        std::istreambuf_iterator<char>()};
    require(contents.find("citrus_completion") != std::string::npos,
            "event log should contain completion method");
}

void test_citrus_completion_reports_deferred_lifecycle_mode_when_enabled()
{
    const auto socket_path = temp_path("completion_enabled.sock");
    std::filesystem::remove(socket_path);

    LocalControlServer server;
    LocalControlServerOptions options;
    options.socket_path = socket_path.string();
    options.allow_gui_lifecycle_commands = true;
    std::string error;
    require(server.Start(options, &error), "server start should allow lifecycle command mode");
    wait_until_running(&server);
    server.UpdateStatus(healthy_status());

    const nlohmann::json response = send_request(
        socket_path,
        request_json(
            "citrus_completion",
            "completion-enabled-req-1",
            "experiment-enabled-42",
            {{"experiment_id", "citrus-exp-42"},
             {"terminal_state", "completed"},
             {"grace_seconds", 0}}));
    server.Stop();

    require(response["ok"].get<bool>(), "completion response should be ok");
    require(!response["diagnostic_only"].get<bool>(),
            "completion response should report non-diagnostic mode when lifecycle commands are enabled");
    require(response["queued_for_gui_thread"].get<bool>(),
            "completion response should still report GUI-thread queueing");
    require(response["effect"]["gui_lifecycle_command_deferred"].get<bool>(),
            "completion response should report deferred GUI lifecycle action");
    require(!response["effect"]["recording_lifecycle_mutated"].get<bool>(),
            "socket thread must still not mutate recording lifecycle");
}

void test_citrus_completion_can_be_enabled_without_stop_recording()
{
    const auto socket_path = temp_path("completion_only_enabled.sock");
    std::filesystem::remove(socket_path);

    LocalControlServer server;
    LocalControlServerOptions options;
    options.socket_path = socket_path.string();
    options.allow_gui_citrus_completion_commands = true;
    std::string error;
    require(server.Start(options, &error),
            "server start should allow citrus_completion-only lifecycle mode");
    wait_until_running(&server);
    server.UpdateStatus(healthy_status());

    const nlohmann::json completion_response = send_request(
        socket_path,
        request_json(
            "citrus_completion",
            "completion-only-req-1",
            "completion-only-op-1",
            {{"experiment_id", "citrus-exp-completion-only"},
             {"terminal_state", "completed"},
             {"grace_seconds", 0}}));
    const nlohmann::json stop_response = send_request(
        socket_path,
        request_json(
            "stop_recording",
            "stop-should-stay-disabled-req-1",
            "stop-should-stay-disabled-op-1",
            {{"reason", "direct_stop_not_allowed"},
             {"grace_seconds", 0}}));
    const std::vector<PendingLocalControlCommand> pending =
        server.DrainPendingCommands();
    server.Stop();

    require(completion_response["ok"].get<bool>(),
            "citrus_completion should be accepted");
    require(!completion_response["diagnostic_only"].get<bool>(),
            "citrus_completion should be non-diagnostic when specifically enabled");
    require(completion_response["queued_for_gui_thread"].get<bool>(),
            "citrus_completion should queue for the GUI thread");
    require(!stop_response["ok"].get<bool>(),
            "stop_recording should remain disabled");
    require(!stop_response["accepted"].get<bool>(),
            "stop_recording should not be accepted");
    require(stop_response["error"]["code"].get<std::string>() ==
                "unsupported_in_diagnostic_mode",
            "stop_recording should report diagnostic-mode unsupported");
    require(pending.size() == 1,
            "only the citrus_completion request should be queued");
    require(pending[0].method == "citrus_completion",
            "queued command should be citrus_completion");
}

void test_stop_recording_queues_when_lifecycle_mode_enabled()
{
    const auto socket_path = temp_path("stop_enabled.sock");
    std::filesystem::remove(socket_path);

    LocalControlServer server;
    LocalControlServerOptions options;
    options.socket_path = socket_path.string();
    options.allow_gui_lifecycle_commands = true;
    std::string error;
    require(server.Start(options, &error), "server start should allow stop_recording mode");
    wait_until_running(&server);
    server.UpdateStatus(healthy_status());

    const nlohmann::json request =
        request_json("stop_recording", "stop-enabled-req-1", "stop-op-1",
                     {{"reason", "orchestrator_stop"},
                      {"grace_seconds", 0}});
    const nlohmann::json first = send_request(socket_path, request);
    const nlohmann::json duplicate = send_request(socket_path, request);
    const nlohmann::json same_operation_duplicate = send_request(
        socket_path,
        request_json("stop_recording", "stop-enabled-req-2", "stop-op-1",
                     {{"reason", "orchestrator_stop_retry"},
                      {"grace_seconds", 5}}));
    const std::vector<PendingLocalControlCommand> pending =
        server.DrainPendingCommands();
    server.Stop();

    require(first["ok"].get<bool>(), "stop_recording response should be ok when enabled");
    require(first["accepted"].get<bool>(),
            "stop_recording response should be accepted when enabled");
    require(!first["diagnostic_only"].get<bool>(),
            "stop_recording response should report non-diagnostic mode when enabled");
    require(first["queued_for_gui_thread"].get<bool>(),
            "stop_recording should queue for GUI-thread handling when enabled");
    require(!first["effect"]["recording_lifecycle_mutated"].get<bool>(),
            "socket thread must not mutate recording lifecycle for stop_recording");
    require(duplicate["duplicate"].get<bool>(),
            "duplicate stop_recording request should be duplicate");
    require(!duplicate["queued_for_gui_thread"].get<bool>(),
            "duplicate stop_recording request should not queue again");
    require(same_operation_duplicate["duplicate"].get<bool>(),
            "same method and operation_id stop_recording should be duplicate with a new request_id");
    require(!same_operation_duplicate["queued_for_gui_thread"].get<bool>(),
            "same-operation stop_recording duplicate should not queue again");
    require(pending.size() == 1, "stop_recording should queue exactly one pending command");
    require(pending[0].method == "stop_recording",
            "pending stop command should preserve method");
    require(pending[0].request_id == "stop-enabled-req-1",
            "pending stop command should preserve request_id");
    require(pending[0].operation_id == "stop-op-1",
            "pending stop command should preserve operation_id");
    require(pending[0].params["reason"].get<std::string>() == "orchestrator_stop",
            "pending stop command should preserve params");
}

void test_start_recording_queues_when_start_mode_enabled()
{
    const auto socket_path = temp_path("start_enabled.sock");
    std::filesystem::remove(socket_path);

    LocalControlServer server;
    LocalControlServerOptions options;
    options.socket_path = socket_path.string();
    options.allow_gui_start_recording_commands = true;
    std::string error;
    require(server.Start(options, &error), "server start should allow start_recording mode");
    wait_until_running(&server);
    LocalControlStatusSnapshot status = healthy_status();
    status.recording_active = false;
    status.active_recorders = 0;
    status.local_control_recording_start.enabled = true;
    server.UpdateStatus(status);

    const nlohmann::json request =
        request_json("start_recording", "start-enabled-req-1", "start-op-1",
                     {{"reason", "orchestrator_start"}});
    const nlohmann::json first = send_request(socket_path, request);
    const nlohmann::json duplicate = send_request(socket_path, request);
    const std::vector<PendingLocalControlCommand> pending =
        server.DrainPendingCommands();
    server.Stop();

    require(first["ok"].get<bool>(), "start_recording response should be ok when enabled");
    require(first["accepted"].get<bool>(),
            "start_recording response should be accepted when enabled");
    require(!first["diagnostic_only"].get<bool>(),
            "start_recording response should report non-diagnostic mode when enabled");
    require(first["queued_for_gui_thread"].get<bool>(),
            "start_recording should queue for GUI-thread handling when enabled");
    require(!first["effect"]["recording_lifecycle_mutated"].get<bool>(),
            "socket thread must not mutate recording lifecycle for start_recording");
    require(!first["effect"]["recording_start_requested"].get<bool>(),
            "socket thread should not directly request recording start");
    require(first["status"]["local_control"]["recording_start"]["enabled"].get<bool>(),
            "status should expose recording start control enabled");
    require(duplicate["duplicate"].get<bool>(),
            "duplicate start_recording request should be duplicate");
    require(!duplicate["queued_for_gui_thread"].get<bool>(),
            "duplicate start_recording request should not queue again");
    require(pending.size() == 1, "start_recording should queue exactly one pending command");
    require(pending[0].method == "start_recording",
            "pending start command should preserve method");
    require(pending[0].request_id == "start-enabled-req-1",
            "pending start command should preserve request_id");
    require(pending[0].operation_id == "start-op-1",
            "pending start command should preserve operation_id");
    require(pending[0].params["reason"].get<std::string>() == "orchestrator_start",
            "pending start command should preserve params");
}

nlohmann::json blank_recording_only_declaration()
{
    return {{"schema_id", "orange.recording_start_declaration"},
            {"schema_version", 1},
            {"declared_by", "delahantyj"},
            {"recording_intent", "recording_only"},
            {"subject_references", {{"schema_version", 1}}}};
}

void test_empty_background_capture_and_start_selection()
{
    const auto socket_path = temp_path("empty_background.sock");
    std::filesystem::remove(socket_path);

    LocalControlServer server;
    LocalControlServerOptions options;
    options.socket_path = socket_path.string();
    options.allow_gui_start_recording_commands = true;
    std::string error;
    require(server.Start(options, &error), "server start should allow start_recording mode");
    wait_until_running(&server);
    LocalControlStatusSnapshot status = healthy_status();
    status.recording_active = false;
    status.active_recorders = 0;
    status.local_control_recording_start.enabled = true;
    status.empty_background_capture = {{"request_id", "cap-1"}, {"state", "captured"}};
    server.UpdateStatus(status);

    const nlohmann::json capture_params = {
        {"declared_by", "jeremy"}, {"dishes_empty", true}, {"stimulus_display", {{"state", "off"}}}};
    const nlohmann::json no_operation =
        send_request(socket_path, request_json("capture_empty_background", "cap-noop", "", capture_params));
    const nlohmann::json not_object = send_request(
        socket_path, request_json("capture_empty_background", "cap-bad", "cap-op-bad", nlohmann::json::array()));
    const nlohmann::json captured =
        send_request(socket_path, request_json("capture_empty_background", "cap-1", "cap-op-1", capture_params));
    // A retry of a refused capture: same operation, new request_id -> queued
    // again; the same request_id is still a duplicate.
    const nlohmann::json retried = send_request(
        socket_path, request_json("capture_empty_background", "cap-1:retry1", "cap-op-1", capture_params));
    const nlohmann::json resent =
        send_request(socket_path, request_json("capture_empty_background", "cap-1", "cap-op-1", capture_params));
    const nlohmann::json selection = {{"capture_id", "2026_11_15_18_00_00"},
                                      {"descriptor_sha256", "sha256:" + std::string(64, 'a')},
                                      {"scene_unchanged_confirmed", true}};
    const nlohmann::json no_declaration = send_request(
        socket_path, request_json("start_recording", "start-nodecl", "start-op-nodecl", {{"empty_background", selection}}));
    const nlohmann::json named = send_request(
        socket_path, request_json("start_recording", "start-named", "start-op-named",
                                  {{"declaration", blank_recording_only_declaration()}, {"empty_background", selection}}));
    const std::vector<PendingLocalControlCommand> pending = server.DrainPendingCommands();
    server.Stop();

    require(!no_operation["ok"].get<bool>(), "capture_empty_background needs an operation_id (it is mutating)");
    require(!not_object["ok"].get<bool>(), "capture_empty_background params must be an object");
    require(captured["ok"].get<bool>() && captured["queued_for_gui_thread"].get<bool>() &&
                captured["effect"]["empty_background_capture_requested"].get<bool>() &&
                captured["effect"]["result_in_status"] == "local_control.empty_background_capture",
            "a capture is accepted, queued for the GUI thread, and points at its status");
    require(captured["status"]["local_control"]["empty_background_capture"]["request_id"] == "cap-1",
            "status carries local_control.empty_background_capture: " + captured["status"].dump().substr(0, 200));
    require(!no_declaration["ok"].get<bool>() &&
                no_declaration["error"]["message"].get<std::string>().find("needs params.declaration") !=
                    std::string::npos,
            "a start naming a capture without its own declaration is refused");
    require(named["ok"].get<bool>() && named["queued_for_gui_thread"].get<bool>(),
            "a declared start naming a capture is queued");
    require(!retried["duplicate"].get<bool>() && retried["queued_for_gui_thread"].get<bool>(),
            "a capture retry under the same operation is queued again");
    require(resent["duplicate"].get<bool>() && !resent["queued_for_gui_thread"].get<bool>(),
            "the same capture request_id is still a duplicate");
    require(pending.size() == 3 && pending[0].method == "capture_empty_background" &&
                pending[0].params == capture_params && pending[0].peer.is_object() &&
                pending[0].peer["uid"] == ::getuid() && pending[1].request_id == "cap-1:retry1" &&
                pending[2].params["empty_background"] == selection,
            "capture and named start reach the GUI thread with params and the SO_PEERCRED peer");
}

void test_confirm_daily_registration()
{
    const auto socket_path = temp_path("daily_registration.sock");
    std::filesystem::remove(socket_path);

    LocalControlServer server;
    LocalControlServerOptions options;
    options.socket_path = socket_path.string();
    options.allow_gui_start_recording_commands = true;
    std::string error;
    require(server.Start(options, &error), "server start should allow start_recording mode");
    wait_until_running(&server);
    LocalControlStatusSnapshot status = healthy_status();
    status.recording_active = false;
    status.active_recorders = 0;
    status.local_control_recording_start.enabled = true;
    status.daily_registration_autorun = {{"stage", "awaiting_operator_confirmation"}, {"transaction_id", "dailyregtxn_x"}};
    server.UpdateStatus(status);

    const nlohmann::json params = {
        {"transaction_id", "dailyregtxn_x"}, {"step", "rims_and_acceptance"}, {"declared_by", "delahantyj"}};
    nlohmann::json wrong_step = params;
    wrong_step["step"] = "accept";
    nlohmann::json extra_key = params;
    extra_key["note"] = "extra";
    const nlohmann::json no_operation =
        send_request(socket_path, request_json("confirm_daily_registration", "conf-noop", "", params));
    const nlohmann::json bad_step =
        send_request(socket_path, request_json("confirm_daily_registration", "conf-step", "conf-op-step", wrong_step));
    const nlohmann::json bad_keys =
        send_request(socket_path, request_json("confirm_daily_registration", "conf-keys", "conf-op-keys", extra_key));
    const nlohmann::json confirmed =
        send_request(socket_path, request_json("confirm_daily_registration", "conf-1", "conf-op-1", params));
    const std::vector<PendingLocalControlCommand> pending = server.DrainPendingCommands();
    server.Stop();

    require(!no_operation["ok"].get<bool>(), "confirm_daily_registration needs an operation_id (it is mutating)");
    require(!bad_step["ok"].get<bool>(), "confirm_daily_registration refuses a step other than rims_and_acceptance");
    require(!bad_keys["ok"].get<bool>(), "confirm_daily_registration refuses extra keys");
    require(confirmed["ok"].get<bool>() && confirmed["queued_for_gui_thread"].get<bool>() &&
                confirmed["effect"]["daily_registration_confirmation_queued"].get<bool>() &&
                confirmed["effect"]["result_in_status"] == "local_control.daily_registration_autorun",
            "a confirmation is accepted, queued for the GUI thread, and points at its status");
    require(confirmed["status"]["local_control"]["daily_registration_autorun"]["stage"] ==
                "awaiting_operator_confirmation",
            "status carries local_control.daily_registration_autorun");
    require(pending.size() == 1 && pending[0].method == "confirm_daily_registration" &&
                pending[0].params == params && pending[0].peer.is_object() && pending[0].peer["uid"] == ::getuid(),
            "the confirmation reaches the GUI thread with its params and the SO_PEERCRED peer");
}

void test_start_recording_orchard_plan_needs_files_root()
{
    const auto socket_path = temp_path("start_orchard.sock");
    std::filesystem::remove(socket_path);

    LocalControlServer server;
    LocalControlServerOptions options;
    options.socket_path = socket_path.string();
    options.allow_gui_start_recording_commands = true;
    std::string error;
    require(server.Start(options, &error), "server start should allow start_recording mode");
    wait_until_running(&server);
    LocalControlStatusSnapshot status = healthy_status();
    status.recording_active = false;
    status.active_recorders = 0;
    status.local_control_recording_start.enabled = true;
    server.UpdateStatus(status);

    const std::filesystem::path fixture_dir =
        std::filesystem::path(ORANGE_SOURCE_DIR) / "tools/fixtures/declaration_v2/orchard_v2";
    nlohmann::json plan;
    for (const auto& entry : std::filesystem::directory_iterator(fixture_dir)) {
        const std::string name = entry.path().filename().string();
        if (name.size() > 24 && name.compare(name.size() - 24, 24, ".orange_declaration.json") == 0) {
            std::ifstream in(entry.path());
            plan = nlohmann::json::parse(in);
        }
    }
    require(plan.is_object(), "the orchard fixture declaration is found");
    const std::string root = fixture_dir.string();

    const nlohmann::json no_root = send_request(
        socket_path, request_json("start_recording", "plan-noroot", "plan-op-noroot", {{"declaration", plan}}));
    const nlohmann::json relative_root = send_request(
        socket_path, request_json("start_recording", "plan-rel", "plan-op-rel",
                                  {{"declaration", plan}, {"declaration_files_root", "tools/fixtures"}}));
    const nlohmann::json v1_with_root = send_request(
        socket_path, request_json("start_recording", "v1-root", "v1-op-root",
                                  {{"declaration", blank_recording_only_declaration()},
                                   {"declaration_files_root", root}}));
    const nlohmann::json root_alone = send_request(
        socket_path, request_json("start_recording", "root-alone", "root-op-alone",
                                  {{"declaration_files_root", root}}));
    const nlohmann::json accepted = send_request(
        socket_path, request_json("start_recording", "plan-ok", "plan-op-ok",
                                  {{"declaration", plan}, {"declaration_files_root", root}}));
    const std::vector<PendingLocalControlCommand> pending = server.DrainPendingCommands();
    server.Stop();

    require(!no_root["ok"].get<bool>() &&
                no_root["error"]["message"].get<std::string>().find("declaration_files_root") != std::string::npos,
            "an orchard declaration without its files root is refused in the response: " + no_root.dump());
    require(!relative_root["ok"].get<bool>(), "a relative files root is refused");
    require(!v1_with_root["ok"].get<bool>(), "a files root is only for an orchard declaration");
    require(!root_alone["ok"].get<bool>(), "a files root without a declaration is refused");
    require(accepted["ok"].get<bool>() && accepted["queued_for_gui_thread"].get<bool>(),
            "an orchard declaration with its files root is queued (the orchestrator's GUI start)");
    require(pending.size() == 1 && pending[0].params["declaration"] == plan &&
                pending[0].params["declaration_files_root"] == root,
            "the declaration and its files root reach the GUI thread unchanged");
}

void test_start_recording_carries_declaration_and_peer()
{
    const auto socket_path = temp_path("start_declaration.sock");
    std::filesystem::remove(socket_path);

    LocalControlServer server;
    LocalControlServerOptions options;
    options.socket_path = socket_path.string();
    options.allow_gui_start_recording_commands = true;
    std::string error;
    require(server.Start(options, &error), "server start should allow start_recording mode");
    wait_until_running(&server);
    LocalControlStatusSnapshot status = healthy_status();
    status.recording_active = false;
    status.active_recorders = 0;
    status.local_control_recording_start.enabled = true;
    server.UpdateStatus(status);

    nlohmann::json bad = blank_recording_only_declaration();
    bad["recording_intent"] = "whatever";
    const nlohmann::json refused = send_request(
        socket_path, request_json("start_recording", "decl-bad", "decl-op-bad", {{"declaration", bad}}));
    nlohmann::json no_identity = blank_recording_only_declaration();
    no_identity.erase("declared_by");
    const nlohmann::json refused_identity = send_request(
        socket_path,
        request_json("start_recording", "decl-noid", "decl-op-noid", {{"declaration", no_identity}}));
    nlohmann::json plan_v2 = blank_recording_only_declaration();
    plan_v2["schema_version"] = 2;
    plan_v2["subject_references"]["schema_version"] = 2;
    plan_v2["source"] = {{"kind", "orange_run_spec"}};
    const nlohmann::json refused_route = send_request(
        socket_path, request_json("start_recording", "decl-route", "decl-op-route", {{"declaration", plan_v2}}));
    const nlohmann::json accepted = send_request(
        socket_path, request_json("start_recording", "decl-ok", "decl-op-ok",
                                  {{"declaration", blank_recording_only_declaration()}}));
    const std::vector<PendingLocalControlCommand> pending = server.DrainPendingCommands();
    server.Stop();

    require(!refused["ok"].get<bool>() && refused["error"]["code"] == "invalid_request",
            "a declaration with an unknown intent is refused before it is queued");
    require(refused["error"]["message"].get<std::string>().find("recording_intent") != std::string::npos,
            "the refusal names the bad field");
    require(!refused_identity["ok"].get<bool>(), "a declaration without declared_by is refused");
    require(!refused_route["ok"].get<bool>() &&
                refused_route["error"]["message"].get<std::string>().find("cannot be declared through") !=
                    std::string::npos,
            "a v2 declaration whose kind is not for the socket is refused in the response");
    require(accepted["ok"].get<bool>() && accepted["queued_for_gui_thread"].get<bool>(),
            "a well-formed declaration is queued");
    require(pending.size() == 1, "only the well-formed start is queued");
    require(pending[0].params["declaration"] == blank_recording_only_declaration(),
            "the declaration reaches the GUI thread unchanged");
    require(pending[0].peer.is_object() && pending[0].peer["uid"] == ::getuid() &&
                pending[0].peer["pid"] == ::getpid(),
            "the queued command names the socket peer from SO_PEERCRED: " + pending[0].peer.dump());
}

nlohmann::json fenced_request_json(const std::string& method,
                                   const std::string& request_id,
                                   const std::string& operation_id,
                                   const uint64_t epoch,
                                   const uint64_t seq,
                                   nlohmann::json params = nlohmann::json::object())
{
    nlohmann::json request =
        request_json(method, request_id, operation_id, std::move(params));
    request["epoch"] = epoch;
    request["seq"] = seq;
    return request;
}

LocalControlServerOptions lifecycle_options(const std::filesystem::path& socket_path)
{
    LocalControlServerOptions options;
    options.socket_path = socket_path.string();
    options.allow_gui_lifecycle_commands = true;
    return options;
}

void require_start_lifecycle_server(LocalControlServer* server,
                                    const LocalControlServerOptions& options)
{
    std::filesystem::remove(options.socket_path);
    std::string error;
    require(server->Start(options, &error),
            "lifecycle server start failed: " + error);
    wait_until_running(server);
    server->UpdateStatus(healthy_status());
}

void test_parse_rejects_invalid_epoch_and_seq()
{
    std::string error;
    nlohmann::json zero_epoch =
        request_json("stop_recording", "fence-parse-req-1", "fence-parse-op-1");
    zero_epoch["epoch"] = 0;
    require(!ParseLocalControlRequest(zero_epoch, nullptr, &error),
            "epoch=0 should fail to parse");
    require(error.find("epoch") != std::string::npos,
            "epoch=0 failure should mention epoch");

    nlohmann::json negative_seq =
        request_json("stop_recording", "fence-parse-req-2", "fence-parse-op-2");
    negative_seq["seq"] = -1;
    require(!ParseLocalControlRequest(negative_seq, nullptr, &error),
            "negative seq should fail to parse");

    nlohmann::json string_epoch =
        request_json("stop_recording", "fence-parse-req-3", "fence-parse-op-3");
    string_epoch["epoch"] = "5";
    require(!ParseLocalControlRequest(string_epoch, nullptr, &error),
            "string epoch should fail to parse");

    orange::control::ParsedLocalControlRequest parsed;
    require(ParseLocalControlRequest(
                fenced_request_json(
                    "stop_recording", "fence-parse-req-4", "fence-parse-op-4", 3, 7),
                &parsed,
                &error),
            "valid fenced request should parse: " + error);
    require(parsed.epoch == 3 && parsed.seq == 7,
            "parsed request should carry epoch and seq");
    require(ParseLocalControlRequest(
                request_json("stop_recording", "fence-parse-req-5", "fence-parse-op-5"),
                &parsed,
                &error),
            "legacy request without epoch/seq should parse");
    require(parsed.epoch == 0 && parsed.seq == 0,
            "legacy request should parse with epoch=0 and seq=0");
}

void test_recording_observation_finalization_requires_complete_payload()
{
    std::string error;
    nlohmann::json missing_receipts = request_json(
        "finalize_recording_observation_bindings",
        "finalize-parse-req-1",
        "finalize-parse-op-1",
        {{"experiment_id", "citexp_fixture"}});
    require(!ParseLocalControlRequest(missing_receipts, nullptr, &error),
            "finalization without receipts should fail to parse");
    require(error.find("receipts") != std::string::npos,
            "missing receipt failure should identify the receipt set");

    orange::control::ParsedLocalControlRequest parsed;
    const nlohmann::json complete = request_json(
        "finalize_recording_observation_bindings",
        "finalize-parse-req-2",
        "finalize-parse-op-2",
        {{"experiment_id", "citexp_fixture"},
         {"recording_folder", "/tmp/recording_observation_fixture"},
         {"receipts", nlohmann::json::array({{{"receipt_id", "fixture"}}})}});
    require(ParseLocalControlRequest(complete, &parsed, &error),
            "complete finalization payload should parse: " + error);
    require(parsed.params.at("receipts").size() == 1,
            "parsed finalization payload lost its receipt");
}

void test_recording_observation_finalization_uses_synchronous_handler()
{
    const auto socket_path = temp_path("observation_finalization.sock");
    std::filesystem::remove(socket_path);
    LocalControlServer server;
    LocalControlServerOptions options;
    options.socket_path = socket_path.string();
    int handler_calls = 0;
    options.recording_observation_finalization_handler =
        [&handler_calls](const nlohmann::json& params,
                         const LocalControlStatusSnapshot&,
                         std::string* error,
                         std::string*) {
            ++handler_calls;
            if (params.value("experiment_id", "") != "citexp_fixture" ||
                params.value("recording_folder", "") !=
                    "/tmp/recording_observation_fixture") {
                *error = "unexpected handler input";
                return nlohmann::json::object();
            }
            return nlohmann::json{{"recording_observation_bindings", {
                {"status", "finalized"},
                {"binding_status", "bound"},
                {"context_count", 1},
            }}};
        };
    std::string error;
    require(server.Start(options, &error),
            "finalization server start failed: " + error);
    wait_until_running(&server);
    auto status = healthy_status();
    status.recording_active = true;
    status.recording_folder = "/tmp/recording_observation_fixture";
    server.UpdateStatus(status);
    const nlohmann::json request = request_json(
        "finalize_recording_observation_bindings",
        "finalize-handler-req-1",
        "finalize-handler-op-1",
        {{"experiment_id", "citexp_fixture"},
         {"recording_folder", "/tmp/recording_observation_fixture"},
         {"receipts", nlohmann::json::array({{{"receipt_id", "fixture"}}})}});
    const nlohmann::json response = send_request(socket_path, request);
    server.Stop();

    require(response.at("ok") && response.at("accepted") &&
                !response.at("queued_for_gui_thread") && handler_calls == 1,
            "finalization was not accepted synchronously exactly once");
    require(response.at("effect").at("recording_observation_bindings")
                    .at("binding_status") == "bound",
            "finalization response did not return the bound collection proof");
    require(server.DrainPendingCommands().empty(),
            "finalization must never enter the GUI-thread command queue");
}

void test_recording_observation_finalization_refusal_carries_handler_code()
{
    const auto socket_path = temp_path("observation_finalization_code.sock");
    std::filesystem::remove(socket_path);
    LocalControlServer server;
    LocalControlServerOptions options;
    options.socket_path = socket_path.string();
    options.recording_observation_finalization_handler =
        [](const nlohmann::json&, const LocalControlStatusSnapshot&,
           std::string* error, std::string* error_code) {
            *error = "a different receipt set for this recording is still being verified";
            *error_code = "finalization_verification_in_progress";
            return nlohmann::json::object();
        };
    std::string error;
    require(server.Start(options, &error),
            "finalization server start failed: " + error);
    wait_until_running(&server);
    const nlohmann::json response = send_request(
        socket_path,
        request_json("finalize_recording_observation_bindings",
                     "finalize-code-req-1",
                     "finalize-code-op-1",
                     {{"experiment_id", "citexp_fixture"},
                      {"recording_folder", "/tmp/recording_observation_fixture"},
                      {"receipts", nlohmann::json::array({{{"receipt_id", "fixture"}}})}}));
    server.Stop();
    require(!response.at("ok") && !response.at("accepted") &&
                response.at("error").at("code") == "finalization_verification_in_progress",
            "the handler's refusal code did not reach the response");
}

void test_fenced_stop_is_queued_and_reports_epoch_telemetry()
{
    const auto socket_path = temp_path("fence_fresh.sock");
    LocalControlServer server;
    require_start_lifecycle_server(&server, lifecycle_options(socket_path));

    require(server.session_epoch() == 1, "server should start at session epoch 1");
    require(server.last_done_seq() == 0, "server should start with last_done_seq 0");

    const nlohmann::json response = send_request(
        socket_path,
        fenced_request_json("stop_recording", "fence-fresh-req-1", "fence-fresh-op-1",
                            1, 1, {{"grace_seconds", 0}}));
    const nlohmann::json status =
        send_request(socket_path, request_json("status", "fence-fresh-status"));
    const std::vector<PendingLocalControlCommand> pending =
        server.DrainPendingCommands();
    server.Stop();

    require(response["ok"].get<bool>(), "fresh fenced stop should be ok");
    require(response["accepted"].get<bool>(), "fresh fenced stop should be accepted");
    require(!response["duplicate"].get<bool>(), "fresh fenced stop should not be duplicate");
    require(response["queued_for_gui_thread"].get<bool>(),
            "fresh fenced stop should queue for the GUI thread");
    require(response["current_epoch"].get<uint64_t>() == 1,
            "response should report current_epoch");
    require(response["last_done_seq"].get<uint64_t>() == 0,
            "response should report last_done_seq");
    require(response["epoch"].get<uint64_t>() == 1, "response should echo request epoch");
    require(response["seq"].get<uint64_t>() == 1, "response should echo request seq");
    require(status["current_epoch"].get<uint64_t>() == 1,
            "status response should report current_epoch");
    require(status["status"]["current_epoch"].get<uint64_t>() == 1,
            "status snapshot should report current_epoch");
    require(status["status"]["last_done_seq"].get<uint64_t>() == 0,
            "status snapshot should report last_done_seq");
    require(pending.size() == 1, "fresh fenced stop should queue exactly one command");
    require(pending[0].epoch == 1 && pending[0].seq == 1,
            "queued command should carry its epoch and seq");
}

void test_stale_epoch_command_is_rejected_and_not_queued()
{
    const auto socket_path = temp_path("fence_stale_epoch.sock");
    LocalControlServer server;
    require_start_lifecycle_server(&server, lifecycle_options(socket_path));

    server.AdvanceSessionEpoch();  // GUI recording start: epoch 1 -> 2
    require(server.session_epoch() == 2, "epoch should advance to 2");

    const nlohmann::json stale = send_request(
        socket_path,
        fenced_request_json("stop_recording", "fence-stale-req-1", "fence-stale-op-1",
                            1, 5, {{"grace_seconds", 0}}));
    const std::vector<PendingLocalControlCommand> pending =
        server.DrainPendingCommands();

    require(!stale["ok"].get<bool>(), "stale-epoch stop should not be ok");
    require(!stale["accepted"].get<bool>(), "stale-epoch stop should not be accepted");
    require(!stale["duplicate"].get<bool>(), "stale-epoch stop should not be duplicate");
    require(!stale["queued_for_gui_thread"].get<bool>(),
            "stale-epoch stop must not queue for the GUI thread");
    require(stale["error"]["code"].get<std::string>() == "stale_epoch",
            "stale-epoch stop should report the stale_epoch error code");
    require(stale["current_epoch"].get<uint64_t>() == 2,
            "stale-epoch rejection should report the current epoch");
    require(pending.empty(), "stale-epoch stop must not create pending commands");

    // A stale-epoch rejection must not burn the request/operation ids: the
    // same ids stamped with the current epoch should be accepted and queued.
    const nlohmann::json current = send_request(
        socket_path,
        fenced_request_json("stop_recording", "fence-stale-req-1", "fence-stale-op-1",
                            2, 1, {{"grace_seconds", 0}}));
    const std::vector<PendingLocalControlCommand> requeued =
        server.DrainPendingCommands();
    server.Stop();

    require(current["ok"].get<bool>() && current["accepted"].get<bool>(),
            "current-epoch stop should be accepted after the stale rejection");
    require(!current["duplicate"].get<bool>(),
            "current-epoch stop should not be duplicate after the stale rejection");
    require(requeued.size() == 1, "current-epoch stop should queue");
}

void test_same_epoch_stale_seq_is_reacked_duplicate_and_not_queued()
{
    const auto socket_path = temp_path("fence_stale_seq.sock");
    LocalControlServer server;
    require_start_lifecycle_server(&server, lifecycle_options(socket_path));

    server.MarkCommandDone(1, 5);
    require(server.last_done_seq() == 5, "last_done_seq should advance to 5");

    const nlohmann::json replay = send_request(
        socket_path,
        fenced_request_json("stop_recording", "fence-seq-req-1", "fence-seq-op-1",
                            1, 5, {{"grace_seconds", 0}}));
    const nlohmann::json older = send_request(
        socket_path,
        fenced_request_json("stop_recording", "fence-seq-req-2", "fence-seq-op-2",
                            1, 4, {{"grace_seconds", 0}}));
    const std::vector<PendingLocalControlCommand> pending =
        server.DrainPendingCommands();

    require(replay["ok"].get<bool>() && replay["accepted"].get<bool>(),
            "stale-seq replay should still be acknowledged");
    require(replay["duplicate"].get<bool>(),
            "stale-seq replay should be re-ACKed as duplicate");
    require(!replay["queued_for_gui_thread"].get<bool>(),
            "stale-seq replay must not queue for the GUI thread");
    require(older["duplicate"].get<bool>(),
            "older-seq replay should also be re-ACKed as duplicate");
    require(pending.empty(), "stale-seq replays must not create pending commands");

    const nlohmann::json fresh = send_request(
        socket_path,
        fenced_request_json("stop_recording", "fence-seq-req-3", "fence-seq-op-3",
                            1, 6, {{"grace_seconds", 0}}));
    const std::vector<PendingLocalControlCommand> queued =
        server.DrainPendingCommands();
    server.Stop();

    require(!fresh["duplicate"].get<bool>(), "seq above last_done should not be duplicate");
    require(fresh["queued_for_gui_thread"].get<bool>(),
            "seq above last_done should queue for the GUI thread");
    require(queued.size() == 1 && queued[0].seq == 6,
            "seq above last_done should queue exactly one command");
}

void test_client_ahead_epoch_is_adopted()
{
    const auto socket_path = temp_path("fence_adopt.sock");
    LocalControlServer server;
    require_start_lifecycle_server(&server, lifecycle_options(socket_path));

    server.MarkCommandDone(1, 3);
    const nlohmann::json ahead = send_request(
        socket_path,
        fenced_request_json("stop_recording", "fence-adopt-req-1", "fence-adopt-op-1",
                            3, 1, {{"grace_seconds", 0}}));
    const std::vector<PendingLocalControlCommand> pending =
        server.DrainPendingCommands();

    require(ahead["ok"].get<bool>() && ahead["accepted"].get<bool>(),
            "client-ahead epoch should be accepted");
    require(ahead["queued_for_gui_thread"].get<bool>(),
            "client-ahead epoch should queue for the GUI thread");
    require(ahead["current_epoch"].get<uint64_t>() == 3,
            "client-ahead epoch should be adopted in the response");
    require(server.session_epoch() == 3, "server should adopt the client-ahead epoch");
    require(server.last_done_seq() == 0,
            "epoch adoption should reset the last_done_seq watermark");
    require(pending.size() == 1, "client-ahead command should queue");

    const nlohmann::json now_stale = send_request(
        socket_path,
        fenced_request_json("stop_recording", "fence-adopt-req-2", "fence-adopt-op-2",
                            2, 9, {{"grace_seconds", 0}}));
    server.Stop();
    require(now_stale["error"]["code"].get<std::string>() == "stale_epoch",
            "epochs below the adopted epoch should now be stale");
}

void test_legacy_requests_bypass_epoch_gates()
{
    const auto socket_path = temp_path("fence_legacy.sock");
    LocalControlServer server;
    require_start_lifecycle_server(&server, lifecycle_options(socket_path));

    server.AdvanceSessionEpoch();
    server.MarkCommandDone(2, 7);

    const nlohmann::json request =
        request_json("stop_recording", "fence-legacy-req-1", "fence-legacy-op-1",
                     {{"grace_seconds", 0}});
    const nlohmann::json first = send_request(socket_path, request);
    const nlohmann::json duplicate = send_request(socket_path, request);
    const std::vector<PendingLocalControlCommand> pending =
        server.DrainPendingCommands();
    server.Stop();

    require(first["ok"].get<bool>() && first["accepted"].get<bool>(),
            "legacy stop should be accepted regardless of epoch state");
    require(!first["duplicate"].get<bool>(), "legacy stop should not be duplicate");
    require(first["queued_for_gui_thread"].get<bool>(),
            "legacy stop should queue for the GUI thread");
    require(first["current_epoch"].get<uint64_t>() == 2,
            "legacy response should still report current_epoch");
    require(!first.contains("epoch") && !first.contains("seq"),
            "legacy response should not invent epoch/seq echoes");
    require(duplicate["duplicate"].get<bool>(),
            "legacy duplicate request_id should still be re-ACKed as duplicate");
    require(!duplicate["queued_for_gui_thread"].get<bool>(),
            "legacy duplicate should not queue again");
    require(pending.size() == 1, "legacy stop should queue exactly once");
    require(pending[0].epoch == 0 && pending[0].seq == 0,
            "legacy pending command should carry no epoch/seq");
}

void test_mark_command_done_ignores_stale_epoch()
{
    LocalControlServer server;
    require(server.session_epoch() == 1, "fresh server should be at epoch 1");

    server.AdvanceSessionEpoch();  // epoch 2
    server.MarkCommandDone(1, 9);
    require(server.last_done_seq() == 0,
            "stale-epoch completion must not advance last_done_seq");

    server.MarkCommandDone(2, 3);
    require(server.last_done_seq() == 3,
            "current-epoch completion should advance last_done_seq");
    server.MarkCommandDone(2, 2);
    require(server.last_done_seq() == 3,
            "completions must not move last_done_seq backwards");
    server.MarkCommandDone(0, 4);
    server.MarkCommandDone(2, 0);
    require(server.last_done_seq() == 3,
            "legacy (zero) epoch/seq completions must be ignored");

    server.AdvanceSessionEpoch();  // epoch 3
    require(server.last_done_seq() == 0,
            "advancing the epoch should reset last_done_seq");
}

void test_dedupe_cap_evicts_oldest_without_breaking_recent_duplicates()
{
    const auto socket_path = temp_path("fence_dedupe_cap.sock");
    LocalControlServer server;
    LocalControlServerOptions options = lifecycle_options(socket_path);
    options.max_dedupe_entries = 3;
    require_start_lifecycle_server(&server, options);

    auto stop_request = [](const int index) {
        const std::string suffix = std::to_string(index);
        return request_json("stop_recording",
                            "cap-req-" + suffix,
                            "cap-op-" + suffix,
                            {{"grace_seconds", 0}});
    };
    for (int i = 1; i <= 4; ++i) {
        const nlohmann::json response = send_request(socket_path, stop_request(i));
        require(!response["duplicate"].get<bool>(),
                "distinct request " + std::to_string(i) + " should not be duplicate");
    }
    require(server.DrainPendingCommands().size() == 4,
            "all four distinct stops should have queued");

    const nlohmann::json recent_duplicate = send_request(socket_path, stop_request(4));
    require(recent_duplicate["duplicate"].get<bool>(),
            "the most recent request should still be detected as duplicate");
    require(!recent_duplicate["queued_for_gui_thread"].get<bool>(),
            "the recent duplicate should not queue again");

    const nlohmann::json evicted = send_request(socket_path, stop_request(1));
    const std::vector<PendingLocalControlCommand> pending =
        server.DrainPendingCommands();
    server.Stop();

    require(!evicted["duplicate"].get<bool>(),
            "the oldest request should have been evicted from the dedupe window");
    require(evicted["queued_for_gui_thread"].get<bool>(),
            "the evicted request should be accepted as new");
    require(pending.size() == 1 && pending[0].request_id == "cap-req-1",
            "the evicted request should queue exactly once");
}

void test_start_stop_are_rejected_in_diagnostic_mode()
{
    const auto socket_path = temp_path("stop.sock");
    std::filesystem::remove(socket_path);

    LocalControlServer server;
    require_start_server(&server, socket_path);
    server.UpdateStatus(healthy_status());

    const nlohmann::json response = send_request(
        socket_path,
        request_json("stop_recording", "stop-req-1", "stop-op-1"));
    server.Stop();

    require(!response["ok"].get<bool>(), "stop_recording should not be ok yet");
    require(!response["accepted"].get<bool>(), "stop_recording should not be accepted yet");
    require(
        response["error"]["code"].get<std::string>() == "unsupported_in_diagnostic_mode",
        "stop_recording should report diagnostic-mode unsupported");

    LocalControlServer enabled_server;
    LocalControlServerOptions options;
    const auto start_socket_path = temp_path("start_enabled.sock");
    std::filesystem::remove(start_socket_path);
    options.socket_path = start_socket_path.string();
    options.allow_gui_lifecycle_commands = true;
    std::string error;
    require(enabled_server.Start(options, &error), "server start should allow lifecycle mode");
    wait_until_running(&enabled_server);
    enabled_server.UpdateStatus(healthy_status());

    const nlohmann::json start_response = send_request(
        start_socket_path,
        request_json("start_recording", "start-req-1", "start-op-1"));
    enabled_server.Stop();

    require(!start_response["ok"].get<bool>(),
            "start_recording should not be ok without the start-specific gate");
    require(!start_response["accepted"].get<bool>(),
            "start_recording should not be accepted without the start-specific gate");
}

}  // namespace

int main()
{
    const std::vector<std::pair<const char*, void (*)()>> tests = {
        {"parse_requires_operation_for_mutating_methods",
         test_parse_requires_operation_for_mutating_methods},
        {"status_request_returns_readiness_snapshot",
         test_status_request_returns_readiness_snapshot},
        {"status_readiness_matches_expected_camera_sets_without_order_sensitivity",
         test_status_readiness_matches_expected_camera_sets_without_order_sensitivity},
        {"citrus_readiness_requires_external_recorders_when_enabled",
         test_citrus_readiness_requires_external_recorders_when_enabled},
        {"status_reports_completed_recording_after_streaming_stop_path",
         test_status_reports_completed_recording_after_streaming_stop_path},
        {"status_recording_manifest_is_null_until_published",
         test_status_recording_manifest_is_null_until_published},
        {"status_reports_launch_configuration", test_status_reports_launch_configuration},
        {"status_reports_separate_stop_and_citrus_completion_gates",
         test_status_reports_separate_stop_and_citrus_completion_gates},
        {"status_reports_local_control_drain_timeout_telemetry",
         test_status_reports_local_control_drain_timeout_telemetry},
        {"status_reports_finalized_after_drain_timeout_as_warning",
         test_status_reports_finalized_after_drain_timeout_as_warning},
        {"status_reports_recording_stop_ack_states",
         test_status_reports_recording_stop_ack_states},
        {"append_local_control_event_log_creates_jsonl",
         test_append_local_control_event_log_creates_jsonl},
        {"server_start_truncates_local_control_event_log",
         test_server_start_truncates_local_control_event_log},
        {"server_start_refuses_live_socket_without_truncating_log",
         test_server_start_refuses_live_socket_without_truncating_log},
        {"server_start_refuses_lockless_live_socket_without_truncating_log",
         test_server_start_refuses_lockless_live_socket_without_truncating_log},
        {"server_start_removes_stale_socket_and_truncates_log",
         test_server_start_removes_stale_socket_and_truncates_log},
        {"server_start_fails_when_socket_parent_is_not_directory",
         test_server_start_fails_when_socket_parent_is_not_directory},
        {"server_start_replaces_unwritable_event_log",
         test_server_start_replaces_unwritable_event_log},
        {"server_start_listens_without_event_log",
         test_server_start_listens_without_event_log},
        {"projected_center_preflight_requires_operation_id",
         test_projected_center_preflight_requires_operation_id},
        {"projected_center_preflight_2010096_fails_without_suppression",
         test_projected_center_preflight_2010096_fails_without_suppression},
        {"projected_center_preflight_2010096_passes_with_pinout_disabled",
         test_projected_center_preflight_2010096_passes_with_pinout_disabled},
        {"projected_center_preflight_2010096_passes_with_outlets_off",
         test_projected_center_preflight_2010096_passes_with_outlets_off},
        {"projected_center_preflight_fails_missing_filter_confirmation",
         test_projected_center_preflight_fails_missing_filter_confirmation},
        {"projected_center_preflight_fails_exposure_and_frame_rate_thresholds",
         test_projected_center_preflight_fails_exposure_and_frame_rate_thresholds},
        {"projected_center_preflight_rejects_recording_active",
         test_projected_center_preflight_rejects_recording_active},
        {"citrus_completion_is_diagnostic_ack_and_logged",
         test_citrus_completion_is_diagnostic_ack_and_logged},
        {"citrus_completion_reports_deferred_lifecycle_mode_when_enabled",
         test_citrus_completion_reports_deferred_lifecycle_mode_when_enabled},
        {"citrus_completion_can_be_enabled_without_stop_recording",
         test_citrus_completion_can_be_enabled_without_stop_recording},
        {"stop_recording_queues_when_lifecycle_mode_enabled",
         test_stop_recording_queues_when_lifecycle_mode_enabled},
        {"start_recording_queues_when_start_mode_enabled",
         test_start_recording_queues_when_start_mode_enabled},
        {"start_recording_carries_declaration_and_peer",
         test_start_recording_carries_declaration_and_peer},
        {"start_recording_orchard_plan_needs_files_root",
         test_start_recording_orchard_plan_needs_files_root},
        {"empty_background_capture_and_start_selection",
         test_empty_background_capture_and_start_selection},
        {"confirm_daily_registration",
         test_confirm_daily_registration},
        {"start_stop_are_rejected_in_diagnostic_mode",
         test_start_stop_are_rejected_in_diagnostic_mode},
        {"parse_rejects_invalid_epoch_and_seq",
         test_parse_rejects_invalid_epoch_and_seq},
        {"recording_observation_finalization_requires_complete_payload",
         test_recording_observation_finalization_requires_complete_payload},
        {"recording_observation_finalization_uses_synchronous_handler",
         test_recording_observation_finalization_uses_synchronous_handler},
        {"recording_observation_finalization_refusal_carries_handler_code",
         test_recording_observation_finalization_refusal_carries_handler_code},
        {"fenced_stop_is_queued_and_reports_epoch_telemetry",
         test_fenced_stop_is_queued_and_reports_epoch_telemetry},
        {"stale_epoch_command_is_rejected_and_not_queued",
         test_stale_epoch_command_is_rejected_and_not_queued},
        {"same_epoch_stale_seq_is_reacked_duplicate_and_not_queued",
         test_same_epoch_stale_seq_is_reacked_duplicate_and_not_queued},
        {"client_ahead_epoch_is_adopted",
         test_client_ahead_epoch_is_adopted},
        {"legacy_requests_bypass_epoch_gates",
         test_legacy_requests_bypass_epoch_gates},
        {"mark_command_done_ignores_stale_epoch",
         test_mark_command_done_ignores_stale_epoch},
        {"dedupe_cap_evicts_oldest_without_breaking_recent_duplicates",
         test_dedupe_cap_evicts_oldest_without_breaking_recent_duplicates},
    };
    for (const auto& test : tests) {
        test.second();
        std::cout << "[PASS] " << test.first << std::endl;
    }
    std::cout << "orange_local_control_tests passed" << std::endl;
    return 0;
}
