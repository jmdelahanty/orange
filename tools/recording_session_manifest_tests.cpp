#include "citrus_recording_geometry.h"
#include "session/recording_session.h"
#include "session/acquisition_index_authority.h"
#include "session/crop_rolling_outputs.h"
#include "NvEncoder/Logger.h"
#include "gui/spatial_layout/sha256.h"
#include "shaman_v2_recording_identity.h"
#include "recording_metadata_csv.h"
#include "ptp_readback_evidence.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

simplelogger::Logger* logger =
    simplelogger::LoggerFactory::CreateConsoleLogger();

namespace {

void require(const bool condition, const std::string& message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

orange::session::RecordingSessionCameraArtifact make_camera_artifact(
    const std::string& serial,
    const int frame_count)
{
    orange::session::RecordingSessionCameraArtifact artifact;
    artifact.camera_serial = serial;
    artifact.video_path = "Cam" + serial + ".mp4";
    artifact.metadata_path = "Cam" + serial + "_meta.csv";
    artifact.keyframe_path = "Cam" + serial + "_keyframe.json";
    artifact.frame_count = frame_count;
    artifact.first_recording_frame_id = 1;
    artifact.last_recording_frame_id = frame_count;
    artifact.recording_frame_id_gaps = 0;
    artifact.packet_count = frame_count;
    artifact.packet_count_source = "external_recorder_summary.packets_written";
    return artifact;
}

std::string write_metadata_csv(
    const std::filesystem::path& path,
    const std::vector<uint64_t>& recording_frame_ids)
{
    std::string bytes =
        "recording_frame_id,timestamp,timestamp_sys,stream_frame_id\n";
    for (const uint64_t frame_id : recording_frame_ids) {
        const std::string frame_text = std::to_string(frame_id);
        bytes += frame_text + ",1000,2000,3000\n";
    }
    std::ofstream output(path, std::ios::binary);
    require(static_cast<bool>(output), "failed to open metadata fixture " + path.string());
    output << bytes;
    require(static_cast<bool>(output), "failed to write metadata fixture " + path.string());
    return bytes;
}

orange::session::RecordingOutputDescriptor make_external_crop_output(
    const std::string& serial,
    const std::string& scope,
    const int frame_count)
{
    orange::session::RecordingOutputDescriptor output;
    output.camera_serial = serial;
    orange::session::apply_crop_recording_output_media_contract(&output);
    output.backend = "external_ipc";
    output.status = "completed";
    output.video_path = "external_crop/Cam" + serial + "_crop_external.mp4";
    output.metadata_path = "Cam" + serial + "_crop_meta.csv";
    output.keyframe_path = "external_crop/Cam" + serial + "_crop_external_keyframe.json";
    output.perf_path = "Cam" + serial + "_crop_perf.csv";
    output.summary_path = "external_crop/Cam" + serial + "_crop_external_summary.json";
    output.frame_count = frame_count;
    output.first_recording_frame_id = 1;
    output.last_recording_frame_id = frame_count;
    output.recording_frame_id_gaps = 0;
    output.packet_count = frame_count;
    output.packet_count_source = "external_crop_recorder_summary.packets_written";
    output.width = 256;
    output.height = 256;
    output.frame_rate = 100;
    output.codec = "hevc";
    output.container = "mp4";
    output.tuning = "lossless";
    output.pixel_source_format = "mono8";
    output.encoded_format = "nv12";
    output.details = {
        {"scope", scope},
        {"stream_id", serial + "_crop"},
        {"video_backend", "external_ipc"},
        {"metadata_backend", "orange_gui_split_crop_csv"}
    };
    return output;
}

nlohmann::json read_json(const std::filesystem::path& path)
{
    std::ifstream input(path);
    require(static_cast<bool>(input), "failed to open JSON fixture " + path.string());
    nlohmann::json value;
    input >> value;
    return value;
}

std::string canonical_semantic_sha256(const nlohmann::json& value)
{
    return "sha256:" + orange::gui::spatial_layout::checksum::sha256_hex(
        value.dump(-1, ' ', false, nlohmann::json::error_handler_t::strict));
}

nlohmann::json make_locked_camera_ptp_evidence(const uint64_t frame_count)
{
    return {
        {"camera_serial", "2010096"},
        {"sync_camera_enabled", true},
        {"finalized", true},
        {"last_recording_frame_id", frame_count},
        {"ptp_offset_ns", {
            {"samples", 5}, {"min", -700}, {"max", 900},
            {"last", 300}, {"mean", 125.0}
        }},
        {"latch_minus_frame_ns", {
            {"samples", 5}, {"min", 4000000}, {"max", 7000000},
            {"last", 5000000}, {"mean", 5100000.0}
        }},
        {"recording_camera_minus_realtime_ns", {
            {"samples", frame_count},
            {"min", 36985000000LL},
            {"max", 36995000000LL},
            {"last", 36990000000LL},
            {"mean", 36990000000.0}
        }},
        {"ptp_mode_readback", {
            {"samples", 5}, {"first", "TwoStep"},
            {"last", "TwoStep"}, {"changes", 0}
        }},
        {"ptp_status_readback", {
            {"samples", 5}, {"first", "Slave"},
            {"last", "Slave"}, {"changes", 0}
        }},
        {"ptp_readback_observations", nlohmann::json::array({{
            {"stream_frame_id", 1},
            {"recording_frame_id", 1},
            {"ptp_mode", "TwoStep"},
            {"ptp_status", "Slave"}
        }})}
    };
}

void test_single_clip_manifest_preserves_full_and_crop_outputs()
{
    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "orange_gui_external_ipc";
    options.session_id = "session_single";
    options.recording_folder = "/tmp/orange_session_manifest_single";
    options.status = "completed";
    options.recording_backend = {{"mode", "external_ipc"}, {"status", "completed"}};
    options.recording_stop_control = {
        {"source", "orange_gui_local_control"},
        {"method", "stop_recording"},
        {"request_id", "req-stop-1"},
        {"operation_id", "op-stop-1"},
        {"ack_state", "executed"},
        {"received_at_utc", "2026-05-29T00:00:00Z"},
        {"event_log", {
            {"source_path", "/tmp/orange_local_control.sock.events.jsonl"},
            {"copied_path", "/tmp/orange_session_manifest_single/orange_local_control.events.jsonl"},
            {"relative_path", "orange_local_control.events.jsonl"},
            {"copied", true},
            {"copied_at_utc", "2026-05-29T00:00:01Z"},
            {"bytes", 512}
        }}
    };
    options.cameras.push_back(make_camera_artifact("2010096", 300));
    options.recording_outputs.push_back(
        make_external_crop_output("2010096", "single_clip", 300));

    const nlohmann::json manifest =
        orange::session::build_single_clip_recording_session_manifest(options);
    const nlohmann::json outputs =
        manifest.value("recording_outputs", nlohmann::json::object());
    const nlohmann::json camera_outputs =
        outputs.value("2010096", nlohmann::json::object());

    require(camera_outputs.contains("full"),
            "single-clip manifest should keep generated full output descriptor");
    require(camera_outputs.contains("crop"),
            "single-clip manifest should include explicit crop output descriptor");
    require(camera_outputs["full"].value("backend", std::string()) == "external_ipc",
            "single-clip full output should inherit external backend");
    require(camera_outputs["crop"].value("backend", std::string()) == "external_ipc",
            "single-clip crop output should keep external backend");
    require(camera_outputs["full"].contains("encoding_budget"),
            "single-clip full output should carry an encoding budget contract");
    require(camera_outputs["crop"].contains("encoding_budget"),
            "single-clip crop output should carry an encoding budget contract");
    require(camera_outputs["crop"]["encoding_budget"]["target"].value(
                "status", std::string()) == "not_applicable",
            "lossless crop should declare target bitrate not applicable");

    const nlohmann::json clip_outputs =
        manifest["clips"][0].value("recording_outputs", nlohmann::json::object());
    require(clip_outputs.value("2010096", nlohmann::json::object()).contains("full"),
            "single-clip compatibility clip should include full output");
    require(clip_outputs.value("2010096", nlohmann::json::object()).contains("crop"),
            "single-clip compatibility clip should include crop output");
    require(
        manifest["recording"]["control"].value("request_id", std::string()) == "req-stop-1",
        "single-clip manifest should preserve local-control stop request id");
    require(
        manifest["recording"]["control"].value("operation_id", std::string()) == "op-stop-1",
        "single-clip manifest should preserve local-control stop operation id");
    require(
        manifest["recording"]["control"].value("ack_state", std::string()) == "executed",
        "single-clip manifest should preserve local-control stop ACK state");
    require(
        manifest["recording"]["control"]["event_log"].value("relative_path", std::string()) ==
            "orange_local_control.events.jsonl",
        "single-clip manifest should preserve local-control event-log relative path");
    require(
        manifest["recording"]["control"]["event_log"].value("bytes", 0) == 512,
        "single-clip manifest should preserve local-control event-log byte count");
}

void test_rolling_manifest_emits_session_aggregate_and_clip_crop_outputs()
{
    orange::session::RollingRecordingSessionManifestOptions options;
    options.producer = "orange_gui_external_ipc";
    options.session_id = "session_rolling";
    options.recording_folder = "/tmp/orange_session_manifest_rolling";
    options.status = "completed";
    options.recording_control.record_for_seconds = 6;
    options.recording_control.clip_seconds = 2;
    options.recording_backend = {{"mode", "external_ipc"}, {"status", "completed"}};
    options.recording_stop_control = {
        {"source", "orange_gui_local_control"},
        {"method", "citrus_completion"},
        {"request_id", "req-completion-1"},
        {"operation_id", "op-completion-1"},
        {"terminal_state", "completed"},
        {"ack_state", "executed"},
        {"received_at_utc", "2026-05-29T00:01:00Z"},
        {"event_log", {
            {"source_path", "/tmp/orange_local_control.sock.events.jsonl"},
            {"copied_path", "/tmp/orange_session_manifest_rolling/orange_local_control.events.jsonl"},
            {"relative_path", "orange_local_control.events.jsonl"},
            {"copied", true},
            {"copied_at_utc", "2026-05-29T00:01:01Z"},
            {"bytes", 1024}
        }}
    };
    options.camera_serials.push_back("2010096");
    options.recording_outputs.push_back(
        make_external_crop_output("2010096", "session_aggregate", 601));

    orange::session::RollingClipManifestOptions clip;
    clip.producer = "orange_gui_external_ipc";
    clip.output_backend = "external_ipc";
    clip.session_id = "session_rolling";
    clip.clip_index = 0;
    clip.clip_id = "clip_000000";
    clip.recording_folder = options.recording_folder;
    clip.directory = "clips/clip_000000";
    clip.status = "completed";
    clip.first_recording_frame_id = 1;
    clip.last_recording_frame_id = 200;
    clip.cameras.push_back(make_camera_artifact("2010096", 200));
    clip.recording_outputs.push_back(
        make_external_crop_output("2010096", "clip", 200));
    options.clips.push_back(clip);

    const nlohmann::json manifest =
        orange::session::build_rolling_clip_recording_session_manifest(options);
    const nlohmann::json top_outputs =
        manifest.value("recording_outputs", nlohmann::json::object());
    const nlohmann::json top_camera_outputs =
        top_outputs.value("2010096", nlohmann::json::object());
    const nlohmann::json top_crop =
        top_camera_outputs.value("crop", nlohmann::json::object());

    require(top_camera_outputs.contains("crop"),
            "rolling manifest should emit top-level session crop output");
    require(top_crop["details"].value("scope", std::string()) == "session_aggregate",
            "rolling top-level crop output should be session aggregate");
    require(!top_camera_outputs.contains("full"),
            "rolling manifest should not invent a session-wide full output descriptor");

    const nlohmann::json clip_outputs =
        manifest["clips"][0].value("recording_outputs", nlohmann::json::object());
    const nlohmann::json clip_camera_outputs =
        clip_outputs.value("2010096", nlohmann::json::object());
    require(clip_camera_outputs.contains("full"),
            "rolling clip should include clip-scoped full output");
    require(clip_camera_outputs["full"].value("backend", std::string()) == "external_ipc",
            "external rolling clip full output should preserve external_ipc backend");
    require(clip_camera_outputs.contains("crop"),
            "rolling clip should include clip-scoped crop output");
    require(clip_camera_outputs["crop"]["details"].value("scope", std::string()) == "clip",
            "rolling clip crop output should remain clip-scoped");
    require(top_crop.contains("encoding_budget"),
            "rolling session crop output should carry an encoding budget contract");
    require(clip_camera_outputs["full"].contains("encoding_budget"),
            "rolling clip full output should carry an encoding budget contract");
    require(clip_camera_outputs["crop"].contains("encoding_budget"),
            "rolling clip crop output should carry an encoding budget contract");
    require(
        manifest["recording"]["control"].value("method", std::string()) == "citrus_completion",
        "rolling manifest should preserve local-control stop method");
    require(
        manifest["recording"]["control"].value("operation_id", std::string()) == "op-completion-1",
        "rolling manifest should preserve local-control stop operation id");
    require(
        manifest["recording"]["control"]["event_log"].value("relative_path", std::string()) ==
            "orange_local_control.events.jsonl",
        "rolling manifest should preserve local-control event-log relative path");
    require(
        manifest["recording"]["control"]["event_log"].value("bytes", 0) == 1024,
        "rolling manifest should preserve local-control event-log byte count");
}

// Headless rolling recording with the external crop recorder: the crop
// recorder summary's rolling_output.clips[] become one `crop` output per
// full-frame clip (the session crop sidecars split per clip), and
// recording_backend.crop_recording carries the recorder accounting. Mirrors
// the GUI finalizer through the shared session helpers.
void test_external_crop_rolling_outputs_declare_one_crop_clip_per_full_frame_clip()
{
    namespace fs = std::filesystem;
    const fs::path root =
        fs::temp_directory_path() /
        ("orange_crop_rolling_outputs_test_" + std::to_string(getpid()));
    fs::remove_all(root);
    const fs::path artifact_root = root / "external_crop_recorder";
    const std::string serial = "700001";
    struct ClipFixture {
        int index;
        uint64_t first;
        uint64_t last;
    };
    const ClipFixture fixtures[] = {{0, 1, 3}, {1, 4, 6}};
    nlohmann::json summary_clips = nlohmann::json::array();
    for (const ClipFixture& fixture : fixtures) {
        const std::string clip_id =
            orange::session::external_recorder_clip_id(fixture.index);
        const fs::path clip_dir = artifact_root / "clips" / clip_id;
        fs::create_directories(clip_dir);
        const fs::path mp4 = clip_dir / ("Cam" + serial + "_crop_external.mp4");
        const fs::path keyframes =
            clip_dir / ("Cam" + serial + "_crop_external_keyframe.json");
        std::ofstream(mp4) << "mp4";
        std::ofstream(keyframes) << "{}";
        summary_clips.push_back({
            {"clip_index", fixture.index},
            {"clip_id", clip_id},
            {"directory", clip_dir.string()},
            {"mp4", mp4.string()},
            {"metadata", ""},
            {"keyframes", keyframes.string()},
            {"first_recording_frame_id", fixture.first},
            {"last_recording_frame_id", fixture.last},
            {"recording_frame_id_gaps", 0},
            {"frame_count", fixture.last - fixture.first + 1},
            {"packets_written", fixture.last - fixture.first + 1},
            {"failed", false},
            {"encoding_budget", {{"schema_id", "orange.recording_encoding_budget"}}}
        });
    }
    {
        std::ofstream meta(root / ("Cam" + serial + "_crop_meta.csv"));
        meta << "recording_frame_id,stream_frame_id,crop_video_frame_index,"
                "session_crop_video_frame_index\n";
        for (uint64_t id = 1; id <= 6; ++id) {
            meta << id << ',' << id << ',' << (id - 1) << ',' << (id - 1) << '\n';
        }
        std::ofstream perf(root / ("Cam" + serial + "_crop_perf.csv"));
        perf << "recording_frame_id,dropped,drop_reason\n";
        for (uint64_t id = 1; id <= 6; ++id) {
            perf << id << ",0,\n";
        }
        // A frame dropped before external submission: in no clip, reported.
        perf << "7,1,queue_full\n";
    }
    const fs::path summary_path =
        artifact_root / ("Cam" + serial + "_crop_external_summary.json");
    const nlohmann::json summary = {
        {"stream_id", serial + "_crop"},
        {"stream_kind", "crop"},
        {"output_kind", "crop"},
        {"codec", "hevc"},
        {"tuning", "lossless"},
        {"fps", 100},
        {"worker_failed", false},
        {"frames_received", 6},
        {"frames_encoded", 6},
        {"encode_dropped", 0},
        {"encode_queue_depth", 64},
        {"encode_queue_high_water", 1},
        {"external_encode", {{"frames_dropped", 0}, {"mp4_packets", 0}, {"enqueue_age_p95_ms", 0.05}}},
        {"merged_output", {{"enabled", false}, {"failed", false}}},
        {"outputs", {{"mp4", ""}, {"mp4_keyframe", ""}}},
        {"ipc_protocol", {{"duration_safety_ceiling_exceeded", false},
                          {"descriptor_intake_completed_cleanly", true}}},
        {"storage_preflight", {{"checked", true}, {"ok", true}}},
        {"video_metadata", {{"encoder", {{"output_width", 384}, {"output_height", 384}}}}},
        {"encoding_budget", {{"schema_id", "orange.recording_encoding_budget"}}},
        {"rolling_output", {{"enabled", true}, {"clips", summary_clips}}}
    };
    std::ofstream(summary_path) << summary.dump(2);
    const fs::path contract_path = root / "external_crop_recorder_contract.json";
    const nlohmann::json contract = {
        {"artifact_root", artifact_root.string()},
        {"recording_control", {{"record_for_seconds", 4}, {"clip_seconds", 2}}},
        {"require_storage_preflight", true},
        {"streams", {{serial + "_crop", {
            {"camera_serial", serial},
            {"stream_id", serial + "_crop"},
            {"stream_kind", "crop"},
            {"output_kind", "crop"},
            {"env_key", serial + "_crop"},
            {"summary_json", summary_path.string()},
            {"status_json", (artifact_root / ("Cam" + serial + "_crop_external_status.json")).string()},
            {"mp4", (artifact_root / ("Cam" + serial + "_crop_external.mp4")).string()},
            {"mp4_keyframe", (artifact_root / ("Cam" + serial + "_crop_external_keyframe.json")).string()},
            {"gop_routing_csv", (artifact_root / ("Cam" + serial + "_crop_external_gop_routing.csv")).string()},
            {"socket_path", "/tmp/orange_external_recorder_700001_crop.sock"},
            {"codec", "hevc"},
            {"tuning", "lossless"},
            {"encode_fps", 100},
            {"encode_max_fps", 0},
            {"gop", 25},
            {"encode_queue_depth", 64},
            {"analytics_gpu_id", 3},
            {"recorder_gpu_id", 4}
        }}}}
    };
    std::ofstream(contract_path) << contract.dump(2);

    orange::session::ExternalCropRecordingBackendInputs inputs;
    inputs.recording_folder = root.string();
    inputs.contract_path = contract_path.string();
    inputs.crop_size_px = 0;  // spec left it to the camera config: take the encoded raster
    inputs.rolling_expected = true;
    const orange::session::ExternalCropRecordingBackendResult crop =
        orange::session::build_external_crop_recording_backend(inputs);
    require(crop.ok, "crop recording backend should be complete: " + crop.error);
    require(crop.rolling_requested, "contract clip_seconds should request rolling");
    require(crop.warnings.size() == 1 && crop.warnings.front().find("1 crop perf row") == 0,
            "the dropped-before-submission perf row should be reported, not fatal");
    require(crop.crop_recording.value("mode", std::string()) == "external_ipc",
            "crop_recording mode");
    require(crop.crop_recording.value("status", std::string()) == "completed",
            "crop_recording status");
    require(crop.crop_recording["frames_encoded"].value(serial, 0) == 6,
            "crop_recording frames_encoded per camera");
    require(crop.crop_recording["stream_config"][serial].value("encode_fps", 0) == 100,
            "crop_recording stream_config");
    require(crop.crop_recording["rollover"].value("supported_mode", std::string()) == "rolling_clips",
            "crop_recording rollover");
    const nlohmann::json records = crop.crop_recording["rolling_clips"][serial];
    require(records.is_array() && records.size() == 2, "two crop clip records");
    for (size_t i = 0; i < records.size(); ++i) {
        const nlohmann::json& record = records[i];
        require(record.value("clip_index", -1) == static_cast<int>(i), "record clip_index");
        require(record.value("frame_count", 0ULL) == 3, "record frame_count");
        require(record.value("metadata_rows", 0ULL) == 3, "record metadata rows == frames");
        require(record.value("perf_rows", 0ULL) == 3, "record perf rows == frames");
        require(record.value("width", 0) == 384 && record.value("height", 0) == 384,
                "record crop raster from the recorder summary");
        require(record.value("stream_id", std::string()) == serial + "_crop", "record stream id");
        const fs::path clip_meta = record.value("metadata", std::string());
        const fs::path clip_perf = record.value("perf", std::string());
        require(fs::exists(clip_meta) && fs::exists(clip_perf),
                "per-clip crop sidecars should be written into the clip directory");
        require(clip_meta.parent_path() == artifact_root / "clips" /
                    orange::session::external_recorder_clip_id(static_cast<int>(i)),
                "per-clip crop metadata lives beside the clip mp4");
        std::ifstream meta(clip_meta);
        std::string line;
        std::vector<std::string> lines;
        while (std::getline(meta, line)) {
            if (!line.empty()) lines.push_back(line);
        }
        require(lines.size() == 4, "per-clip crop metadata has header + 3 rows");
        require(lines[1].rfind(std::to_string(fixtures[i].first) + ",", 0) == 0,
                "per-clip crop metadata starts at the clip's first frame");
        require(lines[1].find(",0,") != std::string::npos,
                "crop_video_frame_index restarts at 0 per clip");
    }
    require(crop.session_outputs.size() == 1, "one session-level crop output");
    require(crop.session_outputs.front().output_kind == "crop", "session output kind");
    require(crop.session_outputs.front().details.value("scope", std::string()) == "session_aggregate",
            "session crop output scope");
    require(crop.session_outputs.front().width == 384, "session crop output raster");

    std::map<int, orange::session::RollingClipManifestOptions> clips_by_index;
    for (const ClipFixture& fixture : fixtures) {
        orange::session::RollingClipManifestOptions& clip = clips_by_index[fixture.index];
        clip.producer = "orange_headless_external_ipc";
        clip.output_backend = "external_ipc";
        clip.session_id = "session_headless_rolling";
        clip.clip_index = fixture.index;
        clip.clip_id = orange::session::external_recorder_clip_id(fixture.index);
        clip.directory = (root / "external_recorder" / "clips" / clip.clip_id).string();
        clip.recording_folder = clip.directory;
        clip.status = "completed";
        clip.first_recording_frame_id = fixture.first;
        clip.last_recording_frame_id = fixture.last;
        clip.drain_completed = true;
        clip.cameras.push_back(make_camera_artifact(serial, 3));
        orange::session::RecordingOutputDescriptor full;
        full.camera_serial = serial;
        full.output_kind = "full";
        full.backend = "external_ipc";
        full.status = "completed";
        full.video_path = clip.directory + "/Cam" + serial + "_external.mp4";
        full.frame_count = 3;
        clip.recording_outputs.push_back(full);
    }
    nlohmann::json recording_backend = {
        {"mode", "external_ipc"},
        {"status", "completed"},
        {"crop_recording", crop.crop_recording}
    };
    std::string attach_error;
    require(orange::session::attach_crop_rolling_outputs_to_clips(
                recording_backend,
                &clips_by_index,
                &attach_error,
                orange::session::kHeadlessSplitCropCsvMetadataBackend),
            "every crop clip should match a full-frame clip: " + attach_error);
    require(attach_error.empty(), "no attach error expected");

    orange::session::RollingRecordingSessionManifestOptions options;
    options.producer = "orange_headless_external_ipc";
    options.session_id = "session_headless_rolling";
    options.recording_folder = root.string();
    options.status = "completed";
    options.recording_control.record_for_seconds = 4;
    options.recording_control.clip_seconds = 2;
    options.recording_backend = recording_backend;
    options.recording_outputs = crop.session_outputs;
    options.camera_serials.push_back(serial);
    for (auto& entry : clips_by_index) {
        options.clips.push_back(entry.second);
    }
    const nlohmann::json manifest =
        orange::session::build_rolling_clip_recording_session_manifest(options);
    require(manifest["recording_backend"]["crop_recording"].value("mode", std::string()) == "external_ipc",
            "manifest recording_backend.crop_recording should be declared");
    require(manifest["recording_backend"]["crop_recording"]["rolling_clips"][serial].size() == 2,
            "manifest recording_backend.crop_recording.rolling_clips per camera");
    require(manifest["recording_outputs"][serial]["crop"]["details"].value("scope", std::string()) ==
                "session_aggregate",
            "manifest session-level crop output");
    require(manifest["clips"].size() == 2, "two clips in the manifest");
    for (size_t i = 0; i < 2; ++i) {
        const nlohmann::json outputs = manifest["clips"][i]["recording_outputs"][serial];
        require(outputs.contains("full") && outputs.contains("crop"),
                "every clip declares both the full and the crop output");
        const nlohmann::json& crop_output = outputs["crop"];
        require(crop_output.value("backend", std::string()) == "external_ipc", "clip crop backend");
        require(crop_output.value("video", std::string()) == records[i].value("video", std::string()),
                "clip crop video is the crop recorder's clip mp4");
        require(crop_output.value("metadata", std::string()) == records[i].value("metadata", std::string()),
                "clip crop metadata is the per-clip split csv");
        require(crop_output.value("frame_count", 0ULL) == 3, "clip crop frame count");
        require(crop_output.value("first_recording_frame_id", 0ULL) == fixtures[i].first &&
                    crop_output.value("last_recording_frame_id", 0ULL) == fixtures[i].last,
                "clip crop frame range");
        require(crop_output["details"].value("clip_index", -1) == static_cast<int>(i),
                "clip crop details.clip_index");
        require(crop_output["details"].value("metadata_backend", std::string()) ==
                    orange::session::kHeadlessSplitCropCsvMetadataBackend,
                "clip crop details.metadata_backend names the headless split");
        require(crop_output["details"]["rollover"].value("requested", false),
                "clip crop details carry the crop rollover contract");
        require(crop_output.value("role", std::string()) == "runtime_derived_acquisition_input",
                "clip crop role from the crop media contract");
    }

    // A crop clip without a full-frame clip of the same index is refused.
    std::map<int, orange::session::RollingClipManifestOptions> partial;
    partial[0] = clips_by_index[0];
    std::string mismatch_error;
    require(!orange::session::attach_crop_rolling_outputs_to_clips(
                recording_backend, &partial, &mismatch_error),
            "a crop clip with no full-frame clip must fail attachment");
    require(mismatch_error.find("clip 1 for camera " + serial) != std::string::npos,
            "mismatch error should name the clip and the camera: " + mismatch_error);

    // A single-clip crop summary in a rolling session cannot declare clips.
    nlohmann::json single_summary = summary;
    single_summary["rolling_output"] = {{"enabled", false}};
    single_summary["merged_output"] = {{"enabled", true}, {"failed", false},
                                       {"packets_written", 6},
                                       {"mp4", (artifact_root / "clips" / "clip_000000" /
                                                ("Cam" + serial + "_crop_external.mp4")).string()}};
    std::ofstream(summary_path) << single_summary.dump(2);
    const orange::session::ExternalCropRecordingBackendResult single =
        orange::session::build_external_crop_recording_backend(inputs);
    require(!single.ok && single.error.find("single-clip output in a rolling session") != std::string::npos,
            "single-clip crop output in a rolling session must be reported: " + single.error);
    require(!single.crop_recording.contains("rolling_clips"),
            "no crop clips without rolling output");

    fs::remove_all(root);
}

void test_camera_preferred_recording_sink_resolution()
{
    unsetenv("ORANGE_GUI_RECORDING_SINK_MODE");
    unsetenv("ORANGE_GUI_DIAGNOSTIC_NO_FULL_FRAME");

    AppStorageConfig app_config;
    app_config.gui_recording_sink_mode = "real";
    app_config.gui_recording_sink_mode_configured = false;

    CameraParams cameras[2]{};
    cameras[0].camera_serial = "2012632";
    cameras[0].recording.preferred_sink_mode = "external_ipc";
    cameras[1].camera_serial = "2010096";
    cameras[1].recording.preferred_sink_mode.clear();

    CameraEachSelect selections[2]{};
    selections[0].record = true;
    selections[1].record = true;

    require(
        orange::session::resolve_gui_recording_sink_mode(
            &app_config, cameras, selections, 2) == "external_ipc",
        "camera preferred external_ipc should resolve when app sink is not configured");

    app_config.gui_recording_sink_mode_configured = true;
    app_config.gui_recording_sink_mode = "real";
    require(
        orange::session::resolve_gui_recording_sink_mode(
            &app_config, cameras, selections, 2) == "real",
        "explicit app sink mode should override camera preference");

    app_config.gui_recording_sink_mode_configured = false;
    setenv("ORANGE_GUI_RECORDING_SINK_MODE", "real", 1);
    require(
        orange::session::resolve_gui_recording_sink_mode(
            &app_config, cameras, selections, 2) == "real",
        "environment sink mode should override camera preference");
    unsetenv("ORANGE_GUI_RECORDING_SINK_MODE");
}

void test_crop_contract_emits_fixed_region_streams()
{
    // Arena-groups phase 0b harness: each fixed region is its own
    // single-shard recorder stream next to the moving crop.
    unsetenv("ORANGE_CROP_EXTERNAL_INTERLEAVE");
    unsetenv("ORANGE_CROP_EXTERNAL_RECORDER_GPU_ID");
    setenv("ORANGE_CROP_EXTERNAL_RECORDER_GPU_ID_CAM_2010093", "4", 1);
    CameraParams cameras[1]{};
    cameras[0].camera_serial = "2010093";
    cameras[0].gpu_id = 3;
    cameras[0].frame_rate = 100;
    cameras[0].recording.encode.gop_length = 25;
    CameraCropPipelineConfig::FixedRegion arena;
    arena.suffix = "_arena1";
    arena.width = 2256;
    arena.height = 2256;
    arena.profile = "arena";
    arena.pool_gpu_id = 3;
    arena.recorder_gpu_id = 3;
    CameraCropPipelineConfig::FixedRegion crop;
    crop.suffix = "_region_crop3";
    crop.x = 936;
    crop.y = 3192;
    crop.width = 384;
    crop.height = 384;
    crop.on_paired_die = true;
    crop.profile = "crop";
    crop.pool_gpu_id = 4;
    crop.recorder_gpu_id = 4;
    cameras[0].crop_pipeline.fixed_regions = {arena, crop};
    CameraEachSelect selections[1]{};
    selections[0].crop_and_encode = true;
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() / "orange_fixed_region_contract_test";
    orange::session::RecordingControlConfig control;
    control.record_for_seconds = 60;
    nlohmann::json contract = orange::session::build_external_crop_recorder_contract(
        folder.string(), "fixed_region_test", cameras, selections, 1, control);
    unsetenv("ORANGE_CROP_EXTERNAL_RECORDER_GPU_ID_CAM_2010093");
    require(contract["validation_errors"].empty(),
            "fixed regions must not add validation errors: " + contract["validation_errors"].dump());
    const nlohmann::json& streams = contract["streams"];
    require(streams.size() == 3, "expected moving crop + 2 region streams, got " + streams.dump());
    require(streams.contains("2010093_crop"), "moving crop stream kept");
    const nlohmann::json& a = streams.at("2010093_arena1");
    require(a.at("stream_kind") == "crop" && a.at("output_kind") == "full", "arena: crop client, full-frame encode");
    require(a.at("gop") == 25 && a.at("preset") == "p1" && a.at("rate_control_mode") == "vbr",
            "arena encodes like the full frame: " + a.dump());
    require(a.at("bitrate_bps") == 11250000 && a.at("max_bitrate_bps") == 15000000, "arena bitrate");
    require(a.at("recorder_gpu_id") == 3 && a.at("expected_shard_gpu_ids") == nlohmann::json::array({3}) &&
                a.at("routing_policy") == "single_shard",
            "arena 1 records on the landing die, one shard");
    require(a.at("prewarm_bytes") == 2256ULL * 2256ULL, "arena prewarm bytes");
    require(a.at("socket_path") == "/tmp/orange_external_recorder_2010093_arena1.sock", "arena socket");
    require(a.at("mp4").get<std::string>().find("Cam2010093_arena1_external.mp4") != std::string::npos,
            "arena mp4 name");
    const nlohmann::json& c = streams.at("2010093_region_crop3");
    require(c.at("output_kind") == "crop" && c.at("gop") == 1 && c.at("preset") == "p7",
            "region crop encodes like the moving crop: " + c.dump());
    require(c.at("recorder_gpu_id") == 4 && c.at("expected_shard_gpu_ids") == nlohmann::json::array({4}),
            "region crop 3 records on the paired die");

    // Slots and recorder on different dies would mean a cross-die read.
    cameras[0].crop_pipeline.fixed_regions[1].recorder_gpu_id = 3;
    contract = orange::session::build_external_crop_recorder_contract(
        folder.string(), "fixed_region_test", cameras, selections, 1, control);
    require(!contract["validation_errors"].empty(), "slot/recorder GPU mismatch must be refused");
}

void test_manifest_references_recording_geometry_contract()
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("orange_session_geometry_" +
         std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    {
        std::ofstream output(folder / "recording_geometry_contract.json");
        output << nlohmann::json{
            {"schema_id", "orange.recording.geometry_contract"},
            {"schema_version", orange::recording_geometry::kRecordingGeometryContractSchemaVersion},
            {"status", "resolved"},
            {"materialized_assets", {
                {"schema_id", "orange.recording.geometry_assets"},
                {"schema_version", 2},
                {"status", "complete"},
                {"relative_path", "recording_geometry_assets/manifest.json"},
                {"sha256", "sha256:" + std::string(64, 'a')},
            }},
        }.dump(2) << '\n';
    }

    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "test";
    options.session_id = "geometry_session";
    options.recording_folder = folder.string();
    options.status = "completed";
    const nlohmann::json manifest =
        orange::session::build_single_clip_recording_session_manifest(options);
    const nlohmann::json reference = manifest.at("metadata").at(
        "recording_geometry_contract");
    require(reference.at("status") == "resolved",
            "session manifest should preserve geometry contract status");
    require(reference.at("relative_path") == "recording_geometry_contract.json",
            "session manifest should use a recording-relative geometry path");
    require(reference.at("sha256").get<std::string>().rfind("sha256:", 0) == 0,
            "session manifest should checksum the exact geometry contract bytes");
    require(reference.at("materialized_assets").at("status") == "complete",
            "session manifest should expose the recording-local geometry asset bundle");
    require(reference.at("materialized_assets").at("relative_path") ==
                "recording_geometry_assets/manifest.json",
            "session manifest should preserve the recording-relative asset path");
    std::filesystem::remove_all(folder);
}

void test_recording_manifest_publication_reports_written_manifest()
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("orange_session_manifest_publication_" +
         std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    const auto write_manifest = [&](const nlohmann::json& manifest) {
        std::ofstream output(folder / "recording_session.json");
        output << manifest.dump(2) << '\n';
    };

    std::string error;
    require(orange::session::recording_manifest_publication(folder.string(), &error).is_null() &&
                !error.empty(),
            "no manifest: nothing to publish, with a reason");

    const std::string digest(64, 'b');
    write_manifest({{"status", "completed"}, {"acquisition_index_mapping_sha256", digest}});
    // A trailing slash and a "." still name the folder the binding request names.
    nlohmann::json published = orange::session::recording_manifest_publication(
        (folder / "." / "").string(), &error);
    require(published.is_object() &&
                published.value("folder", std::string()) ==
                    std::filesystem::weakly_canonical(folder).string() &&
                published.value("status", std::string()) == "completed" &&
                published.value("acquisition_index_mapping_sha256", std::string()) == digest &&
                !published.value("written_at_utc", std::string()).empty() &&
                published.size() == 4,
            "a sealed completed manifest publishes its status and digest: " + published.dump());

    write_manifest({{"status", "failed"}, {"acquisition_index_mapping", {{"status", "unsealed"}}}});
    published = orange::session::recording_manifest_publication(folder.string(), &error);
    require(published.value("status", std::string()) == "failed" &&
                published.contains("acquisition_index_mapping_sha256") &&
                published["acquisition_index_mapping_sha256"].is_null(),
            "an unsealed manifest publishes a null digest: " + published.dump());
    std::filesystem::remove_all(folder);
}

void test_manifest_freezes_inferred_ptp_tai_clock_contract()
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("orange_session_clock_contract_" +
         std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);

    const nlohmann::json ptp_summary = {
        {"schema_version", 1},
        {"sync", {
            {"camera_sync_enabled", true},
            {"mode", "ptp_local"}
        }},
        {"cameras", {
            {"2010096", make_locked_camera_ptp_evidence(100)}
        }}
    };
    {
        std::ofstream output(folder / "ptp_sync_summary.json");
        output << ptp_summary.dump(2) << '\n';
    }

    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "test";
    options.session_id = "clock_session";
    options.recording_folder = folder.string();
    options.status = "completed";
    options.cameras.push_back(make_camera_artifact("2010096", 100));
    const nlohmann::json manifest =
        orange::session::build_single_clip_recording_session_manifest(options);

    std::string error;
    const std::filesystem::path manifest_path = folder / "recording_session.json";
    require(
        orange::session::write_recording_session_manifest(
            manifest_path.string(), manifest, &error),
        "clock contract manifest write should succeed: " + error);

    const nlohmann::json written = read_json(manifest_path);
    const nlohmann::json& contract = written.at("timestamp_clock_contract");
    require(contract.at("schema_id") == "orange.recording.timestamp_clocks",
            "clock contract should carry its schema id");
    require(contract.at("timestamp_fields").at("timestamp_sys").at("clock_id") ==
                "host_realtime",
            "timestamp_sys should resolve to the host realtime clock");
    require(contract.at("timestamp_fields").at("timestamp").at("csv_columns").is_array(),
            "timestamp field aliases should be machine-readable arrays");
    const nlohmann::json& host_clock = contract.at("clocks").at("host_realtime");
    require(host_clock.at("timescale") == "POSIX",
            "host clock should declare POSIX semantics");
    require(host_clock.at("semantic_authority") == "producer_declared",
            "host clock semantics should be producer-declared");

    const nlohmann::json& camera_clock = contract.at("clocks").at("camera_2010096");
    require(camera_clock.at("classification") == "ieee1588_tai",
            "complete PTP evidence should classify the camera clock as inferred TAI");
    require(camera_clock.at("origin") == "1970-01-01T00:00:00 TAI",
            "inferred TAI clock should declare the PTP epoch");
    require(camera_clock.at("semantic_authority") ==
                "inferred_from_recording_evidence",
            "camera TAI semantics should remain explicitly inferred");
    require(camera_clock.at("inference").at("result") ==
                "fallback_inference_pass",
            "camera clock should preserve the fallback inference result");
    require(camera_clock.at("evidence_snapshot")
                .at("recording_camera_minus_realtime_ns").at("samples") == 100,
            "final manifest should freeze paired timestamp evidence");
    require(contract.at("evidence").at("ptp_sync_summary").at("sha256")
                .get<std::string>().rfind("sha256:", 0) == 0,
            "clock contract should fingerprint the source PTP summary");
    require(contract.at("clock_state_intervals").at("2010096")[0]
                .at("last_recording_frame_id") == 100,
            "clock assignment should cover the recording frame interval");

    const std::string frozen_summary_sha = contract.at("evidence")
        .at("ptp_sync_summary").at("sha256").get<std::string>();
    {
        std::ofstream output(folder / "ptp_sync_summary.json");
        output << nlohmann::json{{"sync", {{"camera_sync_enabled", false}}}}.dump(2)
               << '\n';
    }
    require(
        orange::session::write_recording_session_manifest(
            manifest_path.string(), written, &error),
        "rewriting a finalized session should preserve its clock contract: " + error);
    const nlohmann::json rewritten = read_json(manifest_path);
    require(rewritten.at("timestamp_clock_contract").at("evidence")
                .at("ptp_sync_summary").at("sha256") == frozen_summary_sha,
            "finalized clock evidence fingerprint should be immutable on later manifest updates");
    require(rewritten.at("timestamp_clock_contract").at("clocks")
                .at("camera_2010096").at("classification") == "ieee1588_tai",
            "later manifest updates should not reclassify a finalized clock");

    std::filesystem::remove_all(folder);
}

void test_manifest_keeps_camera_epoch_unspecified_without_ptp_evidence()
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("orange_session_clock_unspecified_" +
         std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);

    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "test";
    options.session_id = "clock_unspecified";
    options.recording_folder = folder.string();
    options.status = "completed";
    options.cameras.push_back(make_camera_artifact("2010096", 10));
    const nlohmann::json manifest =
        orange::session::build_single_clip_recording_session_manifest(options);

