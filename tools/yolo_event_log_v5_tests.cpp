// tools/yolo_event_log_v5_tests.cpp
//
// Detector event log v5 (2026-12-01): a recording with the spatial mask or the
// target filter on gets v5 lines, each matching
// docs/schemas/orange_yolo_event_v5.schema.json, and the log validator and
// realtime-products tally read them with no errors:
//  - filter on (header and frame target_filter blocks, target_filter_policy line);
//  - mask on with a REAL policy resolved from a v3 daily registration
//    (tools/fixtures/spatial_mask_v3_contract), filter on and off;
//  - mask and filter off: the log stays v3.
// The real-policy cases are the path that refused the 2026-12-01 audit runs.
#include "event_log_reader.h"
#include "timing/log_writer.h"
#include "yolo_event_log.h"
#include "yolo_event_log_validation.h"
#include "yolo_spatial_mask.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

bool make_folder(std::string path) {
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return !ec;
}

namespace {
namespace tf = orange::target_filter;
void check(bool value, const std::string& message) { if (!value) throw std::runtime_error(message); }

yolo_event_log::YoloResultRecord frame(const std::string& folder, uint64_t id, bool filter, uint64_t generation)
{
    yolo_event_log::YoloResultRecord r;
    r.recording_folder = folder;
    r.recording_frame_id = id;
    r.local_frame_id = id + 100;
    r.camera_frame_id = id + 100;
    r.record_active = true;
    r.camera_timestamp = 1795383821000000000ULL + id * 10000000ULL;
    r.status = "detections";
    r.source_width = 4512; r.source_height = 4512;
    pose::Object o{}; o.rect.x = 2000.0f; o.rect.y = 2000.0f; o.rect.width = 40.0f; o.rect.height = 40.0f; o.prob = 0.8f; o.label = 0;
    r.detections.push_back(o);
    r.spatial_mask.policy_generation = generation;
    r.spatial_mask.raw_detection_count = 1;
    r.spatial_mask.downstream_detection_count = 1;
    if (filter) {
        r.target_filter_enabled = true;
        r.target_filter_config.mode = tf::Mode::kAudit;
        r.target_filter_pixels_per_mm = 53.56462232166547;
        r.target_filter_registration_id = "dailyreg_fixture";
        r.target_filter_output_valid = id != 3;  // frame 3: unavailable
        tf::FrameOutput& out = r.target_filter_output;
        out.state = static_cast<uint32_t>(id == 1 ? tf::State::kAcquiring : (id == 4 ? tf::State::kHeld : tf::State::kFresh));
        out.decision = static_cast<uint32_t>(id == 4 ? tf::Decision::kRejected : tf::Decision::kAccepted);
        out.rejected_this_frame = id == 4 ? 1u : 0u;
        out.distance_px = id == 1 ? -1.0f : 120.0f;
        out.gate_radius_px = id == 1 ? -1.0f : 160.0f;
        out.box_x = 2000.0f; out.box_y = 2000.0f; out.box_w = 40.0f; out.box_h = 40.0f; out.box_conf = 0.8f;
        out.source_stream_frame_id = 102; out.source_recording_frame_id = 2;
        out.source_t_ns = 1795383821020000000LL; out.age_ns = id == 4 ? 20000000 : 0;
    }
    return r;
}

std::vector<nlohmann::json> lines(const std::string& path)
{
    std::ifstream in(path); std::string line; std::vector<nlohmann::json> out;
    while (std::getline(in, line)) out.push_back(nlohmann::json::parse(line));
    return out;
}
}  // namespace

