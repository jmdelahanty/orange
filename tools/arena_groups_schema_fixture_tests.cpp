// Arena-group DRAFT fixtures against the generated strict readers: arena_group_v1,
// arena_assignment_v1 (record_* files), dish_top_rim_observation_v5, recording_geometry_contract_v4,
// recording_start_declaration_v3, yolo_event_v6, stream_manifest_v1, pose_event_v4, crop_ledger_v2,
// camera_delivery_v1, recording_subject_confirmation_v3, recording_subject_reference_v4 and
// dish_rim_gate_evaluation_v2 and dish_top_rim_observation_v6 under tools/fixtures.
// Everything under valid/ must parse and round-trip (parse -> to_json gives back the same JSON
// value); everything under invalid/ must be refused.
// tools/arena_groups_schema_fixture_tests.py runs the same files through jsonschema.
//
//   arena_groups_schema_fixture_tests <tools/fixtures dir>
#include "orange_outputs/orange_arena_assignment_v1.h"
#include "orange_outputs/orange_arena_group_v1.h"
#include "orange_outputs/orange_calibration_dish_rim_gate_evaluation_v2.h"
#include "orange_outputs/orange_camera_delivery_v1.h"
#include "orange_outputs/orange_crop_ledger_v2.h"
#include "orange_outputs/orange_pose_event_v4.h"
#include "orange_outputs/orange_recording_subject_confirmation_v3.h"
#include "orange_outputs/orange_recording_subject_reference_v4.h"
#include "orange_outputs/orange_calibration_dish_top_rim_observation_v5.h"
#include "orange_outputs/orange_calibration_dish_top_rim_observation_v6.h"
#include "orange_outputs/orange_recording_geometry_contract_v4.h"
#include "orange_outputs/orange_recording_start_declaration_v3.h"
#include "orange_outputs/orange_stream_manifest_v1.h"
#include "orange_outputs/orange_yolo_event_v6.h"
#include "orange_outputs/orange_recording_geometry_assets_v3.h"
#include "orange_outputs/orange_analytics_target_filter_recording_arm_v2.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace group = orange::outputs::gen::arena_group_v1;
namespace assignment = orange::outputs::gen::arena_assignment_v1;
namespace rim = orange::outputs::gen::dish_top_rim_observation_v5;
namespace geometry = orange::outputs::gen::recording_geometry_contract_v4;
namespace declaration = orange::outputs::gen::recording_start_declaration_v3;
namespace yolo = orange::outputs::gen::yolo_event_v6;
namespace manifest = orange::outputs::gen::stream_manifest_v1;
namespace pose = orange::outputs::gen::pose_event_v4;
namespace ledger = orange::outputs::gen::crop_ledger_v2;
namespace delivery = orange::outputs::gen::camera_delivery_v1;
namespace confirmation = orange::outputs::gen::recording_subject_confirmation_v3;
namespace reference = orange::outputs::gen::recording_subject_reference_v4;
namespace gate = orange::outputs::gen::dish_rim_gate_evaluation_v2;
namespace rim6 = orange::outputs::gen::dish_top_rim_observation_v6;
namespace assets = orange::outputs::gen::recording_geometry_assets_v3;
namespace tfarm = orange::outputs::gen::target_filter_recording_arm_v2;
namespace fs = std::filesystem;