    std::string error;
    const std::filesystem::path manifest_path = folder / "recording_session.json";
    require(
        orange::session::write_recording_session_manifest(
            manifest_path.string(), manifest, &error),
        "unspecified clock manifest write should succeed: " + error);

    const nlohmann::json written = read_json(manifest_path);
    const nlohmann::json& contract = written.at("timestamp_clock_contract");
    const nlohmann::json& camera_clock = contract.at("clocks").at("camera_2010096");
    require(camera_clock.at("classification") == "device_defined",
            "missing PTP evidence must not classify a camera clock as TAI");
    require(camera_clock.at("origin").is_null(),
            "missing PTP evidence should leave the camera epoch unspecified");
    require(camera_clock.at("timescale") == "device_defined",
            "missing PTP evidence should retain the device-defined timescale");
    require(contract.at("evidence").at("ptp_sync_summary").at("available") == false,
            "manifest should record that PTP evidence was unavailable");
    require(contract.at("clock_state_intervals").at("2010096")[0]
                .at("last_recording_frame_id") == 10,
            "device-defined clocks should still bind to the recorded frame interval");

    std::filesystem::remove_all(folder);
}

void test_manifest_preserves_untraceable_ptp_timescale_evidence()
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("orange_session_ptp_management_" +
         std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    const std::filesystem::path evidence_path = folder / "management_evidence.txt";
    {
        std::ofstream output(evidence_path);
        output
            << "captured_at_utc=2026-08-04T22:00:00Z\n"
            << "socket=/var/run/ptp4l\n"
            << "pmc_exit_status=0\n"
            << "a088c2.fffe.69119e-0 seq 0 RESPONSE MANAGEMENT TIME_PROPERTIES_DATA_SET\n"
            << "currentUtcOffset 37\n"
            << "currentUtcOffsetValid 0\n"
            << "ptpTimescale 1\n"
            << "timeTraceable 0\n"
            << "frequencyTraceable 0\n"
            << "timeSource 0xa0\n"
            << "a088c2.fffe.69119e-0 seq 1 RESPONSE MANAGEMENT PARENT_DATA_SET\n"
            << "grandmasterIdentity a088c2.fffe.69119e\n"
            << "a088c2.fffe.69119e-0 seq 2 RESPONSE MANAGEMENT DEFAULT_DATA_SET\n"
            << "twoStepFlag 1\n"
            << "clockIdentity a088c2.fffe.69119e\n"
            << "domainNumber 0\n";
    }
    require(
        ::setenv(
            "ORANGE_PTP_MANAGEMENT_EVIDENCE_PATH",
            evidence_path.c_str(),
            1) == 0,
        "failed to set PTP evidence test path");
    require(
        initialize_ptp_sync_summary(folder.string(), "ptp_direct", 1, true, nullptr),
        "PTP summary initialization should capture management evidence");
    require(
        update_ptp_sync_summary_camera(
            folder.string(), "2010096", make_locked_camera_ptp_evidence(100)),
        "PTP summary should accept camera evidence");
    ::unsetenv("ORANGE_PTP_MANAGEMENT_EVIDENCE_PATH");

    const nlohmann::json summary = read_json(folder / "ptp_sync_summary.json");
    const nlohmann::json& host = summary.at("host_ptp_management_evidence");
    require(host.at("available") == true,
            "all three pmc datasets should be available");
    require(host.at("time_properties").at("ptpTimescale") == true,
            "pmc ptpTimescale should parse as a boolean");
    require(host.at("time_properties").at("currentUtcOffsetValid") == false,
            "invalid UTC-offset evidence must remain invalid");
    require(host.at("default").at("domainNumber") == 0,
            "PTP domain should be preserved");
    require(host.at("parent").at("grandmasterIdentity") ==
                "a088c2.fffe.69119e",
            "grandmaster identity should be preserved");

    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "test";
    options.session_id = "ptp_direct";
    options.recording_folder = folder.string();
    options.status = "completed";
    options.cameras.push_back(make_camera_artifact("2010096", 100));
    const nlohmann::json manifest =
        orange::session::build_single_clip_recording_session_manifest(options);
    std::string error;
    require(
        orange::session::write_recording_session_manifest(
            (folder / "recording_session.json").string(), manifest, &error),
        "PTP management manifest write should succeed: " + error);
    const nlohmann::json written = read_json(folder / "recording_session.json");
    const nlohmann::json& camera_clock = written.at("timestamp_clock_contract")
        .at("clocks").at("camera_2010096");
    require(camera_clock.at("classification") ==
                "ieee1588_ptp_timescale_untraceable",
            "invalid UTC-offset flag must prevent authoritative TAI classification");
    require(camera_clock.at("timescale") == "PTP",
            "the advertised PTP timescale should still be preserved");
    require(camera_clock.at("semantic_authority") ==
                "ptp_timescale_advertised_utc_relationship_unvalidated",
            "untraceable PTP evidence should remain explicitly qualified");

    std::filesystem::remove_all(folder);
}

