// src/yolo_worker.cpp
#include "yolo_worker.h"
#include "timing/clock.h"
#include "timing/log_writer.h"
#include "pose_worker.h"
#include "yolo_runtime_flags.h"
#include "camera_detect_path.h"
#include "late_owned_copy.h"
#include "kernel.cuh"
#include "npp_utils.h"
#include <cuda_runtime_api.h>
#include <nppi.h>
#include <npp.h>
#include <algorithm>
#include <iostream>
#include <vector>
#include <string>
#include <chrono>
#include <optional>
#include "yolo_payload_generated.h"
#include "message_wrapper_generated.h"
#include "opengldisplay.h"
#include "pose_shaman.h"
#include "thread.h"
#include "global.h"
#include "cuda_context_debug.h"
#include "opencv2/opencv.hpp"
#include "crop_producer_worker.h"
#include "frame_ipc_manager.h"
#include "yolo_event_log.h"
#include "project.h"
#include "fsuid_guard.h"
#include "nvtx_profiling.h"
#include "worker_entry_release.h"
#include "yolo_frame_failure.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <thread>
#include <utility>
#include <cstring>
#include <cctype>
#include <cstdint>
#include <sstream>
#include <pthread.h>
#include <sched.h>
#include <unordered_map>

#ifndef YOLO_PROFILE
#define YOLO_PROFILE 0
#endif
#if YOLO_PROFILE
static constexpr int kYoloProfileLogEvery = 60;
#endif

namespace {
int ParseEnvInt(const char* name, const int default_value, const int min_value)
{
    const char* env = std::getenv(name);
    if (!env || !*env) {
        return default_value;
    }
    char* end = nullptr;
    const long parsed = std::strtol(env, &end, 10);
    if (end == env || *end != '\0' || parsed < min_value) {
        std::cerr << "[YOLO] Ignoring invalid " << name << "='" << env
                  << "', using " << default_value << std::endl;
        return default_value;
    }
    return static_cast<int>(parsed);
}

// Defaults live in src/yolo_runtime_flags.h so the recording snapshot and the
// worker agree on what an unset variable means.
bool EnvFlagEnabledByDefault(const char* name)
{
    return orange::yolo_flags::EnvFlag(name, true);
}

[[maybe_unused]] static bool LegacyEnvFlagEnabledByDefault(const char* name)
{
    const char* env = std::getenv(name);
    if (!env || !*env) {
        return true;
    }
    std::string normalized(env);
    std::transform(
        normalized.begin(),
        normalized.end(),
        normalized.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return normalized != "0" &&
           normalized != "false" &&
           normalized != "off" &&
           normalized != "no";
}

double ParseEnvDouble(const char* name,
                      const double default_value,
                      const double min_value,
                      const double max_value)
{
    const char* env = std::getenv(name);
    if (!env || !*env) {
        return default_value;
    }
    char* end = nullptr;
    const double parsed = std::strtod(env, &end);
    if (end == env || *end != '\0' || parsed < min_value || parsed > max_value) {
        std::cerr << "[YOLO] Ignoring invalid " << name << "='" << env
                  << "', using " << default_value << std::endl;
        return default_value;
    }
    return parsed;
}

struct RuntimeSyntheticDetectionConfig {
    bool enabled = false;
    int every_n_frames = 1;
    int box_width_px = 64;
    int box_height_px = 64;
    int label = 0;
    double confidence = 0.99;
};

const RuntimeSyntheticDetectionConfig& GetRuntimeSyntheticDetectionConfig()
{
    static const RuntimeSyntheticDetectionConfig config = []() {
        RuntimeSyntheticDetectionConfig cfg;
        cfg.enabled = orange::yolo_flags::SyntheticDetectionsEnabled();
        if (!cfg.enabled) {
            return cfg;
        }
        cfg.every_n_frames = ParseEnvInt(
            "ORANGE_HEADLESS_POSE_SYNTHETIC_EVERY_N_FRAMES", 1, 1);
        cfg.box_width_px = ParseEnvInt(
            "ORANGE_HEADLESS_POSE_SYNTHETIC_BOX_WIDTH_PX", 64, 1);
        cfg.box_height_px = ParseEnvInt(
            "ORANGE_HEADLESS_POSE_SYNTHETIC_BOX_HEIGHT_PX", 64, 1);
        cfg.label = ParseEnvInt("ORANGE_HEADLESS_POSE_SYNTHETIC_LABEL", 0, 0);
        cfg.confidence = ParseEnvDouble(
            "ORANGE_HEADLESS_POSE_SYNTHETIC_CONFIDENCE", 0.99, 0.0, 1.0);
        std::cout << "[YOLO] Headless synthetic runtime detections enabled for "
                  << "pose plumbing only. These detections are non-production."
                  << " every_n_frames=" << cfg.every_n_frames
                  << " box=" << cfg.box_width_px << "x" << cfg.box_height_px
                  << " confidence=" << cfg.confidence
                  << " label=" << cfg.label
                  << std::endl;
        return cfg;
    }();
    return config;
}

pose::Object BuildRuntimeSyntheticDetection(const RuntimeSyntheticDetectionConfig& config,
                                            const int source_width,
                                            const int source_height)
{
    pose::Object detection{};
    const float width = static_cast<float>(
        std::min(std::max(1, config.box_width_px), std::max(1, source_width)));
    const float height = static_cast<float>(
        std::min(std::max(1, config.box_height_px), std::max(1, source_height)));
    detection.rect.x = std::max(0.0f, (static_cast<float>(source_width) - width) * 0.5f);
    detection.rect.y = std::max(0.0f, (static_cast<float>(source_height) - height) * 0.5f);
    detection.rect.width = width;
    detection.rect.height = height;
    detection.label = config.label;
    detection.prob = static_cast<float>(config.confidence);
    detection.num_kps = 0;
    return detection;
}

bool SkipCpuResults()
{
    static const bool enabled = []() {
        const bool on = orange::yolo_flags::EnvFlag("ORANGE_YOLO_SKIP_CPU_RESULTS", false);
        if (on) {
            std::cout << "[YOLO] CPU results disabled (postprocess/tracking/IPC/ENet)." << std::endl;
        }
        return on;
    }();
    return enabled;
}

bool UseGpuTiming()
{
    static const bool enabled = []() {
        const bool on = orange::yolo_flags::EnvFlag("ORANGE_YOLO_GPU_TIMING", true);
        std::cout << "[YOLO] GPU event timing: " << (on ? "on" : "off")
                  << " (ORANGE_YOLO_GPU_TIMING)" << std::endl;
        return on;
    }();
    return enabled;
}

bool UseEventSyncWait()
{
    static const bool enabled = []() {
        const bool on = orange::yolo_flags::EnvFlag("ORANGE_YOLO_SYNC_EVENT", true);
        std::cout << "[YOLO] GPU completion sync mode: "
                  << orange::yolo_flags::SyncModeLabel(on)
                  << (on ? " (cudaEventSynchronize)" : " (cudaStreamQuery + usleep)")
                  << std::endl;
        return on;
    }();
    return enabled;
}

bool UseReadyEventFastPath()
{
    static const bool enabled = []() {
        const bool on = EnvFlagEnabledByDefault("ORANGE_YOLO_READY_EVENT_FASTPATH");
        std::cout << "[YOLO] Ready ingress event fast path "
                  << (on ? "enabled" : "disabled") << "." << std::endl;
        return on;
    }();
    return enabled;
}

bool UseDeviceRoi()
{
    static const bool enabled = []() {
        const bool on = orange::yolo_flags::EnvFlag("ORANGE_ANALYTICS_DEVICE_ROI", false);
        if (on) {
            std::cout << "[YOLO] Device-side crop origin (ORANGE_ANALYTICS_DEVICE_ROI) enabled." << std::endl;
        }
        return on;
    }();
    return enabled;
}

bool UseDeviceCrop()
{
    static const bool enabled = []() {
        const bool on = orange::yolo_flags::EnvFlag("ORANGE_ANALYTICS_DEVICE_CROP", false);
        if (on) {
            std::cout << "[YOLO] Device crop path (ORANGE_ANALYTICS_DEVICE_CROP) enabled." << std::endl;
        }
        return on;
    }();
    return enabled;
}

bool UseFusedFrame()
{
    static const bool enabled = []() {
        const bool on = orange::yolo_flags::EnvFlag("ORANGE_ANALYTICS_FUSED_FRAME", false);
        if (on) {
            std::cout << "[YOLO] Fused frame graph (ORANGE_ANALYTICS_FUSED_FRAME) requested." << std::endl;
        }
        return on;
    }();
    return enabled;
}

bool UseCopyStream()
{
    static const bool enabled = []() {
        const bool on = orange::yolo_flags::EnvFlag("ORANGE_ANALYTICS_COPY_STREAM", false);
        if (on) {
            std::cout << "[YOLO] Fused frame: pool copy on its own stream after the graph "
                         "(ORANGE_ANALYTICS_COPY_STREAM on)." << std::endl;
        }
        return on;
    }();
    return enabled;
}

bool UseCopyAfterPose()
{
    static const bool enabled = []() {
        const bool on = orange::yolo_flags::EnvFlag("ORANGE_ANALYTICS_COPY_AFTER_POSE", true);
        if (UseDeviceCrop()) {
            std::cout << "[YOLO] Late owned copy ordered "
                      << (on ? "after pose done (ORANGE_ANALYTICS_COPY_AFTER_POSE on)."
                             : "at detect done (ORANGE_ANALYTICS_COPY_AFTER_POSE off).")
                      << std::endl;
        }
        return on;
    }();
    return enabled;
}

bool UseInlineCropProducer()
{
    static const bool enabled = []() {
        const bool on = orange::yolo_flags::EnvFlag("ORANGE_INLINE_CROP_PRODUCER", false);
        if (on) {
            std::cout << "[YOLO] Inline crop producer enabled." << std::endl;
        }
        return on;
    }();
    return enabled;
}

bool UseYoloDetachInput()
{
    static const bool enabled = []() {
        const bool on = EnvFlagEnabledByDefault("ORANGE_YOLO_DETACH_INPUT");
        std::cout << "[YOLO] Input detach "
                  << (on ? "enabled" : "disabled") << "." << std::endl;
        return on;
    }();
    return enabled;
}

#ifdef ENABLE_NVTX_PROFILING
std::string BuildYoloNvtxLabel(const char* stage,
                               const char* worker_name,
                               const std::string& camera_serial,
                               const WORKER_ENTRY* entry,
                               int gpu_id)
{
    std::ostringstream oss;
    oss << stage
        << " cam=" << (camera_serial.empty() ? "unknown" : camera_serial)
        << " gpu=" << gpu_id;
    if (entry) {
        oss << " rec_frame=" << entry->recording_frame_id
            << " local_frame=" << entry->frame_id
            << " source_gpu=" << entry->image_gpu_id
            << " detach=" << (entry->yolo_input_detach_requested ? 1 : 0);
    }
    if (worker_name) {
        oss << " worker=" << worker_name;
    }
    return oss.str();
}
#endif

uint64_t steady_time_now_ns()
{
    return orange::timing::monotonic_now_ns();
}

bool ParseCpuList(const char* env, cpu_set_t* out_set, std::string* out_str)
{
    if (!env || !*env) {
        return false;
    }
    CPU_ZERO(out_set);
    bool any = false;
    std::string spec(env);
    size_t pos = 0;
    while (pos < spec.size()) {
        while (pos < spec.size() && (spec[pos] == ' ' || spec[pos] == ',')) {
            pos++;
        }
        if (pos >= spec.size()) {
            break;
        }
        size_t end = pos;
        while (end < spec.size() && spec[end] != ',') {
            end++;
        }
        std::string token = spec.substr(pos, end - pos);
        size_t dash = token.find('-');
        if (dash == std::string::npos) {
            int cpu = std::atoi(token.c_str());
            if (cpu >= 0) {
                CPU_SET(cpu, out_set);
                any = true;
            }
        } else {
            int start = std::atoi(token.substr(0, dash).c_str());
            int stop = std::atoi(token.substr(dash + 1).c_str());
            if (start > stop) {
                std::swap(start, stop);
            }
            if (start >= 0) {
                for (int cpu = start; cpu <= stop; ++cpu) {
                    CPU_SET(cpu, out_set);
                    any = true;
                }
            }
        }
        pos = end + 1;
    }
    if (out_str) {
        *out_str = spec;
    }
    return any;
}

std::string FormatCpuSet(const cpu_set_t& cpuset)
{
    std::ostringstream oss;
    bool first = true;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &cpuset)) {
            continue;
        }
        if (!first) {
            oss << "|";
        }
        oss << cpu;
        first = false;
    }
    return first ? std::string("none") : oss.str();
}

std::string SanitizeEnvSuffix(const std::string& value)
{
    std::string out;
    out.reserve(value.size());
    for (unsigned char ch : value) {
        if (std::isalnum(ch)) {
            out.push_back(static_cast<char>(std::toupper(ch)));
        } else {
            out.push_back('_');
        }
    }
    return out;
}

const char* ResolveYoloAffinitySpec(const CameraParams* params, std::string* env_key_out)
{
    if (params && !params->camera_serial.empty()) {
        const std::string env_key =
            "ORANGE_YOLO_AFFINITY_CAM_" + SanitizeEnvSuffix(params->camera_serial);
        const char* env = std::getenv(env_key.c_str());
        if (env && *env) {
            if (env_key_out) {
                *env_key_out = env_key;
            }
            return env;
        }
    }
    const char* env = std::getenv("ORANGE_YOLO_AFFINITY");
    if (env && *env) {
        if (env_key_out) {
            *env_key_out = "ORANGE_YOLO_AFFINITY";
        }
        return env;
    }
    if (env_key_out) {
        env_key_out->clear();
    }
    return nullptr;
}

const char* ResolveYoloRtPrioritySpec(const CameraParams* params, std::string* env_key_out)
{
    if (params && !params->camera_serial.empty()) {
        const std::string env_key =
            "ORANGE_YOLO_RT_PRIORITY_CAM_" + SanitizeEnvSuffix(params->camera_serial);
        const char* env = std::getenv(env_key.c_str());
        if (env && *env) {
            if (env_key_out) {
                *env_key_out = env_key;
            }
            return env;
        }
    }
    const char* env = std::getenv("ORANGE_YOLO_RT_PRIORITY");
    if (env && *env) {
        if (env_key_out) {
            *env_key_out = "ORANGE_YOLO_RT_PRIORITY";
        }
        return env;
    }
    if (env_key_out) {
        env_key_out->clear();
    }
    return nullptr;
}

int ResolveYoloRtPolicy(std::string* policy_name)
{
    const char* env = std::getenv("ORANGE_YOLO_RT_POLICY");
    std::string value = env && *env ? env : "fifo";
    for (char& ch : value) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    if (value == "rr" || value == "round_robin" || value == "sched_rr") {
        if (policy_name) {
            *policy_name = "SCHED_RR";
        }
        return SCHED_RR;
    }
    if (value == "fifo" || value == "sched_fifo") {
        if (policy_name) {
            *policy_name = "SCHED_FIFO";
        }
        return SCHED_FIFO;
    }
    if (policy_name) {
        *policy_name = "SCHED_FIFO";
    }
    std::cerr << "[YOLO] Unknown ORANGE_YOLO_RT_POLICY=" << value
              << ", using SCHED_FIFO" << std::endl;
    return SCHED_FIFO;
}

struct YoloThreadSchedulingSnapshot {
    std::string affinity_env_key;
    std::string affinity_requested_cpus;
    std::string affinity_effective_cpus;
    int affinity_configured = 0;
    int affinity_applied = -1;
};

YoloThreadSchedulingSnapshot ApplyYoloAffinity(const CameraParams* params, const char* thread_name)
{
    YoloThreadSchedulingSnapshot snapshot;
    std::string env_key;
    const char* env = ResolveYoloAffinitySpec(params, &env_key);
    cpu_set_t cpuset;
    std::string spec;
    if (!ParseCpuList(env, &cpuset, &spec)) {
        return snapshot;
    }
    snapshot.affinity_configured = 1;
    snapshot.affinity_env_key = env_key;
    snapshot.affinity_requested_cpus = FormatCpuSet(cpuset);
    int rc = pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
    if (rc != 0) {
        snapshot.affinity_applied = 0;
        std::cerr << "[YOLO] Failed to set affinity for "
                  << (thread_name ? thread_name : "YoloWorker")
                  << " via " << env_key
                  << "=" << spec << ": "
                  << std::strerror(rc) << std::endl;
    } else {
        snapshot.affinity_applied = 1;
        std::cout << "[YOLO] Applied CPU affinity for "
                  << (thread_name ? thread_name : "YoloWorker")
                  << " via " << env_key
                  << "=" << spec << std::endl;
    }
    cpu_set_t effective;
    CPU_ZERO(&effective);
    if (pthread_getaffinity_np(pthread_self(), sizeof(cpu_set_t), &effective) == 0) {
        snapshot.affinity_effective_cpus = FormatCpuSet(effective);
    }
    return snapshot;
}

