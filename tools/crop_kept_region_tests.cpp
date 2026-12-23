// tools/crop_kept_region_tests.cpp
//
// The kept-region rule (src/crop_kept_region.h), its record and declaration
// (src/crop_kept_region_record.h), and the generated readers of the two draft
// schemas on the same documents. Built with the host fast-math flags.
#include "crop_kept_region_record.h"
#include "orange_outputs/orange_crop_kept_region_v1.h"
#include "orange_outputs/orange_crop_outside_fill_v1.h"
#include "orange_outputs/orange_external_recorder_outside_fill_v1.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace kr = orange::crop_kept_region;
namespace fs = std::filesystem;
using kr::Policy;
using kr::Reason;
using kr::Rect;

namespace {

int failures = 0;

void check(bool ok, const std::string& what)
{
    if (!ok) {
        std::cout << "[FAIL] " << what << "\n";
        ++failures;
    }
}

std::string text(const kr::Result& r)
{
    std::ostringstream out;
    out << kr::reason_name(r.reason) << " " << r.kept.x << "," << r.kept.y << "," << r.kept.w << "," << r.kept.h
        << " source " << r.source_recording_frame_id;
    return out.str();
}

void expect(const kr::Result& r, Reason reason, const Rect& kept, uint64_t source, const std::string& what)
{
    check(r.reason == reason && r.kept == kept && r.source_recording_frame_id == source, what + ": got " + text(r));
}

const Rect kWhole{0, 0, 384, 384};

// A 384 px crop at (1000, 2000) with a box given in crop pixels.
kr::FrameInput frame(uint64_t id, double x, double y, double w, double h, double confidence = 0.9)
{
    kr::FrameInput in;
    in.recording_frame_id = id;
    in.crop_valid = true;
    in.crop = Rect{1000, 2000, 384, 384};
    in.has_detection = true;
    in.detection_x = 1000.0 + x;
    in.detection_y = 2000.0 + y;
    in.detection_w = w;
    in.detection_h = h;
    in.detection_confidence = confidence;
    return in;
}

kr::Result once(const kr::Params& p, const kr::FrameInput& in) { return kr::decide(p, in, kr::State{}); }

void test_box_and_rounding()
{
    kr::Params p;
    expect(once(p, frame(7, 100, 120, 50, 40)), Reason::kBoxMargin, {84, 104, 82, 72}, 7, "whole-pixel box + 16");
    // Left/top round down, right/bottom round up: 100.25 -> 100, 150.5 -> 151.
    expect(once(p, frame(7, 100.25, 120.75, 50.25, 40.5)), Reason::kBoxMargin, {84, 104, 83, 74}, 7, "fractional box");
    p.margin_px = 0;
    expect(once(p, frame(1, 100.999, 100.001, 0.0005, 0.0005)), Reason::kBoxMargin, {100, 100, 1, 1}, 1,
           "a box inside one pixel keeps that pixel");
    expect(once(p, frame(1, 100, 100, 10, 10)), Reason::kBoxMargin, {100, 100, 10, 10}, 1, "no margin, exact edges");
    // Any fraction over an edge adds the pixel it touches, on both sides.
    expect(once(p, frame(1, 99.9375, 100, 10.125, 10)), Reason::kBoxMargin, {99, 100, 12, 10}, 1, "touched pixels kept");
}

void test_clipping()
{
    const kr::Params p;
    expect(once(p, frame(1, 5, 370, 40, 14)), Reason::kBoxMargin, {0, 354, 61, 30}, 1, "clipped left and bottom");
    expect(once(p, frame(1, -20, -30, 60, 60)), Reason::kBoxMargin, {0, 0, 56, 46}, 1, "box partly outside");
    expect(once(p, frame(1, -50, -50, 600, 600)), Reason::kBoxMargin, kWhole, 1, "box larger than the crop");
    expect(once(p, frame(1, 400, 10, 20, 20)), Reason::kWholeCropBoxOutsideCrop, kWhole, 0, "box right of the crop");
    expect(once(p, frame(1, 10, -40, 20, 40)), Reason::kWholeCropBoxOutsideCrop, kWhole, 0, "box touches the edge only");
    // The margin alone reaching into the crop is not a box in the crop.
    expect(once(p, frame(1, -30, 10, 20, 20)), Reason::kWholeCropBoxOutsideCrop, kWhole, 0, "only the margin inside");
}

void test_snapping()
{
    kr::Params p;
    p.snap_px = 32;
    expect(once(p, frame(1, 100, 120, 50, 40)), Reason::kBoxMargin, {64, 96, 128, 96}, 1, "snapped outward");
    p.margin_px = 0;
    expect(once(p, frame(1, 64, 96, 32, 64)), Reason::kBoxMargin, {64, 96, 32, 64}, 1, "on the grid: unchanged");
    expect(once(p, frame(1, -5, 350, 20, 100)), Reason::kBoxMargin, {0, 320, 32, 64}, 1, "snapped, then clipped");
    p.snap_px = 100;
    expect(once(p, frame(1, 310, 0, 10, 10)), Reason::kBoxMargin, {300, 0, 84, 100}, 1, "grid that does not divide the crop");
}

void test_no_crop_and_no_detection()
{
    kr::Params p;
    kr::FrameInput blank;
    blank.recording_frame_id = 3;
    expect(once(p, blank), Reason::kNoCrop, {0, 0, 0, 0}, 0, "blank frame");
    kr::FrameInput empty = frame(3, 0, 0, 0, 0);
    empty.has_detection = false;
    expect(once(p, empty), Reason::kWholeCropNoDetection, kWhole, 0, "crop without a detection");
    // A whole-crop row is (0, 0, crop width, crop height) for any crop size.
    kr::FrameInput small = frame(3, 10, 10, 20, 20, 0.1);
    small.crop.w = 256;
    small.crop.h = 192;
    expect(once(p, small), Reason::kWholeCropLowConfidence, {0, 0, 256, 192}, 0, "whole crop of another size");
}

void test_summary_counts()
{
    kr::OutsideFill d;
    d.fill_luma = 223;
    d.fill_source = "fixed";
    d.box_encloses = "whole_larva";
    kr::ReasonCounts counts;
    for (const Reason reason : {Reason::kBoxMargin, Reason::kBoxMargin, Reason::kNoCrop, Reason::kWholeCropJump}) {
        counts.add(reason);
    }
    const nlohmann::json doc = kr::summary_json(d, counts);
    const nlohmann::json& n = doc.at("kept_reason_counts");
    check(n.size() == 10 && doc.at("frame_count") == 4, "every reason is written and the sum is the frame count");
    check(n.at("box_margin") == 2 && n.at("no_crop") == 1 && n.at("whole_crop_jump") == 1 && n.at("held_jump") == 0,
          "counts per reason");
    orange::outputs::gen::external_recorder_outside_fill_v1::OrangeExternalRecorderOutsideFillV1 generated;
    std::string error;
    check(orange::outputs::gen::external_recorder_outside_fill_v1::parse(doc, &generated, &error),
          "generated reader on the summary block: " + error);
}

void test_unusable_numbers()
{
    const kr::Params p;
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    for (const double bad : {nan, inf, -inf, 1e12}) {
        kr::FrameInput in = frame(1, 100, 100, 50, 50);
        in.detection_x = bad;
        expect(once(p, in), Reason::kWholeCropInvalidDetection, kWhole, 0, "unusable x");
    }
    expect(once(p, frame(1, 100, 100, 0, 50)), Reason::kWholeCropInvalidDetection, kWhole, 0, "zero width");
    expect(once(p, frame(1, 100, 100, 50, -1)), Reason::kWholeCropInvalidDetection, kWhole, 0, "negative height");
    expect(once(p, frame(1, 100, 100, 50, 50, nan)), Reason::kWholeCropLowConfidence, kWhole, 0, "NaN confidence");
}

void test_confidence()
{
    kr::Params p;
    expect(once(p, frame(1, 100, 100, 50, 50, 0.499)), Reason::kWholeCropLowConfidence, kWhole, 0, "below");
    expect(once(p, frame(1, 100, 100, 50, 50, 0.5)), Reason::kBoxMargin, {84, 84, 82, 82}, 1, "equal is trusted");
    p.min_confidence = 0.0;
    expect(once(p, frame(1, 100, 100, 50, 50, 0.01)), Reason::kBoxMargin, {84, 84, 82, 82}, 1, "check off");
}

void test_jump()
{
    kr::Params p;
    kr::State s = once(p, frame(1, 100, 100, 50, 50)).next;
    expect(kr::decide(p, frame(2, 150, 100, 50, 50), s), Reason::kBoxMargin, {134, 84, 82, 82}, 2, "50 px is not a jump");
    kr::Result r = kr::decide(p, frame(2, 151, 100, 50, 50), s);
    expect(r, Reason::kWholeCropJump, kWhole, 0, "51 px is a jump");
    // The jumped box is the new reference, so staying there is trusted.
    expect(kr::decide(p, frame(3, 152, 100, 50, 50), r.next), Reason::kBoxMargin, {136, 84, 82, 82}, 3, "after the jump");
    // A low-confidence box is no reference: coming back from it is no jump.
    r = kr::decide(p, frame(2, 300, 300, 50, 50, 0.1), s);
    expect(kr::decide(p, frame(3, 101, 100, 50, 50), r.next), Reason::kBoxMargin, {85, 84, 82, 82}, 3, "back from a doubtful box");
    // The jump is measured in the full frame: a crop that follows does not hide it.
    kr::FrameInput moved = frame(2, 100, 100, 50, 50);
    moved.crop.x += 500;
    moved.detection_x += 500;
    expect(kr::decide(p, moved, s), Reason::kWholeCropJump, kWhole, 0, "crop moved with the box");
    p.max_jump_px = 0;
    expect(kr::decide(p, moved, s), Reason::kBoxMargin, {84, 84, 82, 82}, 2, "check off");
}

void test_hold()
{
    kr::Params p;
    p.on_no_detection = p.on_low_confidence = p.on_jump = Policy::kHoldPrevious;
    p.hold_max_frames = 2;
    const kr::FrameInput doubtful = frame(11, 100, 100, 50, 50, 0.1);
    expect(once(p, doubtful), Reason::kWholeCropLowConfidence, kWhole, 0, "nothing to hold yet");

    const kr::State s = once(p, frame(10, 100, 100, 50, 50)).next;
    kr::Result r = kr::decide(p, doubtful, s);
    expect(r, Reason::kHeldLowConfidence, {84, 84, 82, 82}, 10, "held frame 1");
    r = kr::decide(p, doubtful, r.next);
    expect(r, Reason::kHeldLowConfidence, {84, 84, 82, 82}, 10, "held frame 2");
    r = kr::decide(p, doubtful, r.next);
    expect(r, Reason::kWholeCropLowConfidence, kWhole, 0, "hold ran out");
    r = kr::decide(p, frame(14, 100, 100, 50, 50), r.next);
    expect(kr::decide(p, doubtful, r.next), Reason::kHeldLowConfidence, {84, 84, 82, 82}, 14, "a trusted box renews the hold");

    // Held at the same place in the full frame, so it moves within a moved crop.
    kr::FrameInput shifted = doubtful;
    shifted.crop.x += 90;
    expect(kr::decide(p, shifted, s), Reason::kHeldLowConfidence, {0, 84, 76, 82}, 10, "held in a moved crop, clipped");
    shifted.crop.x += 200;
    expect(kr::decide(p, shifted, s), Reason::kWholeCropLowConfidence, kWhole, 0, "held region outside the crop");

    // Held whole while the crop moves: the place moves against the crop, the size stays.
    shifted = doubtful;
    shifted.crop.x += 30;
    shifted.crop.y -= 12;
    expect(kr::decide(p, shifted, s), Reason::kHeldLowConfidence, {54, 96, 82, 82}, 10, "held in the full frame");
    // The region is held before clipping: what the first crop cut off comes back.
    const kr::State cut = once(p, frame(10, 0, 100, 50, 50)).next;
    expect(kr::decide(p, doubtful, cut), Reason::kHeldLowConfidence, {0, 84, 66, 82}, 10, "held region clipped");
    shifted = doubtful;
    shifted.crop.x -= 40;
    expect(kr::decide(p, shifted, cut), Reason::kHeldLowConfidence, {24, 84, 82, 82}, 10, "held region unclipped again");
    // The grid belongs to the crop, so a held region is snapped anew in each crop.
    kr::Params grid = p;
    grid.snap_px = 32;
    expect(kr::decide(grid, doubtful, s), Reason::kHeldLowConfidence, {64, 64, 128, 128}, 10, "held and snapped");
    shifted = doubtful;
    shifted.crop.x -= 12;
    shifted.crop.y -= 12;
    expect(kr::decide(grid, shifted, s), Reason::kHeldLowConfidence, {96, 96, 96, 96}, 10, "snapped anew in a moved crop");

    kr::FrameInput none = doubtful;
    none.has_detection = false;
    expect(kr::decide(p, none, s), Reason::kHeldNoDetection, {84, 84, 82, 82}, 10, "held without a detection");
    expect(kr::decide(p, frame(11, 200, 100, 50, 50), s), Reason::kHeldJump, {84, 84, 82, 82}, 10, "held over a jump");

    // Blank frames count towards the limit and keep nothing.
    kr::FrameInput blank;
    r = kr::decide(p, blank, s);
    expect(r, Reason::kNoCrop, {0, 0, 0, 0}, 0, "blank during a hold");
    r = kr::decide(p, blank, r.next);
    expect(kr::decide(p, doubtful, r.next), Reason::kWholeCropLowConfidence, kWhole, 0, "blank frames used up the hold");
    // A box with unusable numbers never holds.
    kr::FrameInput broken = doubtful;
    broken.detection_w = 0.0;
    expect(kr::decide(p, broken, s), Reason::kWholeCropInvalidDetection, kWhole, 0, "invalid box is not held");
}

void test_validate()
{
    std::string error;
    kr::Params p;
    check(kr::validate(p, &error), "defaults are valid");
    p.hold_max_frames = 3;
    check(!kr::validate(p, &error), "hold frames without a hold policy refused");
    p.on_jump = Policy::kHoldPrevious;
    check(kr::validate(p, &error), "hold frames with a hold policy");
    p.min_confidence = std::numeric_limits<double>::quiet_NaN();
    check(!kr::validate(p, &error), "NaN min_confidence refused");
}

void test_fill()
{
    const int w = 7, h = 5;
    const std::size_t pitch = 9;
    for (const Rect& kept : {Rect{2, 1, 3, 2}, Rect{0, 0, 7, 5}, Rect{0, 0, 1, 1}, Rect{6, 4, 1, 1}}) {
        std::vector<uint8_t> pixels(pitch * h);
        for (std::size_t i = 0; i < pixels.size(); ++i) {
            pixels[i] = static_cast<uint8_t>(i);
        }
        const std::vector<uint8_t> before = pixels;
        kr::fill_outside(pixels.data(), pitch, w, h, kept, 223);
        bool ok = true;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < static_cast<int>(pitch); ++x) {
                const std::size_t i = static_cast<std::size_t>(y) * pitch + static_cast<std::size_t>(x);
                const bool inside = x >= kept.x && x < kept.x + kept.w && y >= kept.y && y < kept.y + kept.h;
                ok = ok && pixels[i] == (x >= w || inside ? before[i] : 223);
            }
        }
        check(ok, "fill_outside keeps exactly the region and the row padding");
    }
}

