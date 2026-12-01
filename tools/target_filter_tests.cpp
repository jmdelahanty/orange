// tools/target_filter_tests.cpp
//
// Orange target filter v1 (src/target_filter.h) against the offline reference
// (sim.py / sim_relock.py, analysis folder
// ~/orange_data/analysis/detection_jump_bout_analysis_2026_11_22_sessions,
// exported by export_filter_fixture.py into tools/fixtures/target_filter), plus
// scenario tests for the states the replay cannot show directly.
#include "target_filter.h"
#include "target_filter_arm_record.h"
#include "target_filter_config.h"

#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace tf = orange::target_filter;

namespace {

void require(bool condition, const std::string& message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

tf::Params default_params(double ppmm)
{
    tf::Config c;
    c.mode = tf::Mode::kAudit;
    return tf::apply(c, ppmm);
}

struct Stepper {
    tf::Params p;
    tf::RegionState s;
    tf::FrameOutput out;
    uint64_t frame = 0;
    const tf::FrameOutput& box(int64_t t_ms, float cx, float cy)
    {
        tf::FrameInput in;
        in.has_box = 1;
        in.box_x = cx; in.box_y = cy; in.box_w = 0.0f; in.box_h = 0.0f;
        in.box_conf = 0.9f;
        in.t_ns = t_ms * 1000000;
        in.stream_frame_id = ++frame;
        in.recording_frame_id = frame;
        tf::step_target_filter<tf::HostFloatOps>(p, s, in, out);
        return out;
    }
    const tf::FrameOutput& none(int64_t t_ms)
    {
        tf::FrameInput in;
        in.t_ns = t_ms * 1000000;
        in.stream_frame_id = ++frame;
        in.recording_frame_id = frame;
        tf::step_target_filter<tf::HostFloatOps>(p, s, in, out);
        return out;
    }
};

tf::State st(const tf::FrameOutput& o) { return static_cast<tf::State>(o.state); }

void test_off_is_disabled()
{
    tf::Config c;  // mode off
    Stepper k{tf::apply(c, 53.56)};
    require(st(k.box(0, 100, 100)) == tf::State::kDisabled, "off: disabled");
    require(k.s.locked == 0, "off: no state change");
}

void test_scenarios()
{
    const double ppmm = 50.0;  // 3 mm = 150 px, 300 mm/s = 15 px/ms, 2 mm = 100 px
    Stepper k{default_params(ppmm)};
    // Acquire: candidate must last 100 ms.
    require(st(k.box(0, 1000, 1000)) == tf::State::kAcquiring, "t0 acquiring");
    require(st(k.box(50, 1001, 1000)) == tf::State::kAcquiring, "t50 acquiring");
    const auto& a = k.box(100, 1002, 1000);
    require(st(a) == tf::State::kRelocated && a.decision == static_cast<uint32_t>(tf::Decision::kAcquired),
            "t100 acquired");
    require(a.age_ns == 0, "age 0 on the lock frame");
    // Fresh within the gate.
    require(st(k.box(110, 1003, 1000)) == tf::State::kFresh, "fresh");
    // Jump of 40 mm 10 ms later: radius 150 + 15*10 = 300 px < 2000 px -> rejected, held.
    const auto& j = k.box(120, 3003, 1000);
    require(st(j) == tf::State::kHeld && j.rejected_this_frame == 1, "jump rejected, held");
    require(j.box_x == 1003.0f && j.source_recording_frame_id == 4, "held keeps the last accepted box");
    require(j.age_ns == 10 * 1000000, "held age");
    // No box until 1110 ms (age 1000 ms): held; after that lost.
    require(st(k.none(1110)) == tf::State::kHeld, "held at hold_ms");
    const auto& l = k.none(1111);
    require(st(l) == tf::State::kLost && l.box_x == 1003.0f, "lost keeps the last position");
    // The lock is never dropped: the gate has grown past anything, next box accepted.
    require(st(k.box(1200, 3500, 3500)) == tf::State::kFresh, "accepted after a long gap");
}

void test_relocation_needs_majority()
{
    Stepper k{default_params(50.0)};
    k.box(0, 1000, 1000); k.box(100, 1000, 1000);  // lock
    require(k.s.locked == 1, "locked");
    // A far spot every 10 ms for 600 ms while the fish is accepted twice per
    // spot detection: the spot never outnumbers the target, so it never wins.
    int64_t t = 110;
    for (int i = 0; i < 60; ++i, t += 10) {
        k.box(t, 3000, 3000);
        k.box(t + 3, 1000, 1000);
        k.box(t + 6, 1000, 1000);
    }
    require(k.s.target_cx == 1000.0f, "spot without majority does not relocate");
    // One fish acceptance per spot detection: the spot is one ahead (it came
    // first), as in the reference, and relocates once it has lasted 500 ms.
    Stepper m{default_params(50.0)};
    m.box(0, 1000, 1000); m.box(100, 1000, 1000);
    bool relocated = false;
    int64_t start = 110, when = 0;
    for (int64_t tt = start; tt < start + 700; tt += 10) {
        if (m.box(tt, 3000, 3000).decision == static_cast<uint32_t>(tf::Decision::kRelocated)) {
            relocated = true; when = tt; break;
        }
        m.box(tt + 5, 1000, 1000);
    }
    require(relocated && when - start >= 500 && when - start < 510, "relocates at 500 ms with a majority");
}

void test_config_identity()
{
    tf::Config c;  // v1 defaults
    const std::string text = orange::outputs::canonical_json_text(tf::parameters_json(c));
    require(text == "{\"acquire_persist_ms\":100,\"candidate_gap_ms\":100,\"gate_min_mm\":3,\"hold_ms\":1000,"
                    "\"max_speed_mm_per_s\":300,\"relocate_cluster_mm\":2,\"relocate_persist_ms\":500,"
                    "\"target_filter_version\":1}", "canonical parameter text: " + text);
    // Independent value: Python json.dumps(sort_keys=True, separators=(',', ':')) + hashlib.sha256.
    require(tf::config_digest(c) ==
                "sha256:1eec23ede6cb958c0b375398d9d1d38bbc00ca061579d463bfbd36864bd6217b",
            "config digest");
    require(tf::config_hash_u64(c) == 0x1eec23ede6cb958cULL, "config hash = first 8 bytes big-endian");
}

void test_environment()
{
    unsetenv(tf::kEnvMode);
    auto r = tf::resolve_config_from_environment();
    require(r.ok && r.config.mode == tf::Mode::kOff && r.source == "default_off", "default off");
    setenv(tf::kEnvMode, "audit", 1);
    setenv("ORANGE_TARGET_FILTER_HOLD_MS", "750", 1);
    r = tf::resolve_config_from_environment();
    require(r.ok && r.config.mode == tf::Mode::kAudit && r.config.hold_ms == 750 && r.source == "environment",
            "audit with hold 750");
    setenv("ORANGE_TARGET_FILTER_HOLD_MS", "-1", 1);
    require(!tf::resolve_config_from_environment().ok, "negative hold refused");
    setenv("ORANGE_TARGET_FILTER_HOLD_MS", "1000x", 1);
    require(!tf::resolve_config_from_environment().ok, "non-integer refused");
    unsetenv("ORANGE_TARGET_FILTER_HOLD_MS");
    setenv(tf::kEnvMode, "enforce", 1);
    r = tf::resolve_config_from_environment();
    require(!r.ok && r.error.find("revision 5") != std::string::npos, "enforce refused in this release");
    setenv(tf::kEnvMode, "sometimes", 1);
    require(!tf::resolve_config_from_environment().ok, "unknown mode refused");
    unsetenv(tf::kEnvMode);
}

void test_arm_checks_and_record()
{
    tf::Config c; c.mode = tf::Mode::kAudit;
    std::string error;
    require(!tf::check_armable(c, false, 53.5, &error), "needs the spatial mask");
    require(!tf::check_armable(c, true, 0.0, &error), "needs a scale");
    require(tf::check_armable(c, true, 53.5, &error), "armable");
    tf::Config off;
    require(tf::check_armable(off, false, 0.0, &error), "off needs nothing");

    orange::analytics_mask::Policy policy;
    policy.registration_id = "dailyreg_fixture";
    policy.pixels_per_mm = 50.0;
    policy.target_filter = c;
    tf::ArmRecord record = tf::arm_record(c, "environment");
    tf::add_camera(&record, "2010095", policy);
    nlohmann::json contract = nlohmann::json::object();
    tf::store_arm_record(&contract, record);
    const nlohmann::json& j = contract["analytics_runtime"]["target_filter"];
    tf::ArmRecord back;
    require(tf::tf_arm_schema::parse(j, &back, &error, "target_filter"), "arm record parses: " + error);
    require(j["status"] == "armed" && j["mode"] == "audit" && j["rule_version"] == 1, "armed audit v1");
    require(j["config_hash_hex"] == "1eec23ede6cb958c", "hash hex");
    require(j["parameters"]["acquire_persist_ms"] == 100, "parameters");
    const nlohmann::json& cam = j["cameras"]["2010095"];
    require(cam["gate_min_px"] == 150.0 && cam["max_speed_px_per_ms"] == 15.0 && cam["cluster_px"] == 100.0 &&
                cam["hold_ns"] == 1000000000ULL && cam["region_count"] == 1,
            "applied values: " + cam.dump());
    nlohmann::json off_contract = nlohmann::json::object();
    tf::store_arm_record(&off_contract, tf::arm_record(off, "default_off"));
    require(tf::tf_arm_schema::parse(off_contract["analytics_runtime"]["target_filter"], &back, &error, "off"),
            "off record parses: " + error);
}

struct Row { int64_t t_ns; float cx, cy; int expected; };

std::vector<Row> read_fixture(const std::filesystem::path& path, double* ppmm)
{
    std::ifstream f(path);
    require(f.good(), "cannot open " + path.string());
    std::string header;
    std::getline(f, header);
    const auto pos = header.find("ppmm=");
    require(pos != std::string::npos, "fixture header has no ppmm: " + path.string());
    *ppmm = std::stod(header.substr(pos + 5));
    std::vector<Row> rows;
    std::string line;
    while (std::getline(f, line)) {
        Row r{};
        double x = 0, y = 0;
        long long t = 0;
        if (std::sscanf(line.c_str(), "%lld,%lf,%lf,%d", &t, &x, &y, &r.expected) != 4) {
            throw std::runtime_error("bad fixture row in " + path.string() + ": " + line);
        }
        r.t_ns = t; r.cx = static_cast<float>(x); r.cy = static_cast<float>(y);
        rows.push_back(r);
    }
    return rows;
}

void test_replay(const std::filesystem::path& dir)
{
    int files = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().extension() != ".csv") continue;
        double ppmm = 0;
        const auto rows = read_fixture(entry.path(), &ppmm);
        Stepper k{default_params(ppmm)};
        size_t mismatches = 0, first = 0;
        for (size_t i = 0; i < rows.size(); ++i) {
            tf::FrameInput in;
            in.has_box = 1;
            in.box_x = rows[i].cx; in.box_y = rows[i].cy;
            in.t_ns = rows[i].t_ns;
            in.stream_frame_id = i + 1;
            tf::step_target_filter<tf::HostFloatOps>(k.p, k.s, in, k.out);
            const auto d = static_cast<tf::Decision>(k.out.decision);
            const int got = d == tf::Decision::kAccepted ? 1
                : (d == tf::Decision::kRelocated || d == tf::Decision::kAcquired) ? 2 : 0;
            if (got != rows[i].expected) {
                if (mismatches++ == 0) first = i;
            }
        }
        std::cout << entry.path().filename().string() << ": " << rows.size() << " rows, "
                  << mismatches << " mismatches" << (mismatches ? " (first row " + std::to_string(first) + ")" : "")
                  << std::endl;
        require(mismatches == 0, "replay differs from the reference: " + entry.path().filename().string());
        ++files;
    }
    require(files > 0, "no replay fixtures in " + dir.string());
}

}  // namespace

int main(int argc, char** argv)
{
    try {
        test_off_is_disabled();
        test_scenarios();
        test_relocation_needs_majority();
        test_config_identity();
        test_environment();
        test_arm_checks_and_record();
        require(argc > 1, "usage: target_filter_tests <fixture dir>");
        test_replay(argv[1]);
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << std::endl;
        return 1;
    }
    std::cout << "target_filter_tests: all passed" << std::endl;
    return 0;
}
