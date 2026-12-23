// src/crop_kept_region_record.h
//
// DRAFT output names for the kept-region rule (crop_kept_region.h): the
// declaration written once (docs/schemas/orange_crop_outside_fill_v1.schema.json),
// the per-frame columns (docs/schemas/orange_crop_kept_region_v1.schema.json),
// the counts in the recorder summary
// (docs/schemas/orange_external_recorder_outside_fill_v1.schema.json)
// and the reader of the crop_meta.csv rows the rule needs. Not agreed with
// Palette; no recording writes them. Today's only writer is the recorder's
// offline re-encode.
#pragma once

#include "crop_kept_region.h"
#include "json.hpp"
#include "outputs/common/csv.h"

#include <array>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <istream>
#include <stdexcept>
#include <string>
#include <vector>

namespace orange::crop_kept_region {

inline constexpr const char* kOutsideFillSchemaId = "orange.crop_outside_fill";
inline constexpr int kOutsideFillSchemaVersion = 1;
inline constexpr const char* kOutsideFillSummarySchemaId = "orange.external_recorder.outside_fill";
inline constexpr int kOutsideFillSummarySchemaVersion = 1;

// Statements for readers, each with one allowed value.
inline constexpr const char* kOutsidePixels = "not_camera_data";
inline constexpr const char* kDecodedOutsideValues = "not_guaranteed_equal_to_fill_luma";

// Encoder profile names of a crop stream with this mode: not the ordinary crop
// names with a suffix, so that a prefix match cannot take one for the other.
inline constexpr const char* kLosslessProfileName = "external_crop_outside_fill_hevc_lossless_gop1";
inline constexpr const char* kCqpProfileName = "external_crop_outside_fill_hevc_cqp_gop1";

// Join keys (as in crop_meta.csv), then the six drafted columns.
inline constexpr const char* kRecordHeader =
    "recording_frame_id,crop_video_frame_index,"
    "kept_x,kept_y,kept_w,kept_h,kept_reason,kept_source_recording_frame_id";

inline std::string record_row(uint64_t recording_frame_id, uint64_t crop_video_frame_index, const Result& r)
{
    std::string row = std::to_string(recording_frame_id);
    row += ',';
    row += std::to_string(crop_video_frame_index);
    for (const int value : {r.kept.x, r.kept.y, r.kept.w, r.kept.h}) {
        row += ',';
        row += std::to_string(value);
    }
    row += ',';
    row += reason_name(r.reason);
    row += ',';
    row += std::to_string(r.source_recording_frame_id);
    return row;
}

// Where the detector's identity is, in the same start snapshot.
inline constexpr const char* kBoxModel = "models.<serial>.detect";

// The declared mode: the rule's parameters, what the box is meant to hold, and
// the grey.
struct OutsideFill {
    Params params;
    std::string box_encloses;  // head_and_swim_bladder | whole_larva; no default
    int fill_luma = 0;
    std::string fill_source;  // fixed | empty_background_median | measured
};

inline nlohmann::json to_json(const OutsideFill& d)
{
    const Params& p = d.params;
    return {{"schema_id", kOutsideFillSchemaId},
            {"schema_version", kOutsideFillSchemaVersion},
            {"rule_version", kRuleVersion},
            {"box_source", "selected_detection_same_frame"},
            {"box_encloses", d.box_encloses},
            {"box_model", kBoxModel},
            {"margin_px", p.margin_px},
            {"snap_px", p.snap_px},
            {"min_confidence", p.min_confidence},
            {"max_jump_px", p.max_jump_px},
            {"on_no_detection", policy_name(p.on_no_detection)},
            {"on_low_confidence", policy_name(p.on_low_confidence)},
            {"on_jump", policy_name(p.on_jump)},
            {"hold_max_frames", p.hold_max_frames},
            {"fill_luma", d.fill_luma},
            {"fill_source", d.fill_source},
            {"blank_frames", "unfilled_black"},
            {"outside_pixels", kOutsidePixels},
            {"decoded_outside_values", kDecodedOutsideValues}};
}

// Pictures per kept_reason. Every reason is written, also when it is 0; the
// sum is the number of pictures.
class ReasonCounts {
public:
    void add(Reason reason) { ++counts_[static_cast<std::size_t>(reason)]; }