// Writes an executable fake pmc that prints `body` and exits with `exit_code`.
std::filesystem::path write_fake_pmc(const std::filesystem::path& folder,
                                     const std::string& body,
                                     int exit_code)
{
    const std::filesystem::path pmc = folder / "fake_pmc";
    {
        std::ofstream output(pmc);
        output << "#!/bin/sh\ncat <<'PMC_EOF'\n" << body << "PMC_EOF\nexit "
               << exit_code << "\n";
    }
    std::filesystem::permissions(pmc, std::filesystem::perms::owner_all);
    return pmc;
}

void test_ptp_summary_captures_host_evidence_live_at_start()
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("orange_session_ptp_live_" + std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    const std::filesystem::path pmc = write_fake_pmc(
        folder,
        "sending: GET TIME_PROPERTIES_DATA_SET\n"
        "\ta088c2.fffe.69119e-0 seq 0 RESPONSE MANAGEMENT TIME_PROPERTIES_DATA_SET \n"
        "\t\tcurrentUtcOffset      37\n"
        "\t\tcurrentUtcOffsetValid 1\n"
        "\t\tptpTimescale          1\n"
        "\ta088c2.fffe.69119e-0 seq 1 RESPONSE MANAGEMENT PARENT_DATA_SET \n"
        "\t\tgrandmasterIdentity   a088c2.fffe.69119e\n"
        "\ta088c2.fffe.69119e-0 seq 2 RESPONSE MANAGEMENT DEFAULT_DATA_SET \n"
        "\t\ttwoStepFlag           1\n",
        0);
    ::unsetenv("ORANGE_PTP_MANAGEMENT_EVIDENCE_PATH");
    require(::setenv("ORANGE_PTP_PMC_PATH", pmc.c_str(), 1) == 0, "failed to set fake pmc");
    require(initialize_ptp_sync_summary(folder.string(), "ptp_live", 1, true, nullptr),
            "PTP summary initialization should capture live evidence");
    const nlohmann::json host =
        read_json(folder / "ptp_sync_summary.json").at("host_ptp_management_evidence");
    require(host.at("available") == true, "a complete live pmc reply should be available");
    require(host.at("capture_trigger") == "recording_start",
            "live evidence should say it was captured at the recording start");
    require(host.at("source_path").is_null(), "live evidence has no source file");
    require(host.at("pmc_exit_status") == 0, "pmc exit status should be recorded");
    require(host.at("captured_at_utc").is_string(), "capture time should be recorded");
    require(host.at("time_properties").at("currentUtcOffset") == 37 &&
                host.at("time_properties").at("currentUtcOffsetValid") == true,
            "live time properties should parse");

    // A failed live capture is unavailable; the stale /tmp capture is never used instead.
    write_fake_pmc(folder, "", 1);
    std::filesystem::remove(folder / "ptp_sync_summary.json");
    require(initialize_ptp_sync_summary(folder.string(), "ptp_live", 1, true, nullptr),
            "PTP summary initialization should succeed without host evidence");
    const nlohmann::json failed =
        read_json(folder / "ptp_sync_summary.json").at("host_ptp_management_evidence");
    require(failed.at("available") == false, "a failed pmc must leave evidence unavailable");
    require(failed.at("unavailable_reason") == "pmc_exit_status_1",
            "the pmc failure should be named");
    require(failed.at("time_properties").empty(), "no time properties without a reply");

    ::setenv("ORANGE_PTP_PMC_PATH", "/bin/false", 1);
    std::filesystem::remove_all(folder);
}

