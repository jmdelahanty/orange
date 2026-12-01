#include "yolo_event_log.h"
#include "event_log_reader.h"
#include "orange_outputs/orange_yolo_event_v3.h"
#include "orange_outputs/orange_yolo_event_v5.h"
#include "target_filter_config.h"
#include "timing/log_writer.h"
#include "timing/clock.h"
#include "event_log_format.h"
#include "model_identity.h"
#include "yolo_spatial_mask.h"

#include "fsuid_guard.h"
#include "json.hpp"
#include "project.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <utility>

namespace yolo_event_log {

namespace {

uint64_t epoch_time_us()
{
    return orange::timing::realtime_now_us();
}

uint64_t steady_time_us()
{
    return orange::timing::monotonic_now_us();
}

}  // namespace

YoloEventLogger::YoloEventLogger(const std::string& camera_serial,
                                 int camera_id,
                                 const std::string& worker_name)
    : camera_serial_(camera_serial),
      camera_id_(camera_id),
      worker_name_(worker_name),
      running_(true) {
    thread_ = std::thread(&YoloEventLogger::ThreadMain, this);
    orange::timing::LogWriter::Instance().RegisterFlusher(
        this, [this](std::chrono::milliseconds timeout, const std::string& seal_folder) {
            return Flush(timeout, seal_folder);
        });
}

YoloEventLogger::~YoloEventLogger() {
    Stop();
}

void YoloEventLogger::Stop() {
    orange::timing::LogWriter::Instance().UnregisterFlusher(this);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            return;
        }
        running_ = false;
    }
    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

void YoloEventLogger::Close() {
    Event event;
    event.type = EventType::kClose;
    EnqueueEvent(std::move(event));
}

void YoloEventLogger::Enqueue(YoloResultRecord record) {
    if (record.recording_folder.empty()) {
        return;
    }
    Event event;
    event.type = EventType::kYoloResult;
    event.result = std::move(record);
    EnqueueEvent(std::move(event));
}

bool YoloEventLogger::FlushThrough(const std::string& folder, uint64_t last_id,
                                 std::chrono::milliseconds timeout) {
    if (folder.empty() || last_id == 0 || timeout.count() <= 0) return false;
    Event event;
    event.type = EventType::kFlushThrough;
    event.result.recording_folder = folder;
    event.result.recording_frame_id = last_id;
    event.deadline = std::chrono::steady_clock::now() + timeout;
    const auto deadline = event.deadline;
    event.completion = std::make_shared<std::promise<bool>>();
    auto result = event.completion->get_future();
    if (!EnqueueEvent(std::move(event))) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (running_ || !cv_.wait_until(lock, deadline, [&] { return writer_finished_; })) return false;
        const auto found = last_written_by_folder_.find(folder);
        return found != last_written_by_folder_.end() && found->second >= last_id && !failed_folders_.count(folder);
    }
    return result.wait_until(deadline) == std::future_status::ready && result.get();
}

bool YoloEventLogger::Flush(std::chrono::milliseconds timeout, const std::string& seal_folder) {
    Event event;
    event.type = EventType::kFlush;
    event.seal_folder = seal_folder;
    event.completion = std::make_shared<std::promise<bool>>();
    auto result = event.completion->get_future();
    {
        // A barrier is never dropped for a full queue.
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            return true;  // the writer has stopped: its file is closed
        }
        queue_.push_back(std::move(event));
    }
    cv_.notify_all();
    return result.wait_for(timeout) == std::future_status::ready && result.get();
}

bool YoloEventLogger::EnqueueEvent(Event&& event) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) {
        return false;
    }
    if (queue_.size() >= kMaxQueue) {
        dropped_++;
        return false;
    }
    queue_.push_back(std::move(event));
    cv_.notify_one();
    return true;
}