const char* kMetaHeader =
    "recording_frame_id,has_detection,blank_frame,detection_confidence,crop_x,crop_y,crop_w,crop_h,"
    "detection_x,detection_y,detection_w,detection_h,crop_video_frame_index,crop_rect_valid\n";

void test_crop_meta_reader()
{
    std::istringstream in(std::string(kMetaHeader) +
                          "1,1,0,0.770996,36,1009,384,384,158.295,1130.41,140.009,142.762,0,1\n"
                          "2,0,1,0,0,0,0,0,0,0,0,0,1,0\n");
    kr::CropMetaReader reader(in);
    kr::CropMetaRow row;
    check(reader.next(&row) && row.input.recording_frame_id == 1 && !row.blank_frame, "first row");
    // x 122.295..262.304, y 121.41..264.172 in the crop.
    const kr::Result r = once(kr::Params{}, row.input);
    expect(r, Reason::kBoxMargin, {106, 105, 173, 176}, 1, "a real row");
    check(kr::record_row(1, row.crop_video_frame_index, r) == "1,0,106,105,173,176,box_margin,1", "record row text");
    check(reader.next(&row) && row.blank_frame && !row.input.crop_valid, "blank row");
    check(!reader.next(&row), "end of file");

    const auto refused = [](const std::string& body) {
        try {
            std::istringstream bad(body);
            kr::CropMetaReader bad_reader(bad);
            kr::CropMetaRow bad_row;
            while (bad_reader.next(&bad_row)) {
            }
            return false;
        } catch (const std::exception&) {
            return true;
        }
    };
    check(refused("recording_frame_id,crop_x\n1,2\n"), "missing columns refused");
    check(refused(std::string(kMetaHeader) + "1,1,0,0.7,36,1009,384,384,158,1130,140,142,5,1\n"), "index not from 0 refused");
    check(refused(std::string(kMetaHeader) + "1,1,0,0.7,36,1009,384,384,158,1130,140,142,0\n"), "short row refused");
    check(refused(std::string(kMetaHeader) + "1,1,0,0.7,36,1009,384,384,x,1130,140,142,0,1\n"), "non-number refused");
    check(refused(std::string(kMetaHeader) + "1,1,0,0.7,-1,1009,384,384,158,1130,140,142,0,1\n"), "negative crop origin refused");
}