void test_ptp_summary_records_host_clock_configuration()
{
    namespace fs = std::filesystem;
    const fs::path folder = fs::temp_directory_path() /
        ("orange_host_clock_" + std::to_string(static_cast<long long>(::getpid())));
    fs::remove_all(folder);
    const fs::path host = folder / "host";
    auto put = [](const fs::path& path, const std::string& bytes) {
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << bytes;
    };
    put(host / "etc/ptp4l.conf", "[global]\nboundary_clock_jbod 1\n");
    put(host / "etc/systemd/system/ptp4l.service", "ExecStart=/usr/sbin/ptp4l -f /etc/ptp4l.conf\n");
    put(host / "etc/systemd/system/phc2sys.service", "ExecStart=/usr/sbin/phc2sys -a -rr\n");
    put(host / "usr/share/zoneinfo/leap-seconds.list",
        "#@\t4023129600\n3644697600\t36\t# 1 Jul 2015\n3692217600\t37\t# 1 Jan 2017\n");
    put(host / "proc/4242/comm", "phc2sys\n");
    put(host / "proc/4242/cmdline", std::string("/usr/sbin/phc2sys\0-a\0-rr\0", 25));
    put(host / "proc/4243/comm", "ptp4l\n");
    put(host / "proc/4243/cmdline", std::string("/usr/sbin/ptp4l\0-f\0/etc/ptp4l.conf\0", 35));
    require(::setenv("ORANGE_HOST_CLOCK_ROOT", host.c_str(), 1) == 0, "set host clock root");
    require(initialize_ptp_sync_summary(folder.string(), "host_clock", 1, true, nullptr),
            "PTP summary initialization should succeed");
    ::unsetenv("ORANGE_HOST_CLOCK_ROOT");
    const nlohmann::json summary = read_json(folder / "ptp_sync_summary.json");
    require(summary.at("schema_version") == 2, "ptp_sync_summary is v2");
    const nlohmann::json& clock = summary.at("host_clock_configuration");
    require(clock.at("schema_id") == "orange.host_clock.configuration" && clock.at("schema_version") == 1,
            "host clock configuration identity");
    require(clock.at("ptp4l").at("config").at("text") == "[global]\nboundary_clock_jbod 1\n" &&
                clock.at("ptp4l").at("config").at("sha256").get<std::string>().rfind("sha256:", 0) == 0,
            "ptp4l config text and token digest recorded");
    require(clock.at("phc2sys").at("process").at("argv") == nlohmann::json({"/usr/sbin/phc2sys", "-a", "-rr"}),
            "running phc2sys command line recorded (direction -rr)");
    require(clock.at("ptp4l").at("process").at("pid") == 4243, "running ptp4l found by comm");
    require(clock.at("leap_seconds").at("tai_minus_utc_seconds_now") == 37 &&
                clock.at("leap_seconds").at("expires_utc") == "2027-06-28T00:00:00Z",
            "leap table offset and expiry recorded");
    require(clock.at("system_clock").contains("kernel_ntp_synchronized"), "kernel sync state recorded");

    // On the real host every block is present (values depend on the machine).
    fs::remove(folder / "ptp_sync_summary.json");
    require(initialize_ptp_sync_summary(folder.string(), "host_clock", 1, true, nullptr), "real host");
    const nlohmann::json real = read_json(folder / "ptp_sync_summary.json").at("host_clock_configuration");
    require(real.contains("ptp4l") && real.contains("phc2sys") && real.contains("leap_seconds"),
            "real host capture has every block");
    if (const char* out = std::getenv("ORANGE_PTP_SUMMARY_FIXTURE_OUT"); out && *out) {
        fs::copy_file(folder / "ptp_sync_summary.json", out, fs::copy_options::overwrite_existing);
    }
    std::cout << "host clock (real): ptp4l running=" << !real.at("ptp4l").at("process").is_null()
              << " phc2sys=" << real.at("phc2sys").at("process").dump()
              << " ntp_synchronized=" << real.at("system_clock").at("kernel_ntp_synchronized")
              << " tai_minus_utc=" << real.at("leap_seconds").value("tai_minus_utc_seconds_now", nlohmann::json()) << "\n";
    fs::remove_all(folder);
}

