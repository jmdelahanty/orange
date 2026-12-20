#pragma once

// orange.arena_assignment v1 (DRAFT 2026-12-20, arena groups Phase 1): the stateless rule that
// assigns one detector box to at most one region of an arena-group fit (orange.arena_group v1).
// Schema: docs/schemas/orange_arena_assignment_v1.schema.json. Conformance cases, shared with
// Citrus: tools/fixtures/arena_assignment_v1/conformance_cases.json (tools/arena_assignment_tests.cpp
// here, tools/arena_assignment_reference.py for the same cases in Python).
//
// Arithmetic (agreed with Citrus 2026-12-19): centroid = (x + w/2, y + h/2) in native source pixels,
// in double (SHAMAN's float32 x/y/w/h widened to double first). invalid when there are no regions,
// when x, y, w or h is not finite, when w or h is negative, or when the centroid is outside
// [0, width) x [0, height). Per region d = sqrt(dx*dx + dy*dy): inside when d <= radius - inset, dead zone when
// radius - inset < d <= radius. Exactly one region inside -> assigned; two or more -> ambiguous;
// none inside but some dead zone -> dead_zone; else outside. Never forced to the nearest region.
//
// Finiteness is tested on the bits, not with std::isfinite: the host build uses -ffast-math
// (-ffinite-math-only), under which the compiler may fold std::isfinite to true.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace orange::arena_assignment {

inline constexpr int kRuleVersion = 1;

enum class Outcome : std::uint8_t {
    kAssigned = 0,
    kOutside = 1,
    kDeadZone = 2,
    kAmbiguous = 3,
    kInvalid = 4,
};

inline const char* OutcomeName(Outcome outcome)
{
    switch (outcome) {
    case Outcome::kAssigned: return "assigned";
    case Outcome::kOutside: return "outside";
    case Outcome::kDeadZone: return "dead_zone";
    case Outcome::kAmbiguous: return "ambiguous";
    case Outcome::kInvalid: return "invalid";
    }
    return "invalid";
}

struct Region {
    int region_id = 0;
    double center_x_px = 0.0;
    double center_y_px = 0.0;
    double radius_px = 0.0;
    double dead_zone_inset_px = 0.0;
};

struct Box {
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;
};

struct Result {
    Outcome outcome = Outcome::kInvalid;
    int region_id = 0;                      // assigned only; 0 otherwise (null in JSON)
    std::vector<int> candidate_region_ids;  // ascending
    bool has_boundary_distance = false;     // false for invalid (null in JSON)
    double boundary_distance_px = 0.0;      // max over regions of (radius - inset - d)
};

inline bool IsFiniteBits(double value)
{
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return ((bits >> 52) & 0x7FFu) != 0x7FFu;
}

inline Result Assign(const Box& box, int frame_width_px, int frame_height_px, const std::vector<Region>& regions)
{
    Result result;
    // No regions -> invalid (a fit always has one; orange.arena_group v1 minItems 1).
    if (regions.empty() || !IsFiniteBits(box.x) || !IsFiniteBits(box.y) || !IsFiniteBits(box.w) || !IsFiniteBits(box.h)) {
        return result;
    }
    if (box.w < 0.0 || box.h < 0.0) {
        return result;
    }
    const double cx = box.x + box.w / 2.0;
    const double cy = box.y + box.h / 2.0;
    if (!IsFiniteBits(cx) || !IsFiniteBits(cy) || !(cx >= 0.0) || !(cy >= 0.0) ||
        !(cx < static_cast<double>(frame_width_px)) || !(cy < static_cast<double>(frame_height_px))) {
        return result;
    }

    std::vector<int> inside;
    std::vector<int> dead_zone;
    double best = -std::numeric_limits<double>::max();
    for (const Region& region : regions) {
        const double dx = cx - region.center_x_px;
        const double dy = cy - region.center_y_px;
        const double d = std::sqrt(dx * dx + dy * dy);
        const double valid_radius = region.radius_px - region.dead_zone_inset_px;
        if (d <= valid_radius) {
            inside.push_back(region.region_id);
        } else if (d <= region.radius_px) {
            dead_zone.push_back(region.region_id);
        }
        best = std::max(best, valid_radius - d);
    }
    auto ascending = [](std::vector<int> ids) {
        std::sort(ids.begin(), ids.end());
        return ids;
    };

    result.has_boundary_distance = true;
    result.boundary_distance_px = best;
    if (inside.size() == 1) {
        result.outcome = Outcome::kAssigned;
        result.region_id = inside.front();
        result.candidate_region_ids = inside;
    } else if (inside.size() > 1) {
        result.outcome = Outcome::kAmbiguous;
        result.candidate_region_ids = ascending(inside);
    } else if (!dead_zone.empty()) {
        result.outcome = Outcome::kDeadZone;
        result.candidate_region_ids = ascending(dead_zone);
    } else {
        result.outcome = Outcome::kOutside;
    }
    return result;
}

}  // namespace orange::arena_assignment