// Orange's own reader, the generated reader and the fixture's verdict agree.
void test_documents(const fs::path& root)
{
    int seen = 0;
    for (const char* verdict : {"valid", "invalid"}) {
        const bool valid = std::string(verdict) == "valid";
        for (const auto& entry : fs::directory_iterator(root / verdict)) {
            const std::string name = entry.path().filename().string();
            std::ifstream in(entry.path());
            const nlohmann::json doc = nlohmann::json::parse(in);
            std::string error;
            if (name.rfind("fill_", 0) == 0) {
                orange::outputs::gen::crop_outside_fill_v1::OrangeCropOutsideFillV1 generated;
                check(orange::outputs::gen::crop_outside_fill_v1::parse(doc, &generated, &error) == valid,
                      "generated reader on " + name + ": " + error);
                bool accepted = true;
                try {
                    check(kr::to_json(kr::parse_outside_fill(doc)) == doc, "round trip of " + name);
                } catch (const std::exception&) {
                    accepted = false;
                }
                check(accepted == valid, "parse_outside_fill on " + name);
                ++seen;
            } else if (name.rfind("row_", 0) == 0) {
                orange::outputs::gen::crop_kept_region_v1::OrangeCropKeptRegionV1 generated;
                check(orange::outputs::gen::crop_kept_region_v1::parse(doc, &generated, &error) == valid,
                      "generated reader on " + name + ": " + error);
                ++seen;
            } else if (name.rfind("counts_", 0) == 0) {
                orange::outputs::gen::external_recorder_outside_fill_v1::OrangeExternalRecorderOutsideFillV1 generated;
                check(orange::outputs::gen::external_recorder_outside_fill_v1::parse(doc, &generated, &error) == valid,
                      "generated reader on " + name + ": " + error);
                ++seen;
            }
        }
    }
    check(seen >= 20, "fixtures found: " + std::to_string(seen));
}