void test_manifest_freezes_external_returned_identity_proof()
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("orange_session_frame_identity_" +
         std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder / "external_recorder");

    {
        std::ofstream output(folder / "external_recorder_contract.json");
        output << nlohmann::json{
            {"schema_id", "orange.external_recorder.contract"},
            {"schema_version", 1},
            {"require_frame_identity_proof", true},
        }.dump(2) << '\n';
    }
    const std::filesystem::path summary_path =
        folder / "external_recorder" / "Cam2010096_external_summary.json";
    const nlohmann::json proof = {
        {"schema_id", "orange.external_recorder.frame_identity_proof"},
        {"schema_version", 3},
        {"status", "passed"},
        {"canonical_field", "recording_frame_id"},
        {"scope", "recording_session_and_camera_stream"},
        {"assignment_event", "orange_acquisition_recording_frame_sequence"},
        {"row_granularity", "one_encoded_video_frame"},
        {"continuity_policy", "encoded_subset"},
        {"recording_frame_id_gaps_allowed", true},
        {"source_frames_skipped_by_policy", 0},
        {"source_frames_dropped", 0},
        {"video_binding", {
            {"method", "nvenc_input_timestamp_to_output_timestamp_registry"},
            {"metadata_write_event", "completed_gop_after_returned_identity_match"},
            {"submitted_frame_identities", 100},
            {"returned_identity_matches", 100},
            {"identity_mismatches", 0},
            {"outstanding_submitted_identities", 0},
            {"encoded_video_frames", 100},
            {"packets_written", 100},
            {"packet_submissions_accepted", 100},
            {"packet_write_attempts", 100},
            {"packet_submissions_rejected", 0},
            {"packet_write_failures", 0},
            {"metadata_rows", 100},
            {"verification_rule_id", "orange.external_recorder.frame_identity.v1"},
            {"verified", true},
        }},
    };
    {
        std::ofstream output(summary_path);
        output << nlohmann::json{
            {"schema_id", "orange.external_recorder.summary"},
            {"schema_version", 1},
            {"frames_encoded", 100},
            {"frame_identity_proof", proof},
        }.dump(2) << '\n';
    }

    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "test";
    options.session_id = "identity_session";
    options.recording_folder = folder.string();
    options.status = "completed";
    options.recording_backend = {
        {"mode", "external_ipc"},
        {"summary_json", {{"2010096", summary_path.string()}}},
    };
    options.cameras.push_back(make_camera_artifact("2010096", 100));
    const nlohmann::json manifest =
        orange::session::build_single_clip_recording_session_manifest(options);

    std::string error;
    const std::filesystem::path manifest_path = folder / "recording_session.json";
    require(
        orange::session::write_recording_session_manifest(
            manifest_path.string(), manifest, &error),
        "returned identity manifest write should succeed: " + error);
    const nlohmann::json written = read_json(manifest_path);
    const nlohmann::json& contract = written.at("frame_identity_contract");
    require(contract.at("status") == "finalized",
            "frame identity contract should finalize with the session");
    require(contract.at("verification").at("result") == "passed",
            "returned identity contract should pass");
    require(contract.at("camera_streams").at("2010096")
                .at("verification_status") == "passed",
            "camera stream should preserve its returned identity proof");
    require(contract.at("camera_streams").at("2010096").at("summary")
                .at("sha256").get<std::string>().rfind("sha256:", 0) == 0,
            "frame identity source summary should be checksummed");

    const nlohmann::json frozen_contract = contract;
    {
        std::ofstream output(summary_path);
        output << nlohmann::json{{"frames_encoded", 100}}.dump(2) << '\n';
    }
    require(
        orange::session::write_recording_session_manifest(
            manifest_path.string(), written, &error),
        "rewriting should preserve a finalized frame identity contract: " + error);
    require(read_json(manifest_path).at("frame_identity_contract") == frozen_contract,
            "finalized frame identity evidence should be immutable");

    std::filesystem::remove_all(folder);
}

void test_manifest_seals_dense_acquisition_index_mapping_and_exact_metadata_checksum()
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("orange_session_acquisition_mapping_dense_" +
         std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    const std::string metadata_bytes = write_metadata_csv(
        folder / "Cam2010096_meta.csv", {1, 2, 3});

    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "test";
    options.session_id = "acquisition_mapping_dense";
    options.recording_folder = folder.string();
    options.status = "completed";
    options.cameras.push_back(make_camera_artifact("2010096", 3));
    const nlohmann::json manifest =
        orange::session::build_single_clip_recording_session_manifest(options);
    const std::filesystem::path manifest_path = folder / "recording_session.json";
    std::string error;
    require(
        orange::session::write_recording_session_manifest(
            manifest_path.string(), manifest, &error),
        "dense acquisition mapping manifest write should succeed: " + error);

    const nlohmann::json written = read_json(manifest_path);
    const nlohmann::json& mapping = written.at("acquisition_index_mapping");
    require(mapping.at("schema_id") == "orange.recording.acquisition_index_mapping",
            "acquisition mapping should use the closed Orange schema");
    require(mapping.at("schema_version") == 1,
            "acquisition mapping should use schema v1");
    require(mapping.at("status") == "finalized",
            "a dense recording sequence should receive a mapping seal");
    require(mapping.at("recording_id") == "acquisition_mapping_dense",
            "mapping must bind the recording session id");
    require(mapping.at("frame_identity_contract_ref") == "#/frame_identity_contract",
            "mapping must bind the immutable frame identity sibling");
    require(mapping.at("frame_identity_contract_sha256") ==
                canonical_semantic_sha256(written.at("frame_identity_contract")),
            "mapping must bind the exact canonical frame-identity digest");
    const nlohmann::json& stream = mapping.at("camera_streams").at("2010096");
    require(stream.at("coverage").at("first_recording_frame_id") == 1 &&
                stream.at("coverage").at("last_recording_frame_id") == 3 &&
                stream.at("coverage").at("total_acquisitions") == 3 &&
                stream.at("coverage").at("metadata_row_count") == 3 &&
                stream.at("coverage").at("gap_count") == 0,
            "dense mapping coverage should faithfully report metadata rows and range");
    require(stream.at("conversion").at("expression") ==
                "source_acquisition_frame_index = recording_frame_id - 1",
            "mapping must declare the one-based to zero-based subtraction");
    require(stream.at("source_metadata_artifact").at("relative_path") ==
                "Cam2010096_meta.csv",
            "mapping metadata evidence must remain recording-relative");
    require(stream.at("source_metadata_artifact").at("sha256") ==
                "sha256:" + orange::gui::spatial_layout::checksum::sha256_hex(metadata_bytes),
            "mapping must checksum exact metadata artifact bytes");
    require(written.at("acquisition_index_mapping_sha256") ==
                canonical_semantic_sha256(mapping),
            "a finalized mapping must publish its exact canonical semantic digest");

    orange::session::AcquisitionIndexAuthority authority;
    require(
        orange::session::resolve_acquisition_index_authority(
            written,
            manifest_path,
            "2010096",
            &authority,
            &error),
        "the emitted manifest must resolve through the strict acquisition authority: " +
            error);
    std::int64_t source_index = -1;
    require(
        authority.recording_frame_id_to_source_acquisition_index(
            3, &source_index, &error) && source_index == 2,
        "the emitted dense recording domain must map recording frame 3 to index 2");

    const nlohmann::json frozen_mapping = mapping;
    const std::string frozen_mapping_digest =
        written.at("acquisition_index_mapping_sha256").get<std::string>();
    {
        std::ofstream output(folder / "Cam2010096_meta.csv", std::ios::binary);
        output << "recording_frame_id,timestamp\n1,1001\n2,1001\n3,1001\n";
    }
    require(
        orange::session::write_recording_session_manifest(
            manifest_path.string(), written, &error),
        "rewriting a sealed acquisition mapping should succeed: " + error);
    const nlohmann::json rewritten = read_json(manifest_path);
    require(rewritten.at("acquisition_index_mapping") == frozen_mapping &&
                rewritten.at("acquisition_index_mapping_sha256") == frozen_mapping_digest,
            "finalized acquisition mapping evidence must remain immutable on rewrite");

    std::filesystem::remove_all(folder);
}

