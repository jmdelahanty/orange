// Arena-group v1 DRAFT fixtures against the generated strict readers: tools/fixtures/arena_group_v1
// (orange_arena_group_v1) and tools/fixtures/arena_assignment_v1/{valid,invalid}/record_*
// (orange_arena_assignment_v1). Everything under valid/ must parse and round-trip (parse -> to_json
// gives back the same JSON value); everything under invalid/ must be refused.
// tools/arena_groups_schema_fixture_tests.py runs the same files through jsonschema.
//
//   arena_groups_schema_fixture_tests <tools/fixtures dir>
#include "orange_outputs/orange_arena_assignment_v1.h"
#include "orange_outputs/orange_arena_group_v1.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace group = orange::outputs::gen::arena_group_v1;
namespace assignment = orange::outputs::gen::arena_assignment_v1;
namespace fs = std::filesystem;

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

template <typename T, typename Parse, typename Write>
void run_set(const fs::path& dir, const std::string& prefix, std::size_t min_valid, std::size_t min_invalid,
             Parse parse, Write write)
{
    for (const bool valid : {true, false}) {
        const fs::path sub = dir / (valid ? "valid" : "invalid");
        std::size_t count = 0;
        for (const fs::path& path : json_files(sub)) {
            if (path.filename().string().rfind(prefix, 0) != 0) continue;
            ++count;
            std::ifstream in(path);
            const nlohmann::json doc = nlohmann::json::parse(in);
            T value;
            std::string error;
            const bool parsed = parse(doc, &value, &error);
            const std::string name = sub.filename().string() + "/" + path.filename().string();
            if (valid) {
                check(parsed, name + (parsed ? "" : ": " + error));
                if (parsed) check(write(value) == doc, name + " round-trips");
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
        root / "arena_group_v1", "", 2, 24,
        [](const nlohmann::json& j, auto* v, std::string* e) { return group::parse(j, v, e); },
        [](const auto& v) { return group::to_json(v); });
    run_set<assignment::OrangeArenaAssignmentV1>(
        root / "arena_assignment_v1", "record_", 5, 11,
        [](const nlohmann::json& j, auto* v, std::string* e) { return assignment::parse(j, v, e); },
        [](const auto& v) { return assignment::to_json(v); });
    std::cout << (failures == 0 ? "all arena-group fixtures pass\n" : std::to_string(failures) + " failure(s)\n");
    return failures == 0 ? 0 : 1;
}