void ApplyYoloRealtimeScheduling(const CameraParams* params, const char* thread_name)
{
    std::string env_key;
    const char* priority_env = ResolveYoloRtPrioritySpec(params, &env_key);
    if (!priority_env || !*priority_env) {
        return;
    }

    char* end = nullptr;
    long requested_priority = std::strtol(priority_env, &end, 10);
    if (end == priority_env || *end != '\0') {
        std::cerr << "[YOLO] Ignoring invalid " << env_key << "="
                  << priority_env << " for "
                  << (thread_name ? thread_name : "YoloWorker")
                  << std::endl;
        return;
    }
    if (requested_priority <= 0) {
        return;
    }

    std::string policy_name;
    const int policy = ResolveYoloRtPolicy(&policy_name);
    const int min_priority = sched_get_priority_min(policy);
    const int max_priority = sched_get_priority_max(policy);
    if (min_priority < 0 || max_priority < 0) {
        std::cerr << "[YOLO] Failed to query " << policy_name
                  << " priority range for "
                  << (thread_name ? thread_name : "YoloWorker")
                  << ": " << std::strerror(errno) << std::endl;
        return;
    }

    if (requested_priority < min_priority) {
        requested_priority = min_priority;
    } else if (requested_priority > max_priority) {
        requested_priority = max_priority;
    }

    sched_param param{};
    param.sched_priority = static_cast<int>(requested_priority);
    const int rc = pthread_setschedparam(pthread_self(), policy, &param);
    if (rc != 0) {
        std::cerr << "[YOLO] Failed to set " << policy_name
                  << " priority " << requested_priority
                  << " for " << (thread_name ? thread_name : "YoloWorker")
                  << " via " << env_key << "=" << priority_env
                  << ": " << std::strerror(rc) << std::endl;
        return;
    }

    std::cout << "[YOLO] Applied " << policy_name
              << " priority " << requested_priority
              << " for " << (thread_name ? thread_name : "YoloWorker")
              << " via " << env_key << "=" << priority_env
              << std::endl;
}
}  // namespace

