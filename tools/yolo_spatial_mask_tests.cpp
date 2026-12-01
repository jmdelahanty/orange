#include "citrus_recording_geometry.h"
#include "yolo_spatial_mask.h"
#include "spatial_mask_arm_record.h"
#include "orange_outputs/orange_analytics_spatial_mask_runtime_v1.h"
#include "orange_outputs/orange_analytics_spatial_mask_runtime_v2.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

void require(const bool condition, const std::string& message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

nlohmann::json valid_contract()
{
    return {
        {"schema_id", "orange.recording.geometry_contract"},
        {"schema_version", orange::recording_geometry::kRecordingGeometryContractSchemaVersion},
        {"cameras", {
            {"2010095", {
                {"daily_registration_geometry", {
                    {"schema_id", "orange.recording.daily_registration_camera_geometry"},
                    {"schema_version", 2},
                    {"status", "resolved"},
                    {"mode", "selected_daily_registration"},
                    {"registration_id", "dailyreg_fixture"},
                    {"recording_snapshot_entry", {
                        {"artifact_id", "dishrim_fixture_2010095"},
                        {"artifact_schema_id", "orange.calibration.dish_top_rim_observation"},
                        {"artifact_schema_version", 2},
                        {"camera_serial", "2010095"},
                        {"arena_id", "arena_3"},
                        {"coordinate_space", "camera_native_pixels"},
                        {"available_for_downstream_detection_gating", true},
                        {"gating_semantics",
                         "bounding_box_centroid_inside_valid_detection_region"},
                        {"operator_review", {{"accepted", true}}},
                        {"camera", {
                            {"width", 4512},
                            {"height", 4512},
                        }},
                        {"calibration_ref", {
                            {"fingerprint", "fnv1a64:0123456789abcdef"},
                        }},
                        {"valid_detection_region", {
                            {"coordinate_space", "camera_native_pixels"},
                            {"purpose", "bounding_box_centroid_detection_gating"},
                            {"offset_direction", "outward"},
                            {"geometry", {
                                {"type", "circle"},
                                {"center_px", {{"x", 2200.5}, {"y", 2300.25}}},
                                {"radius_px", 2100.0},
                            }},
                        }},
                        {"source", {
                            {"path", "/fixture/observation.json"},
                            {"intended_recording_relative_path",
                             "recording_geometry_assets/cameras/Cam2010095/daily_registration/rim_observation/observation.json"},
                            {"sha256", "sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"},
                        }},
                    }},
                }},
            }},
        }},
    };
}

void test_modes()
{
    using namespace orange::analytics_mask;
    Mode mode = Mode::kOff;
    require(parse_mode("off", &mode) && mode == Mode::kOff, "off mode parse");
    require(parse_mode("audit", &mode) && mode == Mode::kAudit, "audit mode parse");
    require(parse_mode("gate_only", &mode) && mode == Mode::kGateOnly,
            "gate-only mode parse");
    require(parse_mode("gate_and_input_mask", &mode) &&
                mode == Mode::kGateAndInputMask,
            "masked mode parse");
    require(!parse_mode("masked", &mode), "unknown mode must fail");
}

void test_environment_config()
{
    using namespace orange::analytics_mask;
    ::unsetenv("ORANGE_YOLO_SPATIAL_MASK_MODE");
    ::unsetenv("ORANGE_YOLO_SPATIAL_MASK_INPUT_CONTEXT_OUTSET_PX");
    ::unsetenv("ORANGE_YOLO_SPATIAL_MASK_APPLY_TIMEOUT_MS");
    RuntimeConfigResolveResult defaults =
        resolve_runtime_config_from_environment();
    require(defaults.ok && defaults.config.mode == Mode::kOff,
            "environment default must be off");
    require(!defaults.mode_was_explicit, "default mode must not be explicit");
    require(std::abs(defaults.config.centroid_gate_outset_px - 25.0f) < 1e-5f,
            "default centroid gate outset is 25 px");

    ::setenv("ORANGE_YOLO_SPATIAL_MASK_MODE", "gate-and-input-mask", 1);
    ::setenv("ORANGE_YOLO_SPATIAL_MASK_INPUT_CONTEXT_OUTSET_PX", "32.5", 1);
    ::setenv("ORANGE_YOLO_SPATIAL_MASK_APPLY_TIMEOUT_MS", "900", 1);
    RuntimeConfigResolveResult configured =
        resolve_runtime_config_from_environment();
    require(configured.ok && configured.mode_was_explicit,
            "explicit environment config");
    require(configured.config.mode == Mode::kGateAndInputMask,
            "hyphenated environment mode normalization");
    require(std::abs(configured.config.input_context_outset_px - 32.5f) < 1e-5f,
            "environment context outset");
    require(configured.config.apply_timeout_ms == 900,
            "environment apply timeout");
    ::setenv("ORANGE_YOLO_SPATIAL_MASK_GATE_OUTSET_PX", "12", 1);
    require(std::abs(resolve_runtime_config_from_environment()
                         .config.centroid_gate_outset_px - 12.0f) < 1e-5f,
            "environment centroid gate outset");
    ::setenv("ORANGE_YOLO_SPATIAL_MASK_GATE_OUTSET_PX", "-1", 1);
    require(!resolve_runtime_config_from_environment().ok,
            "negative gate outset must fail");
    ::setenv("ORANGE_YOLO_SPATIAL_MASK_GATE_OUTSET_PX", "501", 1);
    require(!resolve_runtime_config_from_environment().ok,
            "gate outset above 500 px must fail");
    ::unsetenv("ORANGE_YOLO_SPATIAL_MASK_GATE_OUTSET_PX");

    ::setenv("ORANGE_YOLO_SPATIAL_MASK_MODE", "unknown", 1);
    require(!resolve_runtime_config_from_environment().ok,
            "invalid explicit mode must fail");
    ::unsetenv("ORANGE_YOLO_SPATIAL_MASK_MODE");
    ::unsetenv("ORANGE_YOLO_SPATIAL_MASK_INPUT_CONTEXT_OUTSET_PX");
    ::unsetenv("ORANGE_YOLO_SPATIAL_MASK_APPLY_TIMEOUT_MS");
}

void test_resolution_and_outset()
{
    using namespace orange::analytics_mask;
    ResolveResult resolved = resolve_policy_from_recording_geometry_contract(
        valid_contract(), "2010095", 4512, 4512,
        Mode::kGateAndInputMask, 24.5f);
    require(resolved.ok, resolved.error);
    require(resolved.policy.registration_id == "dailyreg_fixture",
            "registration identity");
    require(resolved.policy.artifact_id == "dishrim_fixture_2010095",
            "artifact identity");
    require(!resolved.policy.recording_relative_path.empty(),
            "recording-local source path");
    require(std::abs(resolved.policy.centroid_gate_circle.radius - 2100.0f) < 1e-4f,
            "gate radius");
    require(std::abs(resolved.policy.input_circle.radius - 2124.5f) < 1e-4f,
            "input outset");
    const nlohmann::json serialized = policy_to_json(resolved.policy);
    require(serialized["mode"] == "gate_and_input_mask", "serialized mode");
    require(serialized["input_mask"]["enabled"].get<bool>(),
            "serialized input mask enabled");

    // The centroid gate outset widens the enforced (and recorded) gate
    // circle; the input circle extends from the widened gate.
    ResolveResult widened = resolve_policy_from_recording_geometry_contract(
        valid_contract(), "2010095", 4512, 4512,
        Mode::kGateAndInputMask, 24.5f, 25.0f);
    require(widened.ok, widened.error);
    require(std::abs(widened.policy.centroid_gate_circle.radius - 2125.0f) < 1e-4f,
            "gate radius widened by the gate outset");
    require(std::abs(widened.policy.input_circle.radius - 2149.5f) < 1e-4f,
            "input circle extends from the widened gate");
    require(std::abs(policy_to_json(widened.policy)["centroid_gate"]["geometry"]
                         ["radius"].get<double>() - 2125.0) < 1e-3,
            "recorded gate geometry is the enforced circle");
    const GateDecision wall_fish = evaluate_box_centroid(
        widened.policy.centroid_gate_circle.cx + 2100.0f + 6.0f - 50.0f,
        widened.policy.centroid_gate_circle.cy - 50.0f, 100.0f, 100.0f,
        widened.policy.centroid_gate_circle);
    require(wall_fish.inside, "a wall fish 6 px past the registration circle passes");
    require(!resolve_policy_from_recording_geometry_contract(
                 valid_contract(), "2010095", 4512, 4512,
                 Mode::kGateOnly, 0.0f, -1.0f).ok,
            "negative gate outset must fail");

    // The target filter's scale: absent in the fixture (0), read from the
    // accepted inner rim boundary's dish_top_rim camera_scale when present.
    require(resolved.policy.pixels_per_mm == 0.0, "no camera_scale -> 0");
    nlohmann::json scaled = valid_contract();
    nlohmann::json& entry = scaled["cameras"]["2010095"]["daily_registration_geometry"]["recording_snapshot_entry"];
    entry["accepted_inner_rim_boundary"]["camera_scale"] = {
        {"target_plane", "dish_top_rim"}, {"coordinate_space", "camera_native_pixels"},
        {"pixels_per_mm", 53.56462232166547}};
    ResolveResult with_scale = resolve_policy_from_recording_geometry_contract(
        scaled, "2010095", 4512, 4512, Mode::kGateAndInputMask, 0.0f, 25.0f);
    require(with_scale.ok, with_scale.error);
    require(with_scale.policy.pixels_per_mm == 53.56462232166547, "camera_scale read");
    entry["accepted_inner_rim_boundary"]["camera_scale"]["target_plane"] = "projected_surface";
    require(resolve_policy_from_recording_geometry_contract(
                scaled, "2010095", 4512, 4512, Mode::kGateAndInputMask, 0.0f, 25.0f)
                    .policy.pixels_per_mm == 0.0,
            "a scale on another plane is not used");
}

void test_standalone_physical_registration_precedence()
{
    using namespace orange::analytics_mask;
    nlohmann::json contract = valid_contract();
    nlohmann::json physical = contract["cameras"]["2010095"]
        ["daily_registration_geometry"];
    physical["status"] = "selected_resolved";
    physical["mode"] = "selected_physical_registration";
    physical["artifact_id"] = "dishrim_fixture_2010095";
    physical.erase("registration_id");
    contract["cameras"]["2010095"]["physical_registration"] = physical;
    contract["cameras"]["2010095"].erase("daily_registration_geometry");

    ResolveResult resolved = resolve_policy_from_recording_geometry_contract(
        contract, "2010095", 4512, 4512,
        Mode::kGateAndInputMask, 0.0f);
    require(resolved.ok, resolved.error);
    require(resolved.policy.registration_id == "dishrim_fixture_2010095",
            "standalone physical artifact must provide mask identity");

    contract["cameras"]["2010095"]["daily_registration_geometry"] =
        valid_contract()["cameras"]["2010095"]["daily_registration_geometry"];
    contract["cameras"]["2010095"]["physical_registration"]["status"] =
        "invalid_selected";
    ResolveResult invalid = resolve_policy_from_recording_geometry_contract(
        contract, "2010095", 4512, 4512,
        Mode::kGateOnly, 0.0f);
    require(!invalid.ok,
            "invalid explicit physical selection must not fall back to Citrus");
    require(invalid.error_code == "invalid_selected",
            "invalid explicit selection needs a machine-readable classification");

    // An expired physical selection is no selection: the daily registration
    // is used (2026-11-23, Cam2010093 expired 2026-11-20).
    contract["cameras"]["2010095"]["physical_registration"]["error"] =
        "selection_expired:valid_until=2026-11-20T17:16:02Z";
    ResolveResult expired = resolve_policy_from_recording_geometry_contract(
        contract, "2010095", 4512, 4512, Mode::kGateOnly, 0.0f);
    require(expired.ok, "expired physical selection falls back: " + expired.error);
    require(expired.policy.registration_id == "dailyreg_fixture",
            "expired physical selection uses the daily registration");
    contract["cameras"]["2010095"]["physical_registration"]["error"] =
        "checksum_mismatch";
    require(!resolve_policy_from_recording_geometry_contract(
                 contract, "2010095", 4512, 4512, Mode::kGateOnly, 0.0f).ok,
            "a non-expiry invalid selection still refuses");
    contract["cameras"]["2010095"]["physical_registration"].erase("error");

    contract["cameras"]["2010095"].erase("physical_registration");
    contract["cameras"]["2010095"].erase("daily_registration_geometry");
    ResolveResult missing = resolve_policy_from_recording_geometry_contract(
        contract, "2010095", 4512, 4512, Mode::kGateOnly, 0.0f);
    require(!missing.ok && missing.error_code == "missing_required",
            "an enabled mask without a selection must be classified missing_required");
}

void test_strict_resolution_failures()
{
    using namespace orange::analytics_mask;
    ResolveResult wrong_shape = resolve_policy_from_recording_geometry_contract(
        valid_contract(), "2010095", 4096, 4512, Mode::kGateOnly, 0.0f);
    require(!wrong_shape.ok, "raster mismatch must fail");

    nlohmann::json stale = valid_contract();
    stale["cameras"]["2010095"]["daily_registration_geometry"]["status"] =
        "stale";
    ResolveResult stale_result = resolve_policy_from_recording_geometry_contract(
        stale, "2010095", 4512, 4512, Mode::kGateOnly, 0.0f);
    require(!stale_result.ok, "stale selection must fail");

    nlohmann::json bad_checksum = valid_contract();
    bad_checksum["cameras"]["2010095"]["daily_registration_geometry"]
        ["recording_snapshot_entry"]["source"]["sha256"] = "fnv1a64:bad";
    ResolveResult checksum_result = resolve_policy_from_recording_geometry_contract(
        bad_checksum, "2010095", 4512, 4512, Mode::kGateOnly, 0.0f);
    require(!checksum_result.ok, "non-SHA256 artifact identity must fail");

    ResolveResult off = resolve_policy_from_recording_geometry_contract(
        nlohmann::json(), "2010095", 4512, 4512, Mode::kOff, 0.0f);
    require(off.ok, "off mode must not require geometry");
}

void test_centroid_decisions()
{
    using namespace orange::analytics_mask;
    const Circle gate{100.0f, 100.0f, 50.0f};
    GateDecision center = evaluate_box_centroid(90.0f, 90.0f, 20.0f, 20.0f, gate);
    require(center.inside && std::abs(center.signed_boundary_distance_px - 50.0f) < 1e-5f,
            "center box must be inside");
    GateDecision boundary = evaluate_box_centroid(140.0f, 90.0f, 20.0f, 20.0f, gate);
    require(boundary.inside && std::abs(boundary.signed_boundary_distance_px) < 1e-5f,
            "boundary is inclusive");
    GateDecision outside = evaluate_box_centroid(141.0f, 90.0f, 20.0f, 20.0f, gate);
    require(!outside.inside && outside.signed_boundary_distance_px < 0.0f,
            "outside centroid must be rejected");
}

}  // namespace