std::string YoloEventLogger::RecordingIdFromFolder(const std::string& folder) {
    try {
        return std::filesystem::path(folder).filename().string();
    } catch (...) {
        const size_t pos = folder.find_last_of('/');
        return pos == std::string::npos ? folder : folder.substr(pos + 1);
    }
}

void YoloEventLogger::OpenFile(const std::string& folder) {
    if (folder.empty()) {
        return;
    }
    orange::ScopedFsuid fsuid_guard;
    (void)fsuid_guard;
    make_folder(folder);
    current_folder_ = folder;
    recording_id_ = RecordingIdFromFolder(folder);
    file_path_ = current_folder_ + "/Cam" + camera_serial_ + "_yolo_events.jsonl";
    bool sealed = false;
    for (const std::string& sealed_folder : sealed_folders_) {
        sealed = sealed || orange::timing::LogWriter::PathUnder(file_path_, sealed_folder);
    }
    if (sealed) {
        // Finalize already digested this folder: a late row must not change
        // the sealed file.
        std::cerr << "[YOLO_EVENT_LOG] " << worker_name_ << " not reopening " << file_path_
                  << " (folder sealed by finalize)" << std::endl;
        current_folder_.clear();
        recording_id_.clear();
        file_path_.clear();
        return;
    }

    const bool first_open = opened_folders_.insert(current_folder_).second;
    const auto mode = std::ios::out | (first_open ? std::ios::trunc : std::ios::app);
    orange::timing::WrittenFileDigestRegistry::Instance().Opened(file_path_);
    orange::timing::RunningFileDigest& digest = digests_by_folder_[current_folder_];
    if (first_open) {
        digest.Reset();
    } else {
        // Appending: the hash continues only if the file is still what was hashed.
        std::error_code ec;
        const auto size = std::filesystem::file_size(file_path_, ec);
        if (ec || size != digest.bytes()) digest.Fail("file changed while closed");
    }
    file_.open(file_path_, mode);
    if (!file_) {
        digest.Fail("open failed");
        failed_folders_.insert(folder);
        std::cerr << "[YOLO_EVENT_LOG] " << worker_name_
                  << " failed to open " << file_path_ << std::endl;
        current_folder_.clear();
        recording_id_.clear();
        file_path_.clear();
        return;
    }
    std::cout << "[YOLO_EVENT_LOG] " << worker_name_
              << " logging to " << file_path_ << std::endl;
}

void YoloEventLogger::CloseFile() {
    if (file_.is_open()) {
        file_.close();
        orange::timing::RunningFileDigest& digest = digests_by_folder_[current_folder_];
        if (file_.fail()) {
            failed_folders_.insert(current_folder_);
            digest.Fail("flush or close failed");
        }
        orange::timing::WrittenFileDigestRegistry::Instance().Closed(digest.Freeze(file_path_, worker_name_));
    }
    current_folder_.clear();
    recording_id_.clear();
    file_path_.clear();
}

void YoloEventLogger::RotateIfNeeded(const std::string& folder) {
    if (folder == current_folder_ && file_.is_open()) {
        return;
    }
    CloseFile();
    OpenFile(folder);
}

namespace {

nlohmann::json spatial_mask_policy_json(const YoloResultRecord& record)
{
    // A record without the worker's policy (the worker always attaches one; tests
    // and synthetic emitters may not) logs the default off policy, written by the
    // same generated writer as every other policy.
    nlohmann::json spatial_mask = record.spatial_mask.policy
        ? *record.spatial_mask.policy
        : orange::analytics_mask::policy_to_json(orange::analytics_mask::Policy{});
    spatial_mask["policy_generation"] = record.spatial_mask.policy_generation;
    return spatial_mask;
}

}  // namespace

namespace ev = orange::outputs::gen::yolo_event_v3;
namespace ev4 = orange::outputs::gen::yolo_event_v5;  // the filter blocks, unchanged from v4

