// orange.arena_assignment v1 conformance cases (tools/fixtures/arena_assignment_v1/conformance_cases.json)
// against src/arena_assignment.h. tools/arena_assignment_reference.py checks the same cases in Python.
// Built with the host flags (-ffast-math), which is the point: the rule's finiteness test must
// survive -ffinite-math-only.
//
//   arena_assignment_tests <conformance_cases.json>
#include "arena_assignment.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace aa = orange::arena_assignment;

namespace {

double number(const nlohmann::json& value)
{
    if (value.is_string()) {
        const std::string text = value.get<std::string>();
        if (text == "NaN") return std::numeric_limits<double>::quiet_NaN();
        if (text == "Infinity") return std::numeric_limits<double>::infinity();
        if (text == "-Infinity") return -std::numeric_limits<double>::infinity();
        throw std::runtime_error("unknown number string " + text);
    }
    return value.get<double>();
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::cerr << "usage: arena_assignment_tests <conformance_cases.json>\n";
        return 2;
    }
    std::ifstream in(argv[1]);
    const nlohmann::json doc = nlohmann::json::parse(in);
    if (doc.at("rule_id") != "orange.arena_assignment" || doc.at("rule_version") != aa::kRuleVersion) {
        std::cerr << "[FAIL] not orange.arena_assignment v" << aa::kRuleVersion << " cases\n";
        return 1;
    }
    int failures = 0;
    int total = 0;
    for (const auto& c : doc.at("cases")) {
        ++total;
        std::vector<aa::Region> regions;
        for (const auto& r : doc.at("region_sets").at(c.at("regions").get<std::string>())) {
            regions.push_back({r.at("region_id").get<int>(), r.at("center_x_px").get<double>(),
                               r.at("center_y_px").get<double>(), r.at("radius_px").get<double>(),
                               r.at("centroid_gate_outset_px").get<double>()});
        }
        const auto& b = c.at("box");
        const aa::Result got = aa::Assign({number(b.at("x")), number(b.at("y")), number(b.at("w")), number(b.at("h"))},
                                          c.at("frame").at("width_px").get<int>(),
                                          c.at("frame").at("height_px").get<int>(), regions);
        const auto& want = c.at("expected");
        bool ok = want.at("outcome") == aa::OutcomeName(got.outcome) &&
                  want.at("outcome_code") == static_cast<int>(got.outcome) &&
                  (want.at("region_id").is_null() ? got.region_id == 0 : want.at("region_id") == got.region_id) &&
                  want.at("candidate_region_ids").get<std::vector<int>>() == got.candidate_region_ids;
        if (want.at("boundary_distance_px").is_null()) {
            ok = ok && !got.has_boundary_distance;
        } else {
            ok = ok && got.has_boundary_distance &&
                 std::abs(got.boundary_distance_px - want.at("boundary_distance_px").get<double>()) <= 1e-9;
        }
        std::cout << (ok ? "[PASS] " : "[FAIL] ") << c.at("name").get<std::string>();
        if (!ok) {
            std::cout << ": got " << aa::OutcomeName(got.outcome) << " region " << got.region_id << " distance "
                      << got.boundary_distance_px;
        }
        std::cout << "\n";
        failures += ok ? 0 : 1;
    }
    std::cout << (total - failures) << "/" << total << " cases pass\n";
    return failures == 0 ? 0 : 1;
}