void test_manifest_leaves_gapped_acquisition_index_mapping_unsealed()
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("orange_session_acquisition_mapping_gap_" +
         std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    write_metadata_csv(folder / "Cam2010096_meta.csv", {1, 3});

    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "test";
    options.session_id = "acquisition_mapping_gap";
    options.recording_folder = folder.string();
    options.status = "completed";
    options.cameras.push_back(make_camera_artifact("2010096", 2));
    const nlohmann::json manifest =
        orange::session::build_single_clip_recording_session_manifest(options);
    const std::filesystem::path manifest_path = folder / "recording_session.json";
    std::string error;
    require(
        orange::session::write_recording_session_manifest(
            manifest_path.string(), manifest, &error),
        "gapped acquisition mapping manifest write should retain provenance: " + error);

    const nlohmann::json written = read_json(manifest_path);
    const nlohmann::json& mapping = written.at("acquisition_index_mapping");
    const nlohmann::json& stream = mapping.at("camera_streams").at("2010096");
    require(mapping.at("status") == "unsealed" &&
                mapping.at("reason_code") == "camera_stream_not_sealable_v1",
            "a gapped source sequence must fail closed at mapping scope");
    require(stream.at("status") == "unsealed" &&
                stream.at("reason_code") == "noncontiguous_recording_frame_ids",
            "a gapped source sequence must state the stable stream reason");
    require(stream.at("coverage").at("first_recording_frame_id") == 1 &&
                stream.at("coverage").at("last_recording_frame_id") == 3 &&
                stream.at("coverage").at("metadata_row_count") == 2 &&
                stream.at("coverage").at("gap_count") == 1,
            "unsealed evidence must preserve the observed sparse coverage");
    require(!stream.contains("conversion") &&
                !written.contains("acquisition_index_mapping_sha256"),
            "v1 must omit a conversion seal and digest for a gapped recording");

    std::filesystem::remove_all(folder);
}

void test_manifest_rejects_malformed_acquisition_metadata_ids()
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("orange_session_acquisition_mapping_malformed_" +
         std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    {
        std::ofstream output(folder / "Cam2010096_meta.csv", std::ios::binary);
        output
            << "recording_frame_id,timestamp,timestamp_sys\n"
            << "1,1000,2000\n"
            << "1junk,1001,2001\n"
            << "-2,1002,2002\n"
            << " 3,1003,2003\n"
            << "0,1004,2004\n";
    }

    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "test";
    options.session_id = "acquisition_mapping_malformed";
    options.recording_folder = folder.string();
    options.status = "completed";
    options.cameras.push_back(make_camera_artifact("2010096", 2));
    const std::filesystem::path manifest_path = folder / "recording_session.json";
    std::string error;
    require(
        orange::session::write_recording_session_manifest(
            manifest_path.string(),
            orange::session::build_single_clip_recording_session_manifest(options),
            &error),
        "malformed metadata should be retained as unsealed provenance: " + error);

    const nlohmann::json written = read_json(manifest_path);
    const nlohmann::json& stream = written.at("acquisition_index_mapping")
        .at("camera_streams").at("2010096");
    require(stream.at("status") == "unsealed" &&
                stream.at("reason_code") == "noncontiguous_recording_frame_ids" &&
                stream.at("coverage").at("metadata_row_count") == 5 &&
                stream.at("coverage").at("total_acquisitions") == 1,
            "trailing, signed, whitespace-prefixed, and zero IDs must not be dense evidence");
    require(!stream.contains("conversion"),
            "malformed recording IDs must not receive a conversion declaration");

    std::filesystem::remove_all(folder);
}

void test_manifest_requires_recording_frame_id_column()
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("orange_session_acquisition_mapping_identity_column_" +
         std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);

    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "test";
    options.session_id = "acquisition_mapping_identity_column";
    options.recording_folder = folder.string();
    options.status = "completed";
    options.cameras.push_back(make_camera_artifact("2010096", 2));
    const std::filesystem::path manifest_path = folder / "recording_session.json";
    std::string error;

    {
        // frame_identity_v1: a bare frame_id column is not a recording frame id.
        std::ofstream output(folder / "Cam2010096_meta.csv", std::ios::binary);
        output << "frame_id,timestamp,timestamp_sys\n"
               << "1,1000,2000\n"
               << "2,1001,2001\n";
    }
    require(
        orange::session::write_recording_session_manifest(
            manifest_path.string(),
            orange::session::build_single_clip_recording_session_manifest(options),
            &error),
        "frame metadata without recording_frame_id should remain inspectable: " + error);
    const nlohmann::json written = read_json(manifest_path);
    require(
        written.at("acquisition_index_mapping").at("camera_streams")
                .at("2010096").at("reason_code") ==
            "metadata_recording_frame_id_column_missing" &&
            !written.contains("acquisition_index_mapping_sha256"),
        "metadata without a recording_frame_id column must not receive an authority seal");

    std::filesystem::remove_all(folder);
}

void test_manifest_rejects_frame_identity_camera_binding_mismatch()
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("orange_session_acquisition_mapping_identity_mismatch_" +
         std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    write_metadata_csv(folder / "Cam2010096_meta.csv", {1, 2});

    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "test";
    options.session_id = "acquisition_mapping_identity_mismatch";
    options.recording_folder = folder.string();
    options.status = "completed";
    options.cameras.push_back(make_camera_artifact("2010096", 2));
    nlohmann::json manifest =
        orange::session::build_single_clip_recording_session_manifest(options);
    // This has the recognized v2 outer identity so the existing writer must
    // preserve it, but the declared stream is bound to another camera.
    manifest["frame_identity_contract"] = {
        {"schema_id", "orange.recording.frame_identity"},
        {"schema_version", 2},
        {"status", "finalized"},
        {"canonical_field", "recording_frame_id"},
        {"scope", "recording_session_and_camera_stream"},
        {"assignment_event", "orange_acquisition_recording_frame_sequence"},
        {"camera_streams", {
            {"2010096", {{"camera_serial", "2010095"}}},
        }},
    };
    const std::filesystem::path manifest_path = folder / "recording_session.json";
    std::string error;
    require(
        orange::session::write_recording_session_manifest(
            manifest_path.string(), manifest, &error),
        "identity mismatch should be retained as unsealed provenance: " + error);

    const nlohmann::json written = read_json(manifest_path);
    const nlohmann::json& mapping = written.at("acquisition_index_mapping");
    const nlohmann::json& stream = mapping.at("camera_streams").at("2010096");
    require(mapping.at("status") == "unsealed" &&
                stream.at("reason_code") == "frame_identity_camera_binding_mismatch" &&
                !stream.contains("conversion"),
            "a mismatched frame-identity camera binding must fail closed");
    require(mapping.contains("frame_identity_contract_ref") &&
                mapping.contains("frame_identity_contract_sha256"),
            "a supported finalized identity remains digest-bound even when a stream mismatches");

    std::filesystem::remove_all(folder);
}

void test_manifest_rejects_corrupt_finalized_acquisition_mapping()
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("orange_session_acquisition_mapping_corrupt_" +
         std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    write_metadata_csv(folder / "Cam2010096_meta.csv", {1, 2});

    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "test";
    options.session_id = "acquisition_mapping_corrupt";
    options.recording_folder = folder.string();
    options.status = "completed";
    options.cameras.push_back(make_camera_artifact("2010096", 2));
    const std::filesystem::path manifest_path = folder / "recording_session.json";
    std::string error;
    require(
        orange::session::write_recording_session_manifest(
            manifest_path.string(),
            orange::session::build_single_clip_recording_session_manifest(options),
            &error),
        "initial sealed mapping write should succeed: " + error);
    const nlohmann::json sealed = read_json(manifest_path);

    nlohmann::json corrupt = sealed;
    corrupt["acquisition_index_mapping_sha256"] = "sha256:" + std::string(64, '0');
    error.clear();
    require(
        !orange::session::write_recording_session_manifest(
            manifest_path.string(), corrupt, &error),
        "a finalized mapping with a mismatched digest must be rejected");
    require(error.find("invalid semantic-record digest") != std::string::npos &&
                read_json(manifest_path) == sealed,
            "a corrupt finalized mapping must not rewrite the existing manifest");

    corrupt = sealed;
    corrupt.erase("acquisition_index_mapping_sha256");
    error.clear();
    require(
        !orange::session::write_recording_session_manifest(
            manifest_path.string(), corrupt, &error),
        "a finalized mapping without its sibling digest must be rejected");
    require(read_json(manifest_path) == sealed,
            "a missing finalized mapping digest must not rewrite the existing manifest");

    std::filesystem::remove_all(folder);
}

void test_manifest_rejects_duplicate_camera_serial_mapping()
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("orange_session_acquisition_mapping_duplicate_camera_" +
         std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    write_metadata_csv(folder / "Cam2010096_meta.csv", {1, 2});

    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "test";
    options.session_id = "acquisition_mapping_duplicate_camera";
    options.recording_folder = folder.string();
    options.status = "completed";
    options.cameras.push_back(make_camera_artifact("2010096", 2));
    options.cameras.push_back(make_camera_artifact("2010096", 2));
    const std::filesystem::path manifest_path = folder / "recording_session.json";
    std::string error;
    require(
        orange::session::write_recording_session_manifest(
            manifest_path.string(),
            orange::session::build_single_clip_recording_session_manifest(options),
            &error),
        "duplicate camera provenance should be retained as unsealed mapping: " + error);

    const nlohmann::json written = read_json(manifest_path);
    const nlohmann::json& mapping = written.at("acquisition_index_mapping");
    require(mapping.at("status") == "unsealed" &&
                mapping.at("reason_code") == "duplicate_camera_serial" &&
                !mapping.contains("acquisition_index_mapping_sha256") &&
                !written.contains("acquisition_index_mapping_sha256") &&
                !mapping.at("camera_streams").at("2010096").contains("conversion"),
            "duplicate camera entries must not silently collapse into a dense mapping");

    std::filesystem::remove_all(folder);
}