namespace {

// v5 (2026-12-01): a v5 line is the v3 line with schema_version 5, its
// spatial_mask block in the policy's record version (1 off, 2 active), and the
// target filter blocks when the filter is on; header and policy lines are
// checked against the v5 schema before they are written. (v4, the same without
// policy v2, is never written.)
ev4::OrangeYoloEventV5TargetFilterPolicyBlock target_filter_block(const YoloResultRecord& r)
{
    namespace tf = orange::target_filter;
    const tf::Config& c = r.target_filter_config;
    const tf::Params a = tf::apply(c, r.target_filter_pixels_per_mm);
    ev4::OrangeYoloEventV5TargetFilterPolicyBlock b;
    b.mode = tf::mode_to_string(c.mode);
    b.policy_generation = r.spatial_mask.policy_generation;
    b.config_digest = tf::config_digest(c);
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(tf::config_hash_u64(c)));
    b.config_hash_hex = hex;
    b.parameters.gate_min_mm = static_cast<std::uint64_t>(c.gate_min_mm);
    b.parameters.max_speed_mm_per_s = static_cast<std::uint64_t>(c.max_speed_mm_per_s);
    b.parameters.relocate_persist_ms = static_cast<std::uint64_t>(c.relocate_persist_ms);
    b.parameters.relocate_cluster_mm = static_cast<std::uint64_t>(c.relocate_cluster_mm);
    b.parameters.candidate_gap_ms = static_cast<std::uint64_t>(c.candidate_gap_ms);
    b.parameters.acquire_persist_ms = static_cast<std::uint64_t>(c.acquire_persist_ms);
    b.parameters.hold_ms = static_cast<std::uint64_t>(c.hold_ms);
    b.registration_id = r.target_filter_registration_id;
    b.pixels_per_mm = r.target_filter_pixels_per_mm;
    b.applied.gate_min_px = a.gate_min_px;
    b.applied.max_speed_px_per_ms = a.max_speed_px_per_ms;
    b.applied.cluster_px = a.cluster_px;
    b.applied.candidate_gap_ns = static_cast<std::uint64_t>(a.candidate_gap_ns);
    b.applied.relocate_persist_ns = static_cast<std::uint64_t>(a.relocate_persist_ns);
    b.applied.acquire_persist_ns = static_cast<std::uint64_t>(a.acquire_persist_ns);
    b.applied.hold_ns = static_cast<std::uint64_t>(a.hold_ns);
    return b;
}

const char* target_state_name(uint32_t state)
{
    static const char* names[] = {"disabled", "acquiring", "fresh", "relocated", "held", "lost"};
    return state < 6 ? names[state] : "unavailable";
}

const char* target_decision_name(uint32_t decision)
{
    static const char* names[] = {"no_box", "accepted", "rejected", "relocated", "acquired"};
    return decision < 5 ? names[decision] : "no_box";
}

ev4::OrangeYoloEventV5YoloResultTargetFilter target_filter_frame(const YoloResultRecord& r)
{
    using event_log_format::round_confidence;
    using event_log_format::round_px;
    namespace tf = orange::target_filter;
    ev4::OrangeYoloEventV5YoloResultTargetFilter out;
    out.policy_generation = r.spatial_mask.policy_generation;
    if (!r.target_filter_output_valid) {
        out.state = "unavailable";
        out.decision = "no_box";
        out.rejected_this_frame = false;
        return out;
    }
    const tf::FrameOutput& o = r.target_filter_output;
    out.state = target_state_name(o.state);
    out.decision = target_decision_name(o.decision);
    out.rejected_this_frame = o.rejected_this_frame != 0;
    const double ppmm = r.target_filter_pixels_per_mm;
    if (ppmm > 0.0 && o.distance_px >= 0.0f && o.gate_radius_px >= 0.0f) {
        out.distance_mm = round_px(o.distance_px / ppmm);
        out.gate_radius_mm = round_px(o.gate_radius_px / ppmm);
    }
    const auto state = static_cast<tf::State>(o.state);
    if (state == tf::State::kFresh || state == tf::State::kRelocated ||
        state == tf::State::kHeld || state == tf::State::kLost) {
        ev4::OrangeYoloEventV5YoloResultTargetFilterPublished p;
        p.x_px = round_px(o.box_x);
        p.y_px = round_px(o.box_y);
        p.width_px = round_px(o.box_w);
        p.height_px = round_px(o.box_h);
        p.confidence = round_confidence(o.box_conf);
        p.source_stream_frame_id = o.source_stream_frame_id;
        p.source_recording_frame_id = o.source_recording_frame_id;
        p.source_camera_timestamp_ns = static_cast<std::uint64_t>(o.source_t_ns > 0 ? o.source_t_ns : 0);
        p.age_ns = static_cast<std::uint64_t>(o.age_ns > 0 ? o.age_ns : 0);
        out.published = p;
    }
    return out;
}