namespace yolo_perf {
struct YoloServiceSkewSnapshot {
    uint64_t service_sequence = 0;
    uint64_t camera_service_sequence = 0;
    int active_camera_count = 0;
    double same_camera_service_gap_ms = -1.0;
    double service_skew_latest_other_ms = -1.0;
    double service_skew_oldest_other_ms = -1.0;
    int64_t service_count_skew_vs_min = -1;
    int64_t service_count_skew_range = -1;
};

namespace {
struct YoloServiceState {
    uint64_t service_count = 0;
    uint64_t last_start_ns = 0;
};

std::mutex& ServiceSkewMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<std::string, YoloServiceState>& ServiceSkewStates()
{
    static std::unordered_map<std::string, YoloServiceState> states;
    return states;
}

uint64_t& ServiceSkewGlobalSequence()
{
    static uint64_t sequence = 0;
    return sequence;
}
}  // namespace

void RegisterServiceCamera(const std::string& camera_serial)
{
    if (camera_serial.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(ServiceSkewMutex());
    ServiceSkewStates().emplace(camera_serial, YoloServiceState{});
}

void UnregisterServiceCamera(const std::string& camera_serial)
{
    if (camera_serial.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(ServiceSkewMutex());
    ServiceSkewStates().erase(camera_serial);
}

YoloServiceSkewSnapshot RecordServiceStart(
    const std::string& camera_serial,
    uint64_t worker_start_host_ns)
{
    YoloServiceSkewSnapshot snapshot;
    if (camera_serial.empty() || worker_start_host_ns == 0) {
        return snapshot;
    }

    std::lock_guard<std::mutex> lock(ServiceSkewMutex());
    auto& states = ServiceSkewStates();
    auto& state = states[camera_serial];
    snapshot.active_camera_count = static_cast<int>(states.size());
    snapshot.service_sequence = ++ServiceSkewGlobalSequence();
    snapshot.camera_service_sequence = ++state.service_count;
    if (state.last_start_ns > 0 && worker_start_host_ns >= state.last_start_ns) {
        snapshot.same_camera_service_gap_ms =
            static_cast<double>(worker_start_host_ns - state.last_start_ns) / 1000000.0;
    }
    state.last_start_ns = worker_start_host_ns;

    uint64_t latest_other_start_ns = 0;
    uint64_t oldest_other_start_ns = 0;
    uint64_t min_service_count = 0;
    uint64_t max_service_count = 0;
    int observed_camera_count = 0;

    for (const auto& kv : states) {
        const YoloServiceState& other_state = kv.second;
        if (other_state.service_count == 0) {
            continue;
        }
        observed_camera_count++;
        if (min_service_count == 0 || other_state.service_count < min_service_count) {
            min_service_count = other_state.service_count;
        }
        if (other_state.service_count > max_service_count) {
            max_service_count = other_state.service_count;
        }
        if (kv.first == camera_serial || other_state.last_start_ns == 0) {
            continue;
        }
        if (latest_other_start_ns == 0 ||
            other_state.last_start_ns > latest_other_start_ns) {
            latest_other_start_ns = other_state.last_start_ns;
        }
        if (oldest_other_start_ns == 0 ||
            other_state.last_start_ns < oldest_other_start_ns) {
            oldest_other_start_ns = other_state.last_start_ns;
        }
    }

    if (observed_camera_count >= 2 && min_service_count > 0) {
        snapshot.service_count_skew_vs_min =
            static_cast<int64_t>(state.service_count - min_service_count);
        snapshot.service_count_skew_range =
            static_cast<int64_t>(max_service_count - min_service_count);
    }
    if (latest_other_start_ns > 0 && worker_start_host_ns >= latest_other_start_ns) {
        snapshot.service_skew_latest_other_ms =
            static_cast<double>(worker_start_host_ns - latest_other_start_ns) / 1000000.0;
    }
    if (oldest_other_start_ns > 0 && worker_start_host_ns >= oldest_other_start_ns) {
        snapshot.service_skew_oldest_other_ms =
            static_cast<double>(worker_start_host_ns - oldest_other_start_ns) / 1000000.0;
    }
    return snapshot;
}

struct YoloPerfRecord {
    uint64_t frame_id = 0;
    uint64_t recording_frame_id = 0;
    uint64_t timestamp = 0;
    uint64_t timestamp_sys = 0;
    int queue_depth = 0;
    int queue_depth_at_enqueue = -1;
    int queue_depth_after_enqueue = -1;
    int queue_depth_after_dequeue = -1;
    int queue_depth_at_worker_start = -1;
    double fps = 0.0;
    int ok = 0;
    int yolo_affinity_configured = 0;
    int yolo_affinity_applied = -1;
    std::string yolo_affinity_env_key;
    std::string yolo_affinity_requested_cpus;
    std::string yolo_affinity_effective_cpus;
    double acquisition_to_worker_start_ms = -1.0;
    double acquisition_to_ptp_done_ms = -1.0;
    double ptp_done_to_yolo_resource_ready_ms = -1.0;
    double yolo_resource_ready_to_pointer_attrs_done_ms = -1.0;
    double pointer_attrs_done_to_ingress_event_record_ms = -1.0;
    double ingress_event_record_to_yolo_dispatch_ready_ms = -1.0;
    double yolo_dispatch_ready_to_yolo_enqueue_ms = -1.0;
    double recording_submit_call_ms = -1.0;
    double recording_submit_to_yolo_enqueue_ms = -1.0;
    double acquisition_to_yolo_enqueue_ms = -1.0;
    double yolo_enqueue_push_ms = -1.0;
    double yolo_enqueue_to_dequeue_ms = -1.0;
    double yolo_dequeue_to_worker_start_ms = -1.0;
    double yolo_queue_wait_ms = -1.0;
    double oldest_frame_age_at_worker_start_ms = -1.0;
    double oldest_queued_frame_age_at_worker_start_ms = -1.0;
    double ingress_event_record_to_worker_start_ms = -1.0;
    double acquisition_to_yolo_input_ready_ms = -1.0;
    double worker_start_to_yolo_input_ready_ms = -1.0;
    double acquisition_to_detect_done_ms = -1.0;
    double worker_start_to_detect_done_ms = -1.0;
    uint64_t service_sequence = 0;
    uint64_t camera_service_sequence = 0;
    int active_camera_count = 0;
    double same_camera_service_gap_ms = -1.0;
    double service_skew_latest_other_ms = -1.0;
    double service_skew_oldest_other_ms = -1.0;
    int64_t service_count_skew_vs_min = -1;
    int64_t service_count_skew_range = -1;
    int ingress_event_ready_before_wait = -1;
    double wait_ms = -1.0;
    double pre_ms = -1.0;
    double gap_ms = -1.0;
    double enqueue_ms = -1.0;
    double infer_ms = -1.0;
    double sync_ms = -1.0;
    int completion_event_ready_before_sync = -1;
    double cpu_wait_event_ms = -1.0;
    double cpu_ingress_event_query_ms = -1.0;
    double cpu_stream_wait_event_ms = -1.0;
    double cpu_npp_set_stream_ms = -1.0;
    double cpu_preprocess_ms = -1.0;
    double cpu_input_ready_event_record_ms = -1.0;
    double cpu_dump_ms = -1.0;
    double cpu_infer_call_ms = -1.0;
    double cpu_event_record_ms = -1.0;
    double cpu_pre_sync_ms = -1.0;
    double cpu_pre_sync_other_ms = -1.0;
    double cpu_post_sync_ms = -1.0;
    double queue_ms = -1.0;
    double post_ms = -1.0;
    double track_ms = -1.0;
    double ipc_ms = -1.0;
    double enet_ms = -1.0;
    double total_ms = -1.0;
    // "event" (cudaEventSynchronize) or "poll" (cudaStreamQuery + usleep).
    std::string sync_mode;
    double early_copy_ms = -1.0;  // GPU time of the early-owned copy on the acquisition stream
    int gpu_timing = 0;
    // ORANGE_ANALYTICS_DEVICE_ROI: -1 when off; else device valid flag and
    // whether (valid, crop_x, crop_y) matched the CPU crop origin (2 = not
    // comparable because the spatial mask trimmed detections; 3 = synthetic
    // detections in use).
    int device_roi_valid = -1;
    int device_roi_match = -1;
    // ORANGE_ANALYTICS_DEVICE_CROP: -1 off; 1 pose queued from this thread;
    // 0 every pose slot busy (no pose this frame); 2 device ROI unavailable;
    // 3 synthetic detections; 4 source not held long enough (detached
    // input without an owned copy); 5 fused frame graph (step 3: one launch
    // for preprocess, detect, ROI, crop, pose and the pool copy; on this
    // path cpu_pose_enqueue_ms is the whole launch); -2 enqueue failed.
    int device_crop = -1;
    double cpu_pose_enqueue_ms = -1.0;  // CPU cost of the device-stage enqueue
    double cpu_late_copy_ms = -1.0;     // CPU cost of issuing the late owned copy (after the wait)
    double cpu_timing_reads_ms = -1.0;  // CPU cost of the GPU timing event reads (after the wait)
};

// Cam<serial>_yolo_perf.csv. The YOLO thread copies a record into the
// channel's ring (src/timing/log_writer.h); the process log writer thread
// formats and writes it. Ring slots keep their string buffers, so the
// affinity and sync_mode strings stop allocating after the first lap.
class YoloPerfLogger {
public:
    YoloPerfLogger(const std::string& camera_serial, const std::string& worker_name)
        : camera_serial_(camera_serial),
          worker_name_(worker_name) {
        orange::timing::LogChannelOptions options;
        options.name = "yolo_perf";
        options.capacity = 8192;
        channel_ = orange::timing::LogChannel<YoloPerfRecord>::Create(options, &FormatRow);
    }

    ~YoloPerfLogger() {
        Stop();
    }

    void Stop() {
        if (!channel_) {
            return;
        }
        current_folder_.clear();
        channel_->Retire();
        const uint64_t dropped = channel_->counters().dropped_queue_full;
        if (dropped > 0) {
            std::cerr << "[YOLO_PERF] " << worker_name_
                      << " dropped " << dropped << " samples" << std::endl;
        }
        channel_.reset();
    }

    void Rotate(const std::string& folder) {
        if (!channel_ || folder == current_folder_) {
            return;
        }
        current_folder_ = folder;
        if (folder.empty()) {
            channel_->Close();
            return;
        }
        const std::string path = folder + "/Cam" + camera_serial_ + "_yolo_perf.csv";
        channel_->Open(path, kHeader);
        std::cout << "[YOLO_PERF] " << worker_name_ << " logging to " << path << std::endl;
    }

    void Close() {
        if (!channel_) {
            return;
        }
        current_folder_.clear();
        channel_->Close();
    }

    void Enqueue(const YoloPerfRecord& record) {
        if (channel_ && !current_folder_.empty()) {
            channel_->Emit(record);
        }
    }

private:
    static constexpr const char* kHeader =
        "stream_frame_id,recording_frame_id,timestamp,timestamp_sys,queue_depth,queue_depth_at_enqueue,queue_depth_after_enqueue,queue_depth_after_dequeue,queue_depth_at_worker_start,fps,ok,"
                 "yolo_affinity_configured,yolo_affinity_applied,yolo_affinity_env_key,yolo_affinity_requested_cpus,yolo_affinity_effective_cpus,"
                 "acquisition_to_worker_start_ms,acquisition_to_ptp_done_ms,ptp_done_to_yolo_resource_ready_ms,yolo_resource_ready_to_pointer_attrs_done_ms,pointer_attrs_done_to_ingress_event_record_ms,ingress_event_record_to_yolo_dispatch_ready_ms,yolo_dispatch_ready_to_yolo_enqueue_ms,recording_submit_call_ms,recording_submit_to_yolo_enqueue_ms,"
                 "acquisition_to_yolo_enqueue_ms,yolo_enqueue_push_ms,yolo_enqueue_to_dequeue_ms,yolo_dequeue_to_worker_start_ms,yolo_queue_wait_ms,oldest_frame_age_at_worker_start_ms,oldest_queued_frame_age_at_worker_start_ms,"
                 "ingress_event_record_to_worker_start_ms,acquisition_to_yolo_input_ready_ms,worker_start_to_yolo_input_ready_ms,acquisition_to_detect_done_ms,worker_start_to_detect_done_ms,"
                 "service_sequence,camera_service_sequence,active_camera_count,same_camera_service_gap_ms,service_skew_latest_other_ms,service_skew_oldest_other_ms,service_count_skew_vs_min,service_count_skew_range,"
                 "ingress_event_ready_before_wait,wait_ms,pre_ms,gap_ms,enqueue_ms,infer_ms,sync_ms,completion_event_ready_before_sync,"
                 "cpu_wait_event_ms,cpu_ingress_event_query_ms,cpu_stream_wait_event_ms,cpu_npp_set_stream_ms,cpu_preprocess_ms,cpu_input_ready_event_record_ms,cpu_dump_ms,cpu_infer_call_ms,cpu_event_record_ms,cpu_pre_sync_ms,cpu_pre_sync_other_ms,cpu_post_sync_ms,"
                 "queue_ms,post_ms,track_ms,ipc_ms,enet_ms,total_ms,sync_mode,early_copy_ms,gpu_timing,device_roi_valid,device_roi_match,device_crop,cpu_pose_enqueue_ms,cpu_late_copy_ms,cpu_timing_reads_ms\n";

    // Writer thread: the row exactly as the logger's own thread wrote it
    // before 2026-10-11 (std::fixed, 6 decimals).
    static void FormatRow(const YoloPerfRecord& record, std::string& out) {
        std::ostringstream file_;
        file_ << std::fixed << std::setprecision(6);
        file_ << record.frame_id << ","
              << record.recording_frame_id << ","
              << record.timestamp << ","
              << record.timestamp_sys << ","
              << record.queue_depth << ","
              << record.queue_depth_at_enqueue << ","
              << record.queue_depth_after_enqueue << ","
              << record.queue_depth_after_dequeue << ","
              << record.queue_depth_at_worker_start << ","
              << record.fps << ","
              << record.ok << ","
              << record.yolo_affinity_configured << ","
              << record.yolo_affinity_applied << ","
              << record.yolo_affinity_env_key << ","
              << record.yolo_affinity_requested_cpus << ","
              << record.yolo_affinity_effective_cpus << ","
              << record.acquisition_to_worker_start_ms << ","
              << record.acquisition_to_ptp_done_ms << ","
              << record.ptp_done_to_yolo_resource_ready_ms << ","
              << record.yolo_resource_ready_to_pointer_attrs_done_ms << ","
              << record.pointer_attrs_done_to_ingress_event_record_ms << ","
              << record.ingress_event_record_to_yolo_dispatch_ready_ms << ","
              << record.yolo_dispatch_ready_to_yolo_enqueue_ms << ","
              << record.recording_submit_call_ms << ","
              << record.recording_submit_to_yolo_enqueue_ms << ","
              << record.acquisition_to_yolo_enqueue_ms << ","
              << record.yolo_enqueue_push_ms << ","
              << record.yolo_enqueue_to_dequeue_ms << ","
              << record.yolo_dequeue_to_worker_start_ms << ","
              << record.yolo_queue_wait_ms << ","
              << record.oldest_frame_age_at_worker_start_ms << ","
              << record.oldest_queued_frame_age_at_worker_start_ms << ","
              << record.ingress_event_record_to_worker_start_ms << ","
              << record.acquisition_to_yolo_input_ready_ms << ","
              << record.worker_start_to_yolo_input_ready_ms << ","
              << record.acquisition_to_detect_done_ms << ","
              << record.worker_start_to_detect_done_ms << ","
              << record.service_sequence << ","
              << record.camera_service_sequence << ","
              << record.active_camera_count << ","
              << record.same_camera_service_gap_ms << ","
              << record.service_skew_latest_other_ms << ","
              << record.service_skew_oldest_other_ms << ","
              << record.service_count_skew_vs_min << ","
              << record.service_count_skew_range << ","
              << record.ingress_event_ready_before_wait << ","
              << record.wait_ms << ","
              << record.pre_ms << ","
              << record.gap_ms << ","
              << record.enqueue_ms << ","
              << record.infer_ms << ","
              << record.sync_ms << ","
              << record.completion_event_ready_before_sync << ","
              << record.cpu_wait_event_ms << ","
              << record.cpu_ingress_event_query_ms << ","
              << record.cpu_stream_wait_event_ms << ","
              << record.cpu_npp_set_stream_ms << ","
              << record.cpu_preprocess_ms << ","
              << record.cpu_input_ready_event_record_ms << ","
              << record.cpu_dump_ms << ","
              << record.cpu_infer_call_ms << ","
              << record.cpu_event_record_ms << ","
              << record.cpu_pre_sync_ms << ","
              << record.cpu_pre_sync_other_ms << ","
              << record.cpu_post_sync_ms << ","
              << record.queue_ms << ","
              << record.post_ms << ","
              << record.track_ms << ","
              << record.ipc_ms << ","
              << record.enet_ms << ","
              << record.total_ms << ","
              << record.sync_mode << ","
              << record.early_copy_ms << ","
              << record.gpu_timing << ","
              << record.device_roi_valid << ","
              << record.device_roi_match << ","
              << record.device_crop << ","
              << record.cpu_pose_enqueue_ms << ","
              << record.cpu_late_copy_ms << ","
              << record.cpu_timing_reads_ms << "\n";
        out += file_.str();
    }

    std::string camera_serial_;
    std::string worker_name_;
    std::string current_folder_;
    std::shared_ptr<orange::timing::LogChannel<YoloPerfRecord>> channel_;
};

} // namespace yolo_perf

YoloWorker::YoloWorker(const char* name,
                       CameraParams* cam_params,
                       CameraEachSelect* cam_select,
                       CameraControl* camera_control,
                       SafeQueue<WORKER_ENTRY*>& recycle_queue)
    : CThreadWorker(name),
      m_dump_next_frame(false),
      yolov8_instance_(nullptr),
      associated_camera_params_(cam_params),
      associated_camera_select_(cam_select),
      camera_control_(camera_control),
      enet_host_context_(nullptr),
      enet_target_peer_(nullptr),
      fb_builder_(nullptr),
      last_fps_update_time_(std::chrono::steady_clock::now()),
      frame_counter_(0),
      current_fps_(0.0),
      m_recycle_queue(recycle_queue)
{
    active_spatial_mask_policy_json_ = std::make_shared<const nlohmann::json>(
        orange::analytics_mask::policy_to_json(active_spatial_mask_policy_));
    ck(cudaSetDevice(associated_camera_params_->gpu_id));
    std::cout << "YoloWorker constructor set to CUDA device: " << associated_camera_params_->gpu_id << std::endl;

    try {
        if (!associated_camera_params_ || !associated_camera_select_) {
            throw std::runtime_error("CameraParams or CameraEachSelect is null.");
        }

        fb_builder_ = new flatbuffers::FlatBufferBuilder(1024 * 4);

        if (associated_camera_select_->yolo_model == nullptr || strlen(associated_camera_select_->yolo_model) == 0) {
            throw std::runtime_error("YOLO model path is null or empty. Cannot initialize YOLOv8.");
        }

        yolov8_instance_ = new YOLOv8(associated_camera_select_->yolo_model,
                                     associated_camera_params_->width,
                                     associated_camera_params_->height);
        yolov8_instance_->make_pipe(true);

        std::cout << "[YOLOv8 MODEL INFO] " << name << " expects input size: "
                  << yolov8_instance_->inp_w_int << "x" << yolov8_instance_->inp_h_int << std::endl;

        initalize_gpu_frame(&frame_original_gpu_, associated_camera_params_);
        initialize_gpu_debayer(&debayer_gpu_, associated_camera_params_);

        std::cout << "YoloWorker for " << name << " initialized successfully." << std::endl;
        // IPC logging disabled: YOLO IPC note.

        event_logger_ = std::make_shared<yolo_event_log::YoloEventLogger>(
            associated_camera_params_->camera_serial,
            associated_camera_params_->camera_id,
            threadName
        );

        const orange::yolo_flags::PerfLogFlags perf_cfg = orange::yolo_flags::ResolvePerfLog();
        if (perf_cfg.enabled) {
            perf_logger_ = std::make_unique<yolo_perf::YoloPerfLogger>(
                associated_camera_params_->camera_serial,
                threadName
            );
            yolo_perf::RegisterServiceCamera(associated_camera_params_->camera_serial);
            perf_sample_rate_ = perf_cfg.sample_rate;
            if (perf_sample_rate_ < 1) {
                perf_sample_rate_ = 1;
            }
        }

    } catch (const std::exception& e) {
        std::cerr << "YoloWorker Error for " << name << ": " << e.what() << std::endl;

        if (fb_builder_) { delete fb_builder_; fb_builder_ = nullptr; }
        if (yolov8_instance_) { delete yolov8_instance_; yolov8_instance_ = nullptr; }
        if (event_logger_) { event_logger_->Stop(); event_logger_.reset(); }
        if (frame_original_gpu_.d_orig) { cudaFree(frame_original_gpu_.d_orig); frame_original_gpu_.d_orig = nullptr; }
        if (debayer_gpu_.d_debayer) { cudaFree(debayer_gpu_.d_debayer); debayer_gpu_.d_debayer = nullptr; }

        throw;
    }
}

YoloWorker::~YoloWorker() {
    std::cout << "YoloWorker destructor for " << threadName << std::endl;

    if (perf_logger_) {
        perf_logger_->Stop();
        perf_logger_.reset();
    }
    if (associated_camera_params_) {
        yolo_perf::UnregisterServiceCamera(associated_camera_params_->camera_serial);
    }
    if (event_logger_) {
        event_logger_->Stop();
        event_logger_.reset();
    }

    if (associated_camera_params_) {
        // Destructor must not throw (docs/error_handling_convention.md):
        // best-effort device selection during teardown.
        if (cudaSetDevice(associated_camera_params_->gpu_id) != cudaSuccess) {
            std::cerr << "[YoloWorker] destructor: cudaSetDevice failed; continuing teardown" << std::endl;
        }
        if (debayer_gpu_.d_debayer) { cudaFree(debayer_gpu_.d_debayer); }
        if (frame_original_gpu_.d_orig) { cudaFree(frame_original_gpu_.d_orig); }
        if (yolov8_instance_) { delete yolov8_instance_; }
        if (d_target_filter_state_) { cudaFree(d_target_filter_state_); d_target_filter_state_ = nullptr; }
    }

    if (fb_builder_) delete fb_builder_;

    if (device_roi_frames_.load(std::memory_order_relaxed) > 0) {
        std::cout << "[YOLO] device ROI summary for " << threadName
                  << " frames=" << device_roi_frames_.load(std::memory_order_relaxed)
                  << " match=" << device_roi_matches_.load(std::memory_order_relaxed)
                  << " mismatch=" << device_roi_mismatches_.load(std::memory_order_relaxed)
                  << " masked=" << device_roi_masked_.load(std::memory_order_relaxed)
                  << std::endl;
    }
    if (target_filter_frames_.load(std::memory_order_relaxed) > 0) {
        std::cout << "[YOLO] target filter summary for " << threadName
                  << " frames=" << target_filter_frames_.load(std::memory_order_relaxed)
                  << " compared=" << target_filter_compared_.load(std::memory_order_relaxed)
                  << " mismatch=" << target_filter_mismatches_.load(std::memory_order_relaxed)
                  << " rejected=" << target_filter_rejected_.load(std::memory_order_relaxed)
                  << " relocated=" << target_filter_relocated_.load(std::memory_order_relaxed)
                  << " held=" << target_filter_held_.load(std::memory_order_relaxed)
                  << " lost=" << target_filter_lost_.load(std::memory_order_relaxed)
                  << std::endl;
    }
    if (fused_timing_created_) {
        cudaEventDestroy(fused_timing_.pre_start);
        cudaEventDestroy(fused_timing_.pre_end);
        cudaEventDestroy(fused_timing_.infer_start);
        cudaEventDestroy(fused_timing_.infer_end);
        fused_timing_created_ = false;
    }
    if (UseFusedFrame()) {
        std::cout << "[YOLO] fused frame summary for " << threadName
                  << " ready=" << (fused_frame_ready_ ? 1 : 0)
                  << " frames=" << fused_frames_.load(std::memory_order_relaxed)
                  << " slot_busy=" << fused_slot_busy_.load(std::memory_order_relaxed)
                  << std::endl;
    }
    if (UseDeviceCrop()) {
        std::cout << "[YOLO] device crop summary for " << threadName
                  << " enqueued=" << device_crop_enqueued_.load(std::memory_order_relaxed)
                  << " slot_busy=" << device_crop_slot_busy_.load(std::memory_order_relaxed)
                  << " skipped=" << device_crop_skipped_.load(std::memory_order_relaxed)
                  << " failed=" << device_crop_failed_.load(std::memory_order_relaxed)
                  << std::endl;
    }
    std::cout << "YoloWorker destructor complete for " << threadName << std::endl;
}

void YoloWorker::SetCropProducerWorker(CropProducerWorker* crop_worker) {
    m_crop_worker = crop_worker;
}

void YoloWorker::SetPoseWorker(PoseWorker* pose_worker)
{
    m_pose_worker = pose_worker;
}

void YoloWorker::FillDeviceRoiParams(
    DetectRoiParams& p,
    int source_width,
    int source_height,
    const orange::analytics_mask::Policy& policy) const
{
    const int crop_px = m_crop_worker
        ? m_crop_worker->crop_width()
        : sanitize_camera_crop_size_px(associated_camera_params_->crop_pipeline.crop_size_px);
    p.inv_ratio = yolov8_instance_->pparam.ratio;
    p.dw = yolov8_instance_->pparam.dw;
    p.dh = yolov8_instance_->pparam.dh;
    p.src_w = yolov8_instance_->pparam.width;
    p.src_h = yolov8_instance_->pparam.height;
    p.src_w_int = source_width;
    p.src_h_int = source_height;
    p.crop_w = crop_px;
    p.crop_h = crop_px;
    static const int pose_crop_px = []() {
        const char* env = std::getenv("ORANGE_POSE_CROP_SIZE_PX");
        const int v = (env && *env) ? std::atoi(env) : 0;
        return v > 0 ? sanitize_camera_crop_size_px(v) : 0;
    }();
    p.pose_crop_w = pose_crop_px;
    p.pose_crop_h = pose_crop_px;
    p.max_dets = static_cast<int>(yolov8_instance_->output_bindings[1].size / 4);
    // The device twin of the CPU centroid filter below: only an
    // enforcing mask policy drops detections (audit keeps them).
    if (orange::analytics_mask::enforces_centroid(policy.mode)) {
        p.centroid_gate = 1;
        p.gate_cx = policy.centroid_gate_circle.cx;
        p.gate_cy = policy.centroid_gate_circle.cy;
        p.gate_radius = policy.centroid_gate_circle.radius;
    }
    p.target_filter = active_target_filter_;
    p.target_state = d_target_filter_state_;
}

// Step 3: capture one fused graph per pose slot. Runs once, on the worker
// thread, with the first frame as the warm source. Each graph is: [pre_start]
// preprocess(indirect) [pre_end][infer_start] detect enqueue + output copies
// [infer_end] ROI(indirect params) -> slot ROI mirror -> detect_done node ->
// crop(indirect) -> pose preprocess -> input_ready node -> pose enqueue ->
// pose output copy -> done node -> pool copy(indirect) -> graph_end node. Everything per frame
// is read from the slot's FusedFrameArgs. Any failure disables the path for
// the run (the device crop path remains).
bool YoloWorker::CaptureFusedGraphs(
    const unsigned char* d_source,
    int source_width,
    int source_height,
    const FusedTimingEvents* timing,
    const YoloPreprocessCircleMask* mask)
{
    fused_frame_failed_ = true;
    if (!m_pose_worker || !yolov8_instance_ || !yolov8_instance_->stream || !d_source ||
        source_width <= 0 || source_height <= 0 || yolov8_instance_->num_outputs < 4) {
        std::cerr << "[YOLO] fused frame: prerequisites missing for " << threadName << std::endl;
        return false;
    }
    cudaStream_t stream = yolov8_instance_->stream;
    const int w = source_width;
    const int h = source_height;
    yolov8_instance_->set_preprocess_params(w, h);
    const int slots = m_pose_worker->device_slot_count();
    int captured = 0;
    std::string failure;
    for (int i = 0; i < slots; ++i) {
        PoseWorker::FusedSlotView v;
        if (!m_pose_worker->GetFusedSlot(i, &v) || !v.h_args || !v.d_roi || !v.h_roi) {
            failure = "slot view unavailable";
            break;
        }
        std::string error;
        if (!m_pose_worker->WarmPoseSlot(i, stream, &error)) {
            failure = "pose warm enqueue failed: " + error;
            break;
        }
        FusedFrameArgs& args = *v.h_args;
        args = FusedFrameArgs{};
        args.src_frame = d_source;
        args.src_pitch = w;
        args.src_width = w;
        args.src_height = h;
        if (mask) {
            args.mask_enabled = 1;
            args.mask = *mask;
        }
        FillDeviceRoiParams(args.roi_params, w, h, active_spatial_mask_policy_);
        // The capture's warm launch must not step the target filter state.
        args.roi_params.target_filter.enabled = 0;
        std::atomic_thread_fence(std::memory_order_seq_cst);

        cudaGraph_t graph = nullptr;
        try {
            ck(cudaStreamBeginCapture(stream, cudaStreamCaptureModeThreadLocal));
            if (timing) {
                ck(cudaEventRecordWithFlags(timing->pre_start, stream, cudaEventRecordExternal));
            }
            launch_optimized_yolo_preprocess_indirect(
                v.d_args,
                static_cast<float*>(yolov8_instance_->device_ptrs[0]),
                w, h,
                yolov8_instance_->inp_w_int, yolov8_instance_->inp_h_int,
                stream);
            if (timing) {
                ck(cudaEventRecordWithFlags(timing->pre_end, stream, cudaEventRecordExternal));
                ck(cudaEventRecordWithFlags(timing->infer_start, stream, cudaEventRecordExternal));
            }
            yolov8_instance_->enqueue_for_capture();
            if (timing) {
                ck(cudaEventRecordWithFlags(timing->infer_end, stream, cudaEventRecordExternal));
            }
            const int base = yolov8_instance_->num_inputs;
            launch_detect_roi_kernel_indirect(
                static_cast<const int*>(yolov8_instance_->device_ptrs[base + 0]),
                static_cast<const float*>(yolov8_instance_->device_ptrs[base + 1]),
                static_cast<const float*>(yolov8_instance_->device_ptrs[base + 2]),
                static_cast<const int*>(yolov8_instance_->device_ptrs[base + 3]),
                v.d_roi,
                &v.d_args->roi_params,
                stream);
            ck(cudaMemcpyAsync(v.h_roi, v.d_roi, sizeof(DetectRoi), cudaMemcpyDeviceToHost, stream));
            ck(cudaEventRecordWithFlags(v.detect_done_event, stream, cudaEventRecordExternal));
            if (!m_pose_worker->EnqueuePoseStageForCapture(i, stream, &error)) {
                throw std::runtime_error("pose stage capture failed: " + error);
            }
            // done_event fires after the pose output copy so the pose thread
            // wakes before the pool copy; graph_end_event guards slot reuse.
            ck(cudaEventRecordWithFlags(v.done_event, stream, cudaEventRecordExternal));
            if (!UseCopyStream()) {
                launch_indirect_copy(v.d_args, stream);
            }
            ck(cudaEventRecordWithFlags(v.graph_end_event, stream, cudaEventRecordExternal));
            ck(cudaStreamEndCapture(stream, &graph));
            cudaGraphExec_t exec = nullptr;
            const cudaError_t inst = cudaGraphInstantiate(&exec, graph, nullptr, nullptr, 0);
            cudaGraphDestroy(graph);
            graph = nullptr;
            if (inst != cudaSuccess) {
                cudaGetLastError();
                throw std::runtime_error(std::string("graph instantiate failed: ") + cudaGetErrorString(inst));
            }
            // One warm launch on the warm source (copy_bytes 0) so the graph
            // upload is not paid on a real frame.
            ck(cudaGraphLaunch(exec, stream));
            ck(cudaStreamSynchronize(stream));
            m_pose_worker->SetFusedGraph(i, exec);
            ++captured;
        } catch (const std::exception& ex) {
            cudaStreamCaptureStatus status = cudaStreamCaptureStatusNone;
            if (cudaStreamIsCapturing(stream, &status) == cudaSuccess &&
                status != cudaStreamCaptureStatusNone) {
                cudaGraph_t dangling = nullptr;
                cudaStreamEndCapture(stream, &dangling);
                if (dangling) {
                    cudaGraphDestroy(dangling);
                }
            }
            if (graph) {
                cudaGraphDestroy(graph);
            }
            cudaGetLastError();
            cudaStreamSynchronize(stream);
            failure = ex.what();
            break;
        }
    }
    if (slots > 0 && captured == slots) {
        fused_frame_ready_ = true;
        fused_frame_failed_ = false;
        std::cout << "[YOLO] fused frame graphs captured for " << threadName
                  << " slots=" << slots << " source=" << w << "x" << h
                  << " timing_nodes=" << (timing ? 1 : 0)
                  << " mask=" << (mask ? 1 : 0) << std::endl;
        return true;
    }
    for (int i = 0; i < captured; ++i) {
        m_pose_worker->SetFusedGraph(i, nullptr);
    }
    std::cerr << "[YOLO] fused frame disabled for " << threadName
              << " (captured " << captured << "/" << slots << "): " << failure
              << "; the device crop path stays in use" << std::endl;
    return false;
}

bool YoloWorker::RequestSpatialMaskPolicy(
    const orange::analytics_mask::Policy& policy,
    std::uint64_t* generation_out,
    std::string* error_out)
{
    if (generation_out) {
        *generation_out = 0;
    }
    if (error_out) {
        error_out->clear();
    }
    std::string validation_error;
    if (!orange::analytics_mask::validate_policy(policy, &validation_error)) {
        if (error_out) {
            *error_out = validation_error;
        }
        return false;
    }
    if (policy.mode != orange::analytics_mask::Mode::kOff) {
        if (!associated_camera_params_) {
            if (error_out) {
                *error_out = "YOLO worker has no associated camera";
            }
            return false;
        }
        if (policy.camera_serial != associated_camera_params_->camera_serial) {
            if (error_out) {
                *error_out = "spatial mask camera does not match YOLO worker";
            }
            return false;
        }
        if (static_cast<unsigned int>(policy.source_width) !=
                associated_camera_params_->width ||
            static_cast<unsigned int>(policy.source_height) !=
                associated_camera_params_->height) {
            if (error_out) {
                *error_out = "spatial mask raster does not match YOLO worker camera";
            }
            return false;
        }
    }

    std::uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(spatial_mask_mutex_);
        generation = requested_spatial_mask_generation_.load(
            std::memory_order_relaxed) + 1;
        pending_spatial_mask_policy_ = policy;
        pending_spatial_mask_generation_ = generation;
        requested_spatial_mask_generation_.store(
            generation, std::memory_order_release);
    }
    if (generation_out) {
        *generation_out = generation;
    }
    return true;
}

bool YoloWorker::WaitForSpatialMaskPolicy(
    const std::uint64_t generation,
    const std::chrono::milliseconds timeout,
    std::string* error_out)
{
    if (error_out) {
        error_out->clear();
    }
    if (generation == 0) {
        if (error_out) {
            *error_out = "spatial mask generation is zero";
        }
        return false;
    }
    std::unique_lock<std::mutex> lock(spatial_mask_mutex_);
    if (!spatial_mask_cv_.wait_for(lock, timeout, [&]() {
            return applied_spatial_mask_generation_.load(
                       std::memory_order_acquire) >= generation;
        })) {
        if (error_out) {
            *error_out = "timed out waiting for YOLO worker to apply spatial mask";
        }
        return false;
    }
    const std::uint64_t applied = applied_spatial_mask_generation_.load(
        std::memory_order_acquire);
    if (applied != generation) {
        if (error_out) {
            *error_out = "spatial mask request was superseded before recording arm";
        }
        return false;
    }
    return true;
}

void YoloWorker::ApplyPendingSpatialMaskPolicyAtFrameBoundary()
{
    const std::uint64_t requested = requested_spatial_mask_generation_.load(
        std::memory_order_acquire);
    if (requested == applied_spatial_mask_generation_.load(
                         std::memory_order_relaxed)) {
        return;
    }

    orange::analytics_mask::Policy next;
    {
        std::lock_guard<std::mutex> lock(spatial_mask_mutex_);
        if (pending_spatial_mask_generation_ != requested) {
            return;
        }
        next = pending_spatial_mask_policy_;
    }
    std::shared_ptr<const nlohmann::json> next_json;
    try {
        next_json = std::make_shared<const nlohmann::json>(
            orange::analytics_mask::policy_to_json(next));
    } catch (const std::exception& error) {
        std::cerr << "[YOLO][spatial_mask] " << threadName
                  << " failed to materialize generation=" << requested
                  << " error=" << error.what() << std::endl;
        return;
    }
    active_spatial_mask_policy_ = std::move(next);
    active_spatial_mask_policy_json_ = std::move(next_json);
    // Target filter: new parameters and a fresh state for the new arm. The
    // reset is ordered on the YOLO stream before the next frame's selection.
    active_target_filter_ = orange::target_filter::apply(
        active_spatial_mask_policy_.target_filter, active_spatial_mask_policy_.pixels_per_mm);
    if (active_target_filter_.enabled) {
        if (!d_target_filter_state_ &&
            cudaMalloc(reinterpret_cast<void**>(&d_target_filter_state_),
                       sizeof(orange::target_filter::RegionState) *
                           orange::target_filter::kMaxRegions) != cudaSuccess) {
            cudaGetLastError();
            d_target_filter_state_ = nullptr;
            active_target_filter_.enabled = 0;
            std::cerr << "[YOLO][target_filter] " << threadName
                      << " device state allocation failed; filter disabled" << std::endl;
        }
        if (d_target_filter_state_) {
            ck(cudaMemsetAsync(d_target_filter_state_, 0,
                               sizeof(orange::target_filter::RegionState) *
                                   orange::target_filter::kMaxRegions,
                               yolov8_instance_->stream));
        }
    }
    host_target_filter_state_ = orange::target_filter::RegionState{};
    host_target_filter_synced_ = true;
    last_target_filter_output_ = orange::target_filter::FrameOutput{};
    applied_spatial_mask_generation_.store(requested, std::memory_order_release);
    spatial_mask_cv_.notify_all();
    std::cout << "[YOLO][spatial_mask] " << threadName
              << " applied generation=" << requested
              << " mode=" << orange::analytics_mask::mode_to_string(
                     active_spatial_mask_policy_.mode)
              << std::endl;
}

void YoloWorker::StepTargetFilterHostTwin(
    WORKER_ENTRY* entry, const bool device_ran, const bool finished_in_time,
    const DetectRoi* device_result)
{
    namespace tf = orange::target_filter;
    tf::FrameInput in;
    if (finished_in_time && !entry->detections.empty()) {
        // The same selection as the device and the crop producer: highest
        // score, first of equals, among the mask-filtered detections.
        const pose::Object best = *std::max_element(
            entry->detections.begin(), entry->detections.end(),
            [](const pose::Object& a, const pose::Object& b) { return a.prob < b.prob; });
        in.has_box = 1;
        in.box_x = best.rect.x; in.box_y = best.rect.y;
        in.box_w = best.rect.width; in.box_h = best.rect.height;
        in.box_conf = best.prob;
    }
    in.t_ns = static_cast<int64_t>(entry->timestamp);
    in.stream_frame_id = entry->frame_id;
    in.recording_frame_id = entry->recording_frame_id;
    tf::FrameOutput host_out;
    if (host_target_filter_synced_) {
        tf::step_target_filter<tf::HostFloatOps>(
            active_target_filter_, host_target_filter_state_, in, host_out);
    }
    if (device_ran && !finished_in_time) {
        // The device stepped on a box this thread never saw.
        host_target_filter_synced_ = false;
    }
    const tf::FrameOutput* out = &host_out;
    if (device_result) {
        out = &device_result->target;
        if (host_target_filter_synced_) {
            target_filter_compared_.fetch_add(1, std::memory_order_relaxed);
            if (std::memcmp(&host_out, out, sizeof(host_out)) != 0) {
                const uint64_t n = target_filter_mismatches_.fetch_add(1, std::memory_order_relaxed);
                if (n < 10) {
                    std::cerr << "[YOLO][target_filter] device/host mismatch cam="
                              << associated_camera_params_->camera_serial
                              << " frame=" << entry->frame_id
                              << " device state=" << out->state << " decision=" << out->decision
                              << " host state=" << host_out.state << " decision=" << host_out.decision
                              << std::endl;
                }
                // Continue from the device: it is what the pipeline used.
                host_target_filter_synced_ = false;
            }
        }
    } else if (!host_target_filter_synced_) {
        return;  // neither side has a trustworthy output this frame
    }
    last_target_filter_output_ = *out;
    target_filter_output_valid_this_frame_ = true;
    target_filter_frames_.fetch_add(1, std::memory_order_relaxed);
    if (out->rejected_this_frame) target_filter_rejected_.fetch_add(1, std::memory_order_relaxed);
    if (out->decision == static_cast<uint32_t>(tf::Decision::kRelocated)) {
        target_filter_relocated_.fetch_add(1, std::memory_order_relaxed);
    }
    if (out->state == static_cast<uint32_t>(tf::State::kHeld)) {
        target_filter_held_.fetch_add(1, std::memory_order_relaxed);
    } else if (out->state == static_cast<uint32_t>(tf::State::kLost)) {
        target_filter_lost_.fetch_add(1, std::memory_order_relaxed);
    }
}

void YoloWorker::SetDisplayWorker(COpenGLDisplay* display_worker) {
    m_display_worker = display_worker;
}

void YoloWorker::OnQueueInEnqueued(WORKER_ENTRY* entry, int queue_depth_after_enqueue)
{
    if (!entry) {
        return;
    }
    entry->yolo_enqueued_host_ns = steady_time_now_ns();
    entry->yolo_queue_depth_after_enqueue = queue_depth_after_enqueue;
}

void YoloWorker::OnQueueInDequeued(WORKER_ENTRY* entry, int queue_depth_after_dequeue)
{
    if (!entry) {
        return;
    }
    entry->yolo_dequeue_host_ns = steady_time_now_ns();
    entry->yolo_queue_depth_after_dequeue = queue_depth_after_dequeue;
}

void YoloWorker::Warmup(int iterations)
{
    if (iterations <= 0 || !yolov8_instance_ || !associated_camera_params_) {
        return;
    }
    // Headless recording installs its immutable policy before worker start;
    // apply it here so prewarm exercises the selected kernel specialization.
    ApplyPendingSpatialMaskPolicyAtFrameBoundary();
    YoloPreprocessCircleMask preprocess_circle_mask{};
    const YoloPreprocessCircleMask* preprocess_circle_mask_ptr = nullptr;
    if (orange::analytics_mask::masks_input(active_spatial_mask_policy_.mode)) {
        preprocess_circle_mask.center_x = active_spatial_mask_policy_.input_circle.cx;
        preprocess_circle_mask.center_y = active_spatial_mask_policy_.input_circle.cy;
        preprocess_circle_mask.radius_squared =
            active_spatial_mask_policy_.input_circle.radius *
            active_spatial_mask_policy_.input_circle.radius;
        preprocess_circle_mask.outside_tensor_value =
            active_spatial_mask_policy_.outside_tensor_value;
        preprocess_circle_mask_ptr = &preprocess_circle_mask;
    }
    const int gpu_id = associated_camera_params_->gpu_id;
    const int camera_width = associated_camera_params_->width;
    const int camera_height = associated_camera_params_->height;
    const bool is_color = associated_camera_params_->color;
    const size_t bytes_per_pixel = is_color ? 4u : 1u;
    const size_t source_bytes =
        static_cast<size_t>(camera_width) *
        static_cast<size_t>(camera_height) *
        bytes_per_pixel;
    if (source_bytes == 0) {
        return;
    }

    ck(cudaSetDevice(gpu_id));
    unsigned char* d_warmup_source = nullptr;
    const auto started = std::chrono::steady_clock::now();
    ck(cudaMalloc(&d_warmup_source, source_bytes));
    try {
        ck(cudaMemsetAsync(d_warmup_source, 0, source_bytes, yolov8_instance_->stream));
        for (int i = 0; i < iterations; ++i) {
            yolov8_instance_->preprocess_gpu(
                d_warmup_source,
                camera_width,
                camera_height,
                is_color,
                preprocess_circle_mask_ptr);
            yolov8_instance_->infer();
            ck(cudaStreamSynchronize(yolov8_instance_->stream));
            std::vector<pose::Object> warmup_detections;
            yolov8_instance_->postprocess(warmup_detections);
        }
    } catch (...) {
        cudaFree(d_warmup_source);
        throw;
    }
    // Step 3: capture the fused frame graphs here, before acquisition
    // starts, on the warm source, so the capture can neither stall the
    // camera ring nor race other threads' work.
    if (UseFusedFrame() && m_pose_worker && m_pose_worker->device_stage_enabled() &&
        !fused_frame_ready_ && !fused_frame_failed_) {
        const bool timing_on = UseGpuTiming();
        try {
            if (timing_on && !fused_timing_created_) {
                ck(cudaEventCreate(&fused_timing_.pre_start));
                ck(cudaEventCreate(&fused_timing_.pre_end));
                ck(cudaEventCreate(&fused_timing_.infer_start));
                ck(cudaEventCreate(&fused_timing_.infer_end));
                fused_timing_created_ = true;
            }
            (void)CaptureFusedGraphs(
                d_warmup_source, camera_width, camera_height,
                timing_on ? &fused_timing_ : nullptr,
                preprocess_circle_mask_ptr);
        } catch (const std::exception& ex) {
            fused_frame_failed_ = true;
            std::cerr << "[YOLO] fused frame capture threw for " << threadName
                      << ": " << ex.what() << "; the device crop path stays in use" << std::endl;
        }
    }
    ck(cudaFree(d_warmup_source));
    const auto elapsed = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - started).count();
    std::cout << "[YOLO] Warmed " << threadName
              << " iterations=" << iterations
              << " gpu_id=" << gpu_id
              << " source_bytes=" << source_bytes
              << " elapsed_ms=" << elapsed
              << std::endl;
}