void test_manifest_omits_identity_digest_when_identity_is_unfinalized()
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("orange_session_acquisition_mapping_identity_pending_" +
         std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    {
        std::ofstream output(folder / "Cam2010096_meta.csv", std::ios::binary);
    }

    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "test";
    options.session_id = "acquisition_mapping_identity_pending";
    options.recording_folder = folder.string();
    options.status = "recording";
    options.cameras.push_back(make_camera_artifact("2010096", 1));
    const std::filesystem::path manifest_path = folder / "recording_session.json";
    std::string error;
    require(
        orange::session::write_recording_session_manifest(
            manifest_path.string(),
            orange::session::build_single_clip_recording_session_manifest(options),
            &error),
        "pending identity manifest write should retain provenance: " + error);

    const nlohmann::json written = read_json(manifest_path);
    const nlohmann::json& mapping = written.at("acquisition_index_mapping");
    require(mapping.at("status") == "unsealed" &&
                mapping.at("reason_code") == "recording_not_completed" &&
                !mapping.contains("frame_identity_contract_ref") &&
                !mapping.contains("frame_identity_contract_sha256"),
            "an unfinalized identity must not be represented by a placeholder digest");
    const nlohmann::json& stream = mapping.at("camera_streams").at("2010096");
    require(stream.at("source_metadata_artifact").at("sha256") ==
                "sha256:" + orange::gui::spatial_layout::checksum::sha256_hex(""),
            "a readable zero-byte metadata artifact must retain its exact byte digest");
    require(!stream.at("source_metadata_artifact").contains("available"),
            "closed source metadata artifacts must not gain undeclared availability fields");

    std::filesystem::remove_all(folder);
}

void test_manifest_binds_shaman_v2_recording_identity_to_session_id()
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() /
        ("orange_session_shaman_v2_identity_" +
         std::to_string(static_cast<long long>(::getpid())));
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);

    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "test";
    options.session_id = "stable-parent-recording";
    options.recording_folder = folder.string();
    options.status = "recording";
    const std::filesystem::path manifest_path = folder / "recording_session.json";
    const nlohmann::json camera_identity = {
        {"camera_bindings", nlohmann::json::array({{
            {"acquisition_camera_id", "CAM-42"},
            {"camera_serial", "CAM-42"},
            {"shaman_numeric_camera_id", 0},
        }})},
        {"canonicalization", "canonical_json_utf8_sort_keys_compact_v1"},
        {"recording_id", options.session_id},
        {"schema_id", "orange.shaman_v2.camera_identity"},
        {"schema_version", 1},
    };
    {
        std::ofstream snapshot(folder / "recording_snapshot_start.json");
        snapshot << nlohmann::json{
            {"recording_id", options.session_id},
            {"shaman_v2_camera_identity", camera_identity},
            {"shaman_v2_camera_identity_sha256",
             canonical_semantic_sha256(camera_identity)},
        }.dump(2) << '\n';
    }
    std::string error;
    require(
        orange::session::write_recording_session_manifest(
            manifest_path.string(),
            orange::session::build_single_clip_recording_session_manifest(options),
            &error),
        "Shaman-v2 recording identity manifest write should succeed: " + error);

    const nlohmann::json written = read_json(manifest_path);
    const nlohmann::json& identity =
        written.at("shaman_v2_recording_identity");
    require(identity ==
                orange::shaman_v2_recording_identity::binding_record(
                    options.session_id),
            "manifest recording identity must be the closed session_id binding");
    require(written.at("shaman_v2_recording_identity_sha256") ==
                canonical_semantic_sha256(identity),
            "manifest recording identity must carry its semantic digest");
    require(written.at("shaman_v2_camera_identity") == camera_identity &&
                written.at("shaman_v2_camera_identity_sha256") ==
                    canonical_semantic_sha256(camera_identity),
            "manifest must project the immutable acquisition/serial/numeric camera binding");

    nlohmann::json mismatched = written;
    mismatched["session_id"] = "different-recording";
    error.clear();
    require(!orange::session::write_recording_session_manifest(
                manifest_path.string(), mismatched, &error),
            "an existing recording token must not survive a session_id change");
    require(error.find("does not match session_id") != std::string::npos,
            "session/token mismatch should report a stable diagnostic");

    std::filesystem::remove_all(folder);
}

void test_native_metadata_seals_without_changing_v1_contract()
{
    const auto folder = std::filesystem::temp_directory_path() /
        ("orange_native_alias_" + std::to_string(::getpid()));
    std::filesystem::create_directories(folder);
    {
        std::ofstream csv(folder / "Cam2010096_meta.csv");
        orange::recording_metadata::write_header(csv);
        orange::recording_metadata::write_row(csv, 1, 1787695084226944090ULL, 1787695047236290646ULL);
        orange::recording_metadata::write_row(csv, 2, 1787695084236944095ULL, 1787695047246090354ULL);
    }
    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.session_id = "native_alias";
    options.recording_folder = folder.string();
    options.status = "completed";
    options.cameras.push_back(make_camera_artifact("2010096", 2));
    const auto path = folder / "recording_session.json";
    std::string error;
    require(orange::session::write_recording_session_manifest(path.string(),
        orange::session::build_single_clip_recording_session_manifest(options), &error), error);
    auto manifest = read_json(path);
    require(manifest["acquisition_index_mapping"]["schema_version"] == 1 &&
            manifest["acquisition_index_mapping"]["status"] == "finalized",
            "native writer bytes must seal through unchanged mapping v1");
    orange::session::AcquisitionIndexAuthority authority;
    require(orange::session::resolve_acquisition_index_authority(
        manifest, path, "2010096", &authority, &error), error);
    std::int64_t index = -1;
    require(authority.recording_frame_id_to_source_acquisition_index(2, &index, &error) && index == 1,
            "native source conversion must agree with external whole convention");
    std::filesystem::remove_all(folder);
}

void test_clock_classification_requires_closed_successful_readbacks()
{
    const auto folder = std::filesystem::temp_directory_path() /
        ("orange_clock_readback_closure_" + std::to_string(::getpid()));
    std::filesystem::create_directories(folder);
    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.session_id = "clock_readback_closure";
    options.recording_folder = folder.string();
    options.status = "completed";
    options.cameras.push_back(make_camera_artifact("2010096", 2));
    const auto path = folder / "recording_session.json";
    for (int scenario = 0; scenario < 4; ++scenario) {
        auto evidence = make_locked_camera_ptp_evidence(2);
        orange::PtpReadbackEvidence samples;
        samples.recorded_frame(1);
        samples.observe("TwoStep", "Slave", 90919, "first", 100);
        samples.recorded_frame(2);
        samples.observe("TwoStep", scenario == 2 ? std::nullopt : std::optional<std::string>("Slave"),
                        90920, "second", 200);
        evidence["ptp_readback_coverage"] = samples.coverage();
        if (scenario == 1) evidence["finalized"] = false;
        if (scenario == 3) evidence["ptp_readback_coverage"]["omitted_observations"] = 1;
        {
            std::ofstream summary(folder / "ptp_sync_summary.json");
            summary << nlohmann::json{{"sync", {{"camera_sync_enabled", true}, {"mode", "ptp_local"}}},
                {"cameras", {{"2010096", evidence}}}}.dump();
        }
        std::string error;
        require(orange::session::write_recording_session_manifest(path.string(),
            orange::session::build_single_clip_recording_session_manifest(options), &error), error);
        const auto contract = read_json(path)["timestamp_clock_contract"];
        require(contract["clocks"]["camera_2010096"]["classification"] ==
                    (scenario == 0 ? "ieee1588_tai" : "device_defined"),
                "unfinished/failed/omitted readbacks cannot promote the clock classification");
        require(contract["clocks"]["host_realtime"]["sample_event"] ==
                    "after_EVT_CameraGetFrame_and_optional_inline_PTP_check_before_fanout",
                "host sampling description must match inline and deferred latch modes");
    }
    std::filesystem::remove_all(folder);
}

void test_native_rolling_projection_opt_in_seals_existing_v1_authority()
{
    const auto folder = std::filesystem::temp_directory_path() /
        ("orange_native_rolling_projection_" + std::to_string(::getpid()));
    std::filesystem::create_directories(folder);
    orange::session::RollingRecordingSessionManifestOptions options;
    options.session_id = "native_rolling_projection";
    options.recording_folder = folder.string();
    options.status = "completed";
    options.recording_drain_completed = true;
    options.camera_serials = {"2010096"};
    for (int i = 0; i < 2; ++i) {
        orange::session::RollingClipManifestOptions clip;
        clip.session_id = options.session_id;
        clip.clip_index = i;
        clip.clip_id = "clip_" + std::to_string(i);
        clip.directory = "clips/" + clip.clip_id;
        clip.recording_folder = folder.string();
        clip.status = "completed";
        clip.drain_completed = true;
        clip.final_clip = i == 1;
        const int first = i == 0 ? 1 : 3, last = i == 0 ? 2 : 3;
        auto artifact = make_camera_artifact("2010096", last - first + 1);
        artifact.first_recording_frame_id = first;
        artifact.last_recording_frame_id = last;
        artifact.metadata_path = clip.directory + "/Cam2010096_meta.csv";
        artifact.video_path = clip.directory + "/Cam2010096.mp4";
        std::filesystem::create_directories(folder / clip.directory);
        {
            std::ofstream csv(folder / artifact.metadata_path);
            orange::recording_metadata::write_header(csv);
            for (int frame = first; frame <= last; ++frame)
                orange::recording_metadata::write_row(csv, frame, 1000 + frame, 2000 + frame);
            std::ofstream(folder / artifact.video_path) << "declared-parity fixture only";
        }
        clip.cameras.push_back(artifact);
        options.clips.push_back(clip);
    }
    struct RestoreEnv {
        std::optional<std::string> prior;
        RestoreEnv() {
            if (const char* value = std::getenv("ORANGE_ROLLING_ACQUISITION_PROJECTION_V1")) prior = value;
        }
        ~RestoreEnv() {
            if (prior) ::setenv("ORANGE_ROLLING_ACQUISITION_PROJECTION_V1", prior->c_str(), 1);
            else ::unsetenv("ORANGE_ROLLING_ACQUISITION_PROJECTION_V1");
        }
    } restore;
    const auto path = folder / "recording_session.json";
    const auto original = orange::session::build_rolling_clip_recording_session_manifest(options);
    std::string error;
    ::unsetenv("ORANGE_ROLLING_ACQUISITION_PROJECTION_V1");
    require(orange::session::write_recording_session_manifest(path.string(), original, &error), error);
    require(read_json(path)["acquisition_index_mapping"]["status"] == "unsealed",
            "default rolling mode must not silently enable the projection profile");
    ::setenv("ORANGE_ROLLING_ACQUISITION_PROJECTION_V1", "1", 1);
    require(orange::session::write_recording_session_manifest(path.string(), original, &error), error);
    auto manifest = read_json(path);
    require(manifest["acquisition_index_mapping"]["status"] == "finalized",
            "opt-in native rolling must seal with unchanged v1 mapping keys");
    orange::session::AcquisitionIndexAuthority authority;
    require(orange::session::resolve_acquisition_index_authority(manifest, path,
        "2010096", &authority, &error), error);
    std::int64_t index = -1;
    require(authority.recording_frame_id_to_source_acquisition_index(3, &index, &error) && index == 2,
            "partial last clip must map into the parent acquisition domain");
    const auto projection = manifest["rolling_metadata_projection"];
    require(orange::session::write_recording_session_manifest(path.string(), manifest, &error), error);
    require(read_json(path)["rolling_metadata_projection"] == projection,
            "sealed source generation must not be reprojected on later manifest writes");
    // A failed new projection must not silently seal from an older, still
    // readable parent metadata artifact. No source evidence is removed.
    auto failed_retry = original;
    failed_retry["camera_artifacts"] = manifest["camera_artifacts"];
    failed_retry["clips"][1]["drain_completed"] = false;
    require(orange::session::write_recording_session_manifest(path.string(), failed_retry, &error), error);
    const auto rejected = read_json(path);
    require(rejected["rolling_metadata_projection"]["status"] == "unsealed" &&
            rejected["acquisition_index_mapping"]["status"] == "unsealed" &&
            !rejected.contains("acquisition_index_mapping_sha256"),
            "failed projection must not seal from a pre-existing aggregate CSV");
    require(rejected["camera_artifacts"] == manifest["camera_artifacts"],
            "failed projection must preserve original source evidence");
    std::filesystem::remove_all(folder);
}