// The v3 line as v5: schema_version 5 and the spatial_mask block back in its
// record version; the caller adds the filter blocks.
nlohmann::json as_v5(nlohmann::json line, const nlohmann::json& policy_json)
{
    line["schema_version"] = 5;
    if (line.contains("spatial_mask") && line["spatial_mask"].is_object() &&
        line["spatial_mask"].contains("schema_id") && policy_json.is_object()) {
        line["spatial_mask"]["schema_version"] = policy_json.value("schema_version", 1);
    }
    return line;
}

bool spatial_mask_active(const YoloResultRecord& record)
{
    return record.spatial_mask.policy && record.spatial_mask.policy->is_object() &&
           record.spatial_mask.policy->value("mode", std::string("off")) != "off";
}

}  // namespace

int YoloEventLogger::LineVersion(const YoloResultRecord& record) const
{
    const auto it = line_version_by_folder_.find(record.recording_folder);
    return it == line_version_by_folder_.end() ? 3 : it->second;
}

// The spatial-mask policy block, checked against the schema (its runtime-policy keys are open in
// v3 and kept verbatim). A policy the schema refuses is reported and its line not written.
template <class Block>
bool spatial_mask_block(const YoloResultRecord& record, Block* block, std::string* error)
{
    // The v3 struct carries the block's keys verbatim; a v2 policy (v5 log) is
    // carried with its version set back by as_v5 and checked against v5.
    nlohmann::json policy = spatial_mask_policy_json(record);
    if (policy.is_object()) policy["schema_version"] = 1;
    return ev::parse(policy, block, error, "/spatial_mask");
}

void YoloEventLogger::WriteLine(const nlohmann::json& line, const YoloResultRecord& record)
{
    const std::string text = line.dump();
    file_ << text << '\n';
    orange::timing::RunningFileDigest& digest = digests_by_folder_[current_folder_];
    if (!file_) {
        failed_folders_.insert(record.recording_folder);
        digest.Fail("write failed");
        return;
    }
    // Hashed and counted as written, so finalize need not re-read the log.
    digest.Append(text);
    digest.Append("\n", 1);
    event_log_reader::tally_event_line(event_log_reader::EventLogProduct::kDetections, text, &digest.tally());
}

void YoloEventLogger::RefuseLine(const char* kind, const std::string& error, const YoloResultRecord& record)
{
    std::cerr << "[YoloEventLog] " << camera_serial_ << " " << kind
              << " line not written, it does not match orange.yolo_event v" << LineVersion(record)
              << ": " << error << std::endl;
    failed_folders_.insert(record.recording_folder);
}