#define ORANGE_FIXTURE_SET(ns, type, folder, prefix, min_valid, min_invalid, ...)                          \
    run_set<ns::type>(                                                                                    \
        root / folder, prefix, min_valid, min_invalid,                                                    \
        [](const nlohmann::json& j, ns::type* v, std::string* e) { return ns::parse(j, v, e); },         \
        [](const ns::type& v) { return ns::to_json(v); }, ##__VA_ARGS__)

namespace {
int failures = 0;

void check(bool ok, const std::string& what)
{
    std::cout << (ok ? "[PASS] " : "[FAIL] ") << what << "\n";
    failures += ok ? 0 : 1;
}

std::vector<fs::path> json_files(const fs::path& dir)
{
    std::vector<fs::path> paths;
    if (fs::is_directory(dir)) {
        for (const auto& entry : fs::directory_iterator(dir)) {
            if (entry.path().extension() == ".json") paths.push_back(entry.path());
        }
    }
    std::sort(paths.begin(), paths.end());
    return paths;
}

// block: the file is an object keyed by camera serial whose every value is one document; valid when
// every value parses and round-trips, invalid when at least one value is refused.
template <typename T, typename Parse, typename Write>
void run_set(const fs::path& dir, const std::string& prefix, std::size_t min_valid, std::size_t min_invalid,
             Parse parse, Write write, bool block = false)
{
    for (const bool valid : {true, false}) {
        const fs::path sub = dir / (valid ? "valid" : "invalid");
        std::size_t count = 0;
        for (const fs::path& path : json_files(sub)) {
            if (path.filename().string().rfind(prefix, 0) != 0) continue;
            ++count;
            std::ifstream in(path);
            const nlohmann::json doc = nlohmann::json::parse(in);
            std::vector<nlohmann::json> docs;
            if (block) {
                for (const auto& item : doc.items()) docs.push_back(item.value());
            } else {
                docs.push_back(doc);
            }
            bool parsed = true;
            bool round_trips = true;
            std::string error;
            for (const nlohmann::json& one : docs) {
                T value;
                if (!parse(one, &value, &error)) {
                    parsed = false;
                    break;
                }
                round_trips = round_trips && write(value) == one;
            }
            const std::string name = sub.filename().string() + "/" + path.filename().string();
            if (valid) {
                check(parsed, name + (parsed ? "" : ": " + error));
                if (parsed) check(round_trips, name + " round-trips");
            } else {
                check(!parsed, name + (parsed ? ": parsed but must be refused" : " refused: " + error));
            }
        }
        check(count >= (valid ? min_valid : min_invalid),
              dir.filename().string() + "/" + sub.filename().string() + ": " + std::to_string(count) + " files");
    }
}
}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::cerr << "usage: arena_groups_schema_fixture_tests <tools/fixtures dir>\n";
        return 2;
    }
    const fs::path root = argv[1];
    run_set<group::OrangeArenaGroupV1>(
        root / "arena_group_v1", "", 1, 25,
        [](const nlohmann::json& j, auto* v, std::string* e) { return group::parse(j, v, e); },
        [](const auto& v) { return group::to_json(v); });
    run_set<assignment::OrangeArenaAssignmentV1>(
        root / "arena_assignment_v1", "record_", 5, 11,
        [](const nlohmann::json& j, auto* v, std::string* e) { return assignment::parse(j, v, e); },
        [](const auto& v) { return assignment::to_json(v); });
    ORANGE_FIXTURE_SET(rim, OrangeCalibrationDishTopRimObservationV5, "dish_top_rim_observation_v5", "", 2, 25);
    ORANGE_FIXTURE_SET(geometry, OrangeRecordingGeometryContractV4, "recording_geometry_contract_v4", "", 4, 33);
    ORANGE_FIXTURE_SET(declaration, OrangeRecordingStartDeclarationV3, "recording_start_declaration_v3", "", 8, 20);
    ORANGE_FIXTURE_SET(yolo, OrangeYoloEventV6, "yolo_event_v6", "", 10, 20);
    ORANGE_FIXTURE_SET(manifest, OrangeStreamManifestV1, "stream_manifest_v1", "", 5, 20);
    ORANGE_FIXTURE_SET(pose, OrangePoseEventV4, "pose_event_v4", "", 5, 20);
    ORANGE_FIXTURE_SET(ledger, OrangeCropLedgerV2, "crop_ledger_v2", "", 9, 20);
    ORANGE_FIXTURE_SET(delivery, OrangeCameraDeliveryV1, "camera_delivery_v1", "", 5, 21);
    ORANGE_FIXTURE_SET(confirmation, OrangeRecordingSubjectConfirmationV3, "recording_subject_confirmation_v3", "", 8, 20);
    ORANGE_FIXTURE_SET(reference, OrangeRecordingSubjectReferenceV4, "recording_subject_reference_v4", "", 7, 19, true);
    ORANGE_FIXTURE_SET(gate, OrangeCalibrationDishRimGateEvaluationV2, "dish_rim_gate_evaluation_v2", "", 7, 20);
    ORANGE_FIXTURE_SET(rim6, OrangeCalibrationDishTopRimObservationV6, "dish_top_rim_observation_v6", "", 3, 20);
    ORANGE_FIXTURE_SET(assets, OrangeRecordingGeometryAssetsV3, "recording_geometry_assets_v3", "", 4, 21);
    ORANGE_FIXTURE_SET(tfarm, OrangeAnalyticsTargetFilterRecordingArmV2, "target_filter_recording_arm_v2", "", 5, 20);
    std::cout << (failures == 0 ? "all arena-group fixtures pass\n" : std::to_string(failures) + " failure(s)\n");
    return failures == 0 ? 0 : 1;
}