void test_required_registered_context_prevents_parent_completion()
{
    std::string temp = (std::filesystem::temp_directory_path() / "orange_context_parent_XXXXXX").string();
    require(mkdtemp(temp.data()) != nullptr, "context parent fixture failed");
    const std::filesystem::path folder(temp);
    struct Cleanup { std::filesystem::path path; ~Cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); } } cleanup{folder};
    // A required but missing/invalid context must survive a mutable refresh and
    // fail through the real common manifest writer, not only the library seam.
    const nlohmann::json camera_identity = {
        {"schema_id", "orange.shaman_v2.camera_identity"}, {"schema_version", 1},
        {"recording_id", folder.filename().string()},
        {"canonicalization", "canonical_json_utf8_sort_keys_compact_v1"},
        {"camera_bindings", nlohmann::json::array({{{"acquisition_camera_id", "2010096"},
            {"camera_serial", "2010096"}, {"shaman_numeric_camera_id", 0}}})}};
    { std::ofstream out(folder / "recording_snapshot_start.json");
      out << nlohmann::json{{"shaman_v2_camera_identity", camera_identity},
          {"shaman_v2_camera_identity_sha256", canonical_semantic_sha256(camera_identity)},
          {"session", {{"registered_scene_context", {{"required", true}, {"schema_version", 1}}}}}}.dump(); }
    { std::ofstream out(folder / "recording_snapshot.json"); out << "{}"; }
    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "test"; options.session_id = folder.filename().string();
    options.recording_folder = folder.string(); options.status = "completed";
    options.cameras.push_back(make_camera_artifact("2010096", 1));
    const auto manifest = orange::session::build_single_clip_recording_session_manifest(options);
    std::string error;
    const auto path = folder / "recording_session.json";
    require(orange::session::write_recording_session_manifest(path.string(), manifest, &error), error);
    const auto finalized = read_json(path);
    require(finalized.at("status") == "failed" && finalized.at("registered_scene_context").at("status") == "failed",
            "required context failure did not propagate through common parent writer");
}

void test_recording_contexts_flow_through_parent_writers_and_refresh()
{
    // Parent recording context (Citrus transfer-v2): frozen in the sealed start
    // snapshot, copied by the common writer into single-clip and rolling
    // manifests, identical across a mutable refresh, refused when a refresh
    // carries a differing block or the camera membership differs.
    std::string temp = (std::filesystem::temp_directory_path() / "orange_recording_contexts_XXXXXX").string();
    require(mkdtemp(temp.data()) != nullptr, "recording contexts fixture failed");
    const std::filesystem::path folder(temp);
    struct Cleanup { std::filesystem::path path; ~Cleanup() { std::error_code ec; std::filesystem::remove_all(path, ec); } } cleanup{folder};
    const nlohmann::json context = {
        {"schema_id", "citrus.parent_recording_context"}, {"schema_version", 1},
        {"recording_type", "behavior"}, {"recording_subtype", "dish_freeswim"},
        {"behavior_mode", "free"}, {"recording_intent", "recording_only"}, {"data_origin", "acquired"}};
    const nlohmann::json frozen = {{"2010095", context}, {"2010096", context}};
    // The common writer also requires the sealed Shaman-v2 camera identity.
    const nlohmann::json camera_identity = {
        {"schema_id", "orange.shaman_v2.camera_identity"}, {"schema_version", 1},
        {"recording_id", folder.filename().string()},
        {"canonicalization", "canonical_json_utf8_sort_keys_compact_v1"},
        {"camera_bindings", nlohmann::json::array({
            {{"acquisition_camera_id", "2010095"}, {"camera_serial", "2010095"}, {"shaman_numeric_camera_id", 0}},
            {{"acquisition_camera_id", "2010096"}, {"camera_serial", "2010096"}, {"shaman_numeric_camera_id", 1}}})}};
    { std::ofstream out(folder / "recording_snapshot_start.json");
      out << nlohmann::json{{"shaman_v2_camera_identity", camera_identity},
          {"shaman_v2_camera_identity_sha256", canonical_semantic_sha256(camera_identity)},
          {"session", {{"recording_contexts", frozen}}}}.dump(); }
    { std::ofstream out(folder / "recording_snapshot.json"); out << "{}"; }

    orange::session::SingleClipRecordingSessionManifestOptions options;
    options.producer = "test"; options.session_id = folder.filename().string();
    options.recording_folder = folder.string(); options.status = "completed";
    options.cameras.push_back(make_camera_artifact("2010095", 1));
    options.cameras.push_back(make_camera_artifact("2010096", 1));
    const auto manifest = orange::session::build_single_clip_recording_session_manifest(options);
    std::string error;
    const auto path = folder / "recording_session.json";
    require(orange::session::write_recording_session_manifest(path.string(), manifest, &error), error);
    auto written = read_json(path);
    require(written.at("recording_contexts") == frozen, "single-clip manifest must carry the frozen recording_contexts");

    // Post-hoc refresh: re-writing the read-back manifest keeps the block identical.
    require(orange::session::write_recording_session_manifest(path.string(), written, &error), error);
    require(read_json(path).at("recording_contexts") == frozen, "refresh changed recording_contexts");

    // A refresh that carries a differing block is refused by the common writer.
    nlohmann::json tampered = written;
    tampered["recording_contexts"]["2010095"]["recording_intent"] = "stimulus_experiment";
    require(!orange::session::write_recording_session_manifest(path.string(), tampered, &error),
            "differing recording_contexts must be refused by the common writer");
    require(error.find("recording contexts gate") != std::string::npos, "refusal must name the gate: " + error);

    // Rolling parent through the same funnel.
    orange::session::RollingRecordingSessionManifestOptions rolling;
    rolling.producer = "test"; rolling.session_id = folder.filename().string();
    rolling.recording_folder = folder.string(); rolling.status = "completed";
    rolling.camera_serials.push_back("2010095");
    rolling.camera_serials.push_back("2010096");
    orange::session::RollingClipManifestOptions clip;
    clip.producer = "test"; clip.session_id = rolling.session_id; clip.clip_index = 0; clip.clip_id = "clip_000000";
    clip.recording_folder = folder.string(); clip.directory = "clips/clip_000000"; clip.status = "completed";
    clip.first_recording_frame_id = 1; clip.last_recording_frame_id = 1;
    clip.cameras.push_back(make_camera_artifact("2010095", 1));
    clip.cameras.push_back(make_camera_artifact("2010096", 1));
    rolling.clips.push_back(clip);
    const auto rolling_manifest = orange::session::build_rolling_clip_recording_session_manifest(rolling);
    const auto rolling_path = folder / "rolling_recording_session.json";
    require(orange::session::write_recording_session_manifest(rolling_path.string(), rolling_manifest, &error), error);
    require(read_json(rolling_path).at("recording_contexts") == frozen, "rolling manifest must carry the frozen recording_contexts");

    // Camera membership must equal the frozen set.
    orange::session::SingleClipRecordingSessionManifestOptions fewer = options;
    fewer.cameras.clear(); fewer.cameras.push_back(make_camera_artifact("2010095", 1));
    require(!orange::session::write_recording_session_manifest((folder / "fewer.json").string(),
            orange::session::build_single_clip_recording_session_manifest(fewer), &error),
            "camera membership mismatch must be refused");
    require(error.find("membership") != std::string::npos, "membership refusal reason missing: " + error);
}

}  // namespace

int main()
{
    // Never ask the rig's ptp4l from a test; tests that want a reply install a fake pmc.
    ::setenv("ORANGE_PTP_PMC_PATH", "/bin/false", 1);
    struct TestCase {
        const char* name;
        void (*fn)();
    };

    const TestCase tests[] = {
        {"recording_manifest_publication_reports_written_manifest", test_recording_manifest_publication_reports_written_manifest},
        {"required_registered_context_prevents_parent_completion", test_required_registered_context_prevents_parent_completion},
        {"recording_contexts_flow_through_parent_writers_and_refresh", test_recording_contexts_flow_through_parent_writers_and_refresh},
        {"native_rolling_projection_opt_in_seals_existing_v1_authority", test_native_rolling_projection_opt_in_seals_existing_v1_authority},
        {"native_metadata_seals_without_changing_v1_contract", test_native_metadata_seals_without_changing_v1_contract},
        {"clock_classification_requires_closed_successful_readbacks", test_clock_classification_requires_closed_successful_readbacks},
        {"single_clip_manifest_preserves_full_and_crop_outputs",
         test_single_clip_manifest_preserves_full_and_crop_outputs},
        {"rolling_manifest_emits_session_aggregate_and_clip_crop_outputs",
         test_rolling_manifest_emits_session_aggregate_and_clip_crop_outputs},
        {"external_crop_rolling_outputs_declare_one_crop_clip_per_full_frame_clip",
         test_external_crop_rolling_outputs_declare_one_crop_clip_per_full_frame_clip},
        {"camera_preferred_recording_sink_resolution",
         test_camera_preferred_recording_sink_resolution},
        {"crop_contract_emits_fixed_region_streams",
         test_crop_contract_emits_fixed_region_streams},
        {"manifest_references_recording_geometry_contract",
         test_manifest_references_recording_geometry_contract},
        {"manifest_freezes_inferred_ptp_tai_clock_contract",
         test_manifest_freezes_inferred_ptp_tai_clock_contract},
        {"manifest_keeps_camera_epoch_unspecified_without_ptp_evidence",
         test_manifest_keeps_camera_epoch_unspecified_without_ptp_evidence},
        {"manifest_preserves_untraceable_ptp_timescale_evidence",
         test_manifest_preserves_untraceable_ptp_timescale_evidence},
        {"ptp_summary_captures_host_evidence_live_at_start",
         test_ptp_summary_captures_host_evidence_live_at_start},
        {"ptp_summary_records_host_clock_configuration",
         test_ptp_summary_records_host_clock_configuration},
        {"manifest_freezes_external_returned_identity_proof",
         test_manifest_freezes_external_returned_identity_proof},
        {"manifest_seals_dense_acquisition_index_mapping_and_exact_metadata_checksum",
         test_manifest_seals_dense_acquisition_index_mapping_and_exact_metadata_checksum},
        {"manifest_leaves_gapped_acquisition_index_mapping_unsealed",
         test_manifest_leaves_gapped_acquisition_index_mapping_unsealed},
        {"manifest_rejects_malformed_acquisition_metadata_ids",
         test_manifest_rejects_malformed_acquisition_metadata_ids},
        {"manifest_requires_recording_frame_id_column",
         test_manifest_requires_recording_frame_id_column},
        {"manifest_rejects_frame_identity_camera_binding_mismatch",
         test_manifest_rejects_frame_identity_camera_binding_mismatch},
        {"manifest_rejects_corrupt_finalized_acquisition_mapping",
         test_manifest_rejects_corrupt_finalized_acquisition_mapping},
        {"manifest_rejects_duplicate_camera_serial_mapping",
         test_manifest_rejects_duplicate_camera_serial_mapping},
        {"manifest_omits_identity_digest_when_identity_is_unfinalized",
         test_manifest_omits_identity_digest_when_identity_is_unfinalized},
        {"manifest_binds_shaman_v2_recording_identity_to_session_id",
         test_manifest_binds_shaman_v2_recording_identity_to_session_id},
    };

    for (const TestCase& test : tests) {
        try {
            test.fn();
            std::cout << "[PASS] " << test.name << '\n';
        } catch (const std::exception& ex) {
            std::cerr << "[FAIL] " << test.name << ": " << ex.what() << '\n';
            return 1;
        }
    }
    return 0;
}