void YoloEventLogger::WriteSessionHeaderIfNeeded(const YoloResultRecord& record)
{
    if (!header_written_folders_.insert(record.recording_folder).second) {
        return;
    }
    // The folder's line version is fixed here: v5 only when the mask or the target filter
    // is on, so every other recording keeps the v3 log Palette already reads.
    line_version_by_folder_[record.recording_folder] =
        (record.target_filter_enabled || spatial_mask_active(record)) ? 5 : 3;
    last_target_filter_generation_by_folder_[record.recording_folder] = record.spatial_mask.policy_generation;
    // Model identity: the engine bytes hashed once per path (cached by
    // model_identity, already resolved by the recording snapshot) plus the
    // weights -> onnx chain from the engine manifest. Writer thread only.
    const bool real_engine = !record.engine_path.empty() && record.engine_path != "synthetic";
    const orange::model_identity::ModelIdentity identity =
        orange::model_identity::resolve_model_identity(real_engine ? record.engine_path : std::string());
    ev::OrangeYoloEventV3SessionHeader header;
    header.recording_id = recording_id_;
    header.camera_serial = camera_serial_;
    header.camera_id = camera_id_;
    header.worker = worker_name_;
    header.source_frame.width_px = static_cast<std::uint64_t>(record.source_width);
    header.source_frame.height_px = static_cast<std::uint64_t>(record.source_height);
    header.yolo.model_id = record.model_id;
    header.yolo.engine_path = record.engine_path;
    header.yolo.engine_sha256 = identity.engine_sha256;
    header.yolo.engine_bytes = identity.engine_bytes;
    header.yolo.weights_sha256 = identity.weights_sha256;
    header.yolo.onnx_sha256 = identity.onnx_sha256;
    header.yolo.engine_manifest_run_id = identity.run_id;
    header.yolo.gpu_id = record.gpu_id;
    header.yolo.detection_source = record.detection_source;
    header.yolo.synthetic_runtime_detection = record.synthetic_runtime_detection;
    header.citrus_live_ipc.queue_name = record.queue_name;
    header.citrus_live_ipc.enabled = record.ipc_enabled;
    last_policy_generation_by_folder_[record.recording_folder] = record.spatial_mask.policy_generation;
    std::string error;
    if (!spatial_mask_block(record, &header.spatial_mask, &error)) {
        RefuseLine("session_header", error, record);
        return;
    }
    if (LineVersion(record) == 5) {
        nlohmann::json line = as_v5(ev::to_json(header), spatial_mask_policy_json(record));
        if (record.target_filter_enabled) line["target_filter"] = ev4::to_json(target_filter_block(record));
        ev4::OrangeYoloEventV5 check;
        if (!ev4::parse(line, &check, &error)) {
            RefuseLine("session_header", error, record);
            return;
        }
        WriteLine(line, record);
        return;
    }
    WriteLine(ev::to_json(header), record);
}

void YoloEventLogger::WriteSpatialMaskPolicyIfChanged(const YoloResultRecord& record)
{
    uint64_t& last = last_policy_generation_by_folder_[record.recording_folder];
    if (last == record.spatial_mask.policy_generation) {
        return;
    }
    last = record.spatial_mask.policy_generation;
    ev::OrangeYoloEventV3SpatialMaskPolicy policy;
    policy.camera_serial = camera_serial_;
    policy.frame.recording_frame_id = record.recording_frame_id;
    std::string error;
    if (!spatial_mask_block(record, &policy.spatial_mask, &error)) {
        RefuseLine("spatial_mask_policy", error, record);
        return;
    }
    if (LineVersion(record) == 5) {
        nlohmann::json line = as_v5(ev::to_json(policy), spatial_mask_policy_json(record));
        ev4::OrangeYoloEventV5 check;
        if (!ev4::parse(line, &check, &error)) {
            RefuseLine("spatial_mask_policy", error, record);
            return;
        }
        WriteLine(line, record);
        return;
    }
    WriteLine(ev::to_json(policy), record);
}

void YoloEventLogger::WriteTargetFilterPolicyIfChanged(const YoloResultRecord& record)
{
    if (LineVersion(record) != 5 || !record.target_filter_enabled) {
        return;
    }
    uint64_t& last = last_target_filter_generation_by_folder_[record.recording_folder];
    if (last == record.spatial_mask.policy_generation) {
        return;
    }
    last = record.spatial_mask.policy_generation;
    ev4::OrangeYoloEventV5TargetFilterPolicy policy;
    policy.camera_serial = camera_serial_;
    policy.frame.recording_frame_id = record.recording_frame_id;
    policy.target_filter = target_filter_block(record);
    WriteLine(ev4::to_json(policy), record);
}