orange::yolo_flags::CameraDetectPathState YoloWorker::DetectPathState(
    const YoloWorker* yolo_worker,
    const PoseWorker* pose_worker,
    const CameraParams& camera_params,
    const CameraEachSelect& camera_select,
    bool recorder_needs_owned_source)
{
    orange::yolo_flags::CameraDetectPathState state;
    state.camera = camera_params.camera_serial.empty()
        ? std::to_string(camera_params.camera_id)
        : camera_params.camera_serial;
    state.detector = yolo_worker && camera_select.yolo;
    state.pose_worker = pose_worker != nullptr;
    state.color = camera_params.color;
    state.pose_device_stage = pose_worker && pose_worker->device_stage_enabled();
    if (yolo_worker) {
        // The conditions WorkerFunction applies to each frame.
        const PoseWorker* attached = yolo_worker->m_pose_worker;
        const bool synthetic = GetRuntimeSyntheticDetectionConfig().enabled;
        state.device_crop = UseDeviceCrop() && attached && attached->device_stage_enabled() &&
            orange::yolo_flags::DeviceRoiRuns(UseDeviceRoi(), SkipCpuResults()) &&
            yolo_worker->yolov8_instance_ && yolo_worker->yolov8_instance_->num_outputs >= 4 &&
            !synthetic;
        state.fused_frame = orange::yolo_flags::FusedFrameRuns(
            yolo_worker->fused_frame_ready_, SkipCpuResults(), synthetic);
        state.fused_capture_failed = yolo_worker->fused_frame_failed_;
    }
    // Acquisition keeps this switch in a local static; same reader and default.
    state.early_owned_frame =
        orange::yolo_flags::EnvFlag("ORANGE_ANALYTICS_EARLY_OWNED_FRAME", true);
    state.recorder_needs_owned_source = recorder_needs_owned_source;
    state.gpu_direct = camera_params.gpu_direct;
    state.force_ring_copy = camera_params.acquisition_buffer_mode == "force_ring_copy";
    return state;
}

void YoloWorker::SetENetTarget(EnetContext* host_ctx, ENetPeer* target_peer)
{
    std::cout << "YoloWorker (" << this->threadName
              << "): SetENetTarget called. Host_ctx: " << static_cast<void*>(host_ctx)
              << ". Target_peer: " << static_cast<void*>(target_peer) << std::endl;
    enet_host_context_ = host_ctx;
    enet_target_peer_ = target_peer;
}

