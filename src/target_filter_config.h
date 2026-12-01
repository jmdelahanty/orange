// src/target_filter_config.h
//
// Configuration of the Orange target filter v1 (src/target_filter.h): the
// environment interface (the GUI exports analytics.target_filter from the app
// config as these variables at startup, like the spatial mask), the parameter
// object and its digest (agent-contracts citrus-orange/target_filter_v1
// section 5), and the arm-time checks.
//
// This release runs off and audit only. Enforce changes what SHAMAN carries
// and needs revision 5 on both sides first (contract section 6), so it is
// refused here.
#pragma once

#include "outputs/common/digest.h"
#include "target_filter.h"

#include "json.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <string>

namespace orange::target_filter {

inline constexpr const char* kEnvMode = "ORANGE_TARGET_FILTER_MODE";

struct IntKnob {
    const char* env;
    const char* key;   // parameter object / app config key
    int Config::*field;
    int min;
    int max;
};

inline const IntKnob* int_knobs(int* count)
{
    static const IntKnob knobs[] = {
        {"ORANGE_TARGET_FILTER_GATE_MIN_MM", "gate_min_mm", &Config::gate_min_mm, 1, 50},
        {"ORANGE_TARGET_FILTER_MAX_SPEED_MM_PER_S", "max_speed_mm_per_s", &Config::max_speed_mm_per_s, 1, 5000},
        {"ORANGE_TARGET_FILTER_RELOCATE_PERSIST_MS", "relocate_persist_ms", &Config::relocate_persist_ms, 0, 60000},
        {"ORANGE_TARGET_FILTER_RELOCATE_CLUSTER_MM", "relocate_cluster_mm", &Config::relocate_cluster_mm, 0, 50},
        {"ORANGE_TARGET_FILTER_CANDIDATE_GAP_MS", "candidate_gap_ms", &Config::candidate_gap_ms, 1, 10000},
        {"ORANGE_TARGET_FILTER_ACQUIRE_PERSIST_MS", "acquire_persist_ms", &Config::acquire_persist_ms, 0, 60000},
        {"ORANGE_TARGET_FILTER_HOLD_MS", "hold_ms", &Config::hold_ms, 0, 60000},
    };
    *count = static_cast<int>(sizeof(knobs) / sizeof(knobs[0]));
    return knobs;
}

inline const char* mode_to_string(Mode mode)
{
    switch (mode) {
        case Mode::kOff: return "off";
        case Mode::kAudit: return "audit";
        case Mode::kEnforce: return "enforce";
    }
    return "off";
}

inline bool parse_mode(std::string text, Mode* out)
{
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (text == "off") { *out = Mode::kOff; return true; }
    if (text == "audit") { *out = Mode::kAudit; return true; }
    if (text == "enforce") { *out = Mode::kEnforce; return true; }
    return false;
}

struct ResolvedConfig {
    bool ok = false;
    Config config;
    std::string source = "default_off";  // default_off | environment
    std::string error;
};

inline ResolvedConfig resolve_config_from_environment()
{
    ResolvedConfig r;
    const char* mode_env = std::getenv(kEnvMode);
    if (mode_env && *mode_env) {
        if (!parse_mode(mode_env, &r.config.mode)) {
            r.error = std::string(kEnvMode) + " must be off|audit|enforce";
            return r;
        }
        r.source = "environment";
    }
    int count = 0;
    const IntKnob* knobs = int_knobs(&count);
    for (int i = 0; i < count; ++i) {
        const char* value = std::getenv(knobs[i].env);
        if (!value || !*value) continue;
        char* end = nullptr;
        const long parsed = std::strtol(value, &end, 10);
        if (end == value || *end != '\0' || parsed < knobs[i].min || parsed > knobs[i].max) {
            r.error = std::string(knobs[i].env) + " must be an integer within [" +
                std::to_string(knobs[i].min) + "," + std::to_string(knobs[i].max) + "]";
            return r;
        }
        r.config.*(knobs[i].field) = static_cast<int>(parsed);
    }
    if (r.config.mode == Mode::kEnforce) {
        r.error = std::string(kEnvMode) + "=enforce needs SHAMAN v2 revision 5 in Orange and "
            "Citrus (agent-contracts citrus-orange/target_filter_v1 section 6); this release runs "
            "off or audit";
        return r;
    }
    r.ok = true;
    return r;
}

// The parameter object of contract section 5 (integers only).
inline nlohmann::json parameters_json(const Config& c)
{
    nlohmann::json j = nlohmann::json::object();
    j["target_filter_version"] = kRuleVersion;
    int count = 0;
    const IntKnob* knobs = int_knobs(&count);
    for (int i = 0; i < count; ++i) {
        j[knobs[i].key] = c.*(knobs[i].field);
    }
    return j;
}

// sha256:<hex> of the canonical bytes (canonical_json_utf8_sort_keys_compact_v1).
inline std::string config_digest(const Config& c)
{
    return orange::outputs::canonical_json_sha256_token(parameters_json(c));
}

// First 8 bytes of that sha256, big-endian: SHAMAN target_filter_config_hash.
inline uint64_t config_hash_u64(const Config& c)
{
    const std::string token = config_digest(c);
    return static_cast<uint64_t>(std::stoull(token.substr(7, 16), nullptr, 16));
}

// Arm-time check for one camera: the filter needs the registration's scale
// (it runs only with a resolved spatial-mask policy, so the rim gate removes
// outside-dish spots first; contract section 1).
inline bool check_armable(const Config& c, bool spatial_mask_resolved, double pixels_per_mm,
                          std::string* error)
{
    if (c.mode == Mode::kOff) return true;
    if (!spatial_mask_resolved) {
        *error = "target filter needs the YOLO spatial mask (a resolved dish registration); "
                 "set analytics.spatial_mask.mode";
        return false;
    }
    if (!(pixels_per_mm > 0.0) || pixels_per_mm > 1000.0) {
        *error = "target filter needs the registration's dish_top_rim camera_scale.pixels_per_mm";
        return false;
    }
    return true;
}

}  // namespace orange::target_filter