void YoloEventLogger::WriteResult(const YoloResultRecord& record) {
    if (record.recording_folder.empty()) {
        return;
    }
    RotateIfNeeded(record.recording_folder);
    if (!file_.is_open()) {
        return;
    }

    uint64_t& next_sequence = next_sequence_by_folder_[record.recording_folder];
    if (next_sequence == 0) {
        next_sequence = 1;
    }
    // Header and policy lines carry no event_sequence: the counter numbers
    // frame lines only (1..N), so readers that pair frame line i with crop
    // row i keep working once they skip the non-frame kinds.
    WriteSessionHeaderIfNeeded(record);
    WriteSpatialMaskPolicyIfChanged(record);
    WriteTargetFilterPolicyIfChanged(record);

    using event_log_format::round_confidence;
    using event_log_format::round_px;

    ev::OrangeYoloEventV3YoloResult line;
    line.event_sequence = next_sequence++;
    line.camera_serial = camera_serial_;
    line.frame.stream_frame_id = record.local_frame_id;
    line.frame.camera_frame_id = record.camera_frame_id;
    line.frame.recording_frame_id = record.recording_frame_id;
    line.frame.record_active = record.record_active;
    line.timestamps.camera_timestamp = record.camera_timestamp;
    line.timestamps.timestamp_sys_ns = record.timestamp_sys_ns;
    line.timestamps.event_epoch_us = record.event_epoch_us;
    line.timestamps.event_monotonic_us = record.event_monotonic_us;
    line.yolo.status = record.status;
    line.yolo.detection_count = record.detections.size();
    line.yolo.detection_source = record.detection_source;
    line.yolo.synthetic_runtime_detection = record.synthetic_runtime_detection;
    line.yolo.production_detection_valid = !record.synthetic_runtime_detection;
    if (!record.error.empty()) {
        line.yolo.error = record.error;
    }
    for (size_t i = 0; i < record.detections.size(); ++i) {
        const pose::Object& detection = record.detections[i];
        ev::OrangeYoloEventV3YoloResultDetectionsItem item;
        item.index = i;
        item.x_px = round_px(detection.rect.x);
        item.y_px = round_px(detection.rect.y);
        item.width_px = round_px(detection.rect.width);
        item.height_px = round_px(detection.rect.height);
        item.label = detection.label;
        item.confidence = round_confidence(detection.prob);
        // Detect-only engines emit no keypoints; the array is present only
        // when a keypoint model wrote some.
        const size_t keypoint_count = std::min<size_t>(
            detection.num_kps,
            static_cast<size_t>(pose::MAX_KEYPOINTS));
        if (keypoint_count > 0) {
            std::vector<double> keypoints;
            for (size_t k = 0; k < keypoint_count; ++k) {
                keypoints.push_back(round_px(detection.kps[k]));
            }
            item.keypoints = std::move(keypoints);
        }
        line.detections.push_back(std::move(item));
    }
    line.spatial_mask.policy_generation = record.spatial_mask.policy_generation;
    line.spatial_mask.result.raw_detection_count = record.spatial_mask.raw_detection_count;
    line.spatial_mask.result.inside_detection_count = record.spatial_mask.inside_detection_count;
    line.spatial_mask.result.outside_detection_count = record.spatial_mask.outside_detection_count;
    line.spatial_mask.result.downstream_detection_count = record.spatial_mask.downstream_detection_count;
    for (const SpatialMaskOutsideDetection& outside : record.spatial_mask.outside_detections) {
        ev::OrangeYoloEventV3YoloResultSpatialMaskOutsideDetectionsItem item;
        item.raw_index = static_cast<std::int64_t>(outside.raw_index);
        item.box.x_px = round_px(outside.x_px);
        item.box.y_px = round_px(outside.y_px);
        item.box.width_px = round_px(outside.width_px);
        item.box.height_px = round_px(outside.height_px);
        item.box.label = outside.label;
        item.box.confidence = round_confidence(outside.confidence);
        item.centroid_px.x = round_px(outside.centroid_x_px);
        item.centroid_px.y = round_px(outside.centroid_y_px);
        item.signed_boundary_distance_px = round_px(outside.signed_boundary_distance_px);
        item.decision = outside.rejected ? "rejected" : "would_reject";
        line.spatial_mask.outside_detections.push_back(std::move(item));
    }
    line.citrus_live_ipc.enabled = record.ipc_enabled;
    line.citrus_live_ipc.requested = record.ipc_requested;
    line.citrus_live_ipc.request_status = record.ipc_request_status;

    if (LineVersion(record) == 5) {
        nlohmann::json v5 = as_v5(ev::to_json(line), nlohmann::json());
        if (record.target_filter_enabled) v5["target_filter"] = ev4::to_json(target_filter_frame(record));
        WriteLine(v5, record);
    } else {
        WriteLine(ev::to_json(line), record);
    }
    if (file_) last_written_by_folder_[record.recording_folder] = record.recording_frame_id;
}