// policy_to_json output against the published schema
// (docs/schemas/orange_analytics_spatial_mask_runtime_v1.schema.json, generated parser), in
// every mode and with the keys the embedding documents add; the schema's per-mode rules refuse
// contradictions.
void test_policy_matches_published_schema()
{
    using namespace orange::analytics_mask;
    namespace gen = orange::outputs::gen::spatial_mask_runtime_v1;
    namespace gen2 = orange::outputs::gen::spatial_mask_runtime_v2;
    // Each policy is read with the generated reader of the version it is written in
    // (v1 for mode off, v2 for an active mode, 2026-12-01).
    auto parses = [](const nlohmann::json& j, std::string* error) {
        if (j.value("schema_version", 0) == 2) {
            gen2::OrangeAnalyticsSpatialMaskRuntimeV2 parsed;
            return gen2::parse(j, &parsed, error);
        }
        gen::OrangeAnalyticsSpatialMaskRuntimeV1 parsed;
        return gen::parse(j, &parsed, error);
    };
    std::string error;
    const nlohmann::json off = policy_to_json(Policy{});
    require(parses(off, &error), "mode off policy: " + error);
    nlohmann::json event_log = off;
    event_log["policy_generation"] = 1;
    require(parses(event_log, &error), "event-log embedding: " + error);
    nlohmann::json contract = off;
    contract["status"] = "armed";
    contract["policy_generation"] = 3;
    require(parses(contract, &error), "geometry-contract embedding: " + error);

    for (const Mode mode : {Mode::kAudit, Mode::kGateOnly, Mode::kGateAndInputMask}) {
        ResolveResult resolved = resolve_policy_from_recording_geometry_contract(
            valid_contract(), "2010095", 4512, 4512, mode, 24.5f);
        require(resolved.ok, resolved.error);
        const nlohmann::json active = policy_to_json(resolved.policy);
        require(active["schema_version"] == 2, std::string(mode_to_string(mode)) + " policy is v2");
        require(parses(active, &error), std::string(mode_to_string(mode)) + " policy: " + error);
        gen2::OrangeAnalyticsSpatialMaskRuntimeV2 parsed;
        require(gen2::parse(active, &parsed, &error) && gen2::to_json(parsed) == active,
                std::string(mode_to_string(mode)) + " policy round-trips");
    }

    auto refused = [&](nlohmann::json j, const std::string& what, const std::string& expect) {
        std::string why;
        require(!parses(j, &why) && why.find(expect) != std::string::npos,
                "refuses " + what + " (" + why + ")");
    };
    ResolveResult gate = resolve_policy_from_recording_geometry_contract(
        valid_contract(), "2010095", 4512, 4512, Mode::kGateOnly, 24.5f);
    require(gate.ok, gate.error);
    const nlohmann::json gate_only = policy_to_json(gate.policy);
    { auto j = gate_only; j["source"]["sha256"] = std::string(64, 'a');
      refused(j, "an active policy with a bare-hex source digest", "/source/sha256: must match"); }
    { auto j = gate_only; j["input_mask"]["enabled"] = true;
      refused(j, "gate_only with the input mask on", "/input_mask/enabled: must be false"); }
    { auto j = gate_only; j["registration_id"] = "";
      refused(j, "an active policy without a registration", "/registration_id: must be at least 1"); }
    { auto j = off; j["centroid_gate"]["evaluated"] = true;
      refused(j, "mode off that evaluates the gate", "/centroid_gate/evaluated: must be false"); }
    { auto j = off; j["status"] = "pending";
      refused(j, "an unknown embedding status", "/status: value not in enum"); }
    { auto j = off; j["result"] = nlohmann::json::object();
      refused(j, "a frame result merged into the policy", "/result: unexpected field"); }
}