    uint64_t total() const
    {
        uint64_t sum = 0;
        for (const uint64_t n : counts_) {
            sum += n;
        }
        return sum;
    }

    nlohmann::json to_json() const
    {
        nlohmann::json out = nlohmann::json::object();
        for (std::size_t i = 0; i < counts_.size(); ++i) {
            out[reason_name(static_cast<Reason>(i))] = counts_[i];
        }
        return out;
    }

private:
    std::array<uint64_t, static_cast<std::size_t>(Reason::kHeldJump) + 1> counts_{};
};

// The recorder summary's outside_fill block.
inline nlohmann::json summary_json(const OutsideFill& d, const ReasonCounts& counts)
{
    return {{"schema_id", kOutsideFillSummarySchemaId},
            {"schema_version", kOutsideFillSummarySchemaVersion},
            {"rule_version", kRuleVersion},
            {"fill_luma", d.fill_luma},
            {"outside_pixels", kOutsidePixels},
            {"frame_count", counts.total()},
            {"kept_reason_counts", counts.to_json()}};
}

// Strict: every key present, none unknown, all in range. Throws otherwise.
inline OutsideFill parse_outside_fill(const nlohmann::json& doc)
{
    const auto bad = [](const std::string& what) { throw std::runtime_error("outside_fill: " + what); };
    if (!doc.is_object()) {
        bad("not an object");
    }
    const auto integer = [&](const char* key) {
        const auto it = doc.find(key);
        if (it == doc.end() || !it->is_number_integer() || *it < 0 || *it > 1000000) {
            bad(std::string(key) + " must be an integer from 0 to 1000000");
        }
        return it->get<int>();
    };
    const auto policy = [&](const char* key) {
        const auto it = doc.find(key);
        Policy value = Policy::kWholeCrop;
        if (it == doc.end() || !it->is_string() || !parse_policy(it->get<std::string>(), &value)) {
            bad(std::string(key) + " must be whole_crop or hold_previous");
        }
        return value;
    };
    OutsideFill d;
    Params& p = d.params;
    p.margin_px = integer("margin_px");
    p.snap_px = integer("snap_px");
    p.max_jump_px = integer("max_jump_px");
    p.hold_max_frames = integer("hold_max_frames");
    const auto confidence = doc.find("min_confidence");
    if (confidence == doc.end() || !confidence->is_number()) {
        bad("min_confidence must be a number");
    }
    p.min_confidence = confidence->get<double>();
    p.on_no_detection = policy("on_no_detection");
    p.on_low_confidence = policy("on_low_confidence");
    p.on_jump = policy("on_jump");
    std::string error;
    if (!validate(p, &error)) {
        bad(error);
    }
    d.fill_luma = integer("fill_luma");
    if (d.fill_luma > 255) {
        bad("fill_luma must be 0..255");
    }
    const auto encloses = doc.find("box_encloses");
    if (encloses == doc.end() || !encloses->is_string()) {
        bad("box_encloses must be a string");
    }
    d.box_encloses = encloses->get<std::string>();
    if (d.box_encloses != "head_and_swim_bladder" && d.box_encloses != "whole_larva") {
        bad("unknown box_encloses '" + d.box_encloses + "'");
    }
    const auto source = doc.find("fill_source");
    if (source == doc.end() || !source->is_string()) {
        bad("fill_source must be a string");
    }
    d.fill_source = source->get<std::string>();
    if (d.fill_source != "fixed" && d.fill_source != "empty_background_median" && d.fill_source != "measured") {
        bad("unknown fill_source '" + d.fill_source + "'");
    }
    // The constants and any unknown key: the document must be what to_json writes.
    if (to_json(d) != doc) {
        bad("unknown key, or a constant (schema, rule_version, box_source, box_model, blank_frames, the statements) this build does not have");
    }
    return d;
}

struct CropMetaRow {
    FrameInput input;
    uint64_t crop_video_frame_index = 0;
    bool blank_frame = false;
};

// Rows of a Cam<serial>_crop_meta.csv in file order. Throws on a missing
// column, a malformed row, or a crop_video_frame_index that is not 0, 1, 2, ...
class CropMetaReader {
public:
    explicit CropMetaReader(std::istream& in) : in_(in)
    {
        std::string line;
        if (!std::getline(in_, line)) {
            throw std::runtime_error("crop metadata is empty");
        }
        header_ = outputs::split_csv_row(line);
        for (std::size_t i = 0; i < kColumnCount; ++i) {
            column_[i] = outputs::csv_column(header_, kColumns[i]);
            if (column_[i] == static_cast<std::size_t>(-1)) {
                throw std::runtime_error(std::string("crop metadata has no column ") + kColumns[i]);
            }
        }
    }