void YoloEventLogger::ThreadMain() {
    orange::timing::LogWriter::DetachFromCreatorScheduling("orange_yolo_log");
    std::vector<Event> pending;
    std::unique_lock<std::mutex> lock(mutex_);
    while (running_ || !queue_.empty()) {
        if (queue_.empty()) {
            if (pending.empty()) cv_.wait(lock);
            else cv_.wait_for(lock, std::chrono::milliseconds(50));
        }
        const bool have_event = !queue_.empty();
        Event event;
        if (have_event) { event = std::move(queue_.front()); queue_.pop_front(); }
        lock.unlock();

        if (have_event) switch (event.type) {
            case EventType::kClose:
                CloseFile();
                break;
            case EventType::kYoloResult:
                WriteResult(event.result);
                break;
            case EventType::kFlushThrough:
                if (pending.size() >= 8) event.completion->set_value(false);
                else pending.push_back(std::move(event));
                break;
            case EventType::kFlush: {
                bool ok = true;
                if (file_.is_open()) {
                    file_.flush();
                    ok = static_cast<bool>(file_);
                    if (!event.seal_folder.empty() &&
                        orange::timing::LogWriter::PathUnder(file_path_, event.seal_folder)) {
                        CloseFile();  // finalize is about to digest it
                    }
                }
                if (!event.seal_folder.empty()) {
                    sealed_folders_.push_back(event.seal_folder);
                    // Published at close; never reopened.
                    for (auto it = digests_by_folder_.begin(); it != digests_by_folder_.end();) {
                        const std::string key = orange::timing::LogWriter::FolderKey(it->first);
                        const bool sealed = key == event.seal_folder ||
                                            orange::timing::LogWriter::PathUnder(key, event.seal_folder);
                        it = sealed ? digests_by_folder_.erase(it) : std::next(it);
                    }
                }
                event.completion->set_value(ok);
                break;
            }
        }
        for (auto it = pending.begin(); it != pending.end();) {
            const auto& folder = it->result.recording_folder;
            const auto found = last_written_by_folder_.find(folder);
            const bool reached = found != last_written_by_folder_.end() &&
                found->second >= it->result.recording_frame_id;
            const bool expired = std::chrono::steady_clock::now() >= it->deadline;
            if (!reached && !expired && !failed_folders_.count(folder)) { ++it; continue; }
            if (reached && current_folder_ == folder && file_.is_open()) {
                file_.flush();
                if (!file_) failed_folders_.insert(folder);
            }
            it->completion->set_value(reached && !expired && !failed_folders_.count(folder));
            it = pending.erase(it);
        }

        lock.lock();
    }
    CloseFile();
    for (auto& event : pending) event.completion->set_value(false);
    writer_finished_ = true;
    cv_.notify_all();
    if (dropped_ > 0) {
        std::cerr << "[YOLO_EVENT_LOG] " << worker_name_
                  << " dropped " << dropped_ << " events" << std::endl;
    }
}