std::string fixture_dir;

// The arm builder reproduces real arm records byte for byte: the envelope built with the
// recording's inputs, with the recorded policies, equals the recorded document
// (tools/fixtures/generated_outputs/arm_*: a 2026-08-25 GUI gate_only arm, a headless off arm).
void test_arm_record_matches_real_records()
{
    using namespace orange::analytics_mask;
    for (const bool gui : {true, false}) {
        std::ifstream in(fixture_dir + (gui ? "/arm_gui" : "/arm_headless") + "/recording_geometry_contract.json");
        const nlohmann::json recorded = nlohmann::json::parse(in).at("analytics_runtime").at("yolo_spatial_mask");
        Mode mode = Mode::kOff;
        require(parse_mode(recorded.at("mode").get<std::string>(), &mode), "fixture mode");
        ArmRecord record = gui
            ? gui_arm_record(mode, recorded.at("configuration_source"), 0.0f, recorded.at("apply_timeout_ms").get<int>())
            : headless_arm_record(mode, recorded.at("configuration_source"), 0.0f);
        for (auto camera = recorded.at("cameras").begin(); camera != recorded.at("cameras").end(); ++camera) {
            PolicyRecord policy;
            std::string error;
            require(runtime_schema::parse(camera.value(), &policy, &error), "fixture policy: " + error);
            (*record.cameras)[camera.key()] = policy;
        }
        record.status = recorded.at("status");
        record.armed_camera_count = recorded.at("armed_camera_count").get<std::uint64_t>();
        nlohmann::json contract = nlohmann::json::object();
        store_arm_record(&contract, record);
        // Since 2026-12-01 an active record is written as version 2 (cameras runtime v2); the
        // rest of the bytes are unchanged, so the recorded v1 document with those versions set
        // is what the builder writes now.
        nlohmann::json expected = recorded;
        if (mode != Mode::kOff) {
            expected["schema_version"] = 2;
            for (auto& [serial, entry] : expected["cameras"].items()) {
                (void)serial;
                if (entry.contains("schema_id")) entry["schema_version"] = 2;
            }
        }
        require(contract.at("analytics_runtime").at("yolo_spatial_mask").dump() == expected.dump(),
                std::string(gui ? "GUI" : "headless") + " arm record bytes equal the recorded one (versions as written now)");
    }
    // A GUI start whose mask configuration did not resolve.
    nlohmann::json contract = nlohmann::json::object();
    store_arm_record(&contract, failed_arm_record("bad mode"));
    require(contract.at("analytics_runtime").at("yolo_spatial_mask").dump() ==
                R"({"error":"bad mode","schema_id":"orange.analytics.spatial_mask_recording_arm","schema_version":1,"status":"failed"})",
            "early failure record");
}