int main()
{
    try {
        std::string root = (std::filesystem::temp_directory_path() / "yolo_v4_XXXXXX").string();
        check(mkdtemp(root.data()) != nullptr, "temporary directory");
        const auto timeout = std::chrono::seconds(2);
        const std::string on = root + "/on", off = root + "/off";
        {
            yolo_event_log::YoloEventLogger logger("2010095", 3, "v4-test");
            for (uint64_t id = 1; id <= 4; ++id) logger.Enqueue(frame(on, id, true, 1));
            logger.Enqueue(frame(on, 5, true, 2));  // generation change -> two policy lines
            for (uint64_t id = 1; id <= 3; ++id) logger.Enqueue(frame(off, id, false, 1));
            check(orange::timing::LogWriter::Instance().FlushAll(timeout), "flush");
            logger.Stop();
        }
        const auto v4 = lines(on + "/Cam2010095_yolo_events.jsonl");
        check(v4.size() == 8, "v4 line count " + std::to_string(v4.size()));
        for (const auto& l : v4) check(l["schema_version"] == 5, "every line is v5");
        check(v4[0]["event_kind"] == "session_header" && v4[0]["target_filter"]["mode"] == "audit" &&
                  v4[0]["target_filter"]["config_hash_hex"] == "1eec23ede6cb958c",
              "header carries the filter");
        check(v4[5]["event_kind"] == "spatial_mask_policy" && v4[6]["event_kind"] == "target_filter_policy" &&
                  v4[6]["target_filter"]["policy_generation"] == 2,
              "policy lines on the generation change");
        check(v4[1]["target_filter"]["state"] == "acquiring" && !v4[1]["target_filter"].contains("published") &&
                  !v4[1]["target_filter"].contains("distance_mm"),
              "acquiring: no position, no distance");
        check(v4[3]["target_filter"]["state"] == "unavailable", "unavailable frame");
        check(v4[4]["target_filter"]["state"] == "held" && v4[4]["target_filter"]["rejected_this_frame"] == true &&
                  v4[4]["target_filter"]["published"]["source_recording_frame_id"] == 2 &&
                  v4[4]["target_filter"]["published"]["age_ns"] == 20000000 &&
                  v4[4]["target_filter"]["distance_mm"] == 2.24,
              "held frame: " + v4[4]["target_filter"].dump());
        const auto stats = yolo_event_log::summarize_yolo_event_log(on, "2010095", [] { yolo_event_log::SyntheticYoloEventConfig c; c.mode = "real"; return c; }());
        check(stats.rows == 5 && stats.header_rows == 3 && stats.parse_errors == 0 && stats.schema_errors == 0,
              "validator on v5: rows " + std::to_string(stats.rows) + " headers " + std::to_string(stats.header_rows) +
                  " schema errors " + std::to_string(stats.schema_errors) + " " + stats.error);
        orange::timing::EventLogTally tally;
        std::ifstream in(on + "/Cam2010095_yolo_events.jsonl"); std::string line;
        while (std::getline(in, line)) event_log_reader::tally_event_line(event_log_reader::EventLogProduct::kDetections, line, &tally);
        check(tally.parse_errors == 0 && tally.row_count == 5 && tally.schema_version == 5, "tally on v5");
        const auto v3 = lines(off + "/Cam2010095_yolo_events.jsonl");
        for (const auto& l : v3) {
            check(l["schema_version"] == 3 && !l.contains("target_filter"), "filter off stays v3");
        }
        // Real mask policy from a v3 daily registration (2026-12-01).
        {
            std::ifstream in(std::string(ORANGE_SPATIAL_MASK_V3_CONTRACT));
            check(in.good(), "missing fixture " + std::string(ORANGE_SPATIAL_MASK_V3_CONTRACT));
            const nlohmann::json contract = nlohmann::json::parse(in);
            const auto resolved = orange::analytics_mask::resolve_policy_from_recording_geometry_contract(
                contract, "2010095", 4512, 4512, orange::analytics_mask::Mode::kGateAndInputMask, 0.0f, 25.0f);
            check(resolved.ok, "real policy resolves: " + resolved.error);
            const auto policy_json = std::make_shared<const nlohmann::json>(
                orange::analytics_mask::policy_to_json(resolved.policy));
            check((*policy_json)["schema_version"] == 2 && (*policy_json)["source"]["artifact_schema_version"] == 3,
                  "active policy is runtime v2 over a v3 observation");
            for (const bool filter : {true, false}) {
                const std::string folder = root + (filter ? "/mask_filter" : "/mask_only");
                {
                    yolo_event_log::YoloEventLogger logger("2010095", 3, "v5-mask-test");
                    for (uint64_t id = 1; id <= 4; ++id) {
                        auto r = frame(folder, id, filter, 1);
                        r.spatial_mask.policy = policy_json;
                        r.spatial_mask.inside_detection_count = 1;
                        logger.Enqueue(std::move(r));
                    }
                    check(orange::timing::LogWriter::Instance().FlushAll(timeout), "flush mask");
                    logger.Stop();
                }
                const auto ls = lines(folder + "/Cam2010095_yolo_events.jsonl");
                check(ls.size() == 5u, "mask log line count (header + 4 frames) " + std::to_string(ls.size()));
                for (const auto& l : ls) check(l["schema_version"] == 5, "mask on -> v5");
                check(ls[0]["spatial_mask"]["schema_version"] == 2 &&
                          ls[0]["spatial_mask"]["source"]["artifact_schema_version"] == 3,
                      "header carries the v2 policy as written");
                check(ls[0].contains("target_filter") == filter && ls.back().contains("target_filter") == filter,
                      "filter blocks exactly when the filter is on");
                const auto st = yolo_event_log::summarize_yolo_event_log(
                    folder, "2010095", [] { yolo_event_log::SyntheticYoloEventConfig c; c.mode = "real"; return c; }());
                check(st.rows == 4 && st.parse_errors == 0 && st.schema_errors == 0,
                      std::string("validator on a real mask policy (filter ") + (filter ? "on" : "off") +
                          "): rows " + std::to_string(st.rows) + " schema errors " +
                          std::to_string(st.schema_errors) + " " + st.error);
                orange::timing::EventLogTally t;
                std::ifstream f(folder + "/Cam2010095_yolo_events.jsonl"); std::string ln;
                while (std::getline(f, ln)) event_log_reader::tally_event_line(event_log_reader::EventLogProduct::kDetections, ln, &t);
                check(t.parse_errors == 0 && t.row_count == 4, "tally on a real mask policy");
            }
        }
        std::filesystem::remove_all(root);
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << std::endl;
        return 1;
    }
    std::cout << "yolo_event_log_v5_tests: all passed" << std::endl;
    return 0;
}