SyntheticYoloEventEmitter::SyntheticYoloEventEmitter(
    const std::string& camera_serial,
    int camera_id,
    int gpu_id,
    const std::string& queue_name,
    bool ipc_enabled,
    SyntheticYoloEventConfig config)
    : config_(std::move(config)),
      camera_serial_(camera_serial),
      camera_id_(camera_id),
      gpu_id_(gpu_id),
      queue_name_(queue_name),
      ipc_enabled_(ipc_enabled),
      logger_(camera_serial, camera_id, "SyntheticYOLO_Cam_" + camera_serial)
{
}

pose::Object SyntheticYoloEventEmitter::BuildDetection(
    uint64_t recording_frame_id,
    int width,
    int height) const
{
    const float box_width = 40.0f;
    const float box_height = 30.0f;
    const float max_x = std::max(0.0f, static_cast<float>(width) - box_width);
    const float max_y = std::max(0.0f, static_cast<float>(height) - box_height);
    pose::Object detection{};
    detection.rect.x = std::min(100.0f + static_cast<float>(recording_frame_id % 50), max_x);
    detection.rect.y = std::min(200.0f, max_y);
    detection.rect.width = std::min(box_width, std::max(0.0f, static_cast<float>(width)));
    detection.rect.height = std::min(box_height, std::max(0.0f, static_cast<float>(height)));
    detection.label = config_.label;
    detection.prob = static_cast<float>(config_.confidence);
    detection.num_kps = 0;
    return detection;
}

void SyntheticYoloEventEmitter::EmitFrame(const SyntheticYoloFrameInput& frame)
{
    if (!config_.enabled() ||
        frame.recording_folder.empty() ||
        frame.recording_frame_id == 0) {
        return;
    }

    const int cadence = std::max(1, config_.every_n_frames);
    const bool has_detection = (frame.recording_frame_id % static_cast<uint64_t>(cadence)) == 0;
    if (!has_detection && !config_.emit_zero_detections) {
        return;
    }

    YoloResultRecord record;
    record.recording_folder = frame.recording_folder;
    record.status = has_detection ? "detections" : "zero_detections";
    record.local_frame_id = frame.local_frame_id;
    record.camera_frame_id = frame.camera_frame_id;
    record.recording_frame_id = frame.recording_frame_id;
    record.ipc_frame_id = frame.ipc_frame_id;
    record.record_active = frame.record_active;
    record.camera_timestamp = frame.camera_timestamp;
    record.timestamp_sys_ns = frame.timestamp_sys_ns;
    record.event_epoch_us = epoch_time_us();
    record.event_monotonic_us = steady_time_us();
    record.gpu_id = gpu_id_;
    record.source_width = frame.width;
    record.source_height = frame.height;
    record.model_id = "synthetic_headless_v1";
    record.engine_path = "synthetic";
    record.queue_name = queue_name_;
    record.ipc_enabled = ipc_enabled_;
    record.ipc_requested = false;
    if (!ipc_enabled_) {
        record.ipc_request_status = "not_enabled";
    } else if (has_detection) {
        record.ipc_request_status = "not_requested_synthetic";
    } else {
        record.ipc_request_status = "not_requested_zero_detections";
    }
    if (has_detection) {
        record.detections.push_back(BuildDetection(
            frame.recording_frame_id,
            frame.width,
            frame.height));
    }
    record.spatial_mask.raw_detection_count =
        static_cast<int>(record.detections.size());
    record.spatial_mask.downstream_detection_count =
        static_cast<int>(record.detections.size());
    logger_.Enqueue(std::move(record));
}

}  // namespace yolo_event_log