// A real recording's contract (2026-12-01, daily registration on rim
// observation v3, 2010093 with an expired physical selection): every camera
// resolves, with the scale the target filter needs. On .12 this refused the
// arm ("requires an identified schema-v2 top-rim observation").
void test_real_v3_daily_registration_contract()
{
    using namespace orange::analytics_mask;
    const std::filesystem::path path = std::filesystem::path(fixture_dir).parent_path() /
        "spatial_mask_v3_contract" / "recording_geometry_contract_cameras_20261201.json";
    std::ifstream in(path);
    require(in.good(), "missing fixture " + path.string());
    const nlohmann::json contract = nlohmann::json::parse(in);
    for (const char* serial : {"2010093", "2010094", "2010095", "2010096"}) {
        const ResolveResult r = resolve_policy_from_recording_geometry_contract(
            contract, serial, 4512, 4512, Mode::kGateAndInputMask, 0.0f, 25.0f);
        require(r.ok, std::string(serial) + ": " + r.error);
        require(r.policy.artifact_schema_version == 3, std::string(serial) + ": v3 observation");
        require(r.policy.pixels_per_mm > 50.0 && r.policy.pixels_per_mm < 57.0,
                std::string(serial) + ": dish_top_rim scale " + std::to_string(r.policy.pixels_per_mm));
        require(r.policy.registration_id.rfind("dailyreg", 0) == 0 || !r.policy.registration_id.empty(),
                std::string(serial) + ": registration identity");
    }
    // The arm record as recording start builds and stores it (GUI path), on the
    // real policies: version 2, accepted by the strict reader recording_snapshot
    // uses; a mode-off record stays version 1.
    {
        ArmRecord arm = gui_arm_record(Mode::kGateAndInputMask, "environment", 0.0f, 750);
        for (const char* serial : {"2010093", "2010094", "2010095", "2010096"}) {
            const ResolveResult r = resolve_policy_from_recording_geometry_contract(
                contract, serial, 4512, 4512, Mode::kGateAndInputMask, 0.0f, 25.0f);
            set_camera_policy(&arm, serial, r.policy, "resolved");
            update_camera_policy(&arm, serial, "armed", 1);
            const nlohmann::json entry = camera_policy_json(arm, serial);
            require(entry["schema_version"] == 2, std::string(serial) + ": camera entry is runtime v2");
        }
        arm.status = "armed";
        arm.armed_camera_count = 4;
        nlohmann::json stored = nlohmann::json::object();
        store_arm_record(&stored, arm);
        const nlohmann::json& j = stored["analytics_runtime"]["yolo_spatial_mask"];
        std::string mode, status, error;
        require(j["schema_version"] == 2, "active arm record is v2");
        require(read_arm_mode_and_status(j, &mode, &status, &error), "v2 arm record reads: " + error);
        require(mode == "gate_and_input_mask" && status == "armed", "mode and status");

        ArmRecord off = gui_arm_record(Mode::kOff, "default_off", 0.0f, 750);
        Policy off_policy; off_policy.camera_serial = "2010093"; off_policy.source_width = 4512; off_policy.source_height = 4512;
        set_camera_policy(&off, "2010093", off_policy, "resolved");
        update_camera_policy(&off, "2010093", "armed", 1);
        off.status = "armed"; off.armed_camera_count = 1;
        nlohmann::json off_stored = nlohmann::json::object();
        store_arm_record(&off_stored, off);
        require(off_stored["analytics_runtime"]["yolo_spatial_mask"]["schema_version"] == 1 &&
                    camera_policy_json(off, "2010093")["schema_version"] == 1,
                "mode-off records stay v1");
        require(read_arm_mode_and_status(off_stored["analytics_runtime"]["yolo_spatial_mask"], &mode, &status, &error),
                "v1 arm record reads: " + error);
    }

    // An unknown observation version is still refused.
    nlohmann::json future = contract;
    future["cameras"]["2010094"]["daily_registration_geometry"]["recording_snapshot_entry"]
          ["artifact_schema_version"] = 4;
    require(!resolve_policy_from_recording_geometry_contract(
                 future, "2010094", 4512, 4512, Mode::kGateAndInputMask, 0.0f, 25.0f).ok,
            "rim observation v4 is refused until Orange knows it");
}

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::cerr << "usage: yolo_spatial_mask_tests <tools/fixtures/generated_outputs>\n";
        return 2;
    }
    fixture_dir = argv[1];
    try {
        test_modes();
        test_environment_config();
        test_resolution_and_outset();
        test_standalone_physical_registration_precedence();
        test_strict_resolution_failures();
        test_centroid_decisions();
        test_policy_matches_published_schema();
        test_arm_record_matches_real_records();
        test_real_v3_daily_registration_contract();
        std::cout << "yolo_spatial_mask_tests: PASS\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "yolo_spatial_mask_tests: FAIL: " << error.what() << '\n';
        return 1;
    }
}