// Every reason the rule can give is one the row schema accepts, under the
// header's column names.
void test_reasons_match_schema()
{
    const std::vector<std::string> names = orange::outputs::split_csv_row(kr::kRecordHeader);
    for (uint32_t i = 0; i <= static_cast<uint32_t>(Reason::kHeldJump); ++i) {
        kr::Result r;
        r.reason = static_cast<Reason>(i);
        const std::string reason = kr::reason_name(r.reason);
        if (reason != "no_crop") {
            r.kept = kWhole;
        }
        if (reason == "box_margin" || reason.rfind("held_", 0) == 0) {
            r.source_recording_frame_id = 4;
        }
        const std::vector<std::string> cells = orange::outputs::split_csv_row(kr::record_row(5, 4, r));
        check(cells.size() == names.size(), "row and header have the same columns");
        nlohmann::json doc = nlohmann::json::object();
        for (std::size_t c = 0; c < names.size() && c < cells.size(); ++c) {
            doc[names[c]] = names[c] == "kept_reason" ? nlohmann::json(cells[c]) : nlohmann::json(std::stoull(cells[c]));
        }
        orange::outputs::gen::crop_kept_region_v1::OrangeCropKeptRegionV1 generated;
        std::string error;
        check(orange::outputs::gen::crop_kept_region_v1::parse(doc, &generated, &error), reason + ": " + error);
    }
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::cerr << "usage: crop_kept_region_tests <tools/fixtures/crop_kept_region_v1>\n";
        return 2;
    }
    test_box_and_rounding();
    test_clipping();
    test_snapping();
    test_no_crop_and_no_detection();
    test_unusable_numbers();
    test_confidence();
    test_jump();
    test_hold();
    test_validate();
    test_fill();
    test_crop_meta_reader();
    test_documents(argv[1]);
    test_reasons_match_schema();
    test_summary_counts();
    std::cout << "crop_kept_region_tests: " << (failures == 0 ? "PASS" : "FAIL") << " (" << failures << " failures)\n";
    return failures == 0 ? 0 : 1;
}