bool YoloWorker::WorkerFunction(WORKER_ENTRY* entry) {
    static thread_local bool affinity_set = false;
    static thread_local YoloThreadSchedulingSnapshot scheduling_snapshot;
    const WorkerEntryReleaseContext release_context{
        associated_camera_params_ ? associated_camera_params_->camera_serial.c_str() : nullptr,
        threadName};
    if (!affinity_set) {
        scheduling_snapshot = ApplyYoloAffinity(associated_camera_params_, threadName);
        ApplyYoloRealtimeScheduling(associated_camera_params_, threadName);
        affinity_set = true;
    }
    if (!yolov8_instance_ || !entry || !entry->d_image) {
        release_worker_entry_to_recycle(m_recycle_queue, entry, release_context);
        return false;
    }

    // Read by the catch blocks below.
    int held_fused_slot = -1;  // acquired, not yet handed to the pose thread
    int device_crop_col = -1;
    bool live_result_sent = false;
    // End the frame's queued GPU work and release what it holds after an
    // exception (yolo_frame_failure.h). The latch raises the GUI's worker
    // banner and limits the log lines.
    auto release_after_exception = [&](const char* what) {
        char message[768];
        std::snprintf(message, sizeof(message),
                      "Cam%s frame %llu (recording frame %llu) ends as failed: %s",
                      associated_camera_params_->camera_serial.c_str(),
                      static_cast<unsigned long long>(entry->frame_id),
                      static_cast<unsigned long long>(entry->recording_frame_id),
                      what);
        NoteWorkerException(message);
        const bool copied = orange::yolo_frame_failure::release_frame_resources(
            *entry, held_fused_slot,
            [&]() {
                if (yolov8_instance_->stream) {
                    cudaStreamSynchronize(yolov8_instance_->stream);
                }
            },
            [&](int slot) { m_pose_worker->ReleaseFusedSlotUnused(slot); },
            // The stream is synchronized above, so the camera buffer is no
            // longer being read: the late copy can go out unordered.
            [&]() { issue_late_owned_copy(entry, nullptr, false); });
        if (!copied) {
            NoteWorkerException("the owned copy of the failed frame failed too");
        }
    };

    try {
    ApplyPendingSpatialMaskPolicyAtFrameBoundary();
    const orange::analytics_mask::Policy& spatial_mask_policy =
        active_spatial_mask_policy_;
    const std::uint64_t spatial_mask_generation =
        applied_spatial_mask_generation_.load(std::memory_order_acquire);
    const std::shared_ptr<const nlohmann::json>& spatial_mask_policy_json =
        active_spatial_mask_policy_json_;
    YoloPreprocessCircleMask preprocess_circle_mask{};
    const YoloPreprocessCircleMask* preprocess_circle_mask_ptr = nullptr;
    if (orange::analytics_mask::masks_input(spatial_mask_policy.mode)) {
        preprocess_circle_mask.center_x = spatial_mask_policy.input_circle.cx;
        preprocess_circle_mask.center_y = spatial_mask_policy.input_circle.cy;
        preprocess_circle_mask.radius_squared =
            spatial_mask_policy.input_circle.radius *
            spatial_mask_policy.input_circle.radius;
        preprocess_circle_mask.outside_tensor_value =
            spatial_mask_policy.outside_tensor_value;
        preprocess_circle_mask_ptr = &preprocess_circle_mask;
    }

    NVTX_YOLO_DYNAMIC(BuildYoloNvtxLabel(
        "YOLO worker",
        threadName,
        associated_camera_params_->camera_serial,
        entry,
        associated_camera_params_->gpu_id));

        const bool skip_cpu_results = SkipCpuResults();
        const bool ready_event_fast_path = UseReadyEventFastPath();
        const bool yolo_detach_input = UseYoloDetachInput();
        if (perf_logger_) {
            std::string recording_folder;
            {
                std::lock_guard<std::mutex> lock(camera_control_->recording_folder_mutex);
                recording_folder = camera_control_->recording_folder;
            }
            if (recording_folder != perf_log_folder_) {
                perf_log_folder_ = recording_folder;
                if (perf_log_folder_.empty()) {
                    perf_logger_->Close();
                } else {
                    perf_logger_->Rotate(perf_log_folder_);
                }
            }
        }

        const auto fps_now = std::chrono::steady_clock::now();
        frame_counter_++;
        std::chrono::duration<double> fps_elapsed = fps_now - last_fps_update_time_;
        if (fps_elapsed.count() >= 1.0) {
            const double fps = frame_counter_ / fps_elapsed.count();
            current_fps_.store(fps, std::memory_order_relaxed);
            frame_counter_ = 0;
            last_fps_update_time_ = fps_now;
#if YOLO_PROFILE
            std::cout << "[YOLO_FPS] " << threadName
                      << " fps=" << fps
                      << " q=" << GetCountQueueInSize()
                      << std::endl;
#endif
        }

        float ms_pre = -1.0f;
        float ms_gap = -1.0f;
        float ms_infer = -1.0f;
        float ms_wait = -1.0f;
        double ms_enqueue = -1.0;
        double ms_sync_wait = -1.0;
        double ms_queue = -1.0;
        double ms_post = -1.0;
        double ms_track = -1.0;
        double ms_ipc = -1.0;
        double ms_enet = -1.0;
        double ms_cpu_wait_event = 0.0;
        double ms_cpu_ingress_event_query = 0.0;
        double ms_cpu_stream_wait_event = 0.0;
        double ms_cpu_npp_set_stream = 0.0;
        double ms_cpu_preprocess = -1.0;
        double ms_cpu_input_ready_event_record = 0.0;
        double ms_cpu_dump = 0.0;
        double ms_cpu_infer_call = -1.0;
        double ms_cpu_event_record = 0.0;
        double ms_cpu_pre_sync = -1.0;
        double ms_cpu_pre_sync_other = -1.0;
        double ms_cpu_post_sync = -1.0;
        double ms_cpu_late_copy = -1.0;
        bool device_roi_enabled = false;
        DetectRoiParams device_roi_params;
        double ms_cpu_pose_enqueue = -1.0;
        cudaEvent_t device_pose_done_event = nullptr;
        auto inference_start_time = std::chrono::steady_clock::now();
        bool fused_this_frame = false;
        PoseWorker::FusedSlotView fused_view{};
        double ms_cpu_timing_reads = -1.0;
        double ms_total = -1.0;
        double ms_acquisition_to_worker_start = -1.0;
        double ms_acquisition_to_ptp_done = -1.0;
        double ms_ptp_done_to_yolo_resource_ready = -1.0;
        double ms_yolo_resource_ready_to_pointer_attrs_done = -1.0;
        double ms_pointer_attrs_done_to_ingress_event_record = -1.0;
        double ms_ingress_event_record_to_yolo_dispatch_ready = -1.0;
        double ms_yolo_dispatch_ready_to_yolo_enqueue = -1.0;
        double ms_recording_submit_call = -1.0;
        double ms_recording_submit_to_yolo_enqueue = -1.0;
        double ms_acquisition_to_yolo_enqueue = -1.0;
        double ms_yolo_enqueue_push = -1.0;
        double ms_yolo_enqueue_to_dequeue = -1.0;
        double ms_yolo_dequeue_to_worker_start = -1.0;
        double ms_yolo_queue_wait = -1.0;
        double ms_oldest_frame_age_at_worker_start = -1.0;
        double ms_oldest_queued_frame_age_at_worker_start = -1.0;
        double ms_ingress_event_record_to_worker_start = -1.0;
        double ms_acquisition_to_yolo_input_ready = -1.0;
        double ms_worker_start_to_yolo_input_ready = -1.0;
        double ms_acquisition_to_detect_done = -1.0;
        double ms_worker_start_to_detect_done = -1.0;
        int ingress_event_ready_before_wait = -1;
        int completion_event_ready_before_sync = -1;
        uint64_t worker_start_host_ns = steady_time_now_ns();
        int queue_depth_at_worker_start = -1;
        WORKER_ENTRY* oldest_queued_entry = nullptr;
        GetQueueInSnapshotForInstrumentation(
            &queue_depth_at_worker_start,
            &oldest_queued_entry);
        const yolo_perf::YoloServiceSkewSnapshot service_skew =
            perf_logger_
                ? yolo_perf::RecordServiceStart(
                      associated_camera_params_->camera_serial,
                      worker_start_host_ns)
                : yolo_perf::YoloServiceSkewSnapshot{};
        const auto cpu_start = std::chrono::steady_clock::now();
        if (entry->acquisition_receive_host_ns > 0) {
            ms_acquisition_to_worker_start = static_cast<double>(
                worker_start_host_ns - entry->acquisition_receive_host_ns) / 1000000.0;
            ms_oldest_frame_age_at_worker_start = ms_acquisition_to_worker_start;
        }
        if (entry->yolo_enqueue_host_ns > 0 &&
            worker_start_host_ns >= entry->yolo_enqueue_host_ns) {
            ms_yolo_queue_wait = static_cast<double>(
                worker_start_host_ns - entry->yolo_enqueue_host_ns) / 1000000.0;
        }
        if (entry->acquisition_receive_host_ns > 0 &&
            entry->yolo_enqueue_host_ns >= entry->acquisition_receive_host_ns) {
            ms_acquisition_to_yolo_enqueue = static_cast<double>(
                entry->yolo_enqueue_host_ns - entry->acquisition_receive_host_ns) / 1000000.0;
        }
        if (entry->acquisition_receive_host_ns > 0 &&
            entry->yolo_ptp_done_host_ns >= entry->acquisition_receive_host_ns) {
            ms_acquisition_to_ptp_done = static_cast<double>(
                entry->yolo_ptp_done_host_ns - entry->acquisition_receive_host_ns) / 1000000.0;
        }
        if (entry->yolo_ptp_done_host_ns > 0 &&
            entry->yolo_resource_ready_host_ns >= entry->yolo_ptp_done_host_ns) {
            ms_ptp_done_to_yolo_resource_ready = static_cast<double>(
                entry->yolo_resource_ready_host_ns - entry->yolo_ptp_done_host_ns) / 1000000.0;
        }
        if (entry->yolo_resource_ready_host_ns > 0 &&
            entry->yolo_pointer_attrs_done_host_ns >= entry->yolo_resource_ready_host_ns) {
            ms_yolo_resource_ready_to_pointer_attrs_done = static_cast<double>(
                entry->yolo_pointer_attrs_done_host_ns - entry->yolo_resource_ready_host_ns) / 1000000.0;
        }
        if (entry->yolo_pointer_attrs_done_host_ns > 0 &&
            entry->ingress_event_record_host_ns >= entry->yolo_pointer_attrs_done_host_ns) {
            ms_pointer_attrs_done_to_ingress_event_record = static_cast<double>(
                entry->ingress_event_record_host_ns - entry->yolo_pointer_attrs_done_host_ns) / 1000000.0;
        }
        if (entry->ingress_event_record_host_ns > 0 &&
            entry->yolo_dispatch_ready_host_ns >= entry->ingress_event_record_host_ns) {
            ms_ingress_event_record_to_yolo_dispatch_ready = static_cast<double>(
                entry->yolo_dispatch_ready_host_ns - entry->ingress_event_record_host_ns) / 1000000.0;
        }
        if (entry->yolo_dispatch_ready_host_ns > 0 &&
            entry->yolo_enqueue_host_ns >= entry->yolo_dispatch_ready_host_ns) {
            ms_yolo_dispatch_ready_to_yolo_enqueue = static_cast<double>(
                entry->yolo_enqueue_host_ns - entry->yolo_dispatch_ready_host_ns) / 1000000.0;
        }
        if (entry->yolo_before_recording_submit_host_ns > 0 &&
            entry->yolo_after_recording_submit_host_ns >= entry->yolo_before_recording_submit_host_ns) {
            ms_recording_submit_call = static_cast<double>(
                entry->yolo_after_recording_submit_host_ns -
                entry->yolo_before_recording_submit_host_ns) / 1000000.0;
        }
        if (entry->yolo_after_recording_submit_host_ns > 0 &&
            entry->yolo_enqueue_host_ns >= entry->yolo_after_recording_submit_host_ns) {
            ms_recording_submit_to_yolo_enqueue = static_cast<double>(
                entry->yolo_enqueue_host_ns -
                entry->yolo_after_recording_submit_host_ns) / 1000000.0;
        }
        if (entry->yolo_enqueue_host_ns > 0 &&
            entry->yolo_enqueued_host_ns >= entry->yolo_enqueue_host_ns) {
            ms_yolo_enqueue_push = static_cast<double>(
                entry->yolo_enqueued_host_ns - entry->yolo_enqueue_host_ns) / 1000000.0;
        }
        if (entry->yolo_enqueued_host_ns > 0 &&
            entry->yolo_dequeue_host_ns >= entry->yolo_enqueued_host_ns) {
            ms_yolo_enqueue_to_dequeue = static_cast<double>(
                entry->yolo_dequeue_host_ns - entry->yolo_enqueued_host_ns) / 1000000.0;
        }
        if (entry->yolo_dequeue_host_ns > 0 &&
            worker_start_host_ns >= entry->yolo_dequeue_host_ns) {
            ms_yolo_dequeue_to_worker_start = static_cast<double>(
                worker_start_host_ns - entry->yolo_dequeue_host_ns) / 1000000.0;
        }
        if (oldest_queued_entry &&
            oldest_queued_entry->acquisition_receive_host_ns > 0 &&
            worker_start_host_ns >= oldest_queued_entry->acquisition_receive_host_ns) {
            ms_oldest_queued_frame_age_at_worker_start = static_cast<double>(
                worker_start_host_ns - oldest_queued_entry->acquisition_receive_host_ns) / 1000000.0;
        }
        if (entry->ingress_event_record_host_ns > 0 &&
            worker_start_host_ns >= entry->ingress_event_record_host_ns) {
            ms_ingress_event_record_to_worker_start = static_cast<double>(
                worker_start_host_ns - entry->ingress_event_record_host_ns) / 1000000.0;
        }
        struct YoloProfileEvents {
            cudaEvent_t pre_start{};
            cudaEvent_t pre_end{};
            cudaEvent_t infer_start{};
            cudaEvent_t infer_end{};
            cudaEvent_t wait_start{};
            cudaEvent_t wait_end{};
            int device = -1;
            bool initialized = false;

            void Init(int gpu_id) {
                if (initialized) {
                    return;
                }
                device = gpu_id;
                ck(cudaSetDevice(device));
                ck(cudaEventCreate(&pre_start));
                ck(cudaEventCreate(&pre_end));
                ck(cudaEventCreate(&infer_start));
                ck(cudaEventCreate(&infer_end));
                ck(cudaEventCreate(&wait_start));
                ck(cudaEventCreate(&wait_end));
                initialized = true;
            }

            ~YoloProfileEvents() {
                if (!initialized) {
                    return;
                }
                if (device >= 0) {
                    cudaSetDevice(device);
                }
                cudaEventDestroy(pre_start);
                cudaEventDestroy(pre_end);
                cudaEventDestroy(infer_start);
                cudaEventDestroy(infer_end);
                cudaEventDestroy(wait_start);
                cudaEventDestroy(wait_end);
            }
        };

        static thread_local YoloProfileEvents prof_events;
#if YOLO_PROFILE
        static thread_local int prof_count = 0;
#endif
        // Runtime GPU event timing (lever 2d, measured first). The events
        // live on the YOLO stream; the elapsed reads happen after the
        // completion wait below, so they never add a synchronization.
        const bool gpu_timing = UseGpuTiming();
        bool timed_wait = false;
        const int camera_width = associated_camera_params_->width;
        const int camera_height = associated_camera_params_->height;
        bool finished_in_time = false;
        bool processing_failed = false;
        auto sync_wait_start = cpu_start;
        auto sync_wait_end = cpu_start;
        float ms_early_copy = -1.0f;

        // Everything that touches the GPU, up to the detections on the host.
        // An exception in here (a CUDA call that fails) makes this a failed
        // frame, which then takes the same path as any other result below.
        try {
        // Set the CUDA device for this thread.
        ck(cudaSetDevice(associated_camera_params_->gpu_id));
        if (gpu_timing) {
            prof_events.Init(associated_camera_params_->gpu_id);
        }

        // Per-call NPP stream context for this worker's stream (replaces the
        // process-global nppSetStream; the column keeps its name for CSV
        // compatibility and now measures the cached context lookup).
        const auto cpu_npp_set_start = std::chrono::steady_clock::now();
        const NppStreamContext& npp_ctx = NppStreamContextFor(yolov8_instance_->stream);
        const auto cpu_npp_set_end = std::chrono::steady_clock::now();
        ms_cpu_npp_set_stream = std::chrono::duration<double, std::milli>(cpu_npp_set_end - cpu_npp_set_start).count();

        // Wait for the previous stage (acquire_frames) to finish copying data.
        if (entry->event_ptr) {
            NVTX_SYNC_DYNAMIC(BuildYoloNvtxLabel(
                "YOLO source event wait",
                threadName,
                associated_camera_params_->camera_serial,
                entry,
                associated_camera_params_->gpu_id));
            const auto cpu_wait_start = std::chrono::steady_clock::now();
            const auto cpu_query_start = std::chrono::steady_clock::now();
            cudaError_t wait_ready_status = cudaEventQuery(*entry->event_ptr);
            const auto cpu_query_end = std::chrono::steady_clock::now();
            ms_cpu_ingress_event_query =
                std::chrono::duration<double, std::milli>(cpu_query_end - cpu_query_start).count();
            bool issue_stream_wait = true;
            if (wait_ready_status == cudaSuccess) {
                ingress_event_ready_before_wait = 1;
                issue_stream_wait = !ready_event_fast_path;
            } else if (wait_ready_status == cudaErrorNotReady) {
                ingress_event_ready_before_wait = 0;
            } else {
                ingress_event_ready_before_wait = -2;
                cudaGetLastError();
            }
            if (issue_stream_wait) {
                if (gpu_timing) {
                    ck(cudaEventRecord(prof_events.wait_start, yolov8_instance_->stream));
                }
                const auto cpu_stream_wait_start = std::chrono::steady_clock::now();
                ck(cudaStreamWaitEvent(yolov8_instance_->stream, *entry->event_ptr, 0));
                const auto cpu_stream_wait_end = std::chrono::steady_clock::now();
                ms_cpu_stream_wait_event =
                    std::chrono::duration<double, std::milli>(
                        cpu_stream_wait_end - cpu_stream_wait_start).count();
                if (gpu_timing) {
                    ck(cudaEventRecord(prof_events.wait_end, yolov8_instance_->stream));
                    timed_wait = true;
                }
            } else {
                ms_wait = 0.0f;
            }
            const auto cpu_wait_end = std::chrono::steady_clock::now();
            ms_cpu_wait_event = std::chrono::duration<double, std::milli>(cpu_wait_end - cpu_wait_start).count();
        } else {
            ms_cpu_wait_event = 0.0;
        }

        frame_original_gpu_.d_orig = entry->d_image;
        debayer_gpu_.size.width = camera_width;
        debayer_gpu_.size.height = camera_height;

        // Device ROI parameters for this frame (letterbox, frame size, the two
        // crop sizes, the binding capacity and the mask centroid gate); used
        // by the ROI kernel launch and, on the fused path, written into the
        // slot's argument block.
        auto fill_device_roi_params = [&](DetectRoiParams& p) {
            FillDeviceRoiParams(p, entry->width, entry->height, spatial_mask_policy);
            p.frame_camera_timestamp_ns = static_cast<long long>(entry->timestamp);
            p.frame_stream_frame_id = static_cast<unsigned long long>(entry->frame_id);
            p.frame_recording_frame_id = static_cast<unsigned long long>(entry->recording_frame_id);
        };

        // Step 3 (ORANGE_ANALYTICS_FUSED_FRAME): one captured graph per pose
        // slot runs preprocess, detect, ROI, crop, pose, the output copies
        // and the pool copy; per-frame values go through the slot's argument
        // block. This thread does one graph launch and the entry's event
        // records, then waits on the slot's detect-done node. The host work
        // after the wait (postprocess, mask, tracking, IPC, ENet, logs) is
        // unchanged. The graphs were captured in Warmup.
        if (orange::yolo_flags::FusedFrameRuns(
                fused_frame_ready_, skip_cpu_results,
                GetRuntimeSyntheticDetectionConfig().enabled)) {
            const int slot = m_pose_worker->AcquireFusedSlot();
            held_fused_slot = slot;
            if (slot < 0) {
                fused_slot_busy_.fetch_add(1, std::memory_order_relaxed);
                device_crop_col = 0;
            } else if (!m_pose_worker->GetFusedSlot(slot, &fused_view) || !fused_view.fused_exec) {
                m_pose_worker->ReleaseFusedSlotUnused(slot);
                held_fused_slot = -1;
            } else {
                // Same source rule as the device crop path (late_owned_copy.h).
                const unsigned char* d_source = nullptr;
                if (entry->late_owned_copy_pending) {
                    d_source = entry->d_image;
                } else if (entry->has_analytics_owned_source()) {
                    ck(cudaStreamWaitEvent(yolov8_instance_->stream, entry->analytics_ready_event, 0));
                    d_source = entry->d_analytics_image;
                } else if (entry->d_image == entry->d_image_pool || !entry->yolo_input_detach_requested) {
                    d_source = entry->d_image;
                }
                if (!d_source) {
                    m_pose_worker->ReleaseFusedSlotUnused(slot);
                    held_fused_slot = -1;
                    device_crop_col = 4;
                    device_crop_skipped_.fetch_add(1, std::memory_order_relaxed);
                } else {
                    const auto fused_start = std::chrono::steady_clock::now();
                    const uint64_t fused_start_ns = steady_time_now_ns();
                    FusedFrameArgs& args = *fused_view.h_args;
                    args = FusedFrameArgs{};
                    args.src_frame = d_source;
                    args.src_pitch = entry->width;
                    args.src_width = entry->width;
                    args.src_height = entry->height;
                    const bool copy_pending = entry->late_owned_copy_pending;
                    const bool copy_on_stream = UseCopyStream();
                    if (!copy_on_stream && copy_pending && entry->d_analytics_image && entry->late_owned_copy_bytes > 0) {
                        args.copy_src = entry->d_image;
                        args.copy_dst = entry->d_analytics_image;
                        args.copy_bytes = entry->late_owned_copy_bytes;
                    }
                    if (preprocess_circle_mask_ptr) {
                        args.mask_enabled = 1;
                        args.mask = *preprocess_circle_mask_ptr;
                    }
                    fill_device_roi_params(device_roi_params);
                    args.roi_params = device_roi_params;
                    device_roi_enabled = true;
                    std::atomic_thread_fence(std::memory_order_seq_cst);

                    ck(cudaGraphLaunch(fused_view.fused_exec, yolov8_instance_->stream));
                    // The entry's own events fire when the whole graph is done
                    // (pose and pool copy included): later than before for the
                    // display and the camera requeue, unchanged for this thread,
                    // which waits on the slot's detect-done node instead.
                    if (entry->yolo_completion_event) {
                        ck(cudaEventRecord(*entry->yolo_completion_event, yolov8_instance_->stream));
                        entry->yolo_completion_event_recorded.store(true, std::memory_order_release);
                    }
                    if (copy_pending && copy_on_stream) {
                        // The pool copy runs on the device stage stream (idle
                        // on the fused path) after the graph's end node, so
                        // the next frame's graph never queues behind it.
                        const auto late_copy_start = std::chrono::steady_clock::now();
                        issue_late_owned_copy_on_stream(
                            entry, m_pose_worker->device_stage_stream(), &fused_view.graph_end_event, gpu_timing);
                        ms_cpu_late_copy = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - late_copy_start).count();
                    } else if (copy_pending) {
                        entry->analytics_copy_timed = false;
                        ck(cudaEventRecord(entry->analytics_ready_event, yolov8_instance_->stream));
                        entry->late_owned_copy_pending = false;
                        entry->analytics_ready_event_recorded.store(true, std::memory_order_release);
                    }
                    if (yolo_detach_input &&
                        entry->yolo_input_detach_requested &&
                        entry->yolo_input_ready_event) {
                        ck(cudaEventRecord(entry->yolo_input_ready_event, yolov8_instance_->stream));
                        entry->yolo_input_ready_host_ns = steady_time_now_ns();
                        entry->yolo_input_ready_event_recorded.store(true, std::memory_order_release);
                    }
                    const auto fused_end = std::chrono::steady_clock::now();
                    ms_cpu_pose_enqueue = std::chrono::duration<double, std::milli>(fused_end - fused_start).count();
                    ms_enqueue = ms_cpu_pose_enqueue;
                    ms_cpu_infer_call = ms_cpu_pose_enqueue;
                    inference_start_time = fused_start;
                    fused_this_frame = true;
                    const bool pose_queued = m_pose_worker->PublishFusedSlot(slot, entry, fused_start_ns);
                    held_fused_slot = -1;
                    if (pose_queued) {
                        device_crop_col = 5;
                        fused_frames_.fetch_add(1, std::memory_order_relaxed);
                        device_crop_enqueued_.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        device_crop_col = -2;
                        device_crop_failed_.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }

        if (!fused_this_frame) {

        // Debayer or duplicate mono channel to prepare for color conversion.
        {
        NVTX_YOLO_DYNAMIC(BuildYoloNvtxLabel(
            "YOLO preprocess/input_ready",
            threadName,
            associated_camera_params_->camera_serial,
            entry,
            associated_camera_params_->gpu_id));
        const auto cpu_preprocess_start = std::chrono::steady_clock::now();
        if (gpu_timing) {
            ck(cudaEventRecord(prof_events.pre_start, yolov8_instance_->stream));
        }
        {
            NVTX_YOLO_DYNAMIC(BuildYoloNvtxLabel(
                "YOLO preprocess_gpu call",
                threadName,
                associated_camera_params_->camera_serial,
                entry,
                associated_camera_params_->gpu_id));
            if (associated_camera_params_->color) {
                // If color, debayer to RGBA first, then our kernel will handle the rest.
                debayer_frame_gpu(associated_camera_params_, &frame_original_gpu_, &debayer_gpu_, npp_ctx);
                yolov8_instance_->preprocess_gpu(
                    debayer_gpu_.d_debayer,
                    camera_width,
                    camera_height,
                    true,
                    preprocess_circle_mask_ptr);
            } else {
                // If mono, pass the raw mono buffer directly to the kernel.
                yolov8_instance_->preprocess_gpu(
                    frame_original_gpu_.d_orig,
                    camera_width,
                    camera_height,
                    false,
                    preprocess_circle_mask_ptr);
            }
        }
        if (yolo_detach_input &&
            entry->yolo_input_detach_requested &&
            entry->yolo_input_ready_event) {
            NVTX_SYNC_DYNAMIC(BuildYoloNvtxLabel(
                "YOLO input_ready event record",
                threadName,
                associated_camera_params_->camera_serial,
                entry,
                associated_camera_params_->gpu_id));
            const auto cpu_input_ready_event_start = std::chrono::steady_clock::now();
            ck(cudaEventRecord(entry->yolo_input_ready_event, yolov8_instance_->stream));
            const auto cpu_input_ready_event_end = std::chrono::steady_clock::now();
            ms_cpu_input_ready_event_record =
                std::chrono::duration<double, std::milli>(
                    cpu_input_ready_event_end - cpu_input_ready_event_start).count();
            entry->yolo_input_ready_host_ns = steady_time_now_ns();
            entry->yolo_input_ready_event_recorded.store(true, std::memory_order_release);
            if (entry->acquisition_receive_host_ns > 0) {
                ms_acquisition_to_yolo_input_ready = static_cast<double>(
                    entry->yolo_input_ready_host_ns - entry->acquisition_receive_host_ns) / 1000000.0;
            }
            ms_worker_start_to_yolo_input_ready = static_cast<double>(
                entry->yolo_input_ready_host_ns - worker_start_host_ns) / 1000000.0;
        }
        if (gpu_timing) {
            ck(cudaEventRecord(prof_events.pre_end, yolov8_instance_->stream));
        }
        const auto cpu_preprocess_end = std::chrono::steady_clock::now();
        ms_cpu_preprocess = std::chrono::duration<double, std::milli>(cpu_preprocess_end - cpu_preprocess_start).count();
        }

        // Logic for dumping a debug frame if requested.
        bool dump_this_frame = m_dump_next_frame.exchange(false);
        if (dump_this_frame)
        {
            const auto cpu_dump_start = std::chrono::steady_clock::now();
            size_t image_size_bytes = (size_t)camera_width * camera_height * 4;
            unsigned char* h_rgba_buffer = new unsigned char[image_size_bytes];
            ck(cudaMemcpy(h_rgba_buffer, debayer_gpu_.d_debayer, image_size_bytes, cudaMemcpyDeviceToHost));
            try {
                cv::Mat rgba_image(camera_height, camera_width, CV_8UC4, h_rgba_buffer);
                cv::Mat bgr_image;
                cv::cvtColor(rgba_image, bgr_image, cv::COLOR_RGBA2BGR);
                std::string filename = "debug_pre_yolo_" + std::string(associated_camera_params_->camera_serial) + "_" + std::to_string(entry->frame_id) + ".png";
                orange::ScopedFsuid fsuid_guard;
                (void)fsuid_guard;
                cv::imwrite(filename, bgr_image);
                std::cout << "[" << threadName << "] Saved debug image to " << filename << std::endl;
            } catch (const cv::Exception& ex) {
                std::cerr << "OpenCV exception while saving debug image: " << ex.what() << std::endl;
            }
            delete[] h_rgba_buffer;
            const auto cpu_dump_end = std::chrono::steady_clock::now();
            ms_cpu_dump = std::chrono::duration<double, std::milli>(cpu_dump_end - cpu_dump_start).count();
        }

        // Preprocess and run inference. These are non-blocking CUDA calls.
        const auto infer_call_start = std::chrono::steady_clock::now();
        inference_start_time = infer_call_start;
        if (gpu_timing) {
            ck(cudaEventRecord(prof_events.infer_start, yolov8_instance_->stream));
        }
        {
            NVTX_YOLO_DYNAMIC(BuildYoloNvtxLabel(
                "YOLO infer enqueue",
                threadName,
                associated_camera_params_->camera_serial,
                entry,
                associated_camera_params_->gpu_id));
            yolov8_instance_->infer();
        }
        const auto infer_call_end = std::chrono::steady_clock::now();
        ms_enqueue = std::chrono::duration<double, std::milli>(infer_call_end - infer_call_start).count();
        if (gpu_timing) {
            ck(cudaEventRecord(prof_events.infer_end, yolov8_instance_->stream));
        }
        ms_cpu_infer_call = std::chrono::duration<double, std::milli>(infer_call_end - infer_call_start).count();

        // ORANGE_ANALYTICS_DEVICE_ROI: select the crop origin on the device from
        // the EfficientNMS outputs, ordered after the graph on the YOLO stream,
        // and mirror it to pinned host memory before the completion event so
        // the CPU can compare it once the wait below returns.
        device_roi_enabled = orange::yolo_flags::DeviceRoiRuns(UseDeviceRoi(), skip_cpu_results) &&
            entry->d_detect_roi && entry->h_detect_roi && yolov8_instance_->num_outputs >= 4;
        if (device_roi_enabled) {
            fill_device_roi_params(device_roi_params);
            const int base = yolov8_instance_->num_inputs;
            launch_detect_roi_kernel(
                static_cast<const int*>(yolov8_instance_->device_ptrs[base + 0]),
                static_cast<const float*>(yolov8_instance_->device_ptrs[base + 1]),
                static_cast<const float*>(yolov8_instance_->device_ptrs[base + 2]),
                static_cast<const int*>(yolov8_instance_->device_ptrs[base + 3]),
                entry->d_detect_roi,
                device_roi_params,
                yolov8_instance_->stream);
            ck(cudaMemcpyAsync(entry->h_detect_roi, entry->d_detect_roi, sizeof(DetectRoi),
                               cudaMemcpyDeviceToHost, yolov8_instance_->stream));
        }

        // ORANGE_ANALYTICS_DEVICE_CROP: cut the pose crop from the device ROI
        // and queue pose right here, on the GPU timeline behind the detect
        // graph, before this thread does any host work. The source read is
        // covered by the completion event recorded just below; the pose
        // thread only wakes to decode.
        if (UseDeviceCrop() && m_pose_worker && m_pose_worker->device_stage_enabled()) {
            if (!device_roi_enabled) {
                device_crop_col = 2;
                device_crop_skipped_.fetch_add(1, std::memory_order_relaxed);
            } else if (GetRuntimeSyntheticDetectionConfig().enabled) {
                // Synthetic boxes never pass through the engine; the CPU path
                // stays authoritative for them.
                device_crop_col = 3;
                device_crop_skipped_.fetch_add(1, std::memory_order_relaxed);
            } else {
                // Source choice mirrors the late-owned-copy contract
                // (late_owned_copy.h): while the late copy is pending the
                // camera buffer is held until after it; an early owned copy
                // is read behind its ready event; a pool copy lives with the
                // entry. A detached camera buffer with no owned copy may be
                // requeued after preprocess, so it is not safe to read here.
                const unsigned char* d_source = nullptr;
                if (entry->late_owned_copy_pending) {
                    d_source = entry->d_image;
                } else if (entry->has_analytics_owned_source()) {
                    ck(cudaStreamWaitEvent(yolov8_instance_->stream, entry->analytics_ready_event, 0));
                    d_source = entry->d_analytics_image;
                } else if (entry->d_image == entry->d_image_pool || !entry->yolo_input_detach_requested) {
                    d_source = entry->d_image;
                }
                if (!d_source) {
                    device_crop_col = 4;
                    device_crop_skipped_.fetch_add(1, std::memory_order_relaxed);
                } else {
                    device_crop_col = m_pose_worker->EnqueueDeviceStage(
                        entry, d_source, entry->width, yolov8_instance_->stream, &ms_cpu_pose_enqueue,
                        &device_pose_done_event);
                    if (device_crop_col == 1) {
                        device_crop_enqueued_.fetch_add(1, std::memory_order_relaxed);
                        // Step 4: queue the late owned pool copy on the pose
                        // stream, right behind the pose graph, so it does not
                        // overlap pose on the die and needs no cross-stream
                        // wait (which stalled this thread; see late_owned_copy.h).
                        if (UseCopyAfterPose() && entry->late_owned_copy_pending) {
                            const auto late_copy_start = std::chrono::steady_clock::now();
                            issue_late_owned_copy_on_stream(
                                entry, m_pose_worker->device_stage_stream(), nullptr, gpu_timing);
                            ms_cpu_late_copy = std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - late_copy_start).count();
                        }
                    } else if (device_crop_col == 0) {
                        device_crop_slot_busy_.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        device_crop_failed_.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }

        // record per-frame event for synchronization
        if (entry->yolo_completion_event) {
            const auto cpu_event_start = std::chrono::steady_clock::now();
            ck(cudaEventRecord(*entry->yolo_completion_event, yolov8_instance_->stream));
            const auto cpu_event_end = std::chrono::steady_clock::now();
            ms_cpu_event_record = std::chrono::duration<double, std::milli>(cpu_event_end - cpu_event_start).count();
            entry->yolo_completion_event_recorded.store(true, std::memory_order_release);
        }

        }  // !fused_this_frame

        // Wait for the GPU to finish, with a timeout. On the fused path the
        // wait is on the slot's detect-done node, which sits after the detect
        // output copies and before crop and pose in the graph.
        cudaEvent_t completion_wait_event = nullptr;
        if (fused_this_frame) {
            completion_wait_event = fused_view.detect_done_event;
        } else if (entry->yolo_completion_event) {
            completion_wait_event = *entry->yolo_completion_event;
        }
        const int timeout_us = 100000; // 100ms timeout

        {
            NVTX_SYNC_DYNAMIC(BuildYoloNvtxLabel(
                "YOLO completion wait",
                threadName,
                associated_camera_params_->camera_serial,
                entry,
                associated_camera_params_->gpu_id));
            sync_wait_start = std::chrono::steady_clock::now();
        if (completion_wait_event) {
            cudaError_t completion_ready_status = cudaEventQuery(completion_wait_event);
            if (completion_ready_status == cudaSuccess) {
                completion_event_ready_before_sync = 1;
            } else if (completion_ready_status == cudaErrorNotReady) {
                completion_event_ready_before_sync = 0;
            } else {
                completion_event_ready_before_sync = -2;
                cudaGetLastError();
            }
        }
        if (orange::yolo_flags::WaitsOnEvent(UseEventSyncWait(), fused_this_frame) &&
            completion_wait_event) {
            cudaError_t result = cudaEventSynchronize(completion_wait_event);
            if (result == cudaSuccess) {
                finished_in_time = true;
            } else {
                ck(result);
            }
        } else {
            while (true) {
                cudaError_t result = cudaStreamQuery(yolov8_instance_->stream);
                if (result == cudaSuccess) {
                    finished_in_time = true;
                    break;
                }
                if (result != cudaErrorNotReady) {
                    // An actual error occurred
                    ck(result);
                    break;
                }

                auto now = std::chrono::steady_clock::now();
                auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(now - inference_start_time).count();

                if (elapsed_us > timeout_us) {
                    std::cerr << "[YoloWorker] WARNING: Inference timed out after " << elapsed_us << "us. Dropping frame." << std::endl;
                    break; // Timed out
                }

                // Wait for a very short time before polling again
                usleep(100);
            }
        }
            sync_wait_end = std::chrono::steady_clock::now();
        }
        ms_sync_wait = std::chrono::duration<double, std::milli>(sync_wait_end - sync_wait_start).count();
        ms_cpu_pre_sync = std::chrono::duration<double, std::milli>(sync_wait_start - cpu_start).count();
        ms_cpu_pre_sync_other = ms_cpu_pre_sync - (
            ms_cpu_wait_event +
            ms_cpu_npp_set_stream +
            ms_cpu_preprocess +
            ms_cpu_input_ready_event_record +
            ms_cpu_dump +
            ms_cpu_infer_call +
            ms_cpu_event_record
        );
        if (ms_cpu_pre_sync_other < 0.0) {
            ms_cpu_pre_sync_other = 0.0;
        }

        // Lever 2d: issue the owned copy only now, ordered after the
        // completion event, so it overlaps neither preprocess (measured
        // 0.29 -> 0.08 ms) nor the TensorRT graph (measured 2.00 -> 2.26 ms
        // when the copy ran alongside it). It runs in the idle part of the
        // frame period; the recorder, gated on YOLO completion anyway, sees
        // the frame about 0.15 ms later than before.
        if (entry->late_owned_copy_pending) {
            if (!finished_in_time && yolov8_instance_ && yolov8_instance_->stream) {
                cudaStreamSynchronize(yolov8_instance_->stream);
            }
            // (On the device crop path with ORANGE_ANALYTICS_COPY_AFTER_POSE
            // the copy was already queued on the pose stream at enqueue time
            // and late_owned_copy_pending is false here.)
            cudaEvent_t* copy_after = nullptr;
            if (finished_in_time && entry->yolo_completion_event) {
                copy_after = entry->yolo_completion_event;
            }
            const auto late_copy_start = std::chrono::steady_clock::now();
            issue_late_owned_copy(entry, copy_after, gpu_timing);
            ms_cpu_late_copy = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - late_copy_start).count();
        }
        const auto timing_reads_start = std::chrono::steady_clock::now();
        if (gpu_timing && finished_in_time) {
            // infer_end precedes the completion event on the same stream, so
            // this synchronize returns immediately after the wait above.
            // On the fused path the four stage events are nodes of the slot
            // graph (fused_timing_); the ingress wait events are recorded
            // outside the graph either way.
            const cudaEvent_t ev_pre_start = fused_this_frame ? fused_timing_.pre_start : prof_events.pre_start;
            const cudaEvent_t ev_pre_end = fused_this_frame ? fused_timing_.pre_end : prof_events.pre_end;
            const cudaEvent_t ev_infer_start = fused_this_frame ? fused_timing_.infer_start : prof_events.infer_start;
            const cudaEvent_t ev_infer_end = fused_this_frame ? fused_timing_.infer_end : prof_events.infer_end;
            ck(cudaEventSynchronize(ev_infer_end));
            if (timed_wait) {
                ck(cudaEventElapsedTime(&ms_wait, prof_events.wait_start, prof_events.wait_end));
            }
            ck(cudaEventElapsedTime(&ms_pre, ev_pre_start, ev_pre_end));
            ck(cudaEventElapsedTime(&ms_gap, ev_pre_end, ev_infer_start));
            ck(cudaEventElapsedTime(&ms_infer, ev_infer_start, ev_infer_end));
            ms_queue = ms_sync_wait - ms_infer;
            if (ms_queue < 0.0) {
                ms_queue = 0.0;
            }
            // Early-owned copy on the acquisition stream (concurrent with
            // preprocess, not serial with it). Only reported once complete.
            if (entry->has_analytics_owned_source() &&
                entry->analytics_copy_timing_start &&
                entry->analytics_copy_timing_end &&
                entry->analytics_copy_timed) {
                const cudaError_t copy_done = cudaEventQuery(entry->analytics_copy_timing_end);
                if (copy_done == cudaSuccess) {
                    ck(cudaEventElapsedTime(
                        &ms_early_copy,
                        entry->analytics_copy_timing_start,
                        entry->analytics_copy_timing_end));
                } else if (copy_done != cudaErrorNotReady) {
                    ck(copy_done);
                } else {
                    cudaGetLastError();
                }
            }
        }
        ms_cpu_timing_reads = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - timing_reads_start).count();
        if (finished_in_time) {
            // Now that the GPU is finished, process the results.
            // This completely REPLACES entry->detections, preventing stale data
            const auto post_start = std::chrono::steady_clock::now();
            if (!skip_cpu_results) {
                yolov8_instance_->postprocess(entry->detections);
            } else {
                entry->detections.clear();
            }
            const auto post_end = std::chrono::steady_clock::now();
            ms_post = std::chrono::duration<double, std::milli>(post_end - post_start).count();
        } else {
            // Timed out, clear any potential partial results
            entry->detections.clear();
        }
        } catch (const std::exception& e) {
            finished_in_time = false;
            processing_failed = true;
            if (held_fused_slot >= 0) {
                device_crop_col = -2;
                device_crop_failed_.fetch_add(1, std::memory_order_relaxed);
            }
            release_after_exception(e.what());
            entry->detections.clear();
        }

        const RuntimeSyntheticDetectionConfig& synthetic_detection_config =
            GetRuntimeSyntheticDetectionConfig();
        const bool synthetic_detection_mode =
            synthetic_detection_config.enabled && finished_in_time && !skip_cpu_results;
        bool synthetic_detection_emitted = false;
        if (synthetic_detection_mode) {
            entry->detections.clear();
            const uint64_t synthetic_frame_id =
                entry->recording_frame_id > 0 ? entry->recording_frame_id : entry->frame_id;
            if (synthetic_frame_id > 0 &&
                (synthetic_frame_id %
                 static_cast<uint64_t>(synthetic_detection_config.every_n_frames)) == 0) {
                entry->detections.push_back(BuildRuntimeSyntheticDetection(
                    synthetic_detection_config,
                    camera_width,
                    camera_height));
                synthetic_detection_emitted = true;
            }
        }

        yolo_event_log::SpatialMaskResult spatial_mask_result;
        spatial_mask_result.raw_detection_count =
            static_cast<int>(entry->detections.size());
        if (!skip_cpu_results &&
            orange::analytics_mask::evaluates_centroid(
                spatial_mask_policy.mode)) {
            const bool enforce = orange::analytics_mask::enforces_centroid(
                spatial_mask_policy.mode);
            std::size_t write_index = 0;
            for (std::size_t raw_index = 0;
                 raw_index < entry->detections.size();
                 ++raw_index) {
                pose::Object& detection = entry->detections[raw_index];
                const orange::analytics_mask::GateDecision decision =
                    orange::analytics_mask::evaluate_box_centroid(
                        detection.rect.x,
                        detection.rect.y,
                        detection.rect.width,
                        detection.rect.height,
                        spatial_mask_policy.centroid_gate_circle);
                if (decision.inside) {
                    ++spatial_mask_result.inside_detection_count;
                    if (enforce) {
                        if (write_index != raw_index) {
                            entry->detections[write_index] = std::move(detection);
                        }
                        ++write_index;
                    }
                    continue;
                }

                ++spatial_mask_result.outside_detection_count;
                yolo_event_log::SpatialMaskOutsideDetection outside;
                outside.raw_index = static_cast<int>(raw_index);
                outside.x_px = detection.rect.x;
                outside.y_px = detection.rect.y;
                outside.width_px = detection.rect.width;
                outside.height_px = detection.rect.height;
                outside.label = detection.label;
                outside.confidence = detection.prob;
                outside.centroid_x_px = decision.centroid_x;
                outside.centroid_y_px = decision.centroid_y;
                outside.signed_boundary_distance_px =
                    decision.signed_boundary_distance_px;
                outside.rejected = enforce;
                spatial_mask_result.outside_detections.push_back(
                    std::move(outside));
            }
            if (enforce) {
                entry->detections.resize(write_index);
            }
        }
        spatial_mask_result.downstream_detection_count =
            static_cast<int>(entry->detections.size());

        // ORANGE_ANALYTICS_DEVICE_ROI: compare the device crop origin with the
        // CPU one the crop producer would compute from entry->detections.
        int device_roi_valid_col = -1;
        int device_roi_match_col = -1;
        if (device_roi_enabled && finished_in_time) {
            const DetectRoi& dev = fused_this_frame ? *fused_view.h_roi : *entry->h_detect_roi;
            device_roi_valid_col = dev.valid;
            device_roi_frames_.fetch_add(1, std::memory_order_relaxed);
            const bool mask_trimmed =
                spatial_mask_result.raw_detection_count != spatial_mask_result.downstream_detection_count;
            if (synthetic_detection_mode) {
                // Synthetic detections are injected on the CPU and never pass
                // through the engine, so the device result is not comparable.
                device_roi_match_col = 3;
                device_roi_masked_.fetch_add(1, std::memory_order_relaxed);
            } else if (mask_trimmed && !device_roi_params.centroid_gate) {
                device_roi_match_col = 2;
                device_roi_masked_.fetch_add(1, std::memory_order_relaxed);
            } else {
                const bool cpu_has = !entry->detections.empty();
                int cpu_x = 0, cpu_y = 0, cpu_px = 0, cpu_py = 0;
                const int pose_w = device_roi_params.pose_crop_w > 0 ? device_roi_params.pose_crop_w : device_roi_params.crop_w;
                const int pose_h = device_roi_params.pose_crop_h > 0 ? device_roi_params.pose_crop_h : device_roi_params.crop_h;
                if (cpu_has) {
                    const pose::Object best = *std::max_element(
                        entry->detections.begin(), entry->detections.end(),
                        [](const pose::Object& a, const pose::Object& b) { return a.prob < b.prob; });
                    const float cx = best.rect.x + best.rect.width * 0.5f;
                    const float cy = best.rect.y + best.rect.height * 0.5f;
                    cpu_x = std::clamp(static_cast<int>(cx) - device_roi_params.crop_w / 2, 0,
                                       entry->width - device_roi_params.crop_w);
                    cpu_y = std::clamp(static_cast<int>(cy) - device_roi_params.crop_h / 2, 0,
                                       entry->height - device_roi_params.crop_h);
                    cpu_px = std::clamp(static_cast<int>(cx) - pose_w / 2, 0, entry->width - pose_w);
                    cpu_py = std::clamp(static_cast<int>(cy) - pose_h / 2, 0, entry->height - pose_h);
                }
                const bool match = (cpu_has == (dev.valid == 1)) &&
                    (!cpu_has || (cpu_x == dev.crop_x && cpu_y == dev.crop_y &&
                                  cpu_px == dev.pose_crop_x && cpu_py == dev.pose_crop_y));
                device_roi_match_col = match ? 1 : 0;
                if (match) {
                    device_roi_matches_.fetch_add(1, std::memory_order_relaxed);
                } else {
                    device_roi_mismatches_.fetch_add(1, std::memory_order_relaxed);
                    if (device_roi_logged_mismatches_.fetch_add(1, std::memory_order_relaxed) < 10) {
                        std::cerr << "[YOLO] device ROI mismatch cam="
                                  << associated_camera_params_->camera_serial
                                  << " frame=" << entry->frame_id
                                  << " cpu has=" << cpu_has << " crop=(" << cpu_x << "," << cpu_y << ")"
                                  << " pose=(" << cpu_px << "," << cpu_py << ")"
                                  << " device valid=" << dev.valid << " crop=(" << dev.crop_x << "," << dev.crop_y << ")"
                                  << " pose=(" << dev.pose_crop_x << "," << dev.pose_crop_y << " size " << dev.pose_crop_w << ")"
                                  << " n=" << dev.num_dets << " best=" << dev.best_index
                                  << " score=" << dev.score << " cpu_n=" << entry->detections.size()
                                  << std::endl;
                    }
                }
            }
        }

        target_filter_output_valid_this_frame_ = false;
        // A frame that failed before its device selection was queued stepped the
        // filter on neither side.
        if (active_target_filter_.enabled && !skip_cpu_results && !synthetic_detection_mode &&
            !(processing_failed && !device_roi_enabled)) {
            const DetectRoi* device_result = nullptr;
            if (device_roi_enabled && finished_in_time) {
                device_result = fused_this_frame ? fused_view.h_roi : entry->h_detect_roi;
            }
            StepTargetFilterHostTwin(entry, device_roi_enabled, finished_in_time, device_result);
        }

        // Update velocity tracking with new detections
#if YOLO_PROFILE
        const auto track_start = std::chrono::steady_clock::now();
#endif
        if (!skip_cpu_results) {
            uint64_t current_timestamp_us = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()
            ).count();
            velocity_tracker_.updateTracking(entry->detections, current_timestamp_us);
        }
#if YOLO_PROFILE
        const auto track_end = std::chrono::steady_clock::now();
        ms_track = std::chrono::duration<double, std::milli>(track_end - track_start).count();
#endif

        if (!skip_cpu_results) {
            entry->yolo_detect_done_host_ns = steady_time_now_ns();
            if (entry->acquisition_receive_host_ns > 0) {
                ms_acquisition_to_detect_done = static_cast<double>(
                    entry->yolo_detect_done_host_ns - entry->acquisition_receive_host_ns) / 1000000.0;
            }
            ms_worker_start_to_detect_done = static_cast<double>(
                entry->yolo_detect_done_host_ns - worker_start_host_ns) / 1000000.0;
        }

        // Mark if we have detections
        entry->has_detections = !entry->detections.empty();
        entry->detections_ready.store(true);

        // Feed crop production after detections are finalized. In inline mode we
        // keep the WORKER_ENTRY alive until this worker finishes its remaining
        // CPU-side bookkeeping, then release it normally at the end.
        const bool inline_crop_producer =
            !skip_cpu_results &&
            m_crop_worker &&
            entry->analytics_owned_frame_valid &&
            UseInlineCropProducer();
        if (!skip_cpu_results && m_crop_worker) {
            if (inline_crop_producer) {
                m_crop_worker->ProcessEntryInline(entry);
            } else {
                bool enqueue_rejected = false;
                if (!retain_and_enqueue_worker_entry(
                        m_crop_worker,
                        m_recycle_queue,
                        entry,
                        WorkerEntryReleaseContext{
                            associated_camera_params_
                                ? associated_camera_params_->camera_serial.c_str()
                                : nullptr,
                            "yolo_crop"},
                        &enqueue_rejected) &&
                    enqueue_rejected) {
                    std::cerr << "[YOLO] Crop worker enqueue rejected"
                              << " cam=" << (associated_camera_params_
                                                 ? associated_camera_params_->camera_serial
                                                 : "unknown")
                              << " frame=" << entry->frame_id
                              << " recording_frame=" << entry->recording_frame_id
                              << std::endl;
                }
            }
        }

        // NEW: Update Frame IPC with YOLO detection results
        const auto ipc_start = std::chrono::steady_clock::now();
        uint64_t frame_id_for_ipc = entry->ipc_frame_id;
        if (frame_id_for_ipc == 0) {
            frame_id_for_ipc = (entry->recording_frame_id > 0)
                               ? entry->recording_frame_id
                               : entry->frame_id;
        }

        FrameIPCManager* frame_ipc = entry->frame_ipc_manager;
        const bool frame_ipc_enabled = frame_ipc && frame_ipc->isEnabled();
        const bool frame_ipc_v2_enabled =
            frame_ipc_enabled && frame_ipc->isV2Enabled();
        const std::string frame_ipc_queue_name = frame_ipc
            ? frame_ipc->getQueueName()
            : shaman_v2::queue_name_for_camera_serial(associated_camera_params_->camera_serial);
        bool frame_ipc_update_requested = false;
        std::string frame_ipc_request_status = frame_ipc_enabled
            ? "not_requested_zero_detections"
            : "not_enabled";

        const std::string detection_model_id =
            (associated_camera_select_ && associated_camera_select_->yolo_model)
                ? build_model_id_from_path(associated_camera_select_->yolo_model)
                : "unknown";
        const uint64_t detection_model_id_hash =
            shaman_v2::fnv1a64(detection_model_id);

        std::string yolo_status;
        std::string yolo_error;
        if (processing_failed) {
            yolo_status = orange::yolo_frame_failure::kRowStatus;
            yolo_error = orange::yolo_frame_failure::kRowError;
            frame_ipc_request_status = frame_ipc_enabled
                ? "not_requested_failed"
                : "not_enabled";
        } else if (!finished_in_time) {
            yolo_status = "timeout";
            yolo_error = "inference_timeout";
            frame_ipc_request_status = frame_ipc_enabled
                ? "not_requested_failed"
                : "not_enabled";
        } else if (skip_cpu_results) {
            yolo_status = "failed";
            yolo_error = "cpu_results_skipped";
            frame_ipc_request_status = frame_ipc_enabled
                ? "not_requested_failed"
                : "not_enabled";
        } else if (entry->has_detections) {
            yolo_status = "detections";
            frame_ipc_request_status = frame_ipc_enabled ? "queued" : "not_enabled";
        } else {
            yolo_status = "zero_detections";
            if (frame_ipc_enabled &&
                spatial_mask_result.raw_detection_count > 0 &&
                spatial_mask_result.outside_detection_count > 0 &&
                orange::analytics_mask::enforces_centroid(
                    spatial_mask_policy.mode)) {
                frame_ipc_request_status = "not_requested_spatial_gate";
            } else {
                frame_ipc_request_status = frame_ipc_enabled
                    ? "not_requested_zero_detections"
                    : "not_enabled";
            }
        }
        if (synthetic_detection_mode && !frame_ipc_v2_enabled) {
            frame_ipc_request_status = "not_requested_synthetic_runtime";
        }

        // The frame's pose status as detect leaves it. On the device stage
        // (device crop or fused graph) pose runs on every frame queued to it
        // and its result follows; a frame not queued (slot busy, no safe
        // source, synthetic boxes, path not taken) is not requested, and a
        // failed queue is failed. The crop pipeline path decides later, per
        // crop, so the expectation stays.
        std::optional<shaman_v2::PoseStatus> live_pose_status;
        if (m_pose_worker && m_pose_worker->device_stage_enabled() &&
            device_crop_col != 1 && device_crop_col != 5) {
            live_pose_status = device_crop_col == -2
                ? shaman_v2::PoseStatus::kFailed
                : shaman_v2::PoseStatus::kNotRequested;
        }

        if (frame_ipc_enabled && !synthetic_detection_mode) {
            std::vector<shaman::Object> shaman_objects;
            shaman_v2::DetectionStatus live_status =
                shaman_v2::DetectionStatus::kFailed;
            shaman_v2::DetectionResultReason detection_reason =
                shaman_v2::DetectionResultReason::kProcessingFailed;
            if (finished_in_time && !skip_cpu_results) {
                shaman_objects = conv_shaman(entry->detections);
                live_status = shaman_objects.empty()
                    ? shaman_v2::DetectionStatus::kZeroDetections
                    : shaman_v2::DetectionStatus::kDetections;
                if (spatial_mask_result.raw_detection_count == 0) {
                    detection_reason =
                        shaman_v2::DetectionResultReason::kNoSourceDetections;
                } else if (spatial_mask_result.downstream_detection_count == 0) {
                    detection_reason =
                        shaman_v2::DetectionResultReason::kAllDetectionsRejectedByMask;
                } else if (spatial_mask_result.downstream_detection_count >
                           static_cast<int>(shaman_v2::kMaxObjects)) {
                    live_status = shaman_v2::DetectionStatus::kFailed;
                    detection_reason =
                        shaman_v2::DetectionResultReason::kObjectsTruncated;
                } else {
                    detection_reason = shaman_v2::DetectionResultReason::kNone;
                }
            } else if (processing_failed) {
                live_status = orange::yolo_frame_failure::kLiveStatus;
                detection_reason = orange::yolo_frame_failure::kLiveReason;
            } else if (!finished_in_time) {
                detection_reason =
                    shaman_v2::DetectionResultReason::kInferenceTimeout;
            } else if (skip_cpu_results) {
                detection_reason =
                    shaman_v2::DetectionResultReason::kCpuResultsSkipped;
            }
            frame_ipc_update_requested =
                frame_ipc->updateFrameWithDetectionResult(
                    frame_id_for_ipc,
                    entry->frame_id,
                    live_status,
                    std::move(shaman_objects),
                    static_cast<uint32_t>(std::max(
                        0, spatial_mask_result.raw_detection_count)),
                    static_cast<uint32_t>(std::max(
                        0, spatial_mask_result.downstream_detection_count)),
                    detection_model_id_hash,
                    detection_reason,
                    false,
                    live_pose_status);
            frame_ipc_request_status = frame_ipc_update_requested
                ? "queued"
                : "not_enabled";
        } else if (synthetic_detection_mode && frame_ipc_v2_enabled) {
            // Synthetic runtime detections are test-only, but when live IPC is
            // explicitly enabled they still need a terminal state so the base
            // slot cannot remain pending forever. Mark every emitted object
            // synthetic so Citrus cannot mistake this path for production
            // detector output.
            std::vector<shaman::Object> synthetic_objects =
                conv_shaman(entry->detections);
            const uint32_t synthetic_count = static_cast<uint32_t>(
                synthetic_objects.size());
            const auto synthetic_status = synthetic_objects.empty()
                ? shaman_v2::DetectionStatus::kZeroDetections
                : shaman_v2::DetectionStatus::kDetections;
            const auto synthetic_reason = synthetic_objects.empty()
                ? shaman_v2::DetectionResultReason::kNoSourceDetections
                : shaman_v2::DetectionResultReason::kNone;
            frame_ipc_update_requested =
                frame_ipc->publishSyntheticYoloResult(
                    frame_id_for_ipc,
                    entry->frame_id,
                    std::move(synthetic_objects),
                    synthetic_count,
                    synthetic_count,
                    detection_model_id_hash,
                    synthetic_status,
                    synthetic_reason,
                    live_pose_status);
            frame_ipc_request_status = frame_ipc_update_requested
                ? "queued"
                : "not_enabled";
        }
        live_result_sent = true;
        const auto ipc_end = std::chrono::steady_clock::now();
        ms_ipc = std::chrono::duration<double, std::milli>(ipc_end - ipc_start).count();

        // Handle ENet sending if configured
        const auto enet_start = std::chrono::steady_clock::now();
        if (!skip_cpu_results && !synthetic_detection_mode && enet_target_peer_ && associated_camera_select_->send_yolo_via_enet && !entry->detections.empty()) {
            // ENet code remains unchanged
        }
        const auto enet_end = std::chrono::steady_clock::now();
        ms_enet = std::chrono::duration<double, std::milli>(enet_end - enet_start).count();

        const bool has_recording_frame = entry->recording_frame_id > 0;
        if (event_logger_ && !entry->recording_folder.empty() && has_recording_frame) {
            yolo_event_log::YoloResultRecord record;
            record.recording_folder = entry->recording_folder;
            record.status = std::move(yolo_status);
            record.error = std::move(yolo_error);
            record.local_frame_id = entry->frame_id;
            record.camera_frame_id = entry->camera_frame_id != 0
                ? entry->camera_frame_id
                : entry->frame_id;
            record.recording_frame_id = entry->recording_frame_id;
            record.ipc_frame_id = frame_id_for_ipc;
            record.record_active = entry->recording_frame_id > 0;
            record.camera_timestamp = entry->timestamp;
            record.timestamp_sys_ns = entry->timestamp_sys;
            record.event_epoch_us = get_epoch_time_us();
            record.event_monotonic_us = get_steady_time_us();
            record.gpu_id = associated_camera_params_->gpu_id;
            record.source_width = associated_camera_params_->width;
            record.source_height = associated_camera_params_->height;
            record.engine_path = associated_camera_select_->yolo_model
                ? associated_camera_select_->yolo_model
                : "";
            record.model_id = build_model_id_from_path(record.engine_path);
            record.detection_source = synthetic_detection_mode
                ? "synthetic_center_box"
                : "model";
            record.synthetic_runtime_detection = synthetic_detection_mode;
            if (synthetic_detection_mode && synthetic_detection_emitted) {
                record.error = "synthetic_runtime_detection_non_production";
            }
            record.detections = entry->detections;
            spatial_mask_result.policy = spatial_mask_policy_json;
            spatial_mask_result.policy_generation = spatial_mask_generation;
            record.spatial_mask = std::move(spatial_mask_result);
            if (active_target_filter_.enabled) {
                record.target_filter_enabled = true;
                record.target_filter_config = active_spatial_mask_policy_.target_filter;
                record.target_filter_pixels_per_mm = active_spatial_mask_policy_.pixels_per_mm;
                record.target_filter_registration_id = active_spatial_mask_policy_.registration_id;
                record.target_filter_output_valid = target_filter_output_valid_this_frame_;
                record.target_filter_output = last_target_filter_output_;
            }
            record.queue_name = frame_ipc_queue_name;
            record.ipc_enabled = frame_ipc_enabled;
            record.ipc_requested = frame_ipc_update_requested;
            record.ipc_request_status = std::move(frame_ipc_request_status);
            event_logger_->Enqueue(std::move(record));
        }

        const auto cpu_end = std::chrono::steady_clock::now();
        ms_total = std::chrono::duration<double, std::milli>(cpu_end - cpu_start).count();
        ms_cpu_post_sync = std::chrono::duration<double, std::milli>(cpu_end - sync_wait_end).count();
#if YOLO_PROFILE
        prof_count++;
        if (prof_count % kYoloProfileLogEvery == 0) {
            std::cout << "[YOLO_TIME] " << threadName
                      << " wait=" << ms_wait << "ms"
                      << " pre=" << ms_pre << "ms"
                      << " gap=" << ms_gap << "ms"
                      << " enqueue=" << ms_enqueue << "ms"
                      << " infer=" << ms_infer << "ms"
                      << " sync=" << ms_sync_wait << "ms"
                      << " cpu_wait=" << ms_cpu_wait_event << "ms"
                      << " cpu_npp_set=" << ms_cpu_npp_set_stream << "ms"
                      << " cpu_pre=" << ms_cpu_preprocess << "ms"
                      << " cpu_dump=" << ms_cpu_dump << "ms"
                      << " cpu_infer=" << ms_cpu_infer_call << "ms"
                      << " cpu_event=" << ms_cpu_event_record << "ms"
                      << " cpu_pre_sync=" << ms_cpu_pre_sync << "ms"
                      << " cpu_pre_other=" << ms_cpu_pre_sync_other << "ms"
                      << " cpu_post_sync=" << ms_cpu_post_sync << "ms"
                      << " queue=" << ms_queue << "ms"
                      << " post=" << ms_post << "ms"
                      << " track=" << ms_track << "ms"
                      << " ipc=" << ms_ipc << "ms"
                      << " enet=" << ms_enet << "ms"
                      << " total=" << ms_total << "ms"
                      << std::endl;
        }
#endif

        if (perf_logger_ && !perf_log_folder_.empty() && has_recording_frame) {
            perf_sample_counter_++;
            if (perf_sample_counter_ % static_cast<uint64_t>(perf_sample_rate_) == 0) {
                yolo_perf::YoloPerfRecord record;
                record.frame_id = entry->frame_id;
                record.recording_frame_id = entry->recording_frame_id;
                record.timestamp = entry->timestamp;
                record.timestamp_sys = entry->timestamp_sys;
                record.queue_depth = GetCountQueueInSize();
                record.queue_depth_at_enqueue = entry->yolo_queue_depth_at_enqueue;
                record.queue_depth_after_enqueue = entry->yolo_queue_depth_after_enqueue;
                record.queue_depth_after_dequeue = entry->yolo_queue_depth_after_dequeue;
                record.queue_depth_at_worker_start = queue_depth_at_worker_start;
                record.fps = current_fps_.load(std::memory_order_relaxed);
                record.ok = finished_in_time ? 1 : 0;
                record.yolo_affinity_configured = scheduling_snapshot.affinity_configured;
                record.yolo_affinity_applied = scheduling_snapshot.affinity_applied;
                record.yolo_affinity_env_key = scheduling_snapshot.affinity_env_key;
                record.yolo_affinity_requested_cpus =
                    scheduling_snapshot.affinity_requested_cpus;
                record.yolo_affinity_effective_cpus =
                    scheduling_snapshot.affinity_effective_cpus;
                record.acquisition_to_worker_start_ms = ms_acquisition_to_worker_start;
                record.acquisition_to_ptp_done_ms = ms_acquisition_to_ptp_done;
                record.ptp_done_to_yolo_resource_ready_ms =
                    ms_ptp_done_to_yolo_resource_ready;
                record.yolo_resource_ready_to_pointer_attrs_done_ms =
                    ms_yolo_resource_ready_to_pointer_attrs_done;
                record.pointer_attrs_done_to_ingress_event_record_ms =
                    ms_pointer_attrs_done_to_ingress_event_record;
                record.ingress_event_record_to_yolo_dispatch_ready_ms =
                    ms_ingress_event_record_to_yolo_dispatch_ready;
                record.yolo_dispatch_ready_to_yolo_enqueue_ms =
                    ms_yolo_dispatch_ready_to_yolo_enqueue;
                record.recording_submit_call_ms = ms_recording_submit_call;
                record.recording_submit_to_yolo_enqueue_ms =
                    ms_recording_submit_to_yolo_enqueue;
                record.acquisition_to_yolo_enqueue_ms = ms_acquisition_to_yolo_enqueue;
                record.yolo_enqueue_push_ms = ms_yolo_enqueue_push;
                record.yolo_enqueue_to_dequeue_ms = ms_yolo_enqueue_to_dequeue;
                record.yolo_dequeue_to_worker_start_ms = ms_yolo_dequeue_to_worker_start;
                record.yolo_queue_wait_ms = ms_yolo_queue_wait;
                record.oldest_frame_age_at_worker_start_ms =
                    ms_oldest_frame_age_at_worker_start;
                record.oldest_queued_frame_age_at_worker_start_ms =
                    ms_oldest_queued_frame_age_at_worker_start;
                record.ingress_event_record_to_worker_start_ms = ms_ingress_event_record_to_worker_start;
                record.acquisition_to_yolo_input_ready_ms = ms_acquisition_to_yolo_input_ready;
                record.worker_start_to_yolo_input_ready_ms = ms_worker_start_to_yolo_input_ready;
                record.acquisition_to_detect_done_ms = ms_acquisition_to_detect_done;
                record.worker_start_to_detect_done_ms = ms_worker_start_to_detect_done;
                record.service_sequence = service_skew.service_sequence;
                record.camera_service_sequence = service_skew.camera_service_sequence;
                record.active_camera_count = service_skew.active_camera_count;
                record.same_camera_service_gap_ms = service_skew.same_camera_service_gap_ms;
                record.service_skew_latest_other_ms =
                    service_skew.service_skew_latest_other_ms;
                record.service_skew_oldest_other_ms =
                    service_skew.service_skew_oldest_other_ms;
                record.service_count_skew_vs_min =
                    service_skew.service_count_skew_vs_min;
                record.service_count_skew_range =
                    service_skew.service_count_skew_range;
                record.ingress_event_ready_before_wait = ingress_event_ready_before_wait;
                record.wait_ms = ms_wait;
                record.pre_ms = ms_pre;
                record.gap_ms = ms_gap;
                record.enqueue_ms = ms_enqueue;
                record.infer_ms = ms_infer;
                record.sync_ms = ms_sync_wait;
                record.completion_event_ready_before_sync = completion_event_ready_before_sync;
                record.cpu_wait_event_ms = ms_cpu_wait_event;
                record.cpu_ingress_event_query_ms = ms_cpu_ingress_event_query;
                record.cpu_stream_wait_event_ms = ms_cpu_stream_wait_event;
                record.cpu_npp_set_stream_ms = ms_cpu_npp_set_stream;
                record.cpu_preprocess_ms = ms_cpu_preprocess;
                record.cpu_input_ready_event_record_ms = ms_cpu_input_ready_event_record;
                record.cpu_dump_ms = ms_cpu_dump;
                record.cpu_infer_call_ms = ms_cpu_infer_call;
                record.cpu_event_record_ms = ms_cpu_event_record;
                record.cpu_pre_sync_ms = ms_cpu_pre_sync;
                record.cpu_pre_sync_other_ms = ms_cpu_pre_sync_other;
                record.cpu_post_sync_ms = ms_cpu_post_sync;
                record.queue_ms = ms_queue;
                record.post_ms = ms_post;
                record.track_ms = ms_track;
                record.ipc_ms = ms_ipc;
                record.enet_ms = ms_enet;
                record.total_ms = ms_total;
                record.sync_mode = orange::yolo_flags::SyncModeLabel(
                    orange::yolo_flags::WaitsOnEvent(UseEventSyncWait(), fused_this_frame));
                record.early_copy_ms = ms_early_copy;
                record.gpu_timing = gpu_timing ? 1 : 0;
                record.device_roi_valid = device_roi_valid_col;
                record.device_roi_match = device_roi_match_col;
                record.device_crop = device_crop_col;
                record.cpu_pose_enqueue_ms = ms_cpu_pose_enqueue;
                record.cpu_late_copy_ms = ms_cpu_late_copy;
                record.cpu_timing_reads_ms = ms_cpu_timing_reads;
                perf_logger_->Enqueue(record);
            }
        }
    } catch (const std::exception& e) {
        // Outside the detection itself (a log or an allocation on this
        // thread): end the frame as far as it had not got.
        release_after_exception(e.what());
        orange::yolo_frame_failure::publish_no_detections_if_pending(*entry);
        FrameIPCManager* frame_ipc = entry->frame_ipc_manager;
        if (!live_result_sent && frame_ipc && frame_ipc->isEnabled()) {
            try {
                std::optional<shaman_v2::PoseStatus> pose_status;
                if (m_pose_worker && m_pose_worker->device_stage_enabled() &&
                    device_crop_col != 1 && device_crop_col != 5) {
                    pose_status = device_crop_col == -2
                        ? shaman_v2::PoseStatus::kFailed
                        : shaman_v2::PoseStatus::kNotRequested;
                }
                const uint64_t ipc_frame_id = entry->ipc_frame_id != 0
                    ? entry->ipc_frame_id
                    : (entry->recording_frame_id > 0 ? entry->recording_frame_id : entry->frame_id);
                frame_ipc->updateFrameWithDetectionResult(
                    ipc_frame_id, entry->frame_id,
                    orange::yolo_frame_failure::kLiveStatus, {}, 0, 0,
                    shaman_v2::fnv1a64(
                        associated_camera_select_ && associated_camera_select_->yolo_model
                            ? build_model_id_from_path(associated_camera_select_->yolo_model)
                            : std::string("unknown")),
                    orange::yolo_frame_failure::kLiveReason, false, pose_status);
            } catch (const std::exception& ipc_error) {
                NoteWorkerException(ipc_error.what());
            }
        }
    }

    // Reference counting for recycling the WORKER_ENTRY.
    release_worker_entry_to_recycle(m_recycle_queue, entry, release_context);

    // This worker doesn't pass an item to its own output queue so we return false
    return false;
}

void YoloWorker::WorkerReset() {
    last_fps_update_time_ = std::chrono::steady_clock::now();
    frame_counter_ = 0;
    current_fps_ = 0.0;
    perf_sample_counter_ = 0;
}
