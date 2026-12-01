#pragma once

// The recording's target filter arm record, recording_geometry_contract.json
// analytics_runtime.target_filter, built as the struct generated from the published
// orange.analytics.target_filter_recording_arm v1 (docs/schemas). Written beside the spatial
// mask arm record (src/spatial_mask_arm_record.h) by the GUI and the headless client: the filter
// rides on each camera's spatial mask policy (Policy::target_filter, Policy::pixels_per_mm).

#include "json.hpp"
#include "orange_outputs/orange_analytics_target_filter_recording_arm_v1.h"
#include "target_filter_config.h"
#include "yolo_spatial_mask.h"

#include <cstdint>
#include <cstdio>
#include <iostream>
#include <string>

namespace orange::target_filter {

namespace tf_arm_schema = orange::outputs::gen::target_filter_recording_arm_v1;
using ArmRecord = tf_arm_schema::OrangeAnalyticsTargetFilterRecordingArmV1;

inline ArmRecord arm_record(const Config& c, const std::string& configuration_source)
{
    ArmRecord r;
    r.mode = mode_to_string(c.mode);
    if (c.mode == Mode::kOff) {
        r.status = "off";
        r.configuration_source = configuration_source;
        return r;
    }
    r.status = "armed";
    r.configuration_source = configuration_source;
    r.has_rule_version = true;
    tf_arm_schema::OrangeAnalyticsTargetFilterRecordingArmV1Parameters p;
    p.gate_min_mm = static_cast<std::uint64_t>(c.gate_min_mm);
    p.max_speed_mm_per_s = static_cast<std::uint64_t>(c.max_speed_mm_per_s);
    p.relocate_persist_ms = static_cast<std::uint64_t>(c.relocate_persist_ms);
    p.relocate_cluster_mm = static_cast<std::uint64_t>(c.relocate_cluster_mm);
    p.candidate_gap_ms = static_cast<std::uint64_t>(c.candidate_gap_ms);
    p.acquire_persist_ms = static_cast<std::uint64_t>(c.acquire_persist_ms);
    p.hold_ms = static_cast<std::uint64_t>(c.hold_ms);
    r.parameters = p;
    r.config_digest = config_digest(c);
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(config_hash_u64(c)));
    r.config_hash_hex = std::string(hex);
    r.cameras.emplace();
    return r;
}

inline ArmRecord failed_arm_record(const Config& c, const std::string& error)
{
    ArmRecord r;
    r.mode = mode_to_string(c.mode);
    r.status = "failed";
    r.error = error;
    return r;
}

inline void add_camera(ArmRecord* r, const std::string& serial,
                       const orange::analytics_mask::Policy& policy)
{
    if (!r->cameras) return;
    const Params a = apply(policy.target_filter, policy.pixels_per_mm);
    tf_arm_schema::OrangeAnalyticsTargetFilterRecordingArmV1Camera cam;
    cam.registration_id = policy.registration_id;
    cam.pixels_per_mm = policy.pixels_per_mm;
    cam.gate_min_px = a.gate_min_px;
    cam.max_speed_px_per_ms = a.max_speed_px_per_ms;
    cam.cluster_px = a.cluster_px;
    cam.candidate_gap_ns = static_cast<std::uint64_t>(a.candidate_gap_ns);
    cam.relocate_persist_ns = static_cast<std::uint64_t>(a.relocate_persist_ns);
    cam.acquire_persist_ns = static_cast<std::uint64_t>(a.acquire_persist_ns);
    cam.hold_ns = static_cast<std::uint64_t>(a.hold_ns);
    (*r->cameras)[serial] = cam;
}

inline void store_arm_record(nlohmann::json* contract, const ArmRecord& record)
{
    const nlohmann::json json = tf_arm_schema::to_json(record);
    ArmRecord check;
    std::string error;
    if (!tf_arm_schema::parse(json, &check, &error, "analytics_runtime/target_filter")) {
        std::cerr << "[target_filter] arm record does not match "
                     "orange.analytics.target_filter_recording_arm v1: " << error << std::endl;
    }
    (*contract)["analytics_runtime"]["target_filter"] = json;
}

}  // namespace orange::target_filter