    bool next(CropMetaRow* row)
    {
        std::string line;
        if (!std::getline(in_, line)) {
            return false;
        }
        std::string error;
        if (!outputs::parse_csv_row(line, &fields_, &error) || fields_.size() != header_.size()) {
            fail("malformed row");
        }
        FrameInput& in = row->input;
        in.recording_frame_id = integer(0);
        row->crop_video_frame_index = integer(1);
        if (row->crop_video_frame_index != rows_) {
            fail("crop_video_frame_index is not contiguous from 0");
        }
        in.has_detection = integer(2) != 0;
        row->blank_frame = integer(3) != 0;
        in.crop_valid = integer(4) != 0;
        in.crop = Rect{static_cast<int>(integer(5)), static_cast<int>(integer(6)),
                       static_cast<int>(integer(7)), static_cast<int>(integer(8))};
        in.detection_x = number(9);
        in.detection_y = number(10);
        in.detection_w = number(11);
        in.detection_h = number(12);
        in.detection_confidence = number(13);
        ++rows_;
        return true;
    }

private:
    static constexpr std::size_t kColumnCount = 14;
    static constexpr const char* kColumns[kColumnCount] = {
        "recording_frame_id", "crop_video_frame_index", "has_detection", "blank_frame",
        "crop_rect_valid", "crop_x", "crop_y", "crop_w", "crop_h",
        "detection_x", "detection_y", "detection_w", "detection_h", "detection_confidence"};

    [[noreturn]] void fail(const std::string& what) const
    {
        throw std::runtime_error("crop metadata row " + std::to_string(rows_) + ": " + what);
    }

    const std::string& text(std::size_t i) const { return fields_[column_[i]]; }

    uint64_t integer(std::size_t i) const
    {
        uint64_t value = 0;
        const std::string& t = text(i);
        const auto parsed = std::from_chars(t.data(), t.data() + t.size(), value);
        if (t.empty() || parsed.ec != std::errc() || parsed.ptr != t.data() + t.size()) {
            fail(std::string(kColumns[i]) + " is not a non-negative integer: '" + t + "'");
        }
        return value;
    }

    double number(std::size_t i) const
    {
        const std::string& t = text(i);
        char* end = nullptr;
        const double value = std::strtod(t.c_str(), &end);
        if (t.empty() || end != t.c_str() + t.size()) {
            fail(std::string(kColumns[i]) + " is not a number: '" + t + "'");
        }
        return value;
    }

    std::istream& in_;
    std::vector<std::string> header_;
    std::vector<std::string> fields_;
    std::size_t column_[kColumnCount] = {};
    uint64_t rows_ = 0;
};

}  // namespace orange::crop_kept_region
