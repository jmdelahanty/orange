#include "NvEncoder/NvEncoderCuda.h"
#include "FFmpegWriter.h"
#include "crop_kept_region_record.h"
#include "media_content_digest.h"
#include "external_recorder_ipc_protocol.h"
#include "external_recorder_frame_metadata.h"
#include "external_recorder_duration_limit.h"
#include "encoder_qp_map.h"
#include "fsuid_guard.h"
#include "recording_encoding_budget.h"
#include "video_encode_profile.h"

#include <cuda.h>
#include <execinfo.h>
#include <cuda_runtime.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cmath>
#include <csignal>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

std::atomic<bool> g_stop_requested{false};

struct Options {
    std::string socket_path;
    int gpu_id = 0;
    uint64_t max_frames = 0;
    std::string csv_path;
    bool encode = false;
    uint32_t encode_max_fps = 0;
    uint32_t encode_queue_depth = 8;
    uint32_t encode_prewarm_slots = 0;
    uint64_t encode_prewarm_bytes = 0;
    bool encode_prewarm_peer_copy = false;
    bool direct_input_source = false;
    bool deferred_source_release = false;
    // Lever 2c: encode straight from the NV12-shaped acquisition pool buffer
    // (registered with NVENC once per pointer) with no copy, releasing the
    // source by RELEASE after NVENC has unmapped it. Implies direct-source
    // and deferred-release. Frames from another GPU, or without the nv12_pool
    // layout token, fall back to the direct-source copy.
    bool registered_source = false;
    // Not an option: set by parse_options for every full-frame HEVC stream of
    // the native (CUDA 13) build. The same-GPU shard then encodes from native
    // NV12 arrays; H.264 is not validated there and keeps the registered source.
    bool native_local_input = false;
    // Optional PTX surface-write update for the native local backend. Empty
    // keeps the validated CUDA copy-engine path.
    std::string native_local_kernel_ptx;
    // Early peer staging (2026-09-17): a shard on a GPU other than the
    // source GPU copies the pool frame into a recorder-owned NV12 staging
    // buffer at descriptor arrival (intake thread, detect-gated) instead of
    // inside the encode loop. The 3.2 ms peer copy then overlaps the NVENC
    // input wait instead of adding to it, and the pool entry is released as
    // soon as the copy lands. Requires registered_source (external input
    // slots) and the nv12_pool layout; same-GPU shards are unaffected.
    bool early_peer_stage = false;
    // Explicit CUDA peer access from an other-GPU shard to the source GPU
    // (2026-09-17). Without it a device-to-device copy between the two dies
    // is not guaranteed to use the PCIe peer path; the probe only ever
    // relied on cudaIpcMemLazyEnablePeerAccess at handle import, which acts
    // for the importing (source) device's context.
    bool peer_access = false;
    // Early staging as a push: issue the staging copy from the source GPU's
    // context (its copy engine writes into the shard GPU's staging buffer,
    // posted PCIe writes) instead of the shard GPU pulling (PCIe reads).
    // Only meaningful with early_peer_stage.
    bool early_stage_push = false;
    bool prewarm_first_picture = true;
    // Phase-locked encode submission (2026-09-18): on the same-GPU (local)
    // full-frame shard, hold each frame and submit it to NVENC no earlier
    // than capture + encode_phase_ms (system clock, from the descriptor's
    // timestamp_sys). The driver's Convert_PL2BL kernels (0.62 ms of SM
    // time per 4512x4512 frame, in this process's context) then land in a
    // window after the analytics' detect and pose graphs instead of drifting
    // onto them. 0 = off.
    double encode_phase_ms = 0.0;
    // Split submit/harvest (2026-09-18): on Linux nvEncLockBitstream blocks
    // until the frame is encoded, so one encode thread that submits and then
    // locks sits about 11 ms per frame (extra_output_delay 1) and cannot hold
    // the phase for the next frame. With split_submit the encode thread only
    // maps and submits (SubmitFrameOnly, returns in ~0.2 ms) and a harvest
    // thread locks the bitstreams in order, writes the packets and releases
    // the sources. Direct-source (registered / early-staged) loop only.
    bool split_submit = false;
    // Owner push (2026-09-19): the analytics process copies each frame that
    // routes to a peer-GPU shard into a staging buffer this recorder exported
    // (STAGE lines at prewarm), and sends the FRAME with staged=<index> once
    // the copy is complete. The peer shard then never reads the pool buffer:
    // a peer read of an IPC-imported buffer collapses to ~3 GB/s under load
    // while a push from the source die holds 6 GB/s (tools/p2p_ipc_pull_bench).
    // The shard returns slots with STAGEFREE <index>. Full-frame shards only.
    bool owner_push = false;
    uint32_t owner_push_slots = 8;
    // Offline re-encode (2026-10-09, chroma repair of owner-push GOPs): read
    // raw 8-bit luma frames (width*height bytes each) from a file or stdin,
    // encode them with this recorder's NVENC configuration (the same flags as
    // the recording) and neutral chroma, and write Annex B packets. No IPC.
    std::string offline_reencode_input;
    std::string offline_reencode_output;
    uint32_t offline_width = 4512;
    uint32_t offline_height = 4512;
    // "gray" = width*height bytes per frame; "yuv420p" = planar 4:2:0 frames
    // as a decoder emits them (only the luma plane is used), which spares the
    // decoder side a per-frame pixel-format conversion.
    std::string offline_input_format = "gray";
    // Offline experiments only (never set by a recording): spatial adaptive
    // quantization, and a per-picture QP delta map read from a file.
    int offline_aq = -1;              // -1 = leave the profile's setting (off)
    uint32_t offline_aq_strength = 0; // 0 = driver's choice, else 1..15
    std::string offline_qp_delta_map; // int8 per 32 px CTB (16 px MB for H.264), raster order, one grid per frame
    // Grey outside the larva's box (crop_kept_region.h, DRAFT, sw-5mpc): the
    // declaration, the recording's crop_meta.csv, and the crop_video_frame_index
    // of the first input frame (-1 = not given; there is no safe default).
    std::string offline_outside_fill;
    std::string offline_crop_meta;
    int64_t offline_crop_meta_first_frame = -1;
    size_t shard_count = 1;  // set by make_shard_options; the STAGE line tells the client the routing modulus
    // Added to gop_index before the shard modulus (env ORANGE_EXTERNAL_RECORDER_GOP_ROUTE_OFFSET,
    // --gop-route-offset): lets the two cameras of one card alternate their peer windows.
    uint32_t gop_route_offset = 0;
    uint32_t fps = 60;
    std::string codec = "hevc";
    std::string preset = "p1";
    std::string tuning = "ll";
    std::string rate_control_mode = "vbr";
    uint32_t quality_value = 20;
    uint32_t gop = 25;
    uint32_t max_pending_gops = 8;
    uint64_t max_pending_bytes = 268435456;
    uint64_t max_pending_frontier_age_ms = 2000;
    uint64_t max_writer_queue_packets = 512;
    uint64_t max_writer_queue_bytes = 134217728;
    uint32_t bitrate_bps = 150000000;
    uint32_t max_bitrate_bps = 150000000;
    uint32_t vbv_buffer_size = 150000000;
    uint32_t extra_output_delay = 3;
    bool monochrome = true;
    std::string bitstream_out_path;
    std::string mp4_out_path;
    // Rolling clips go under <rolling_clip_root>/clips/clip_N/ instead of next
    // to the mp4 (so a crop recorder's clips can sit beside the full-frame
    // clips, as the transfer envelope requires). Empty: the mp4's directory.
    std::string rolling_clip_root;
    std::string mp4_keyframe_path;
    std::string metadata_csv_path;
    bool write_frame_metadata = true;
    std::string encode_csv_path;
    std::string summary_json_path;
    std::string status_json_path;
    std::string gop_routing_csv_path;
    // Producer-side media content digests (receipt-backed sealer, 2026-10-09):
    // after each video finalizes, its path is handed to one SCHED_IDLE hasher
    // thread (never blocking the writer) that writes
    // <video>.content_digest.json. ORANGE_EXTERNAL_RECORDER_CONTENT_DIGEST_RECEIPTS=1
    // enables it (default off until the receipt-aware sealer is released);
    // ORANGE_EXTERNAL_RECORDER_RECORDING_ROOT names the run folder that holds
    // recording_session.json (default: the parent of the summary JSON's
    // directory); receipts name video_path relative to it and session_id =
    // its basename. See src/media_content_digest.h.
    bool content_digest_receipts = false;
    std::string content_digest_recording_root;
    uint32_t content_digest_queue_capacity = 64;
    uint32_t content_digest_finish_wait_ms = 10000;
    orange::media_digest::ContentDigestHasher* content_digest_hasher = nullptr;
    std::string session_id;
    std::string stream_id;
    std::string stream_kind = "full_frame";
    std::string output_kind = "full";
    uint32_t record_for_seconds = 0;
    uint32_t clip_seconds = 0;
    uint64_t terminal_tail_coalesce_frames = 0;
    uint64_t min_free_bytes = 0;
    uint64_t low_space_warning_bytes = 0;
    int shard_id = 0;
    std::vector<int> shard_gpu_ids;
    std::string routing_policy = "single_shard";
    bool preserve_shard_mp4s = false;
    orange::encoding::QpMapPolicy importance_map;
};

struct FrameDescriptor {
    std::string camera_serial;
    std::string session_id;
    std::string stream_id;
    uint64_t recording_frame_id = 0;
    uint64_t local_frame_id = 0;
    uint64_t gop_index = 0;
    uint32_t frame_index_within_gop = 0;
    int source_gpu_id = -1;
    int assigned_gpu_id = -1;
    int assigned_shard_id = 0;
    int width = 0;
    int height = 0;
    int pixel_format = 0;
    uint64_t bytes = 0;
    uint64_t timestamp = 0;
    uint64_t timestamp_sys = 0;
    std::string routing_policy = "single_shard";
    std::string handle_hex;
    bool nv12_pool = false;
    int staged_index = -1;  // owner push: frame already copied into this shard staging slot  // source buffer is Y plane + chroma(128) plane
    // Ingress reached its deferred-release cap: copy the frame into a
    // recorder-owned staging buffer and RELEASE the source at once instead
    // of holding the pool entry until NVENC unmaps it.
    bool copy_release = false;
    uint64_t pool_bytes = 0;  // full NV12-shaped pool allocation (bytes is the Y plane only)
};

struct ImportedHandle {
    void* ptr = nullptr;
};

struct Sample {
    uint64_t frame_index = 0;
    std::string camera_serial;
    std::string session_id;
    std::string stream_id;
    uint64_t recording_frame_id = 0;
    uint64_t local_frame_id = 0;
    uint64_t gop_index = 0;
    uint32_t frame_index_within_gop = 0;
    int source_gpu_id = -1;
    int assigned_gpu_id = -1;
    int assigned_shard_id = 0;
    std::string routing_policy = "single_shard";
    uint64_t bytes = 0;
    double total_ms = 0.0;
    double open_handle_ms = 0.0;
    double copy_ms = 0.0;
    bool opened_handle = false;
    bool detach_copied = true;
    bool encode_enqueued = false;
    bool encode_skipped = false;
    bool encode_dropped = false;
    uint64_t encode_queue_depth = 0;
};

struct IpcProtocolState {
    bool recorder_hello_sent = false;
    bool client_hello_received = false;
    uint64_t recorder_status_messages_sent = 0;
    uint64_t recorder_status_send_failures = 0;
    uint64_t client_control_messages_received = 0;
    uint64_t client_drain_messages_received = 0;
    uint64_t client_finalize_messages_received = 0;
    bool client_drain_received = false;
    bool client_finalize_received = false;
    uint64_t client_drain_first_frame_count = 0;
    uint64_t client_finalize_frame_count = 0;
    std::string client_control_state = "open";
    std::string descriptor_intake_end_reason = "not_started";
    bool descriptor_intake_completed_cleanly = false;
    bool duration_safety_ceiling_exceeded = false;
    uint64_t duration_safety_rejected_descriptor_ordinal = 0;
    uint64_t duration_safety_rejected_recording_frame_id = 0;
    std::string last_client_control_command;
    std::string last_client_control_reason;
};

void signal_handler(int)
{
    g_stop_requested.store(true, std::memory_order_release);
}

// A crash leaves the recorder's status "stopped by signal" and the session
// incomplete even when every frame and the summary were already written
// (first seen 2026-10-09: one GUI crop recorder, SIGSEGV in libnvcuvid at
// teardown). Print a raw backtrace to stderr (the recorder log) so the next
// occurrence names the frame, then re-raise with the default action.
void crash_handler(int sig)
{
    void* frames[64];
    const int count = backtrace(frames, 64);
    const char* name = sig == SIGSEGV ? "SIGSEGV" : sig == SIGABRT ? "SIGABRT" : sig == SIGBUS ? "SIGBUS" : "signal";
    char line[128];
    const int n = std::snprintf(line, sizeof(line), "external_recorder_ipc_probe fatal %s (%d); backtrace (%d frames):\n", name, sig, count);
    if (n > 0) (void)!write(STDERR_FILENO, line, static_cast<size_t>(n));
    backtrace_symbols_fd(frames, count, STDERR_FILENO);
    std::signal(sig, SIG_DFL);
    raise(sig);
}

[[noreturn]] void usage(const char* argv0, int exit_code)
{
    std::ostream& out = exit_code == 0 ? std::cout : std::cerr;
    out
        << "Usage:\n"
        << "  " << argv0 << " --socket <path> [options]\n\n"
        << "Options:\n"
        << "  --socket <path>       Unix socket path to listen on.\n"
        << "  --gpu-id <int>        CUDA device for recorder-owned detach copy. Default 0.\n"
        << "  --max-frames <int>    Exit after this many frames. 0 means until signal. Default 0.\n"
        << "  --csv <path>          Optional timing CSV.\n"
        << "  --encode              Encode detached frames in a worker thread after ACK.\n"
        << "  --encode-max-fps <int> Encode at most this FPS. 0 means every frame. Default 0.\n"
        << "  --encode-queue-depth <int> Recorder-owned detach slots. Default 8.\n"
        << "  --prewarm-slots <int> Preallocate this many encode detach slots per shard. Default 0.\n"
        << "  --prewarm-bytes <int> Frame byte size for pre-listen detach slot allocation. Default 0.\n"
        << "  --prewarm-peer-copy   After first IPC import, copy 1 byte into each shard to warm peer paths.\n"
        << "  --direct-input-source Copy IPC source directly into NVENC input before ACK. Experimental.\n"
        << "  --deferred-source-release Send RELEASE after source consumption; ACK only accepts work. Experimental.\n"
        << "  --split-submit        Submit on the encode thread, lock bitstreams on a harvest thread (env ORANGE_EXTERNAL_RECORDER_SPLIT_SUBMIT=1). Default off.\n"
        << "  --offline-reencode-input <path|->  Offline mode: raw 8-bit luma frames to encode with neutral chroma (no IPC)\n"
        << "  --offline-reencode-output <path>   Offline mode: Annex B output; <path>.frames.csv lists bytes per frame\n"
        << "  --offline-width/--offline-height    Offline frame size (default 4512x4512)\n"
        << "  --offline-input-format gray|yuv420p Offline input layout (default gray; yuv420p uses the luma plane only)\n"
        << "  --offline-aq 0|1      Offline mode only: spatial adaptive quantization (a recording always runs with it off)\n"
        << "  --offline-aq-strength <1..15>       Offline mode only: spatial AQ strength (default: the driver's choice)\n"
        << "  --offline-qp-delta-map <path>       Offline mode only: int8 QP delta per 32 px block (16 px for H.264), raster order,\n"
        << "                        one ceil(width/block) x ceil(height/block) grid per input frame, added to the encoder's QP\n"
        << "  --offline-outside-fill <json>       Offline mode only, DRAFT: grey outside the detection box (orange.crop_outside_fill v1).\n"
        << "                        Writes <output>.kept_region.csv, <output>.outside_fill.json and <output>.kept_region_summary.json.\n"
        << "                        Needs --output-kind crop and the next two options:\n"
        << "  --offline-crop-meta <csv>           The recording's Cam<serial>_crop_meta.csv (its crop video must be lossless)\n"
        << "  --offline-crop-meta-first-frame <n> crop_video_frame_index of the first input frame\n"
        << "  --owner-push          Peer-GPU shards export staging slots; the analytics process pushes frames into them (env ORANGE_EXTERNAL_RECORDER_OWNER_PUSH=1, slots ORANGE_EXTERNAL_RECORDER_OWNER_PUSH_SLOTS). Default off.\n"
        << "  --native-local-kernel-ptx <path> Use PTX surface-write Y updates for native local input (env ORANGE_EXTERNAL_RECORDER_NATIVE_KERNEL_PTX).\n"
        << "  --registered-source   Encode from the NV12-shaped pool buffer registered with NVENC (no copy); implies --direct-input-source and --deferred-source-release. Default on since 2026-09-04 (env ORANGE_EXTERNAL_RECORDER_REGISTERED_SOURCE=0 disables).\n"
        << "  --early-peer-stage    Other-GPU shards copy the pool frame into a staging buffer at descriptor arrival, before the NVENC input wait. Default on since 2026-09-17 (env ORANGE_EXTERNAL_RECORDER_EARLY_PEER_STAGE=0 disables).\n"
        << "  --encode-phase-ms <ms> Local full-frame shard: submit each frame to NVENC no earlier than capture + ms (env ORANGE_EXTERNAL_RECORDER_ENCODE_PHASE_MS). 0 = off.\n"
        << "  --early-stage-push    Issue the early staging copy from the source GPU (push) instead of the shard GPU (pull) (env ORANGE_EXTERNAL_RECORDER_EARLY_STAGE_PUSH=1).\n"
        << "  --peer-access         Enable CUDA peer access from an other-GPU shard to the source GPU before its copies (env ORANGE_EXTERNAL_RECORDER_PEER_ACCESS=1).\n"
        << "  --fps <int>           Encoder nominal FPS. Default 60.\n"
        << "  --codec <hevc|h264>   Default hevc.\n"
        << "  --preset <p1|p3|p5|p7> Default p1.\n"
        << "  --tuning <ll|ull|hq|lossless> Default ll.\n"
        << "  --rate-control <vbr|vbr_cq|cqp> Default vbr. Ignored for lossless tuning.\n"
        << "  --quality <0..51>     VBR-CQ target quality or CQP quantizer. Default 20.\n"
        << "  --gop <int>           GOP length. Default 25.\n"
        << "  --max-pending-gops <int> Fail if merged output buffers more GOPs. Default 8.\n"
        << "  --max-pending-bytes <int> Fail if merged output buffers more bytes. Default 268435456.\n"
        << "  --max-pending-frontier-age-ms <int> Fail if the next releasable GOP stalls longer. Default 2000.\n"
        << "  --max-writer-queue-packets <int> Per-MP4-writer packet limit. Default 512.\n"
        << "  --max-writer-queue-bytes <int> Per-MP4-writer byte limit. Default 134217728.\n"
        << "  --bitrate-bps <int>   Average bitrate. Default 150000000.\n"
        << "  --max-bitrate-bps <int> Max bitrate. Default 150000000.\n"
        << "  --vbv-buffer-size <int> VBV buffer size. Default 150000000.\n"
        << "  --extra-output-delay <int> NvEncoder extra output delay. Default 3.\n"
        << "  --bitstream-out <path> Optional raw elementary stream output.\n"
        << "  --mp4-out <path>       Optional MP4 output. Implies --encode.\n"
        << "  --mp4-keyframe <path>  Optional keyframe sidecar path for --mp4-out.\n"
        << "  --metadata-csv <path>  Per-video-frame timestamp CSV. Defaults to <mp4-stem>_meta.csv.\n"
        << "  --encode-csv <path>   Optional external encode timing CSV.\n"
        << "  --summary-json <path>  Optional run summary JSON.\n"
        << "  --status-json <path>   Optional live status/heartbeat JSON.\n"
        << "  --gop-routing-csv <path> Optional per-frame route/shard CSV.\n"
        << "  --session-id <id>     Session id for artifacts. Defaults to first descriptor.\n"
        << "  --stream-id <id>      Stream id for artifacts. Defaults to camera serial.\n"
        << "  --stream-kind <kind>  Stream kind label: full_frame or crop. Default full_frame.\n"
        << "  --output-kind <kind>  Output kind label: full or crop. Default full.\n"
        << "  --record-for-seconds <int> Session recording duration intent. Default 0.\n"
        << "  --clip-seconds <int>  Enable GOP-aligned rolling clip MP4 outputs. Default 0.\n"
        << "  --rolling-clip-root <dir>  Write rolling clips under <dir>/clips/clip_N/ instead of beside the mp4 (crop recorders use the full-frame recorder's root so every output of a clip shares its directory).\n"
        << "  --terminal-tail-coalesce-frames <int> Coalesce this many overrun frames into the final requested clip. Default GOP length.\n"
        << "  --min-free-bytes <int> Require this much available storage before listening. Default 0.\n"
        << "  --low-space-warning-bytes <int> Mark storage_preflight.low_space below this available-byte threshold. Default 0.\n"
        << "  --shard-id <int>      Recorder shard id for this process/lane. Default 0.\n"
        << "  --shard-gpu-ids <csv> Diagnostic multi-shard GPU ids, e.g. 5,6.\n"
        << "  --routing-policy <name> Routing policy label. Default single_shard.\n"
        << "  --preserve-shard-mp4s Keep diagnostic per-shard MP4 files after merged output finalizes.\n"
        << "  --importance-map-mode <off|static_dish_prior> Default off.\n"
        << "  --importance-map-center-x-px <float> Protected circle center X in source camera pixels.\n"
        << "  --importance-map-center-y-px <float> Protected circle center Y in source camera pixels.\n"
        << "  --importance-map-radius-px <float> Protected circle radius in source camera pixels.\n"
        << "  --importance-map-halo-px <float> Neutral halo outside the protected circle. Default 64.\n"
        << "  --importance-map-inside-delta-qp <int> Inside-circle QP delta. Default -2.\n"
        << "  --importance-map-halo-delta-qp <int> Halo QP delta. Default 0.\n"
        << "  --importance-map-outside-delta-qp <int> Outside QP delta. Default 2.\n"
        << "  --monochrome          Enable NVENC monochrome encoding. Default.\n"
        << "  --no-monochrome       Disable monochrome encoding.\n"
        << "  --help\n";
    std::exit(exit_code);
}

uint64_t parse_u64(const std::string& value, const char* name)
{
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(value.c_str(), &end, 10);
    if (end == value.c_str() || *end != '\0') {
        throw std::runtime_error(std::string("Invalid ") + name + ": " + value);
    }
    return static_cast<uint64_t>(parsed);
}

int parse_i32(const std::string& value, const char* name)
{
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (end == value.c_str() || *end != '\0' ||
        parsed < 0 || parsed > std::numeric_limits<int>::max()) {
        throw std::runtime_error(std::string("Invalid ") + name + ": " + value);
    }
    return static_cast<int>(parsed);
}

int parse_signed_i32(const std::string& value, const char* name)
{
    char* end = nullptr;
    const long parsed = std::strtol(value.c_str(), &end, 10);
    if (end == value.c_str() || *end != '\0' ||
        parsed < std::numeric_limits<int>::min() ||
        parsed > std::numeric_limits<int>::max()) {
        throw std::runtime_error(std::string("Invalid ") + name + ": " + value);
    }
    return static_cast<int>(parsed);
}

double parse_finite_double(const std::string& value, const char* name)
{
    char* end = nullptr;
    const double parsed = std::strtod(value.c_str(), &end);
    if (end == value.c_str() || *end != '\0' || !std::isfinite(parsed)) {
        throw std::runtime_error(std::string("Invalid ") + name + ": " + value);
    }
    return parsed;
}

std::vector<int> parse_i32_list(const std::string& value, const char* name)
{
    std::vector<int> out;
    std::stringstream stream(value);
    std::string item;
    while (std::getline(stream, item, ',')) {
        item.erase(
            item.begin(),
            std::find_if(item.begin(), item.end(), [](unsigned char ch) {
                return !std::isspace(ch);
            }));
        item.erase(
            std::find_if(item.rbegin(), item.rend(), [](unsigned char ch) {
                return !std::isspace(ch);
            }).base(),
            item.end());
        if (item.empty()) {
            throw std::runtime_error(std::string("Invalid empty item in ") + name);
        }
        out.push_back(parse_i32(item, name));
    }
    if (out.empty()) {
        throw std::runtime_error(std::string("Invalid empty ") + name);
    }
    return out;
}

uint32_t parse_u32(const std::string& value, const char* name)
{
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(value.c_str(), &end, 10);
    if (end == value.c_str() || *end != '\0' ||
        parsed > std::numeric_limits<uint32_t>::max()) {
        throw std::runtime_error(std::string("Invalid ") + name + ": " + value);
    }
    return static_cast<uint32_t>(parsed);
}

std::string lower_ascii(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

bool env_flag_enabled(const char* name, bool default_value = false)
{
    const char* value = std::getenv(name);
    if (!value || !*value) {
        return default_value;
    }
    const std::string normalized = lower_ascii(value);
    return normalized == "1" ||
           normalized == "true" ||
           normalized == "yes" ||
           normalized == "on";
}

uint64_t env_u64(const char* name, const uint64_t default_value)
{
    const char* value = std::getenv(name);
    if (!value || !*value) {
        return default_value;
    }
    return parse_u64(value, name);
}

// Hand a finalized video to the receipt hasher. Never blocks; a refused or
// disabled request is a normal, counted outcome. Call only after the writer
// has been destroyed (trailer, playback patch and finalization sidecar done).
void request_content_digest_receipt(const Options& options, const std::string& video_path)
{
    if (!options.content_digest_receipts || !options.content_digest_hasher || video_path.empty()) {
        return;
    }
    const std::filesystem::path root = options.content_digest_recording_root.empty()
        ? std::filesystem::path(options.summary_json_path).parent_path().parent_path()
        : std::filesystem::path(options.content_digest_recording_root);
    orange::media_digest::ReceiptRequest request;
    request.video_path = video_path;
    request.recording_root = root.string();
    request.session_id = root.filename().string();
    (void)options.content_digest_hasher->try_enqueue(std::move(request));
}

Options parse_options(int argc, char** argv)
{
    Options options;
    options.direct_input_source =
        env_flag_enabled("ORANGE_EXTERNAL_RECORDER_DIRECT_INPUT", false);
    options.deferred_source_release =
        env_flag_enabled("ORANGE_EXTERNAL_RECORDER_DEFERRED_RELEASE", false);
    // Default on since 2026-09-04 (lever 2c; 30-minute endurance passed).
    // ORANGE_EXTERNAL_RECORDER_REGISTERED_SOURCE=0 restores the copy path.
    if (const char* kernel_env = std::getenv("ORANGE_EXTERNAL_RECORDER_NATIVE_KERNEL_PTX");
        kernel_env && *kernel_env) {
        options.native_local_kernel_ptx = kernel_env;
    }
    options.registered_source =
        env_flag_enabled("ORANGE_EXTERNAL_RECORDER_REGISTERED_SOURCE", true);
    // Default on since 2026-09-17 (600 s endurance passed, zero camera drops).
    // ORANGE_EXTERNAL_RECORDER_EARLY_PEER_STAGE=0 restores the in-loop copy.
    options.early_peer_stage =
        env_flag_enabled("ORANGE_EXTERNAL_RECORDER_EARLY_PEER_STAGE", true);
    options.peer_access =
        env_flag_enabled("ORANGE_EXTERNAL_RECORDER_PEER_ACCESS", false);
    options.early_stage_push =
        env_flag_enabled("ORANGE_EXTERNAL_RECORDER_EARLY_STAGE_PUSH", false);
    // One real picture through NVENC per non-native shard during preparation
    // (output discarded, next real picture forced IDR); see
    // prewarm_first_picture(). ORANGE_EXTERNAL_RECORDER_PREWARM_FIRST_PICTURE=0 disables it.
    options.prewarm_first_picture =
        env_flag_enabled("ORANGE_EXTERNAL_RECORDER_PREWARM_FIRST_PICTURE", true);
    options.content_digest_receipts =
        env_flag_enabled("ORANGE_EXTERNAL_RECORDER_CONTENT_DIGEST_RECEIPTS", false);
    if (const char* root_env = std::getenv("ORANGE_EXTERNAL_RECORDER_RECORDING_ROOT"); root_env && *root_env) {
        options.content_digest_recording_root = root_env;
    }
    if (const char* cap_env = std::getenv("ORANGE_EXTERNAL_RECORDER_CONTENT_DIGEST_QUEUE"); cap_env && *cap_env) {
        options.content_digest_queue_capacity = parse_u32(cap_env, "ORANGE_EXTERNAL_RECORDER_CONTENT_DIGEST_QUEUE");
    }
    if (const char* wait_env = std::getenv("ORANGE_EXTERNAL_RECORDER_CONTENT_DIGEST_FINISH_WAIT_MS"); wait_env && *wait_env) {
        options.content_digest_finish_wait_ms = parse_u32(wait_env, "ORANGE_EXTERNAL_RECORDER_CONTENT_DIGEST_FINISH_WAIT_MS");
    }
    if (const char* phase_env = std::getenv("ORANGE_EXTERNAL_RECORDER_ENCODE_PHASE_MS"); phase_env && *phase_env) {
        options.encode_phase_ms = std::atof(phase_env);
    }
    options.split_submit =
        env_flag_enabled("ORANGE_EXTERNAL_RECORDER_SPLIT_SUBMIT", false);
    options.owner_push =
        env_flag_enabled("ORANGE_EXTERNAL_RECORDER_OWNER_PUSH", false);
    if (const char* off_env = std::getenv("ORANGE_EXTERNAL_RECORDER_GOP_ROUTE_OFFSET"); off_env && *off_env) {
        options.gop_route_offset = static_cast<uint32_t>(std::max(0, std::atoi(off_env)));
    }
    if (const char* slots_env = std::getenv("ORANGE_EXTERNAL_RECORDER_OWNER_PUSH_SLOTS"); slots_env && *slots_env) {
        options.owner_push_slots = static_cast<uint32_t>(std::max(1, std::atoi(slots_env)));
    }
    // NVENC pipelining depth. With the default 3 the driver defers its input
    // conversion kernels (Convert_PL2BL) until the engine picks the frame up,
    // about two frames after submission, so the phase lock cannot place them;
    // with 0 or 1 they run about 0.2 ms after the encode call (nsys, 2026-09-18).
    if (const char* od_env = std::getenv("ORANGE_EXTERNAL_RECORDER_EXTRA_OUTPUT_DELAY"); od_env && *od_env) {
        options.extra_output_delay = static_cast<uint32_t>(std::atoi(od_env));
    }
    options.min_free_bytes =
        env_u64("ORANGE_EXTERNAL_RECORDER_MIN_FREE_BYTES", 0);
    options.low_space_warning_bytes =
        env_u64("ORANGE_EXTERNAL_RECORDER_LOW_SPACE_WARNING_BYTES", 0);
    options.preserve_shard_mp4s =
        env_flag_enabled("ORANGE_EXTERNAL_RECORDER_PRESERVE_SHARD_MP4S", false);
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        std::string inline_value;
        const std::size_t equals = arg.find('=');
        if (arg.rfind("--", 0) == 0 && equals != std::string::npos) {
            inline_value = arg.substr(equals + 1);
            arg = arg.substr(0, equals);
        }
        auto consume = [&](const char* name) -> std::string {
            if (!inline_value.empty()) {
                return inline_value;
            }
            if (i + 1 >= argc) {
                throw std::runtime_error(std::string("Missing value for ") + name);
            }
            return argv[++i];
        };

        if (arg == "--help" || arg == "-h") {
            usage(argv[0], 0);
        } else if (arg == "--socket") {
            options.socket_path = consume(arg.c_str());
        } else if (arg == "--gpu-id" || arg == "--gpu") {
            options.gpu_id = parse_i32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--max-frames") {
            options.max_frames = parse_u64(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--csv") {
            options.csv_path = consume(arg.c_str());
        } else if (arg == "--encode") {
            options.encode = true;
        } else if (arg == "--encode-max-fps") {
            options.encode_max_fps = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--encode-queue-depth") {
            options.encode_queue_depth = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--prewarm-slots") {
            options.encode_prewarm_slots = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--prewarm-bytes") {
            options.encode_prewarm_bytes = parse_u64(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--prewarm-peer-copy") {
            options.encode_prewarm_peer_copy = true;
        } else if (arg == "--direct-input-source") {
            options.direct_input_source = true;
        } else if (arg == "--deferred-source-release") {
            options.deferred_source_release = true;
        } else if (arg == "--native-local-kernel-ptx") {
            options.native_local_kernel_ptx = consume(arg.c_str());
        } else if (arg == "--registered-source") {
            options.registered_source = true;
        } else if (arg == "--early-peer-stage") {
            options.early_peer_stage = true;
        } else if (arg == "--peer-access") {
            options.peer_access = true;
        } else if (arg == "--early-stage-push") {
            options.early_stage_push = true;
        } else if (arg == "--encode-phase-ms") {
            options.encode_phase_ms = std::atof(consume(arg.c_str()).c_str());
        } else if (arg == "--split-submit") {
            options.split_submit = true;
        } else if (arg == "--owner-push") {
            options.owner_push = true;
        } else if (arg == "--gop-route-offset") {
            options.gop_route_offset = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--fps") {
            options.fps = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--codec") {
            options.codec = lower_ascii(consume(arg.c_str()));
        } else if (arg == "--preset") {
            options.preset = lower_ascii(consume(arg.c_str()));
        } else if (arg == "--tuning") {
            options.tuning = lower_ascii(consume(arg.c_str()));
        } else if (arg == "--rate-control") {
            options.rate_control_mode = lower_ascii(consume(arg.c_str()));
        } else if (arg == "--quality" || arg == "--cq" || arg == "--qp") {
            options.quality_value = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--gop") {
            options.gop = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--max-pending-gops") {
            options.max_pending_gops = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--max-pending-bytes") {
            options.max_pending_bytes = parse_u64(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--max-pending-frontier-age-ms") {
            options.max_pending_frontier_age_ms = parse_u64(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--max-writer-queue-packets") {
            options.max_writer_queue_packets = parse_u64(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--max-writer-queue-bytes") {
            options.max_writer_queue_bytes = parse_u64(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--bitrate-bps") {
            options.bitrate_bps = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--max-bitrate-bps") {
            options.max_bitrate_bps = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--vbv-buffer-size") {
            options.vbv_buffer_size = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--extra-output-delay") {
            options.extra_output_delay = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--bitstream-out") {
            options.bitstream_out_path = consume(arg.c_str());
            options.encode = true;
        } else if (arg == "--mp4-out") {
            options.mp4_out_path = consume(arg.c_str());
            options.encode = true;
        } else if (arg == "--offline-reencode-input") {
            options.offline_reencode_input = consume(arg.c_str());
        } else if (arg == "--offline-reencode-output") {
            options.offline_reencode_output = consume(arg.c_str());
        } else if (arg == "--offline-width") {
            options.offline_width = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--offline-height") {
            options.offline_height = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--offline-input-format") {
            options.offline_input_format = consume(arg.c_str());
        } else if (arg == "--offline-aq") {
            options.offline_aq = parse_u32(consume(arg.c_str()), arg.c_str()) ? 1 : 0;
        } else if (arg == "--offline-aq-strength") {
            options.offline_aq_strength = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--offline-qp-delta-map") {
            options.offline_qp_delta_map = consume(arg.c_str());
        } else if (arg == "--offline-outside-fill") {
            options.offline_outside_fill = consume(arg.c_str());
        } else if (arg == "--offline-crop-meta") {
            options.offline_crop_meta = consume(arg.c_str());
        } else if (arg == "--offline-crop-meta-first-frame") {
            options.offline_crop_meta_first_frame = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--rolling-clip-root") {
            options.rolling_clip_root = consume(arg.c_str());
        } else if (arg == "--mp4-keyframe" || arg == "--mp4-keyframe-path") {
            options.mp4_keyframe_path = consume(arg.c_str());
        } else if (arg == "--metadata-csv") {
            options.metadata_csv_path = consume(arg.c_str());
        } else if (arg == "--encode-csv") {
            options.encode_csv_path = consume(arg.c_str());
        } else if (arg == "--summary-json") {
            options.summary_json_path = consume(arg.c_str());
        } else if (arg == "--status-json") {
            options.status_json_path = consume(arg.c_str());
        } else if (arg == "--gop-routing-csv") {
            options.gop_routing_csv_path = consume(arg.c_str());
        } else if (arg == "--session-id") {
            options.session_id = consume(arg.c_str());
        } else if (arg == "--stream-id") {
            options.stream_id = consume(arg.c_str());
        } else if (arg == "--stream-kind") {
            options.stream_kind = lower_ascii(consume(arg.c_str()));
        } else if (arg == "--output-kind") {
            options.output_kind = lower_ascii(consume(arg.c_str()));
        } else if (arg == "--record-for-seconds") {
            options.record_for_seconds = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--clip-seconds") {
            options.clip_seconds = parse_u32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--terminal-tail-coalesce-frames") {
            options.terminal_tail_coalesce_frames =
                parse_u64(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--min-free-bytes") {
            options.min_free_bytes = parse_u64(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--low-space-warning-bytes") {
            options.low_space_warning_bytes =
                parse_u64(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--shard-id") {
            options.shard_id = parse_i32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--shard-gpu-ids") {
            options.shard_gpu_ids = parse_i32_list(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--routing-policy") {
            options.routing_policy = lower_ascii(consume(arg.c_str()));
        } else if (arg == "--preserve-shard-mp4s") {
            options.preserve_shard_mp4s = true;
        } else if (arg == "--no-preserve-shard-mp4s") {
            options.preserve_shard_mp4s = false;
        } else if (arg == "--importance-map-mode") {
            options.importance_map.mode = orange::encoding::normalize_qp_map_mode(
                consume(arg.c_str()));
        } else if (arg == "--importance-map-center-x-px") {
            options.importance_map.circle.center_x_px =
                parse_finite_double(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--importance-map-center-y-px") {
            options.importance_map.circle.center_y_px =
                parse_finite_double(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--importance-map-radius-px") {
            options.importance_map.circle.radius_px =
                parse_finite_double(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--importance-map-halo-px") {
            options.importance_map.halo_px =
                parse_finite_double(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--importance-map-inside-delta-qp") {
            options.importance_map.inside_delta_qp =
                parse_signed_i32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--importance-map-halo-delta-qp") {
            options.importance_map.halo_delta_qp =
                parse_signed_i32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--importance-map-outside-delta-qp") {
            options.importance_map.outside_delta_qp =
                parse_signed_i32(consume(arg.c_str()), arg.c_str());
        } else if (arg == "--importance-map-source-artifact-path") {
            options.importance_map.source_artifact_path = consume(arg.c_str());
        } else if (arg == "--importance-map-source-artifact-sha256") {
            options.importance_map.source_artifact_sha256 = consume(arg.c_str());
        } else if (arg == "--importance-map-source-artifact-fingerprint") {
            options.importance_map.source_artifact_fingerprint = consume(arg.c_str());
        } else if (arg == "--monochrome") {
            options.monochrome = true;
        } else if (arg == "--no-monochrome") {
            options.monochrome = false;
        } else {
            throw std::runtime_error("Unknown argument: " + arg);
        }
    }

    if (options.socket_path.empty() && options.offline_reencode_output.empty()) {
        throw std::runtime_error("--socket is required");
    }
    if (options.offline_reencode_output.empty() &&
        (options.offline_aq >= 0 || options.offline_aq_strength != 0 ||
         !options.offline_qp_delta_map.empty())) {
        throw std::runtime_error(
            "--offline-aq, --offline-aq-strength and --offline-qp-delta-map need --offline-reencode-output");
    }
    const bool any_outside_fill = !options.offline_outside_fill.empty() ||
        !options.offline_crop_meta.empty() || options.offline_crop_meta_first_frame >= 0;
    if (any_outside_fill &&
        (options.offline_reencode_output.empty() || options.offline_outside_fill.empty() ||
         options.offline_crop_meta.empty() || options.offline_crop_meta_first_frame < 0)) {
        throw std::runtime_error(
            "--offline-outside-fill, --offline-crop-meta and --offline-crop-meta-first-frame "
            "go together and need --offline-reencode-output");
    }
    if (any_outside_fill && options.output_kind != "crop") {
        throw std::runtime_error("--offline-outside-fill needs --output-kind crop");
    }
    if (options.offline_aq_strength > 15) {
        throw std::runtime_error("--offline-aq-strength must be 1..15");
    }
    if (options.socket_path.size() >= sizeof(sockaddr_un{}.sun_path)) {
        throw std::runtime_error("--socket path is too long");
    }
    if (options.encode_queue_depth == 0) {
        throw std::runtime_error("--encode-queue-depth must be positive");
    }
    if (options.gop == 0) {
        throw std::runtime_error("--gop must be positive");
    }
    orange::external_recorder::DurationSafetyLimit duration_limit;
    std::string duration_limit_error;
    if (!orange::external_recorder::ResolveDurationSafetyLimit(
            options.record_for_seconds,
            options.fps,
            options.gop,
            &duration_limit,
            &duration_limit_error)) {
        throw std::runtime_error(duration_limit_error);
    }
    if (options.max_pending_gops == 0) {
        throw std::runtime_error("--max-pending-gops must be positive");
    }
    if (options.max_pending_bytes == 0) {
        throw std::runtime_error("--max-pending-bytes must be positive");
    }
    if (options.max_pending_frontier_age_ms == 0) {
        throw std::runtime_error("--max-pending-frontier-age-ms must be positive");
    }
    if (options.max_writer_queue_packets == 0) {
        throw std::runtime_error("--max-writer-queue-packets must be positive");
    }
    if (options.max_writer_queue_bytes == 0) {
        throw std::runtime_error("--max-writer-queue-bytes must be positive");
    }
    if (options.max_writer_queue_packets >
            static_cast<uint64_t>(std::numeric_limits<size_t>::max()) ||
        options.max_writer_queue_bytes >
            static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        throw std::runtime_error("MP4 writer queue limit exceeds platform size_t");
    }
    if (options.encode_prewarm_slots > options.encode_queue_depth) {
        throw std::runtime_error("--prewarm-slots must be less than or equal to --encode-queue-depth");
    }
    if (options.codec != "hevc" && options.codec != "h264") {
        throw std::runtime_error("--codec must be hevc or h264");
    }
    if (options.rate_control_mode != "vbr" &&
        options.rate_control_mode != "vbr_cq" &&
        options.rate_control_mode != "cqp") {
        throw std::runtime_error("--rate-control must be vbr, vbr_cq, or cqp");
    }
    if (options.quality_value > 51) {
        throw std::runtime_error("--quality must be <= 51");
    }
    if (options.routing_policy.empty()) {
        throw std::runtime_error("--routing-policy must not be empty");
    }
    if (options.stream_kind != "full_frame" && options.stream_kind != "crop") {
        throw std::runtime_error("--stream-kind must be full_frame or crop");
    }
    if (options.output_kind != "full" && options.output_kind != "crop") {
        throw std::runtime_error("--output-kind must be full or crop");
    }
    if (!options.shard_gpu_ids.empty() && options.shard_gpu_ids.size() < 2) {
        throw std::runtime_error("--shard-gpu-ids requires at least two GPU ids");
    }
    if (!options.shard_gpu_ids.empty() && options.routing_policy == "single_shard") {
        options.routing_policy = "gop_modulo";
    }
    std::string importance_map_error;
    if (!orange::encoding::validate_qp_map_policy(
            options.importance_map,
            &importance_map_error)) {
        throw std::runtime_error("Invalid importance map: " + importance_map_error);
    }
    if (options.importance_map.enabled() && options.stream_kind != "full_frame") {
        throw std::runtime_error(
            "Importance maps are currently supported only for full_frame streams");
    }
#ifdef ORANGE_NVENC_NATIVE_ARRAY_INPUT
    options.native_local_input = options.stream_kind == "full_frame" && options.codec == "hevc";
#endif
    if (options.native_local_input) {
        options.registered_source = true;
    }
    if (!options.native_local_kernel_ptx.empty()) {
#ifndef ORANGE_NVENC_NATIVE_ARRAY_INPUT
        throw std::runtime_error(
            "--native-local-kernel-ptx requires the isolated CUDA13/NVENC13 recorder build");
#else
        if (!options.native_local_input) {
            throw std::runtime_error(
                "--native-local-kernel-ptx applies only to full-frame HEVC streams");
        }
        std::ifstream kernel_ptx(options.native_local_kernel_ptx, std::ios::binary);
        if (!kernel_ptx) {
            throw std::runtime_error(
                "Native local kernel PTX is missing or unreadable: " +
                options.native_local_kernel_ptx);
        }
#endif
    }
    if (options.registered_source) {
        options.direct_input_source = true;
        options.deferred_source_release = true;
    }
    return options;
}

void check_cuda(cudaError_t status, const char* call)
{
    if (status != cudaSuccess) {
        throw std::runtime_error(
            std::string(call) + " failed: " + cudaGetErrorString(status));
    }
}

void check_cu(CUresult status, const char* call)
{
    if (status != CUDA_SUCCESS) {
        const char* name = nullptr;
        const char* text = nullptr;
        cuGetErrorName(status, &name);
        cuGetErrorString(status, &text);
        throw std::runtime_error(
            std::string(call) + " failed: " + (name ? name : "CUDA_ERROR") +
            " " + (text ? text : ""));
    }
}

double elapsed_ms(std::chrono::steady_clock::time_point start)
{
    return static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start).count()) / 1000000.0;
}

std::string ipc_handle_to_hex(const cudaIpcMemHandle_t& handle)
{
    static const char* digits = "0123456789abcdef";
    const auto* bytes = reinterpret_cast<const unsigned char*>(&handle);
    std::string hex;
    hex.reserve(sizeof(cudaIpcMemHandle_t) * 2);
    for (size_t i = 0; i < sizeof(cudaIpcMemHandle_t); ++i) {
        hex.push_back(digits[bytes[i] >> 4]);
        hex.push_back(digits[bytes[i] & 0x0f]);
    }
    return hex;
}

bool hex_to_ipc_handle(const std::string& hex, cudaIpcMemHandle_t* handle)
{
    if (!handle || hex.size() != sizeof(cudaIpcMemHandle_t) * 2) {
        return false;
    }
    auto* bytes = reinterpret_cast<unsigned char*>(handle);
    for (size_t i = 0; i < sizeof(cudaIpcMemHandle_t); ++i) {
        const std::string byte_hex = hex.substr(i * 2, 2);
        char* end = nullptr;
        const unsigned long parsed = std::strtoul(byte_hex.c_str(), &end, 16);
        if (end == byte_hex.c_str() || *end != '\0' || parsed > 0xffUL) {
            return false;
        }
        bytes[i] = static_cast<unsigned char>(parsed);
    }
    return true;
}

double ns_to_ms(uint64_t ns)
{
    return static_cast<double>(ns) / 1000000.0;
}

void ensure_parent_directory(const std::string& path)
{
    if (path.empty()) {
        return;
    }
    const std::filesystem::path fs_path(path);
    const std::filesystem::path parent = fs_path.parent_path();
    if (!parent.empty()) {
        orange::ScopedFsuid fsuid_guard;
        (void)fsuid_guard;
        std::filesystem::create_directories(parent);
    }
}

std::string derive_keyframe_path(const std::string& mp4_path)
{
    std::filesystem::path path(mp4_path);
    const std::string stem = path.stem().string();
    path.replace_filename(stem + "_keyframes.json");
    return path.string();
}

std::string normalize_keyframe_sidecar_path(const std::string& keyframe_path)
{
    if (keyframe_path.empty()) {
        return {};
    }
    std::filesystem::path path(keyframe_path);
    if (path.extension() == ".csv") {
        path.replace_extension(".json");
    } else if (path.extension().empty()) {
        path += ".json";
    }
    return path.string();
}

std::string add_suffix_to_path_stem(const std::string& path, const std::string& suffix)
{
    if (path.empty()) {
        return {};
    }
    std::filesystem::path fs_path(path);
    const std::string stem = fs_path.stem().string();
    fs_path.replace_filename(stem + suffix + fs_path.extension().string());
    return fs_path.string();
}

std::string shard_suffix(size_t shard_index, int gpu_id)
{
    return "_shard" + std::to_string(shard_index) + "_gpu" + std::to_string(gpu_id);
}

std::string format_clip_id(int clip_index)
{
    std::ostringstream out;
    out << "clip_" << std::setw(6) << std::setfill('0') << clip_index;
    return out.str();
}

std::string json_escape(const std::string& value)
{
    std::ostringstream out;
    for (unsigned char c : value) {
        switch (c) {
        case '"':
            out << "\\\"";
            break;
        case '\\':
            out << "\\\\";
            break;
        case '\b':
            out << "\\b";
            break;
        case '\f':
            out << "\\f";
            break;
        case '\n':
            out << "\\n";
            break;
        case '\r':
            out << "\\r";
            break;
        case '\t':
            out << "\\t";
            break;
        default:
            if (c < 0x20) {
                out << "\\u"
                    << std::hex << std::setw(4) << std::setfill('0')
                    << static_cast<unsigned int>(c)
                    << std::dec << std::setfill(' ');
            } else {
                out << static_cast<char>(c);
            }
            break;
        }
    }
    return out.str();
}

uintmax_t file_size_or_zero(const std::string& path)
{
    if (path.empty()) {
        return 0;
    }
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    return ec ? 0 : size;
}

bool file_exists(const std::string& path)
{
    if (path.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::exists(path, ec) && !ec;
}

// The GOP the NVENC session actually runs: crop streams (lossless or
// constant QP) and any lossless stream are all-intra (1); the full frame
// uses the contract's gop. For crops the contract's gop is only the shards'
// routing period. Mirrors build_external_video_encode_profile().
static bool encoder_runs_all_intra(const Options& options)
{
    return options.output_kind == "crop" || video_encode_tuning_is_lossless(options.tuning);
}

static uint32_t encoder_resolved_gop_length(const Options& options)
{
    return encoder_runs_all_intra(options) ? 1u : std::max<uint32_t>(1u, options.gop);
}

// A crop stream with grey outside the kept region has its own names, because a
// reader classifies the stream from the profile name, tuning and QP. Only the
// offline re-encode can set the mode today.
static const char* external_profile_name(const Options& options)
{
    if (options.output_kind != "crop") {
        return "external_full_hevc_low_latency";
    }
    const bool lossless = video_encode_tuning_is_lossless(normalize_video_encode_tuning(options.tuning));
    if (!options.offline_outside_fill.empty()) {
        return lossless ? orange::crop_kept_region::kLosslessProfileName
                        : orange::crop_kept_region::kCqpProfileName;
    }
    return lossless ? "external_crop_hevc_lossless_gop1" : "external_crop_hevc_cqp_gop1";
}

VideoEncodeProfile build_external_video_encode_profile(
    const Options& options,
    const std::string& camera_serial,
    int width,
    int height,
    int source_gpu_id,
    int encode_gpu_id)
{
    VideoEncodeProfile profile;
    profile.name = external_profile_name(options);
    profile.output_kind = options.output_kind;
    profile.role = options.output_kind == "crop"
        ? "runtime_derived_acquisition_input"
        : "ingest_authoritative";
    profile.camera_serial = camera_serial;
    profile.codec = normalize_video_encode_codec(options.codec);
    profile.preset = normalize_video_encode_preset(options.preset);
    profile.tuning = normalize_video_encode_tuning(options.tuning);
    profile.rate_control_mode =
        normalize_video_encode_rate_control_mode(options.rate_control_mode);
    profile.output_mode = options.output_kind == "crop" ? "crop" : "factor";
    profile.input_format = "nv12";
    profile.source_format = "mono8";
    profile.quality_value =
        video_encode_tuning_is_lossless(profile.tuning)
            ? 0
            : clamp_video_encode_quality_value(static_cast<int>(options.quality_value));
    profile.requested_gop_length = static_cast<int>(std::max<uint32_t>(1, options.gop));
    profile.resolved_gop_length = static_cast<int>(encoder_resolved_gop_length(options));
    profile.width = static_cast<uint32_t>(std::max(0, width));
    profile.height = static_cast<uint32_t>(std::max(0, height));
    profile.source_width = profile.width;
    profile.source_height = profile.height;
    profile.fps = std::max<uint32_t>(1, options.fps);
    profile.downsample_factor = 1;
    profile.resize_enabled = false;
    profile.color = !options.monochrome;
    profile.source_gpu_id = source_gpu_id;
    profile.encode_gpu_id = encode_gpu_id;
    profile.encoder_control_overrides.target_bitrate_bps =
        static_cast<int>(options.bitrate_bps);
    profile.encoder_control_overrides.max_bitrate_bps =
        static_cast<int>(std::max(options.max_bitrate_bps, options.bitrate_bps));
    profile.encoder_control_overrides.vbv_buffer_size =
        static_cast<int>(options.vbv_buffer_size);
    profile.encoder_control_overrides.aq = 0;
    profile.encoder_control_overrides.temporal_aq = 0;
    profile.encoder_control_overrides.lookahead = 0;
    profile.source_pixel_contract = resolve_video_source_pixel_contract(profile);
    return profile;
}

VideoEncodeProfile build_external_video_encode_profile(
    const Options& options,
    const FrameDescriptor& desc,
    int encode_gpu_id)
{
    return build_external_video_encode_profile(
        options,
        desc.camera_serial,
        desc.width,
        desc.height,
        desc.source_gpu_id,
        encode_gpu_id);
}

std::vector<std::pair<std::string, std::string>> build_external_video_metadata_tags(
    const Options& options,
    const FrameDescriptor& desc,
    int encode_gpu_id,
    std::vector<std::pair<std::string, std::string>> extra_tags = {})
{
    std::vector<std::pair<std::string, std::string>> tags =
        build_video_encode_metadata_tags(
            build_external_video_encode_profile(options, desc, encode_gpu_id));
    tags.emplace_back("producer", "external_recorder_ipc_probe");
    tags.emplace_back("camera_serial", desc.camera_serial);
    tags.emplace_back("stream_id", desc.stream_id);
    tags.emplace_back("external_recorder", "true");
    tags.emplace_back(
        "importance_map_mode",
        orange::encoding::normalize_qp_map_mode(options.importance_map.mode));
    if (!options.importance_map.source_artifact_sha256.empty()) {
        tags.emplace_back(
            "importance_map_source_sha256",
            options.importance_map.source_artifact_sha256);
    }
    for (auto& tag : extra_tags) {
        tags.push_back(std::move(tag));
    }
    return tags;
}

std::string json_dump_for_inline_value(const nlohmann::json& value,
                                       const std::string& continuation_indent)
{
    const std::string dumped = value.dump(2);
    std::ostringstream out;
    for (char ch : dumped) {
        out << ch;
        if (ch == '\n') {
            out << continuation_indent;
        }
    }
    return out.str();
}

struct StoragePathSnapshot {
    std::string path;
    bool ok = true;
    bool meets_min_free = true;
    bool below_warning = false;
    uint64_t capacity_bytes = 0;
    uint64_t free_bytes = 0;
    uint64_t available_bytes = 0;
    std::string error;
};

struct StoragePreflightSnapshot {
    bool checked = false;
    bool ok = true;
    bool low_space = false;
    uint64_t min_free_bytes = 0;
    uint64_t low_space_warning_bytes = 0;
    std::vector<StoragePathSnapshot> paths;
};

std::string storage_probe_path_for_output(const std::string& output_path)
{
    if (output_path.empty()) {
        return {};
    }
    const std::filesystem::path path(output_path);
    std::filesystem::path parent = path.parent_path();
    if (parent.empty()) {
        std::error_code ec;
        parent = std::filesystem::current_path(ec);
        if (ec) {
            parent = ".";
        }
    }
    return parent.string();
}

void append_storage_output_path(const std::string& output_path,
                                std::set<std::string>* seen,
                                std::vector<std::string>* probe_paths)
{
    if (output_path.empty() || !seen || !probe_paths) {
        return;
    }
    const std::string probe_path = storage_probe_path_for_output(output_path);
    if (probe_path.empty() || !seen->insert(probe_path).second) {
        return;
    }
    probe_paths->push_back(probe_path);
}

std::vector<std::string> storage_probe_paths(const Options& options)
{
    std::set<std::string> seen;
    std::vector<std::string> paths;
    append_storage_output_path(options.csv_path, &seen, &paths);
    append_storage_output_path(options.bitstream_out_path, &seen, &paths);
    append_storage_output_path(options.mp4_out_path, &seen, &paths);
    append_storage_output_path(options.mp4_keyframe_path, &seen, &paths);
    append_storage_output_path(options.metadata_csv_path, &seen, &paths);
    append_storage_output_path(options.encode_csv_path, &seen, &paths);
    append_storage_output_path(options.summary_json_path, &seen, &paths);
    append_storage_output_path(options.status_json_path, &seen, &paths);
    append_storage_output_path(options.gop_routing_csv_path, &seen, &paths);
    return paths;
}

StoragePreflightSnapshot collect_storage_preflight(const Options& options)
{
    StoragePreflightSnapshot snapshot;
    snapshot.min_free_bytes = options.min_free_bytes;
    snapshot.low_space_warning_bytes = options.low_space_warning_bytes;

    const std::vector<std::string> probe_paths = storage_probe_paths(options);
    snapshot.checked = !probe_paths.empty();
    for (const std::string& probe_path : probe_paths) {
        StoragePathSnapshot path_snapshot;
        path_snapshot.path = probe_path;
        try {
            orange::ScopedFsuid fsuid_guard;
            (void)fsuid_guard;
            std::error_code create_error;
            std::filesystem::create_directories(probe_path, create_error);
            if (create_error) {
                path_snapshot.ok = false;
                path_snapshot.meets_min_free = false;
                path_snapshot.error =
                    "failed to create storage directory: " + create_error.message();
            } else {
                std::error_code space_error;
                const std::filesystem::space_info info =
                    std::filesystem::space(probe_path, space_error);
                if (space_error) {
                    path_snapshot.ok = false;
                    path_snapshot.meets_min_free = false;
                    path_snapshot.error =
                        "failed to query storage space: " + space_error.message();
                } else {
                    path_snapshot.capacity_bytes =
                        static_cast<uint64_t>(info.capacity);
                    path_snapshot.free_bytes =
                        static_cast<uint64_t>(info.free);
                    path_snapshot.available_bytes =
                        static_cast<uint64_t>(info.available);
                    path_snapshot.meets_min_free =
                        options.min_free_bytes == 0 ||
                        path_snapshot.available_bytes >= options.min_free_bytes;
                    path_snapshot.below_warning =
                        options.low_space_warning_bytes > 0 &&
                        path_snapshot.available_bytes <
                            options.low_space_warning_bytes;
                    path_snapshot.ok = path_snapshot.meets_min_free;
                    if (!path_snapshot.meets_min_free) {
                        path_snapshot.error =
                            "available storage below required minimum";
                    }
                }
            }
        } catch (const std::exception& ex) {
            path_snapshot.ok = false;
            path_snapshot.meets_min_free = false;
            path_snapshot.error = ex.what();
        }

        snapshot.ok = snapshot.ok && path_snapshot.ok;
        snapshot.low_space = snapshot.low_space || path_snapshot.below_warning;
        snapshot.paths.push_back(std::move(path_snapshot));
    }

    return snapshot;
}

std::string storage_preflight_error_message(const StoragePreflightSnapshot& snapshot)
{
    for (const StoragePathSnapshot& path : snapshot.paths) {
        if (!path.ok) {
            std::ostringstream out;
            out << "storage preflight failed for " << path.path;
            if (!path.error.empty()) {
                out << ": " << path.error;
            }
            if (snapshot.min_free_bytes > 0) {
                out << " (available_bytes=" << path.available_bytes
                    << ", min_free_bytes=" << snapshot.min_free_bytes << ")";
            }
            return out.str();
        }
    }
    return "storage preflight failed";
}

void write_storage_preflight_json(std::ostream& out,
                                  const StoragePreflightSnapshot& snapshot,
                                  const std::string& indent)
{
    out << indent << "\"storage_preflight\": {\n";
    out << indent << "  \"checked\": " << (snapshot.checked ? "true" : "false") << ",\n";
    out << indent << "  \"ok\": " << (snapshot.ok ? "true" : "false") << ",\n";
    out << indent << "  \"low_space\": " << (snapshot.low_space ? "true" : "false") << ",\n";
    out << indent << "  \"min_free_bytes\": " << snapshot.min_free_bytes << ",\n";
    out << indent << "  \"low_space_warning_bytes\": "
        << snapshot.low_space_warning_bytes << ",\n";
    out << indent << "  \"paths\": [\n";
    for (size_t i = 0; i < snapshot.paths.size(); ++i) {
        const StoragePathSnapshot& path = snapshot.paths[i];
        out << indent << "    {\n";
        out << indent << "      \"path\": \"" << json_escape(path.path) << "\",\n";
        out << indent << "      \"ok\": " << (path.ok ? "true" : "false") << ",\n";
        out << indent << "      \"meets_min_free\": "
            << (path.meets_min_free ? "true" : "false") << ",\n";
        out << indent << "      \"below_warning\": "
            << (path.below_warning ? "true" : "false") << ",\n";
        out << indent << "      \"capacity_bytes\": "
            << path.capacity_bytes << ",\n";
        out << indent << "      \"free_bytes\": " << path.free_bytes << ",\n";
        out << indent << "      \"available_bytes\": "
            << path.available_bytes << ",\n";
        out << indent << "      \"error\": \""
            << json_escape(path.error) << "\"\n";
        out << indent << "    }" << (i + 1 < snapshot.paths.size() ? "," : "") << "\n";
    }
    out << indent << "  ]\n";
    out << indent << "}";
}

void write_ipc_protocol_json(std::ostream& out,
                             const IpcProtocolState& state,
                             const std::string& indent)
{
    out << indent << "\"ipc_protocol\": {\n";
    out << indent << "  \"name\": \""
        << json_escape(orange::external_recorder::ipc::kProtocolName) << "\",\n";
    out << indent << "  \"version\": "
        << orange::external_recorder::ipc::kProtocolVersion << ",\n";
    out << indent << "  \"recorder_hello_sent\": "
        << (state.recorder_hello_sent ? "true" : "false") << ",\n";
    out << indent << "  \"client_hello_received\": "
        << (state.client_hello_received ? "true" : "false") << ",\n";
    out << indent << "  \"recorder_status_messages_sent\": "
        << state.recorder_status_messages_sent << ",\n";
    out << indent << "  \"recorder_status_send_failures\": "
        << state.recorder_status_send_failures << ",\n";
    out << indent << "  \"client_control_messages_received\": "
        << state.client_control_messages_received << ",\n";
    out << indent << "  \"client_drain_messages_received\": "
        << state.client_drain_messages_received << ",\n";
    out << indent << "  \"client_finalize_messages_received\": "
        << state.client_finalize_messages_received << ",\n";
    out << indent << "  \"client_drain_received\": "
        << (state.client_drain_received ? "true" : "false") << ",\n";
    out << indent << "  \"client_finalize_received\": "
        << (state.client_finalize_received ? "true" : "false") << ",\n";
    out << indent << "  \"client_drain_first_frame_count\": "
        << state.client_drain_first_frame_count << ",\n";
    out << indent << "  \"client_finalize_frame_count\": "
        << state.client_finalize_frame_count << ",\n";
    out << indent << "  \"client_control_state\": \""
        << json_escape(state.client_control_state) << "\",\n";
    out << indent << "  \"descriptor_intake_end_reason\": \""
        << json_escape(state.descriptor_intake_end_reason) << "\",\n";
    out << indent << "  \"descriptor_intake_completed_cleanly\": "
        << (state.descriptor_intake_completed_cleanly ? "true" : "false") << ",\n";
    out << indent << "  \"duration_safety_ceiling_exceeded\": "
        << (state.duration_safety_ceiling_exceeded ? "true" : "false") << ",\n";
    out << indent << "  \"duration_safety_rejected_descriptor_ordinal\": "
        << state.duration_safety_rejected_descriptor_ordinal << ",\n";
    out << indent << "  \"duration_safety_rejected_recording_frame_id\": "
        << state.duration_safety_rejected_recording_frame_id << ",\n";
    out << indent << "  \"last_client_control_command\": \""
        << json_escape(state.last_client_control_command) << "\",\n";
    out << indent << "  \"last_client_control_reason\": \""
        << json_escape(state.last_client_control_reason) << "\"\n";
    out << indent << "}";
}

double percentile_ms(std::vector<double> values, double percentile)
{
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    const double clamped = std::max(0.0, std::min(100.0, percentile));
    const size_t index = static_cast<size_t>(
        (clamped / 100.0) * static_cast<double>(values.size() - 1));
    return values[index];
}

class BoundedLatencySamples {
public:
    static constexpr size_t kDefaultCapacity = 65536;

    explicit BoundedLatencySamples(size_t capacity = kDefaultCapacity)
        : capacity_(std::max<size_t>(1, capacity))
    {
        samples_.reserve(capacity_);
    }

    void observe(double value)
    {
        ++observed_count_;
        if (samples_.size() < capacity_) {
            samples_.push_back(value);
            return;
        }

        // Deterministic Algorithm-R-style reservoir selection. This preserves
        // a bounded, run-wide sample instead of silently changing p95 into a
        // recent-window statistic for long recordings.
        const uint64_t replacement = mix64(observed_count_) % observed_count_;
        if (replacement < capacity_) {
            samples_[static_cast<size_t>(replacement)] = value;
        }
    }

    double percentile(double value) const
    {
        return percentile_ms(samples_, value);
    }

    uint64_t observed_count() const { return observed_count_; }
    size_t retained_count() const { return samples_.size(); }
    size_t capacity() const { return capacity_; }

private:
    static uint64_t mix64(uint64_t value)
    {
        value += 0x9e3779b97f4a7c15ULL;
        value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
        value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;
        return value ^ (value >> 31U);
    }

    size_t capacity_ = kDefaultCapacity;
    uint64_t observed_count_ = 0;
    std::vector<double> samples_;
};

uint64_t elapsed_ns(std::chrono::steady_clock::time_point start)
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start).count());
}

uint64_t steady_clock_now_ns()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

struct RollingStatusSnapshot {
    bool enabled = false;
    uint32_t record_for_seconds = 0;
    uint32_t clip_seconds = 0;
    uint64_t clip_span_frames = 0;
    uint64_t target_frame_count = 0;
    int current_clip_index = 0;
    uint64_t next_rollover_at_recording_frame_id = 0;
    uint64_t frames_until_next_rollover = 0;
    uint64_t completed_clip_count = 0;
    int last_completed_clip_index = -1;
    uint64_t last_completed_clip_first_recording_frame_id = 0;
    uint64_t last_completed_clip_last_recording_frame_id = 0;
    uint64_t last_completed_clip_frame_count = 0;
    uint64_t last_completed_clip_packets_written = 0;
    std::string last_rollover_status = "none";
};

struct RecorderBufferHealthSnapshot {
    uint64_t pending_gops = 0;
    uint64_t pending_bytes = 0;
    uint64_t peak_pending_gops = 0;
    uint64_t peak_pending_bytes = 0;
    uint64_t frontier_age_ms = 0;
    uint64_t peak_frontier_age_ms = 0;
    uint64_t merged_writer_queued_packets = 0;
    uint64_t merged_writer_queued_bytes = 0;
    uint64_t merged_writer_peak_queued_packets = 0;
    uint64_t merged_writer_peak_queued_bytes = 0;
    uint64_t rolling_writer_queued_packets = 0;
    uint64_t rolling_writer_queued_bytes = 0;
    uint64_t rolling_writer_peak_queued_packets = 0;
    uint64_t rolling_writer_peak_queued_bytes = 0;
    bool writer_queue_overflowed = false;
};

struct ProcessMemorySnapshot {
    uint64_t rss_kib = 0;
    uint64_t peak_rss_kib = 0;
};

ProcessMemorySnapshot collect_process_memory_snapshot()
{
    ProcessMemorySnapshot snapshot;
#ifdef __linux__
    std::ifstream status("/proc/self/status");
    std::string key;
    while (status >> key) {
        if (key == "VmRSS:" || key == "VmHWM:") {
            uint64_t value_kib = 0;
            std::string unit;
            status >> value_kib >> unit;
            if (key == "VmRSS:") {
                snapshot.rss_kib = value_kib;
            } else {
                snapshot.peak_rss_kib = value_kib;
            }
        } else {
            std::string remainder;
            std::getline(status, remainder);
        }
    }
#endif
    return snapshot;
}

RollingStatusSnapshot rolling_status_from_progress(const Options& options,
                                                   const uint64_t frames_received)
{
    RollingStatusSnapshot status;
    status.enabled = options.clip_seconds > 0;
    status.record_for_seconds = options.record_for_seconds;
    status.clip_seconds = options.clip_seconds;
    if (!status.enabled) {
        return status;
    }

    const uint64_t fps = static_cast<uint64_t>(std::max<uint32_t>(1, options.fps));
    const uint64_t gop = static_cast<uint64_t>(std::max<uint32_t>(1, options.gop));
    const uint64_t requested_clip_frames =
        static_cast<uint64_t>(std::max<uint32_t>(1, options.clip_seconds)) * fps;
    status.clip_span_frames =
        ((requested_clip_frames + gop - 1) / gop) * gop;
    if (options.record_for_seconds > 0) {
        status.target_frame_count =
            static_cast<uint64_t>(options.record_for_seconds) * fps;
    }
    if (status.clip_span_frames == 0) {
        return status;
    }

    const uint64_t zero_based_frame =
        frames_received > 0 ? frames_received - 1 : 0;
    status.current_clip_index =
        static_cast<int>(zero_based_frame / status.clip_span_frames);
    if (status.target_frame_count > 0) {
        const uint64_t expected_clip_count =
            (status.target_frame_count + status.clip_span_frames - 1) /
            status.clip_span_frames;
        const int final_clip_index =
            static_cast<int>(expected_clip_count > 0 ? expected_clip_count - 1 : 0);
        const uint64_t overrun_frames =
            frames_received > status.target_frame_count
                ? frames_received - status.target_frame_count
                : 0;
        if (status.current_clip_index > final_clip_index &&
            overrun_frames > 0 &&
            overrun_frames <= gop) {
            status.current_clip_index = final_clip_index;
        }
    }

    const uint64_t current_clip_end_frame =
        (static_cast<uint64_t>(std::max(0, status.current_clip_index)) + 1) *
        status.clip_span_frames;
    status.next_rollover_at_recording_frame_id = current_clip_end_frame + 1;
    status.frames_until_next_rollover =
        frames_received < current_clip_end_frame
            ? current_clip_end_frame - frames_received
            : 0;
    return status;
}

orange::external_recorder::DurationSafetyLimit duration_safety_limit(
    const Options& options)
{
    orange::external_recorder::DurationSafetyLimit limit;
    std::string error;
    if (!orange::external_recorder::ResolveDurationSafetyLimit(
            options.record_for_seconds,
            options.fps,
            options.gop,
            &limit,
            &error)) {
        throw std::runtime_error(error);
    }
    return limit;
}

void write_duration_safety_limit_json(std::ostream& out,
                                      const Options& options,
                                      const std::string& indent)
{
    const auto limit = duration_safety_limit(options);
    out << indent << "\"duration_safety_limit\": {\n";
    out << indent << "  \"enabled\": " << (limit.enabled ? "true" : "false") << ",\n";
    out << indent << "  \"clock_role\": \"independent_frame_count_backstop\",\n";
    out << indent << "  \"target_frame_count\": " << limit.target_frame_count << ",\n";
    out << indent << "  \"grace_frame_count\": " << limit.grace_frame_count << ",\n";
    out << indent << "  \"ceiling_frame_count\": " << limit.ceiling_frame_count << ",\n";
    out << indent << "  \"policy\": \"" << json_escape(limit.policy) << "\"\n";
    out << indent << "}";
}

std::vector<int> effective_shard_gpu_ids(const Options& options);

bool write_recorder_status_json(const Options& options,
                                const std::string& session_id,
                                const std::string& stream_id,
                                const std::string& status,
                                const uint64_t heartbeat_sequence,
                                const uint64_t frames_received,
                                const uint64_t acks_sent,
                                const uint64_t detach_copied,
                                const uint64_t encode_enqueued,
                                const uint64_t encode_skipped,
                                const uint64_t encode_dropped,
                                const uint64_t encode_queue_high_water,
                                const uint64_t frames_encoded,
                                const uint64_t frames_dropped,
                                const bool worker_failed,
                                const std::string& error_message,
                                const RollingStatusSnapshot& rolling_status,
                                const IpcProtocolState& protocol_state,
                                const RecorderBufferHealthSnapshot* buffer_health = nullptr,
                                const StoragePreflightSnapshot* storage_override = nullptr)
{
    if (options.status_json_path.empty()) {
        return true;
    }

    try {
        ensure_parent_directory(options.status_json_path);
        const std::string temp_path = options.status_json_path + ".tmp";
        {
            orange::ScopedFsuid fsuid_guard;
            (void)fsuid_guard;
            std::ofstream out(temp_path, std::ios::out | std::ios::trunc);
            if (!out) {
                return false;
            }
            out << "{\n";
            out << "  \"schema_id\": \"orange.external_recorder.status\",\n";
            out << "  \"schema_version\": 1,\n";
            out << "  \"tool\": \"external_recorder_ipc_probe\",\n";
            out << "  \"status\": \"" << json_escape(status) << "\",\n";
            out << "  \"session_id\": \"" << json_escape(session_id) << "\",\n";
            out << "  \"stream_id\": \"" << json_escape(stream_id) << "\",\n";
            out << "  \"stream_kind\": \"" << json_escape(options.stream_kind) << "\",\n";
            out << "  \"output_kind\": \"" << json_escape(options.output_kind) << "\",\n";
            out << "  \"socket_path\": \"" << json_escape(options.socket_path) << "\",\n";
            out << "  \"status_json\": \"" << json_escape(options.status_json_path) << "\",\n";
            out << "  \"steady_clock_ns\": " << steady_clock_now_ns() << ",\n";
            out << "  \"heartbeat_sequence\": " << heartbeat_sequence << ",\n";
            out << "  \"recorder_gpu_id\": " << options.gpu_id << ",\n";
            out << "  \"shard_gpu_ids\": [";
            const std::vector<int> shard_gpu_ids = effective_shard_gpu_ids(options);
            for (size_t i = 0; i < shard_gpu_ids.size(); ++i) {
                if (i > 0) {
                    out << ", ";
                }
                out << shard_gpu_ids[i];
            }
            out << "],\n";
            out << "  \"routing_policy\": \"" << json_escape(options.routing_policy) << "\",\n";
            out << "  \"importance_map_requested_mode\": \""
                << json_escape(orange::encoding::normalize_qp_map_mode(
                       options.importance_map.mode))
                << "\",\n";
            out << "  \"rate_control_requested_mode\": \""
                << json_escape(options.rate_control_mode) << "\",\n";
            out << "  \"rate_control_quality_value\": "
                << options.quality_value << ",\n";
            out << "  \"frame_rate\": " << options.fps << ",\n";
            // resolved_gop_length is the ENCODER GOP (1 for the all-intra
            // lossless crop streams); the contract's gop is the GOP-parity
            // routing period of the shards, reported as routing_gop_period
            // (2026-10-08: a consumer read the routing period as the encoder
            // GOP and refused a correct all-intra file).
            out << "  \"resolved_gop_length\": " << encoder_resolved_gop_length(options) << ",\n";
            out << "  \"routing_gop_period\": " << options.gop << ",\n";
            out << "  \"recording_config_fingerprint_scope\": \""
                << orange::external_recorder::ipc::kRecordingConfigFingerprintScope
                << "\",\n";
            out << "  \"recording_config_fingerprint\": \""
                << orange::external_recorder::ipc::build_recording_config_fingerprint(
                       static_cast<int>(options.fps),
                       static_cast<int>(options.gop))
                << "\",\n";
            out << "  \"max_pending_gops\": " << options.max_pending_gops << ",\n";
            out << "  \"max_pending_bytes\": " << options.max_pending_bytes << ",\n";
            out << "  \"max_pending_frontier_age_ms\": "
                << options.max_pending_frontier_age_ms << ",\n";
            out << "  \"max_writer_queue_packets\": "
                << options.max_writer_queue_packets << ",\n";
            out << "  \"max_writer_queue_bytes\": "
                << options.max_writer_queue_bytes << ",\n";
            out << "  \"recording_control\": {\n";
            out << "    \"record_for_seconds\": " << options.record_for_seconds << ",\n";
            out << "    \"clip_seconds\": " << options.clip_seconds << "\n";
            out << "  },\n";
            write_duration_safety_limit_json(out, options, "  ");
            out << ",\n";
            out << "  \"rolling\": {\n";
            out << "    \"enabled\": " << (rolling_status.enabled ? "true" : "false") << ",\n";
            out << "    \"implementation\": \""
                << (rolling_status.enabled
                        ? "external_recorder_gop_boundary_writer_rotation"
                        : "none") << "\",\n";
            out << "    \"record_for_seconds\": "
                << rolling_status.record_for_seconds << ",\n";
            out << "    \"clip_seconds\": " << rolling_status.clip_seconds << ",\n";
            out << "    \"clip_span_frames\": "
                << rolling_status.clip_span_frames << ",\n";
            out << "    \"target_frame_count\": "
                << rolling_status.target_frame_count << ",\n";
            out << "    \"current_clip_index\": "
                << rolling_status.current_clip_index << ",\n";
            out << "    \"next_rollover_at_recording_frame_id\": "
                << rolling_status.next_rollover_at_recording_frame_id << ",\n";
            out << "    \"frames_until_next_rollover\": "
                << rolling_status.frames_until_next_rollover << ",\n";
            out << "    \"completed_clip_count\": "
                << rolling_status.completed_clip_count << ",\n";
            out << "    \"last_completed_clip_index\": "
                << rolling_status.last_completed_clip_index << ",\n";
            out << "    \"last_completed_clip_first_recording_frame_id\": "
                << rolling_status.last_completed_clip_first_recording_frame_id << ",\n";
            out << "    \"last_completed_clip_last_recording_frame_id\": "
                << rolling_status.last_completed_clip_last_recording_frame_id << ",\n";
            out << "    \"last_completed_clip_frame_count\": "
                << rolling_status.last_completed_clip_frame_count << ",\n";
            out << "    \"last_completed_clip_packets_written\": "
                << rolling_status.last_completed_clip_packets_written << ",\n";
            out << "    \"last_rollover_status\": \""
                << json_escape(rolling_status.last_rollover_status) << "\"\n";
            out << "  },\n";
            out << "  \"frames_received\": " << frames_received << ",\n";
            out << "  \"acks_sent\": " << acks_sent << ",\n";
            out << "  \"detach_copied\": " << detach_copied << ",\n";
            out << "  \"encode_enqueued\": " << encode_enqueued << ",\n";
            out << "  \"encode_skipped\": " << encode_skipped << ",\n";
            out << "  \"encode_dropped\": " << encode_dropped << ",\n";
            out << "  \"encode_queue_high_water\": " << encode_queue_high_water << ",\n";
            out << "  \"frames_encoded\": " << frames_encoded << ",\n";
            out << "  \"frames_dropped\": " << frames_dropped << ",\n";
            out << "  \"worker_failed\": " << (worker_failed ? "true" : "false") << ",\n";
            const RecorderBufferHealthSnapshot empty_buffer_health;
            const RecorderBufferHealthSnapshot& buffers =
                buffer_health ? *buffer_health : empty_buffer_health;
            out << "  \"buffer_health\": {\n";
            out << "    \"pending_gops\": " << buffers.pending_gops << ",\n";
            out << "    \"pending_bytes\": " << buffers.pending_bytes << ",\n";
            out << "    \"peak_pending_gops\": " << buffers.peak_pending_gops << ",\n";
            out << "    \"peak_pending_bytes\": " << buffers.peak_pending_bytes << ",\n";
            out << "    \"frontier_age_ms\": " << buffers.frontier_age_ms << ",\n";
            out << "    \"peak_frontier_age_ms\": "
                << buffers.peak_frontier_age_ms << ",\n";
            out << "    \"merged_writer_queued_packets\": "
                << buffers.merged_writer_queued_packets << ",\n";
            out << "    \"merged_writer_queued_bytes\": "
                << buffers.merged_writer_queued_bytes << ",\n";
            out << "    \"merged_writer_peak_queued_packets\": "
                << buffers.merged_writer_peak_queued_packets << ",\n";
            out << "    \"merged_writer_peak_queued_bytes\": "
                << buffers.merged_writer_peak_queued_bytes << ",\n";
            out << "    \"rolling_writer_queued_packets\": "
                << buffers.rolling_writer_queued_packets << ",\n";
            out << "    \"rolling_writer_queued_bytes\": "
                << buffers.rolling_writer_queued_bytes << ",\n";
            out << "    \"rolling_writer_peak_queued_packets\": "
                << buffers.rolling_writer_peak_queued_packets << ",\n";
            out << "    \"rolling_writer_peak_queued_bytes\": "
                << buffers.rolling_writer_peak_queued_bytes << ",\n";
            out << "    \"writer_queue_overflowed\": "
                << (buffers.writer_queue_overflowed ? "true" : "false") << "\n";
            out << "  },\n";
            const ProcessMemorySnapshot process_memory =
                collect_process_memory_snapshot();
            out << "  \"process_memory\": {\n";
            out << "    \"rss_kib\": " << process_memory.rss_kib << ",\n";
            out << "    \"peak_rss_kib\": " << process_memory.peak_rss_kib << "\n";
            out << "  },\n";
            write_ipc_protocol_json(out, protocol_state, "  ");
            out << ",\n";
            const StoragePreflightSnapshot storage =
                storage_override ? *storage_override : collect_storage_preflight(options);
            write_storage_preflight_json(out, storage, "  ");
            if (!error_message.empty()) {
                out << ",\n  \"error\": \"" << json_escape(error_message) << "\"\n";
            } else {
                out << "\n";
            }
            out << "}\n";
            out.close();
            if (!out) {
                return false;
            }
        }

        std::error_code ec;
        std::filesystem::rename(temp_path, options.status_json_path, ec);
        if (ec) {
            std::filesystem::remove(options.status_json_path, ec);
            ec.clear();
            std::filesystem::rename(temp_path, options.status_json_path, ec);
        }
        return !ec;
    } catch (...) {
        return false;
    }
}

GUID resolve_codec_guid(const std::string& codec)
{
    return codec == "h264" ? NV_ENC_CODEC_H264_GUID : NV_ENC_CODEC_HEVC_GUID;
}

GUID resolve_preset_guid(const std::string& preset)
{
    if (preset == "p1") {
        return NV_ENC_PRESET_P1_GUID;
    }
    if (preset == "p5") {
        return NV_ENC_PRESET_P5_GUID;
    }
    if (preset == "p7") {
        return NV_ENC_PRESET_P7_GUID;
    }
    return NV_ENC_PRESET_P3_GUID;
}

FFmpegWriterQueueConfig external_writer_queue_config(const Options& options)
{
    FFmpegWriterQueueConfig config;
    config.max_queued_packets =
        static_cast<size_t>(options.max_writer_queue_packets);
    config.max_queued_bytes =
        static_cast<size_t>(options.max_writer_queue_bytes);
    return config;
}

NV_ENC_TUNING_INFO resolve_tuning_info(const std::string& tuning)
{
    if (tuning == "ll") {
        return NV_ENC_TUNING_INFO_LOW_LATENCY;
    }
    if (tuning == "ull") {
        return NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
    }
    if (tuning == "lossless") {
        return NV_ENC_TUNING_INFO_LOSSLESS;
    }
    return NV_ENC_TUNING_INFO_HIGH_QUALITY;
}

void configure_encoder_params(const Options& options,
                              uint32_t width,
                              uint32_t height,
                              NV_ENC_INITIALIZE_PARAMS* initialize_params,
                              NV_ENC_CONFIG* encode_config,
                              NvEncoderCuda* encoder)
{
    *initialize_params = {NV_ENC_INITIALIZE_PARAMS_VER};
    *encode_config = {NV_ENC_CONFIG_VER};
    initialize_params->encodeConfig = encode_config;

    encoder->CreateDefaultEncoderParams(
        initialize_params,
        resolve_codec_guid(options.codec),
        resolve_preset_guid(options.preset),
        resolve_tuning_info(options.tuning));

    const VideoEncodeProfile profile = build_external_video_encode_profile(
        options,
        "",
        static_cast<int>(width),
        static_cast<int>(height),
        -1,
        options.gpu_id);
    apply_video_encode_profile_to_nvenc_config(
        profile, initialize_params, encode_config);
    encode_config->rcParams.qpMapMode =
        options.importance_map.enabled()
            ? NV_ENC_QP_MAP_DELTA
            : NV_ENC_QP_MAP_DISABLED;
}

int create_listen_socket(const std::string& socket_path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        throw std::runtime_error("socket() failed: " + std::string(std::strerror(errno)));
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, socket_path.c_str(), sizeof(addr.sun_path) - 1);

    unlink(socket_path.c_str());
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        const std::string message = "bind(" + socket_path + ") failed: " +
            std::string(std::strerror(errno));
        close(fd);
        throw std::runtime_error(message);
    }
    chmod(socket_path.c_str(), 0666);
    if (listen(fd, 1) != 0) {
        const std::string message = "listen() failed: " + std::string(std::strerror(errno));
        close(fd);
        throw std::runtime_error(message);
    }
    return fd;
}

bool read_line(int fd, std::string* line)
{
    if (line) {
        line->clear();
    }
    char ch = '\0';
    while (!g_stop_requested.load(std::memory_order_acquire)) {
        const ssize_t n = recv(fd, &ch, 1, 0);
        if (n == 0) {
            return false;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (ch == '\n') {
            return true;
        }
        if (line) {
            line->push_back(ch);
        }
    }
    return false;
}

bool write_all(int fd, const std::string& data)
{
    const char* cursor = data.data();
    size_t remaining = data.size();
    while (remaining > 0) {
        const ssize_t written = send(fd, cursor, remaining, MSG_NOSIGNAL);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            return false;
        }
        cursor += written;
        remaining -= static_cast<size_t>(written);
    }
    return true;
}

bool write_protocol_line(int fd, std::mutex* mutex, const std::string& line)
{
    if (mutex) {
        std::lock_guard<std::mutex> lock(*mutex);
        return write_all(fd, line);
    }
    return write_all(fd, line);
}

bool write_recorder_status_protocol_line(int fd,
                                         std::mutex* mutex,
                                         IpcProtocolState* state,
                                         const std::string& session_id,
                                         const std::string& stream_id,
                                         const std::string& status,
                                         uint64_t heartbeat_sequence,
                                         uint64_t frames_received,
                                         uint64_t acks_sent,
                                         uint64_t frames_encoded,
                                         uint64_t encode_dropped,
                                         bool worker_failed)
{
    if (fd < 0 || !state || !state->client_hello_received) {
        return true;
    }
    const std::string line =
        orange::external_recorder::ipc::build_recorder_status_line(
            session_id,
            stream_id,
            status,
            heartbeat_sequence,
            frames_received,
            acks_sent,
            frames_encoded,
            encode_dropped,
            worker_failed);
    if (!write_protocol_line(fd, mutex, line)) {
        ++state->recorder_status_send_failures;
        return false;
    }
    ++state->recorder_status_messages_sent;
    return true;
}

bool parse_frame_descriptor(const std::string& line, FrameDescriptor* desc)
{
    if (!desc) {
        return false;
    }
    std::istringstream in(line);
    std::string kind;
    in >> kind;
    if (kind != "FRAME") {
        return false;
    }
    in >> desc->camera_serial
       >> desc->recording_frame_id
       >> desc->local_frame_id
       >> desc->source_gpu_id
       >> desc->width
       >> desc->height
       >> desc->pixel_format
       >> desc->bytes
       >> desc->timestamp
       >> desc->timestamp_sys
       >> desc->handle_hex;
    if (!in || desc->handle_hex.empty() || desc->bytes == 0) {
        return false;
    }

    std::string session_id;
    std::string stream_id;
    uint64_t gop_index = 0;
    uint32_t frame_index_within_gop = 0;
    int assigned_gpu_id = -1;
    int assigned_shard_id = 0;
    std::string routing_policy;
    if (in >> session_id >> stream_id >> gop_index >> frame_index_within_gop >>
        assigned_gpu_id >> assigned_shard_id >> routing_policy) {
        desc->session_id = std::move(session_id);
        desc->stream_id = std::move(stream_id);
        desc->gop_index = gop_index;
        desc->frame_index_within_gop = frame_index_within_gop;
        desc->assigned_gpu_id = assigned_gpu_id;
        desc->assigned_shard_id = assigned_shard_id;
        desc->routing_policy = std::move(routing_policy);
    }
    std::string extra_token;
    while (in >> extra_token) {
        if (extra_token == "nv12_pool") {
            desc->nv12_pool = true;
        } else if (extra_token == "copy_release") {
            desc->copy_release = true;
        } else if (extra_token.rfind("pool_bytes=", 0) == 0) {
            desc->pool_bytes = std::strtoull(extra_token.c_str() + 11, nullptr, 10);
        } else if (extra_token.rfind("staged=", 0) == 0) {
            desc->staged_index = std::atoi(extra_token.c_str() + 7);
        }
    }
    if (desc->stream_id.empty()) {
        desc->stream_id = desc->camera_serial;
    }
    const uint64_t zero_based_frame =
        desc->recording_frame_id > 0 ? desc->recording_frame_id - 1 : 0;
    if (desc->gop_index == 0 && desc->frame_index_within_gop == 0 &&
        desc->recording_frame_id > 1) {
        // Older senders did not provide GOP metadata; preserve a usable best
        // effort frame index so route artifacts remain inspectable.
        desc->frame_index_within_gop = static_cast<uint32_t>(zero_based_frame);
    }
    return true;
}

void apply_descriptor_defaults(const Options& options, FrameDescriptor* desc)
{
    if (!desc) {
        return;
    }
    if (!options.session_id.empty()) {
        desc->session_id = options.session_id;
    } else if (desc->session_id.empty()) {
        desc->session_id = "external_recorder_session";
    }
    if (!options.stream_id.empty()) {
        desc->stream_id = options.stream_id;
    } else if (desc->stream_id.empty()) {
        desc->stream_id = desc->camera_serial;
    }
    desc->routing_policy = options.routing_policy;
}

void write_csv_header(std::ofstream& csv)
{
    csv << "recorder_receive_sequence,camera_serial,session_id,stream_id,recording_frame_id,"
           "stream_frame_id,gop_index,position_in_gop,source_gpu_id,"
           "assigned_gpu_id,assigned_shard_id,routing_policy,bytes,"
           "total_ms,open_handle_ms,copy_ms,opened_handle,detach_copied,"
           "encode_enqueued,encode_skipped,encode_dropped,encode_queue_depth\n";
}

void write_csv_row(std::ofstream& csv, const Sample& sample)
{
    csv << sample.frame_index << ","
        << sample.camera_serial << ","
        << sample.session_id << ","
        << sample.stream_id << ","
        << sample.recording_frame_id << ","
        << sample.local_frame_id << ","
        << sample.gop_index << ","
        << sample.frame_index_within_gop << ","
        << sample.source_gpu_id << ","
        << sample.assigned_gpu_id << ","
        << sample.assigned_shard_id << ","
        << sample.routing_policy << ","
        << sample.bytes << ","
        << std::fixed << std::setprecision(6)
        << sample.total_ms << ","
        << sample.open_handle_ms << ","
        << sample.copy_ms << ","
        << (sample.opened_handle ? "true" : "false") << ","
        << (sample.detach_copied ? "true" : "false") << ","
        << (sample.encode_enqueued ? "true" : "false") << ","
        << (sample.encode_skipped ? "true" : "false") << ","
        << (sample.encode_dropped ? "true" : "false") << ","
        << sample.encode_queue_depth << "\n";
}

void write_gop_routing_csv_header(std::ofstream& csv)
{
    csv << "recorder_receive_sequence,camera_serial,session_id,stream_id,recording_frame_id,"
           "stream_frame_id,gop_index,position_in_gop,source_gpu_id,"
           "assigned_gpu_id,assigned_shard_id,routing_policy,detach_copied,"
           "encode_enqueued,encode_skipped,encode_dropped,encode_queue_depth\n";
}

void write_gop_routing_csv_row(std::ofstream& csv, const Sample& sample)
{
    csv << sample.frame_index << ","
        << sample.camera_serial << ","
        << sample.session_id << ","
        << sample.stream_id << ","
        << sample.recording_frame_id << ","
        << sample.local_frame_id << ","
        << sample.gop_index << ","
        << sample.frame_index_within_gop << ","
        << sample.source_gpu_id << ","
        << sample.assigned_gpu_id << ","
        << sample.assigned_shard_id << ","
        << sample.routing_policy << ","
        << (sample.detach_copied ? "true" : "false") << ","
        << (sample.encode_enqueued ? "true" : "false") << ","
        << (sample.encode_skipped ? "true" : "false") << ","
        << (sample.encode_dropped ? "true" : "false") << ","
        << sample.encode_queue_depth << "\n";
}

struct EncodeSample {
    uint64_t encode_index = 0;
    uint64_t source_frame_index = 0;
    std::string camera_serial;
    std::string session_id;
    std::string stream_id;
    uint64_t recording_frame_id = 0;
    uint64_t local_frame_id = 0;
    uint64_t gop_index = 0;
    uint32_t frame_index_within_gop = 0;
    int source_gpu_id = -1;
    int assigned_gpu_id = -1;
    int assigned_shard_id = 0;
    std::string routing_policy = "single_shard";
    uint64_t bytes = 0;
    double enqueue_age_ms = 0.0;
    double prepare_ms = 0.0;
    double slot_reuse_wait_ms = 0.0;
    // Early peer staging: time the encode thread waited for the copy queued
    // at descriptor arrival to land (0 when it had already landed).
    double stage_wait_ms = 0.0;
    // Early peer staging: GPU-timed duration of the staging copy itself.
    double stage_copy_ms = 0.0;
    // Phase-locked submission: how long the encode thread held the frame
    // before submitting (0 when the target time had already passed).
    double phase_wait_ms = 0.0;
    double encode_total_ms = 0.0;
    double encode_picture_ms = 0.0;
    double completion_wait_ms = 0.0;
    double lock_bitstream_ms = 0.0;
    double bitstream_copy_ms = 0.0;
    double unlock_bitstream_ms = 0.0;
    double unmap_input_resource_ms = 0.0;
    double bitstream_fetch_ms = 0.0;
    uint32_t output_packets = 0;
    uint64_t output_bytes = 0;
    uint32_t returned_packets = 0;
    uint64_t returned_bytes = 0;
};

struct EncodeSummary {
    bool native_local_requested = false;
    bool native_local_resolved = false;
    uint64_t native_frames = 0;
    std::string native_update = "none";
    std::string native_source_release_boundary;
    int assigned_gpu_id = -1;
    int assigned_shard_id = 0;
    std::string routing_policy = "single_shard";
    std::string camera_serial;
    std::string stream_id;
    int source_gpu_id = -1;
    int width = 0;
    int height = 0;
    int pixel_format = 0;
    uint64_t frames_encoded = 0;
    uint64_t frames_dropped = 0;
    uint64_t source_releases_sent = 0;
    uint64_t source_release_failures = 0;
    uint64_t returned_packets = 0;
    uint64_t returned_bytes = 0;
    uint64_t raw_packets = 0;
    uint64_t raw_bytes = 0;
    orange::recording::PacketWriteStats mp4_packet_writes;
    uint64_t flush_packets = 0;
    uint64_t flush_bytes = 0;
    bool failed = false;
    bool mp4_queue_overflowed = false;
    uint64_t mp4_queue_overflow_events = 0;
    size_t mp4_peak_queued_packets = 0;
    size_t mp4_peak_queued_bytes = 0;
    uint64_t latency_samples_observed = 0;
    uint64_t latency_samples_retained = 0;
    uint64_t latency_sample_capacity = 0;
    double enqueue_age_p95_ms = 0.0;
    double prepare_p95_ms = 0.0;
    double slot_reuse_wait_p95_ms = 0.0;
    double encode_total_p95_ms = 0.0;
    double encode_picture_p95_ms = 0.0;
    double lock_bitstream_p95_ms = 0.0;
    double bitstream_fetch_p95_ms = 0.0;
    double mp4_push_mean_ms = 0.0;
    double mp4_push_max_ms = 0.0;
    double mp4_write_mean_ms = 0.0;
    double mp4_write_max_ms = 0.0;
    uint64_t prewarm_slots = 0;
    double prewarm_ms = 0.0;
    bool prewarm_peer_copy = false;
    std::string encode_csv_path;
    std::string bitstream_out_path;
    std::string mp4_path;
    std::string mp4_keyframe_path;
    orange::external_recorder::FrameMetadataSummary frame_metadata;
    std::string mp4_retention_status = "not_evaluated";
    bool mp4_retained = false;
    bool mp4_removed_after_merge = false;
    std::string mp4_retention_error;
    orange::encoding::QpDeltaMap importance_map;
};

nlohmann::json importance_map_summary_json(
    const Options& options,
    const orange::encoding::QpDeltaMap& map,
    const std::vector<EncodeSummary>& shards)
{
    nlohmann::json shard_status = nlohmann::json::array();
    for (const EncodeSummary& shard : shards) {
        shard_status.push_back({
            {"assigned_gpu_id", shard.assigned_gpu_id},
            {"assigned_shard_id", shard.assigned_shard_id},
            {"enabled", shard.importance_map.enabled()},
            {"checksum", shard.importance_map.checksum},
        });
    }
    return {
        {"requested_mode", orange::encoding::normalize_qp_map_mode(
            options.importance_map.mode)},
        {"active_mode", map.enabled() ? map.mode : orange::encoding::kQpMapModeOff},
        {"enabled", map.enabled()},
        {"geometry", {
            {"shape", "circle"},
            {"center_x_px", options.importance_map.circle.center_x_px},
            {"center_y_px", options.importance_map.circle.center_y_px},
            {"radius_px", options.importance_map.circle.radius_px},
        }},
        {"halo_px", options.importance_map.halo_px},
        {"inside_delta_qp", options.importance_map.inside_delta_qp},
        {"halo_delta_qp", options.importance_map.halo_delta_qp},
        {"outside_delta_qp", options.importance_map.outside_delta_qp},
        {"block_size", map.block_size},
        {"grid_width", map.grid_width},
        {"grid_height", map.grid_height},
        {"map_size_bytes", map.size_bytes()},
        {"inside_block_count", map.inside_block_count},
        {"halo_block_count", map.halo_block_count},
        {"outside_block_count", map.outside_block_count},
        {"map_checksum", map.checksum},
        {"block_classification", "block_intersects_protected_circle"},
        {"source", {
            {"artifact_path", options.importance_map.source_artifact_path},
            {"artifact_sha256", options.importance_map.source_artifact_sha256},
            {"artifact_fingerprint", options.importance_map.source_artifact_fingerprint},
        }},
        {"shards", std::move(shard_status)},
    };
}

nlohmann::json rate_control_summary_json(const Options& options)
{
    const std::string strategy = resolve_video_encode_rate_control_strategy(
        options.tuning, options.rate_control_mode);
    const bool const_qp = strategy == "lossless" || strategy == "cqp";
    const uint32_t resolved_max_bitrate = const_qp
        ? 0U
        : std::max(options.max_bitrate_bps, options.bitrate_bps);
    const uint32_t resolved_vbv = const_qp
        ? 0U
        : (options.vbv_buffer_size > 0
               ? options.vbv_buffer_size
               : resolved_max_bitrate);
    return {
        {"requested_mode", options.rate_control_mode},
        {"resolved_strategy", strategy},
        {"nvenc_rate_control_mode", const_qp ? "constqp" : "vbr"},
        {"quality_value", options.quality_value},
        {"target_quality_active", strategy == "vbr_cq"},
        {"target_quality", strategy == "vbr_cq" ? options.quality_value : 0U},
        {"target_quality_lsb", 0},
        {"const_qp_active", const_qp},
        {"const_qp", const_qp
             ? (strategy == "lossless" ? 0U : options.quality_value)
             : 0U},
        {"average_bitrate_bps", const_qp ? 0U : options.bitrate_bps},
        {"max_bitrate_bps", resolved_max_bitrate},
        {"vbv_buffer_size", resolved_vbv},
        {"aq", false},
        {"temporal_aq", false},
        {"lookahead", false},
    };
}

nlohmann::json external_recording_encoding_budget_json(
    const Options& options,
    const int width,
    const int height,
    const uint64_t encoded_frame_count,
    const uint64_t encoded_payload_bytes,
    const uint64_t container_bytes,
    const std::string& payload_source,
    const std::string& container_source)
{
    const std::string strategy = resolve_video_encode_rate_control_strategy(
        options.tuning, options.rate_control_mode);
    const bool target_bitrate_applicable =
        strategy != "lossless" && strategy != "cqp";
    orange::session::RecordingEncodingBudgetInputs budget;
    budget.rate_control_strategy = strategy;
    budget.target_bitrate_applicable = target_bitrate_applicable;
    budget.target_average_bitrate_bps = target_bitrate_applicable
        ? options.bitrate_bps
        : 0U;
    budget.target_maximum_bitrate_bps = target_bitrate_applicable
        ? std::max(options.max_bitrate_bps, options.bitrate_bps)
        : 0U;
    budget.target_source = "external_recorder.resolved_rate_control";
    budget.nominal_frame_rate_fps = options.fps;
    budget.width_px = width > 0 ? static_cast<uint32_t>(width) : 0U;
    budget.height_px = height > 0 ? static_cast<uint32_t>(height) : 0U;
    budget.encoded_frame_count = encoded_frame_count;
    budget.encoded_payload_bytes = encoded_payload_bytes;
    budget.encoded_payload_bytes_source = payload_source;
    budget.container_bytes = container_bytes;
    budget.container_bytes_source = container_source;
    budget.encoded_duration_source =
        "encoded_frame_count_over_nominal_frame_rate";
    return orange::session::build_recording_encoding_budget_json(budget);
}

struct RollingClipOutputSummary {
    int clip_index = 0;
    std::string clip_id;
    std::string directory;
    std::string mp4_path;
    std::string metadata_path;
    std::string keyframe_path;
    uint64_t first_recording_frame_id = 0;
    uint64_t last_recording_frame_id = 0;
    uint64_t recording_frame_id_gaps = 0;
    uint64_t frame_count = 0;
    orange::recording::PacketWriteStats packet_writes;
    uint64_t gops_released = 0;
    bool failed = false;
};

struct RollingOutputSummary {
    bool enabled = false;
    std::string implementation;
    uint32_t record_for_seconds = 0;
    uint32_t clip_seconds = 0;
    uint64_t clip_span_frames = 0;
    uint64_t clip_span_gops = 0;
    uint64_t target_frame_count = 0;
    uint64_t terminal_tail_coalesce_frames = 0;
    uint64_t terminal_tail_coalesced_frames = 0;
    std::vector<RollingClipOutputSummary> clips;
};

struct MergedOutputSummary {
    bool coordinator_enabled = false;
    bool enabled = false;
    bool failed = false;
    std::string camera_serial;
    std::string stream_id;
    int source_gpu_id = -1;
    int width = 0;
    int height = 0;
    int pixel_format = 0;
    orange::recording::PacketWriteStats packet_writes;
    uint64_t gops_released = 0;
    uint64_t frame_identities_submitted = 0;
    uint64_t frame_identities_returned = 0;
    uint64_t frame_identity_mismatches = 0;
    uint64_t outstanding_frame_identities = 0;
    uint64_t pending_gops = 0;
    uint64_t pending_bytes = 0;
    uint64_t peak_pending_gops = 0;
    uint64_t peak_pending_bytes = 0;
    uint64_t frontier_age_ms = 0;
    uint64_t peak_frontier_age_ms = 0;
    bool mp4_queue_overflowed = false;
    uint64_t mp4_queue_overflow_events = 0;
    size_t mp4_queued_packets = 0;
    size_t mp4_queued_bytes = 0;
    size_t mp4_peak_queued_packets = 0;
    size_t mp4_peak_queued_bytes = 0;
    bool rolling_mp4_queue_overflowed = false;
    uint64_t rolling_mp4_queue_overflow_events = 0;
    size_t rolling_mp4_queued_packets = 0;
    size_t rolling_mp4_queued_bytes = 0;
    size_t rolling_mp4_peak_queued_packets = 0;
    size_t rolling_mp4_peak_queued_bytes = 0;
    double mp4_push_mean_ms = 0.0;
    double mp4_push_max_ms = 0.0;
    double mp4_write_mean_ms = 0.0;
    double mp4_write_max_ms = 0.0;
    std::string mp4_path;
    std::string mp4_keyframe_path;
    orange::external_recorder::FrameMetadataSummary frame_metadata;
    std::string error_message;
    RollingOutputSummary rolling;
};

nlohmann::json frame_identity_proof_json(
    const MergedOutputSummary& merged,
    const EncodeSummary& encoded,
    uint64_t encode_skipped,
    uint64_t encode_dropped)
{
    uint64_t metadata_rows = merged.frame_metadata.rows_written;
    if (merged.rolling.enabled) {
        metadata_rows = 0;
        for (const RollingClipOutputSummary& clip : merged.rolling.clips) {
            metadata_rows += clip.frame_count;
        }
    }
    const bool verified =
        merged.coordinator_enabled &&
        !merged.failed &&
        merged.frame_identities_submitted == encoded.frames_encoded &&
        merged.frame_identities_returned == encoded.frames_encoded &&
        merged.frame_identity_mismatches == 0 &&
        merged.outstanding_frame_identities == 0 &&
        orange::recording::packet_writes_balanced(merged.packet_writes) &&
        merged.packet_writes.packets_written == encoded.frames_encoded &&
        metadata_rows == encoded.frames_encoded;
    return {
        {"schema_id", "orange.external_recorder.frame_identity_proof"},
        {"schema_version", 3},
        {"status", verified ? "passed" : "failed"},
        {"canonical_field", "recording_frame_id"},
        {"scope", "recording_session_and_camera_stream"},
        {"assignment_event", "orange_acquisition_recording_frame_sequence"},
        {"row_granularity", "one_encoded_video_frame"},
        {"continuity_policy", "encoded_subset"},
        {"recording_frame_id_gaps_allowed", true},
        {"source_frames_skipped_by_policy", encode_skipped},
        {"source_frames_dropped", encode_dropped},
        {"video_binding", {
            {"method", "nvenc_input_timestamp_to_output_timestamp_registry"},
            {"metadata_write_event", "completed_gop_after_returned_identity_match"},
            {"submitted_frame_identities", merged.frame_identities_submitted},
            {"returned_identity_matches", merged.frame_identities_returned},
            {"identity_mismatches", merged.frame_identity_mismatches},
            {"outstanding_submitted_identities", merged.outstanding_frame_identities},
            {"encoded_video_frames", encoded.frames_encoded},
            {"packet_submissions_accepted", merged.packet_writes.submissions_accepted},
            {"packet_submissions_rejected", merged.packet_writes.submissions_rejected},
            {"packet_write_attempts", merged.packet_writes.write_attempts},
            {"packets_written", merged.packet_writes.packets_written},
            {"packet_write_failures", merged.packet_writes.write_failures},
            {"first_packet_write_error_code",
             merged.packet_writes.first_write_error_code == 0
                 ? nlohmann::json(nullptr)
                 : nlohmann::json(merged.packet_writes.first_write_error_code)},
            {"metadata_rows", metadata_rows},
            {"verification_rule_id", "orange.external_recorder.frame_identity.v2"},
            {"verified", verified},
        }},
    };
}

EncodeSummary aggregate_encode_summaries(const std::vector<EncodeSummary>& summaries)
{
    EncodeSummary out;
    if (summaries.empty()) {
        return out;
    }
    out.assigned_gpu_id = summaries.size() == 1 ? summaries.front().assigned_gpu_id : -1;
    out.assigned_shard_id = summaries.size() == 1 ? summaries.front().assigned_shard_id : -1;
    out.routing_policy = summaries.front().routing_policy;
    out.camera_serial = summaries.front().camera_serial;
    out.stream_id = summaries.front().stream_id;
    out.source_gpu_id = summaries.front().source_gpu_id;
    out.width = summaries.front().width;
    out.height = summaries.front().height;
    out.pixel_format = summaries.front().pixel_format;
    out.importance_map = summaries.front().importance_map;
    for (const EncodeSummary& summary : summaries) {
        out.native_local_requested |= summary.native_local_requested;
        out.native_local_resolved |= summary.native_local_resolved;
        out.native_frames += summary.native_frames;
        if (summary.native_local_resolved) {
            if (out.native_update == "none") {
                out.native_update = summary.native_update;
                out.native_source_release_boundary =
                    summary.native_source_release_boundary;
            } else if (out.native_update != summary.native_update) {
                out.native_update = "mixed";
                out.native_source_release_boundary = "mixed";
            }
        }
        out.frames_encoded += summary.frames_encoded;
        out.frames_dropped += summary.frames_dropped;
        out.source_releases_sent += summary.source_releases_sent;
        out.source_release_failures += summary.source_release_failures;
        out.returned_packets += summary.returned_packets;
        out.returned_bytes += summary.returned_bytes;
        out.raw_packets += summary.raw_packets;
        out.raw_bytes += summary.raw_bytes;
        out.mp4_packet_writes.accumulate(summary.mp4_packet_writes);
        out.flush_packets += summary.flush_packets;
        out.flush_bytes += summary.flush_bytes;
        out.failed = out.failed || summary.failed;
        out.mp4_queue_overflowed = out.mp4_queue_overflowed || summary.mp4_queue_overflowed;
        out.mp4_queue_overflow_events += summary.mp4_queue_overflow_events;
        out.mp4_peak_queued_packets =
            std::max(out.mp4_peak_queued_packets, summary.mp4_peak_queued_packets);
        out.mp4_peak_queued_bytes =
            std::max(out.mp4_peak_queued_bytes, summary.mp4_peak_queued_bytes);
        out.latency_samples_observed += summary.latency_samples_observed;
        out.latency_samples_retained += summary.latency_samples_retained;
        out.latency_sample_capacity += summary.latency_sample_capacity;
        out.enqueue_age_p95_ms =
            std::max(out.enqueue_age_p95_ms, summary.enqueue_age_p95_ms);
        out.prepare_p95_ms =
            std::max(out.prepare_p95_ms, summary.prepare_p95_ms);
        out.slot_reuse_wait_p95_ms =
            std::max(out.slot_reuse_wait_p95_ms, summary.slot_reuse_wait_p95_ms);
        out.encode_total_p95_ms =
            std::max(out.encode_total_p95_ms, summary.encode_total_p95_ms);
        out.encode_picture_p95_ms =
            std::max(out.encode_picture_p95_ms, summary.encode_picture_p95_ms);
        out.lock_bitstream_p95_ms =
            std::max(out.lock_bitstream_p95_ms, summary.lock_bitstream_p95_ms);
        out.bitstream_fetch_p95_ms =
            std::max(out.bitstream_fetch_p95_ms, summary.bitstream_fetch_p95_ms);
        out.mp4_push_mean_ms =
            std::max(out.mp4_push_mean_ms, summary.mp4_push_mean_ms);
        out.mp4_push_max_ms =
            std::max(out.mp4_push_max_ms, summary.mp4_push_max_ms);
        out.mp4_write_mean_ms =
            std::max(out.mp4_write_mean_ms, summary.mp4_write_mean_ms);
        out.mp4_write_max_ms =
            std::max(out.mp4_write_max_ms, summary.mp4_write_max_ms);
        out.prewarm_slots += summary.prewarm_slots;
        out.prewarm_ms += summary.prewarm_ms;
        out.prewarm_peer_copy = out.prewarm_peer_copy || summary.prewarm_peer_copy;
    }
    if (summaries.size() == 1) {
        out.encode_csv_path = summaries.front().encode_csv_path;
        out.bitstream_out_path = summaries.front().bitstream_out_path;
        out.mp4_path = summaries.front().mp4_path;
        out.mp4_keyframe_path = summaries.front().mp4_keyframe_path;
        out.frame_metadata = summaries.front().frame_metadata;
    }
    return out;
}

bool merged_output_clean_for_shard_cleanup(const MergedOutputSummary& merged)
{
    return merged.enabled &&
           !merged.failed &&
           merged.pending_gops == 0 &&
           merged.packet_writes.packets_written > 0 &&
           !merged.mp4_path.empty() &&
           file_exists(merged.mp4_path);
}

void apply_shard_mp4_retention(const Options& options,
                               const MergedOutputSummary& merged,
                               bool descriptor_intake_clean,
                               std::vector<EncodeSummary>* shard_summaries)
{
    if (!shard_summaries || shard_summaries->empty()) {
        return;
    }
    const bool duplicate_shard_mp4s =
        std::any_of(
            shard_summaries->begin(),
            shard_summaries->end(),
            [&](const EncodeSummary& shard) {
                return !shard.mp4_path.empty() &&
                       shard.mp4_path != merged.mp4_path;
            });
    bool shards_clean = true;
    for (const EncodeSummary& shard : *shard_summaries) {
        shards_clean = shards_clean &&
                       !shard.failed &&
                       shard.frames_dropped == 0 &&
                       shard.frames_encoded > 0;
    }
    const bool can_delete =
        duplicate_shard_mp4s &&
        !options.preserve_shard_mp4s &&
        descriptor_intake_clean &&
        shards_clean &&
        merged_output_clean_for_shard_cleanup(merged);

    for (EncodeSummary& shard : *shard_summaries) {
        shard.mp4_retained = file_exists(shard.mp4_path);
        shard.mp4_removed_after_merge = false;
        shard.mp4_retention_error.clear();

        if (shard.mp4_path.empty()) {
            shard.mp4_retention_status = "not_applicable_no_mp4_path";
            shard.mp4_retained = false;
            continue;
        }
        if (shard.mp4_path == merged.mp4_path) {
            shard.mp4_retention_status = "not_applicable_final_mp4";
            continue;
        }
        if (!duplicate_shard_mp4s) {
            shard.mp4_retention_status = "not_applicable_no_duplicate_shard_mp4";
            continue;
        }
        if (options.preserve_shard_mp4s) {
            shard.mp4_retention_status = "preserved_by_request";
            continue;
        }
        if (!descriptor_intake_clean) {
            shard.mp4_retention_status = "preserved_descriptor_intake_incomplete";
            continue;
        }
        if (!shards_clean) {
            shard.mp4_retention_status = "preserved_shard_incomplete";
            continue;
        }
        if (!merged_output_clean_for_shard_cleanup(merged)) {
            shard.mp4_retention_status = "preserved_merged_incomplete";
            continue;
        }
        if (!can_delete) {
            shard.mp4_retention_status = "preserved";
            continue;
        }

        std::error_code ec;
        bool removed = false;
        {
            orange::ScopedFsuid fsuid_guard;
            (void)fsuid_guard;
            removed = std::filesystem::remove(shard.mp4_path, ec);
        }
        if (ec) {
            shard.mp4_retention_status = "delete_failed";
            shard.mp4_retention_error = ec.message();
            shard.mp4_retained = file_exists(shard.mp4_path);
            continue;
        }
        if (removed) {
            shard.mp4_retention_status = "deleted_after_merged_finalization";
            shard.mp4_removed_after_merge = true;
            shard.mp4_retained = false;
            continue;
        }
        shard.mp4_retention_status = "already_absent_after_merged_finalization";
        shard.mp4_retained = false;
    }
}

void write_encode_csv_header(std::ofstream& csv)
{
    csv << "recorder_encode_sequence,recorder_source_sequence,camera_serial,session_id,stream_id,"
           "recording_frame_id,stream_frame_id,gop_index,frame_index_within_gop,"
           "source_gpu_id,assigned_gpu_id,assigned_shard_id,routing_policy,bytes,"
           "enqueue_age_ms,prepare_ms,slot_reuse_wait_ms,stage_wait_ms,stage_copy_ms,phase_wait_ms,encode_total_ms,"
           "encode_picture_ms,completion_wait_ms,lock_bitstream_ms,"
           "bitstream_copy_ms,unlock_bitstream_ms,unmap_input_resource_ms,"
           "bitstream_fetch_ms,output_packets,output_bytes,returned_packets,"
           "returned_bytes\n";
}

void write_encode_csv_row(std::ofstream& csv, const EncodeSample& sample)
{
    csv << sample.encode_index << ","
        << sample.source_frame_index << ","
        << sample.camera_serial << ","
        << sample.session_id << ","
        << sample.stream_id << ","
        << sample.recording_frame_id << ","
        << sample.local_frame_id << ","
        << sample.gop_index << ","
        << sample.frame_index_within_gop << ","
        << sample.source_gpu_id << ","
        << sample.assigned_gpu_id << ","
        << sample.assigned_shard_id << ","
        << sample.routing_policy << ","
        << sample.bytes << ","
        << std::fixed << std::setprecision(6)
        << sample.enqueue_age_ms << ","
        << sample.prepare_ms << ","
        << sample.slot_reuse_wait_ms << ","
        << sample.stage_wait_ms << ","
        << sample.stage_copy_ms << ","
        << sample.phase_wait_ms << ","
        << sample.encode_total_ms << ","
        << sample.encode_picture_ms << ","
        << sample.completion_wait_ms << ","
        << sample.lock_bitstream_ms << ","
        << sample.bitstream_copy_ms << ","
        << sample.unlock_bitstream_ms << ","
        << sample.unmap_input_resource_ms << ","
        << sample.bitstream_fetch_ms << ","
        << sample.output_packets << ","
        << sample.output_bytes << ","
        << sample.returned_packets << ","
        << sample.returned_bytes << "\n";
}

struct DeviceSlot {
    void* ptr = nullptr;
    uint64_t bytes = 0;
    bool allocated = false;
    cudaEvent_t detach_ready_event = nullptr;
    cudaEvent_t slot_reusable_event = nullptr;
    bool detach_ready_recorded = false;
    bool slot_reusable_recorded = false;
};

class MergedGopOutput {
public:
    explicit MergedGopOutput(Options options)
        : options_(std::move(options)),
          gop_length_(std::max<uint32_t>(1, options_.gop)),
          mp4_path_(options_.mp4_out_path),
          mp4_keyframe_path_(
              options_.mp4_keyframe_path.empty()
                  ? derive_keyframe_path(options_.mp4_out_path)
                  : normalize_keyframe_sidecar_path(options_.mp4_keyframe_path)),
          metadata_path_(
              options_.metadata_csv_path.empty()
                  ? orange::external_recorder::DeriveFrameMetadataPath(
                        options_.mp4_out_path)
                  : options_.metadata_csv_path)
    {
        rolling_enabled_ = options_.clip_seconds > 0;
        session_mp4_enabled_ = !rolling_enabled_;
        if (rolling_enabled_) {
            const uint64_t requested_clip_frames =
                static_cast<uint64_t>(std::max<uint32_t>(1, options_.clip_seconds)) *
                static_cast<uint64_t>(std::max<uint32_t>(1, options_.fps));
            clip_span_gops_ = std::max<uint64_t>(
                1,
                (requested_clip_frames + static_cast<uint64_t>(gop_length_) - 1) /
                    static_cast<uint64_t>(gop_length_));
            clip_span_frames_ = clip_span_gops_ * static_cast<uint64_t>(gop_length_);
            if (options_.record_for_seconds > 0) {
                target_frame_count_ =
                    static_cast<uint64_t>(options_.record_for_seconds) *
                    static_cast<uint64_t>(std::max<uint32_t>(1, options_.fps));
                terminal_tail_coalesce_frames_ =
                    options_.terminal_tail_coalesce_frames > 0
                        ? options_.terminal_tail_coalesce_frames
                        : static_cast<uint64_t>(gop_length_);
            }
        }
    }

    void note_submitted(const FrameDescriptor& desc)
    {
        if (mp4_path_.empty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        std::string identity_error;
        if (!submitted_identities_.note(
                orange::external_recorder::ipc::SubmittedFrameIdentity{
                    desc.recording_frame_id,
                    desc.gop_index,
                    desc.frame_index_within_gop},
                &identity_error)) {
            frame_identity_mismatches_++;
            fail_locked("invalid submitted frame identity: " + identity_error);
        }
        frame_identities_submitted_++;
        ensure_writer_locked(desc);
        mark_older_gops_complete_locked(desc.gop_index);
        PendingGop& gop = pending_gops_[desc.gop_index];
        gop.gop_index = desc.gop_index;
        if (gop.first_seen_ns == 0) {
            gop.first_seen_ns = steady_clock_now_ns();
        }
        gop.submitted_count++;
        gop.frames.push_back(SubmittedFrame{
            desc.camera_serial,
            desc.session_id,
            desc.stream_id,
            desc.recording_frame_id,
            desc.local_frame_id,
            desc.gop_index,
            desc.frame_index_within_gop,
            desc.source_gpu_id,
            desc.assigned_gpu_id,
            desc.assigned_shard_id,
            desc.width,
            desc.height,
            desc.pixel_format,
            desc.bytes,
            desc.timestamp,
            desc.timestamp_sys});
        if (desc.frame_index_within_gop + 1 >= gop_length_) {
            gop.submitted_complete = true;
        }
        refresh_complete_locked(gop);
        enforce_pending_limits_locked("submitted descriptor");
        flush_ready_locked(false);
    }

    void submit_packets(const std::vector<std::vector<uint8_t>>& packets,
                        const std::vector<uint64_t>& output_timestamps)
    {
        if (mp4_path_.empty() || packets.empty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (output_timestamps.size() != packets.size()) {
            std::ostringstream error;
            error << "NVENC packet identity count mismatch: packets="
                  << packets.size()
                  << " output_timestamps=" << output_timestamps.size();
            frame_identity_mismatches_++;
            fail_locked(error.str());
        }
        std::set<uint64_t> batch_timestamps;
        for (size_t i = 0; i < packets.size(); ++i) {
            orange::external_recorder::ipc::SubmittedFrameIdentity identity;
            std::string identity_error;
            const bool duplicate_in_batch =
                !batch_timestamps.insert(output_timestamps[i]).second;
            if (!submitted_identities_.consume(
                    output_timestamps[i],
                    &identity,
                    &identity_error)) {
                frame_identity_mismatches_++;
                std::ostringstream error;
                error << "invalid NVENC packet identity: " << identity_error
                      << " packet_index=" << i
                      << " packet_count=" << packets.size()
                      << " duplicate_in_batch="
                      << (duplicate_in_batch ? "true" : "false")
                      << " outstanding_submitted_identities="
                      << submitted_identities_.size()
                      << " batch_output_timestamps=";
                for (size_t j = 0; j < output_timestamps.size(); ++j) {
                    if (j > 0) {
                        error << ",";
                    }
                    error << output_timestamps[j];
                }
                fail_locked(error.str());
            }
            frame_identities_returned_++;
            PendingGop& gop = pending_gops_[identity.gop_index];
            gop.gop_index = identity.gop_index;
            if (gop.first_seen_ns == 0) {
                gop.first_seen_ns = steady_clock_now_ns();
            }
            BufferedPacket packet;
            packet.bytes = packets[i];
            packet.recording_frame_id = identity.recording_frame_id;
            packet.gop_index = identity.gop_index;
            packet.frame_index_within_gop = identity.frame_index_within_gop;
            gop.total_bytes += packet.bytes.size();
            pending_bytes_ += packet.bytes.size();
            gop.packets.push_back(std::move(packet));
            gop.emitted_count++;
            refresh_complete_locked(gop);
            enforce_pending_limits_locked("encoded packet");
        }
        flush_ready_locked(false);
    }

    void finish()
    {
        if (mp4_path_.empty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& [unused_gop_index, gop] : pending_gops_) {
            (void)unused_gop_index;
            gop.submitted_complete = true;
            refresh_complete_locked(gop);
        }
        std::string finalization_error;
        if (!submitted_identities_.empty()) {
            finalization_error =
                "encoder finalization left " +
                std::to_string(submitted_identities_.size()) +
                " submitted frame identity record(s) without output packets";
        }
        if (finalization_error.empty()) {
            for (const auto& [gop_index, gop] : pending_gops_) {
                if (!gop.complete || gop.emitted_count != gop.submitted_count) {
                    std::ostringstream error;
                    error << "encoder finalization found incomplete GOP " << gop_index
                          << ": submitted=" << gop.submitted_count
                          << " emitted=" << gop.emitted_count;
                    finalization_error = error.str();
                    break;
                }
            }
        }
        if (finalization_error.empty()) {
            flush_ready_locked(true);
        } else {
            failed_ = true;
            error_message_ = finalization_error;
        }
        finish_writer_locked();
        finish_clip_writer_locked();
        finish_session_frame_metadata_locked();
        if (!finalization_error.empty()) {
            throw std::runtime_error(finalization_error);
        }
    }

    MergedOutputSummary summary() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        MergedOutputSummary out;
        out.coordinator_enabled = !mp4_path_.empty();
        out.enabled = session_mp4_enabled_ && !mp4_path_.empty();
        out.failed = failed_;
        out.packet_writes = packet_writes_;
        out.gops_released = gops_released_;
        out.frame_identities_submitted = frame_identities_submitted_;
        out.frame_identities_returned = frame_identities_returned_;
        out.frame_identity_mismatches = frame_identity_mismatches_;
        out.outstanding_frame_identities = submitted_identities_.size();
        out.pending_gops = pending_gops_.size();
        out.pending_bytes = pending_bytes_;
        out.peak_pending_gops = peak_pending_gops_;
        out.peak_pending_bytes = peak_pending_bytes_;
        out.frontier_age_ms =
            current_frontier_age_ms_locked(steady_clock_now_ns());
        out.peak_frontier_age_ms = std::max(
            peak_frontier_age_ms_, out.frontier_age_ms);
        out.mp4_queue_overflowed = mp4_queue_overflowed_;
        out.mp4_queue_overflow_events = mp4_queue_overflow_events_;
        if (writer_) {
            out.mp4_queue_overflowed =
                out.mp4_queue_overflowed || writer_->has_queue_overflowed();
            out.mp4_queue_overflow_events = std::max<uint64_t>(
                out.mp4_queue_overflow_events,
                writer_->queue_overflow_events());
            out.mp4_queued_packets = writer_->queued_packets();
            out.mp4_queued_bytes = writer_->queued_bytes();
            out.mp4_peak_queued_packets = std::max(
                out.mp4_peak_queued_packets,
                writer_->peak_queued_packets());
            out.mp4_peak_queued_bytes = std::max(
                out.mp4_peak_queued_bytes,
                writer_->peak_queued_bytes());
        }
        out.rolling_mp4_queue_overflowed = rolling_mp4_queue_overflowed_;
        out.rolling_mp4_queue_overflow_events = rolling_mp4_queue_overflow_events_;
        out.rolling_mp4_peak_queued_packets = rolling_mp4_peak_queued_packets_;
        out.rolling_mp4_peak_queued_bytes = rolling_mp4_peak_queued_bytes_;
        if (clip_writer_) {
            out.rolling_mp4_queue_overflowed =
                out.rolling_mp4_queue_overflowed ||
                clip_writer_->has_queue_overflowed();
            out.rolling_mp4_queue_overflow_events +=
                clip_writer_->queue_overflow_events();
            out.rolling_mp4_queued_packets = clip_writer_->queued_packets();
            out.rolling_mp4_queued_bytes = clip_writer_->queued_bytes();
            out.rolling_mp4_peak_queued_packets = std::max(
                out.rolling_mp4_peak_queued_packets,
                clip_writer_->peak_queued_packets());
            out.rolling_mp4_peak_queued_bytes = std::max(
                out.rolling_mp4_peak_queued_bytes,
                clip_writer_->peak_queued_bytes());
        }
        out.mp4_peak_queued_packets = std::max(
            out.mp4_peak_queued_packets,
            mp4_peak_queued_packets_);
        out.mp4_peak_queued_bytes = std::max(
            out.mp4_peak_queued_bytes,
            mp4_peak_queued_bytes_);
        out.mp4_push_mean_ms = writer_latency_.push_packet_total.mean_ms();
        out.mp4_push_max_ms = writer_latency_.push_packet_total.max_ms();
        out.mp4_write_mean_ms = writer_latency_.packet_write.mean_ms();
        out.mp4_write_max_ms = writer_latency_.packet_write.max_ms();
        out.mp4_path = out.enabled ? mp4_path_ : std::string();
        out.mp4_keyframe_path = out.enabled ? mp4_keyframe_path_ : std::string();
        if (out.enabled) {
            out.frame_metadata = session_frame_metadata_.summary();
        }
        out.error_message = error_message_;
        if (have_first_desc_) {
            out.camera_serial = first_desc_.camera_serial;
            out.stream_id = first_desc_.stream_id;
            out.source_gpu_id = first_desc_.source_gpu_id;
            out.width = first_desc_.width;
            out.height = first_desc_.height;
            out.pixel_format = first_desc_.pixel_format;
        }
        out.rolling.enabled = rolling_enabled_;
        out.rolling.implementation =
            rolling_enabled_ ? "external_recorder_gop_boundary_writer_rotation" : "none";
        out.rolling.record_for_seconds = options_.record_for_seconds;
        out.rolling.clip_seconds = options_.clip_seconds;
        out.rolling.clip_span_frames = clip_span_frames_;
        out.rolling.clip_span_gops = clip_span_gops_;
        out.rolling.target_frame_count = target_frame_count_;
        out.rolling.terminal_tail_coalesce_frames = terminal_tail_coalesce_frames_;
        out.rolling.terminal_tail_coalesced_frames = terminal_tail_coalesced_frames_;
        out.rolling.clips = clip_summaries_;
        return out;
    }

private:
    struct BufferedPacket {
        std::vector<uint8_t> bytes;
        uint64_t recording_frame_id = 0;
        uint64_t gop_index = 0;
        uint32_t frame_index_within_gop = 0;
    };

    struct SubmittedFrame {
        std::string camera_serial;
        std::string session_id;
        std::string stream_id;
        uint64_t recording_frame_id = 0;
        uint64_t local_frame_id = 0;
        uint64_t gop_index = 0;
        uint32_t frame_index_within_gop = 0;
        int source_gpu_id = -1;
        int assigned_gpu_id = -1;
        int assigned_shard_id = 0;
        int width = 0;
        int height = 0;
        int pixel_format = 0;
        uint64_t bytes = 0;
        uint64_t timestamp = 0;
        uint64_t timestamp_sys = 0;
    };

    struct PendingGop {
        uint64_t gop_index = 0;
        uint64_t submitted_count = 0;
        uint64_t emitted_count = 0;
        uint64_t total_bytes = 0;
        uint64_t first_seen_ns = 0;
        bool submitted_complete = false;
        bool complete = false;
        std::vector<BufferedPacket> packets;
        std::vector<SubmittedFrame> frames;
    };

    [[noreturn]] void fail_locked(const std::string& message)
    {
        failed_ = true;
        error_message_ = message;
        throw std::runtime_error(error_message_);
    }

    uint64_t current_frontier_age_ms_locked(uint64_t now_ns) const
    {
        if (pending_gops_.empty()) {
            return 0;
        }
        auto frontier = pending_gops_.find(next_gop_to_release_);
        if (frontier == pending_gops_.end()) {
            frontier = pending_gops_.begin();
        }
        const uint64_t first_seen_ns = frontier->second.first_seen_ns;
        if (first_seen_ns == 0 || now_ns <= first_seen_ns) {
            return 0;
        }
        return (now_ns - first_seen_ns) / 1000000ULL;
    }

    void enforce_pending_limits_locked(const char* context)
    {
        peak_pending_gops_ = std::max<uint64_t>(
            peak_pending_gops_, pending_gops_.size());
        peak_pending_bytes_ = std::max(peak_pending_bytes_, pending_bytes_);
        const uint64_t frontier_age_ms =
            current_frontier_age_ms_locked(steady_clock_now_ns());
        peak_frontier_age_ms_ = std::max(peak_frontier_age_ms_, frontier_age_ms);
        std::string budget_error;
        const bool within_count_and_bytes =
            orange::external_recorder::ipc::validate_pending_gop_budget(
                pending_gops_.size(),
                pending_bytes_,
                options_.max_pending_gops,
                options_.max_pending_bytes,
                &budget_error);
        std::string frontier_error;
        const bool within_frontier_age =
            orange::external_recorder::ipc::validate_pending_frontier_age(
                pending_gops_.size(),
                frontier_age_ms,
                options_.max_pending_frontier_age_ms,
                &frontier_error);
        if (within_count_and_bytes && within_frontier_age) {
            return;
        }
        std::ostringstream error;
        error << "merged GOP pending budget exceeded after "
              << (context ? context : "update")
              << ": pending_gops=" << pending_gops_.size()
              << " limit_gops=" << options_.max_pending_gops
              << " pending_bytes=" << pending_bytes_
              << " limit_bytes=" << options_.max_pending_bytes
              << " frontier_age_ms=" << frontier_age_ms
              << " limit_frontier_age_ms="
              << options_.max_pending_frontier_age_ms;
        if (!budget_error.empty()) {
            error << " reason=" << budget_error;
        } else if (!frontier_error.empty()) {
            error << " reason=" << frontier_error;
        }
        error << " next_gop_to_release=" << next_gop_to_release_ << " pending=[";
        size_t listed = 0;
        for (const auto& [gop_index, gop] : pending_gops_) {
            if (listed++ >= 6) {
                error << " ...";
                break;
            }
            error << (listed > 1 ? " " : "") << gop_index
                  << ":sub=" << gop.submitted_count
                  << ",emit=" << gop.emitted_count
                  << ",subdone=" << (gop.submitted_complete ? 1 : 0)
                  << ",complete=" << (gop.complete ? 1 : 0);
        }
        error << "]";
        fail_locked(error.str());
    }

    void ensure_writer_locked(const FrameDescriptor& desc)
    {
        note_first_descriptor_locked(desc);
        ensure_session_frame_metadata_locked();
        if (!session_mp4_enabled_ || writer_ || mp4_path_.empty()) {
            return;
        }
        ensure_parent_directory(mp4_path_);
        ensure_parent_directory(mp4_keyframe_path_);
        const AVCodecID codec_id =
            options_.codec == "h264" ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC;
        const std::vector<std::pair<std::string, std::string>> metadata_tags =
            build_external_video_metadata_tags(
                options_,
                desc,
                options_.gpu_id,
                {
                    {"merged_gop_output", "true"},
                    {"routing_policy", options_.routing_policy}
                });
        writer_ = std::make_unique<FFmpegWriter>(
            codec_id,
            desc.width,
            desc.height,
            static_cast<int>(std::max<uint32_t>(1, options_.fps)),
            mp4_path_.c_str(),
            mp4_keyframe_path_.c_str(),
            metadata_tags,
            external_writer_queue_config(options_));
        if (!writer_->is_open()) {
            failed_ = true;
            error_message_ = "failed to open merged MP4 output: " + mp4_path_;
            throw std::runtime_error(error_message_);
        }
        writer_->create_thread();
    }

    void ensure_session_frame_metadata_locked()
    {
        if (!session_mp4_enabled_ || !options_.write_frame_metadata ||
            mp4_path_.empty() || session_frame_metadata_.is_open()) {
            return;
        }
        ensure_parent_directory(metadata_path_);
        std::string error;
        {
            orange::ScopedFsuid fsuid_guard;
            (void)fsuid_guard;
            if (session_frame_metadata_.Open(metadata_path_, &error)) {
                return;
            }
        }
        fail_locked(error);
    }

    void write_session_frame_metadata_rows_locked(PendingGop& gop)
    {
        if (!session_mp4_enabled_ || !session_frame_metadata_.is_open()) {
            return;
        }
        std::stable_sort(
            gop.frames.begin(),
            gop.frames.end(),
            [](const SubmittedFrame& lhs, const SubmittedFrame& rhs) {
                return lhs.recording_frame_id < rhs.recording_frame_id;
            });
        for (const SubmittedFrame& frame : gop.frames) {
            std::string error;
            if (!session_frame_metadata_.Write(
                    orange::external_recorder::FrameMetadataRecord{
                        frame.recording_frame_id,
                        frame.local_frame_id,
                        frame.gop_index,
                        frame.frame_index_within_gop,
                        frame.timestamp,
                        frame.timestamp_sys,
                        frame.source_gpu_id,
                        frame.assigned_gpu_id,
                        frame.assigned_shard_id,
                        frame.bytes},
                    &error)) {
                fail_locked(error);
            }
        }
        std::string error;
        if (!session_frame_metadata_.Flush(&error)) {
            fail_locked(error);
        }
    }

    void finish_session_frame_metadata_locked()
    {
        std::string error;
        if (!session_frame_metadata_.Close(&error)) {
            fail_locked(error);
        }
    }

    int raw_clip_index_for_zero_based_frame(uint64_t zero_based_frame) const
    {
        if (!rolling_enabled_ || clip_span_frames_ == 0) {
            return 0;
        }
        return static_cast<int>(zero_based_frame / clip_span_frames_);
    }

    int expected_final_clip_index() const
    {
        if (!rolling_enabled_ || clip_span_frames_ == 0 || target_frame_count_ == 0) {
            return -1;
        }
        const uint64_t expected_clip_count =
            (target_frame_count_ + clip_span_frames_ - 1) / clip_span_frames_;
        return static_cast<int>(expected_clip_count > 0 ? expected_clip_count - 1 : 0);
    }

    bool should_coalesce_terminal_tail(uint64_t zero_based_frame) const
    {
        if (target_frame_count_ == 0 || terminal_tail_coalesce_frames_ == 0) {
            return false;
        }
        if (zero_based_frame < target_frame_count_) {
            return false;
        }
        const uint64_t one_based_frame = zero_based_frame + 1;
        const uint64_t overrun_frames = one_based_frame - target_frame_count_;
        return overrun_frames > 0 && overrun_frames <= terminal_tail_coalesce_frames_;
    }

    int clip_index_for_zero_based_frame(uint64_t zero_based_frame) const
    {
        const int raw_clip_index = raw_clip_index_for_zero_based_frame(zero_based_frame);
        const int final_clip_index = expected_final_clip_index();
        if (final_clip_index >= 0 &&
            raw_clip_index > final_clip_index &&
            should_coalesce_terminal_tail(zero_based_frame)) {
            return final_clip_index;
        }
        return raw_clip_index;
    }

    std::filesystem::path clip_directory_path(int clip_index) const
    {
        const std::filesystem::path root = options_.rolling_clip_root.empty()
            ? std::filesystem::path(mp4_path_).parent_path()
            : std::filesystem::path(options_.rolling_clip_root);
        return root / "clips" / format_clip_id(clip_index);
    }

    std::string clip_output_path(int clip_index, const std::string& suffix) const
    {
        const std::filesystem::path base(mp4_path_);
        return (clip_directory_path(clip_index) /
                (base.stem().string() + suffix)).string();
    }

    void finish_clip_writer_locked()
    {
        // The receipt is requested only once everything for this clip is
        // final: the MP4 (trailer, playback patch, finalization sidecar,
        // keyframe sidecar) and the clip's frame-metadata CSV. Its
        // appearance is therefore a safe "this video is final" signal.
        const std::string finished_clip_mp4_path =
            clip_writer_ ? current_clip_summary_.mp4_path : std::string();
        if (clip_writer_) {
            clip_writer_->quit_thread();
            clip_writer_->join_thread();
            const FFmpegWriterPacketWriteStats packet_stats =
                clip_writer_->packet_write_stats();
            const bool overflowed = clip_writer_->has_queue_overflowed();
            const bool writer_failed = clip_writer_->writer_thread_failed();
            const bool packet_writes_incomplete =
                !orange::recording::packet_writes_balanced(packet_stats);
            current_clip_summary_.packet_writes = packet_stats;
            packet_writes_.accumulate(packet_stats);
            rolling_mp4_queue_overflowed_ =
                rolling_mp4_queue_overflowed_ || overflowed;
            rolling_mp4_queue_overflow_events_ +=
                clip_writer_->queue_overflow_events();
            rolling_mp4_peak_queued_packets_ = std::max(
                rolling_mp4_peak_queued_packets_,
                clip_writer_->peak_queued_packets());
            rolling_mp4_peak_queued_bytes_ = std::max(
                rolling_mp4_peak_queued_bytes_,
                clip_writer_->peak_queued_bytes());
            current_clip_summary_.failed =
                current_clip_summary_.failed || overflowed || writer_failed ||
                packet_writes_incomplete;
            failed_ = failed_ || overflowed || writer_failed ||
                packet_writes_incomplete;
            if ((overflowed || writer_failed || packet_writes_incomplete) &&
                error_message_.empty()) {
                error_message_ = overflowed
                    ? "rolling clip MP4 writer queue overflowed"
                    : (packet_writes_incomplete
                           ? "rolling clip MP4 writer packet-write accounting is incomplete"
                           : "rolling clip MP4 writer thread failed");
            }
            clip_writer_.reset();
        }
        if (clip_metadata_) {
            std::string metadata_error;
            const orange::external_recorder::FrameMetadataSummary metadata_summary =
                clip_metadata_->summary();
            if (!clip_metadata_->Close(&metadata_error)) {
                fail_locked(metadata_error);
            }
            if (current_clip_summary_.frame_count > 0 &&
                !orange::external_recorder::ValidateAuthoritativeFrameMetadata(
                    metadata_summary,
                    current_clip_summary_.frame_count,
                    current_clip_summary_.packet_writes.packets_written,
                    &metadata_error)) {
                fail_locked(metadata_error);
            }
            current_clip_summary_.recording_frame_id_gaps =
                metadata_summary.recording_frame_id_gaps;
            clip_metadata_.reset();
        }
        if (current_clip_index_ >= 0 &&
            (current_clip_summary_.frame_count > 0 ||
             current_clip_summary_.packet_writes.packets_written > 0)) {
            const uint64_t previous_recording_frame_id =
                clip_summaries_.empty()
                    ? 0
                    : clip_summaries_.back().last_recording_frame_id;
            if (current_clip_summary_.first_recording_frame_id >
                previous_recording_frame_id + 1) {
                current_clip_summary_.recording_frame_id_gaps +=
                    current_clip_summary_.first_recording_frame_id -
                    previous_recording_frame_id - 1;
            }
            clip_summaries_.push_back(current_clip_summary_);
        }
        current_clip_summary_ = RollingClipOutputSummary{};
        current_clip_index_ = -1;
        current_clip_pts_counter_ = 0;
        request_content_digest_receipt(options_, finished_clip_mp4_path);
    }

    void ensure_clip_writer_locked(const FrameDescriptor& desc, int clip_index)
    {
        if (!rolling_enabled_ || mp4_path_.empty()) {
            return;
        }
        if (clip_writer_ && current_clip_index_ == clip_index) {
            return;
        }
        if (current_clip_index_ >= 0 && current_clip_index_ != clip_index) {
            finish_clip_writer_locked();
        }

        current_clip_index_ = clip_index;
        current_clip_pts_counter_ = 0;
        current_clip_summary_ = RollingClipOutputSummary{};
        current_clip_summary_.clip_index = clip_index;
        current_clip_summary_.clip_id = format_clip_id(clip_index);
        current_clip_summary_.directory = clip_directory_path(clip_index).string();
        current_clip_summary_.mp4_path = clip_output_path(clip_index, ".mp4");
        current_clip_summary_.metadata_path = clip_output_path(clip_index, "_meta.csv");
        current_clip_summary_.keyframe_path = clip_output_path(clip_index, "_keyframe.json");

        ensure_parent_directory(current_clip_summary_.mp4_path);
        ensure_parent_directory(current_clip_summary_.metadata_path);
        ensure_parent_directory(current_clip_summary_.keyframe_path);
        clip_metadata_ =
            std::make_unique<orange::external_recorder::FrameMetadataCsvWriter>();
        std::string metadata_error;
        {
            orange::ScopedFsuid fsuid_guard;
            (void)fsuid_guard;
            if (!clip_metadata_->Open(
                    current_clip_summary_.metadata_path,
                    &metadata_error)) {
                throw std::runtime_error(metadata_error);
            }
        }

        const AVCodecID codec_id =
            options_.codec == "h264" ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC;
        const std::vector<std::pair<std::string, std::string>> metadata_tags =
            build_external_video_metadata_tags(
                options_,
                desc,
                options_.gpu_id,
                {
                    {"rolling_clip", "true"},
                    {"clip_id", current_clip_summary_.clip_id},
                    {"routing_policy", options_.routing_policy}
                });
        clip_writer_ = std::make_unique<FFmpegWriter>(
            codec_id,
            desc.width,
            desc.height,
            static_cast<int>(std::max<uint32_t>(1, options_.fps)),
            current_clip_summary_.mp4_path.c_str(),
            current_clip_summary_.keyframe_path.c_str(),
            metadata_tags,
            external_writer_queue_config(options_));
        if (!clip_writer_->is_open()) {
            failed_ = true;
            error_message_ = "failed to open rolling clip MP4 output: " +
                current_clip_summary_.mp4_path;
            throw std::runtime_error(error_message_);
        }
        clip_writer_->create_thread();
    }

    void write_clip_metadata_rows_locked(PendingGop& gop)
    {
        if (!rolling_enabled_ || !clip_metadata_) {
            return;
        }
        std::stable_sort(
            gop.frames.begin(),
            gop.frames.end(),
            [](const SubmittedFrame& lhs, const SubmittedFrame& rhs) {
                return lhs.recording_frame_id < rhs.recording_frame_id;
            });
        for (const SubmittedFrame& frame : gop.frames) {
            std::string metadata_error;
            if (!clip_metadata_->Write(
                    orange::external_recorder::FrameMetadataRecord{
                        frame.recording_frame_id,
                        frame.local_frame_id,
                        frame.gop_index,
                        frame.frame_index_within_gop,
                        frame.timestamp,
                        frame.timestamp_sys,
                        frame.source_gpu_id,
                        frame.assigned_gpu_id,
                        frame.assigned_shard_id,
                        frame.bytes},
                    &metadata_error)) {
                fail_locked(metadata_error);
            }
            if (current_clip_summary_.first_recording_frame_id == 0 ||
                frame.recording_frame_id <
                    current_clip_summary_.first_recording_frame_id) {
                current_clip_summary_.first_recording_frame_id =
                    frame.recording_frame_id;
            }
            current_clip_summary_.last_recording_frame_id =
                std::max(
                    current_clip_summary_.last_recording_frame_id,
                    frame.recording_frame_id);
            current_clip_summary_.frame_count++;
        }
        std::string metadata_error;
        if (!clip_metadata_->Flush(&metadata_error)) {
            fail_locked(metadata_error);
        }
    }

    void refresh_complete_locked(PendingGop& gop)
    {
        if (gop.submitted_complete &&
            gop.submitted_count > 0 &&
            gop.emitted_count >= gop.submitted_count) {
            gop.complete = true;
        }
    }

    void mark_older_gops_complete_locked(uint64_t current_gop_index)
    {
        for (auto& [gop_index, gop] : pending_gops_) {
            if (gop_index >= current_gop_index) {
                break;
            }
            gop.submitted_complete = true;
            refresh_complete_locked(gop);
        }
    }

    void flush_ready_locked(bool flush_all)
    {
        while (true) {
            auto it = pending_gops_.find(next_gop_to_release_);
            if (it == pending_gops_.end()) {
                if (flush_all && !pending_gops_.empty()) {
                    it = pending_gops_.begin();
                    next_gop_to_release_ = it->first;
                } else {
                    break;
                }
            }
            if (!flush_all && !it->second.complete) {
                break;
            }
            PendingGop gop = std::move(it->second);
            pending_gops_.erase(it);
            pending_bytes_ -= gop.total_bytes;
            release_gop_locked(gop);
            next_gop_to_release_++;
        }
    }

    void release_gop_locked(PendingGop& gop)
    {
        if (!writer_ && !rolling_enabled_) {
            return;
        }
        std::stable_sort(
            gop.packets.begin(),
            gop.packets.end(),
            [](const BufferedPacket& lhs, const BufferedPacket& rhs) {
                return lhs.recording_frame_id < rhs.recording_frame_id;
            });
        const uint64_t first_zero_based_frame =
            !gop.packets.empty()
                ? gop.packets.front().recording_frame_id - 1
                : gop.gop_index * static_cast<uint64_t>(gop_length_);
        const int raw_clip_index =
            raw_clip_index_for_zero_based_frame(first_zero_based_frame);
        const int assigned_clip_index =
            clip_index_for_zero_based_frame(first_zero_based_frame);
        if (!rolling_enabled_) {
            write_session_frame_metadata_rows_locked(gop);
        }
        if (rolling_enabled_) {
            FrameDescriptor clip_desc;
            if (!gop.frames.empty()) {
                const SubmittedFrame& frame = gop.frames.front();
                clip_desc.camera_serial = frame.camera_serial;
                clip_desc.session_id = frame.session_id;
                clip_desc.stream_id = frame.stream_id;
                clip_desc.recording_frame_id = frame.recording_frame_id;
                clip_desc.local_frame_id = frame.local_frame_id;
                clip_desc.gop_index = frame.gop_index;
                clip_desc.frame_index_within_gop = frame.frame_index_within_gop;
                clip_desc.source_gpu_id = frame.source_gpu_id;
                clip_desc.assigned_gpu_id = frame.assigned_gpu_id;
                clip_desc.assigned_shard_id = frame.assigned_shard_id;
                clip_desc.width = frame.width;
                clip_desc.height = frame.height;
                clip_desc.pixel_format = frame.pixel_format;
            }
            ensure_clip_writer_locked(
                clip_desc,
                assigned_clip_index);
            if (assigned_clip_index != raw_clip_index &&
                should_coalesce_terminal_tail(first_zero_based_frame)) {
                for (const SubmittedFrame& frame : gop.frames) {
                    if (frame.recording_frame_id > target_frame_count_) {
                        terminal_tail_coalesced_frames_++;
                    }
                }
            }
            write_clip_metadata_rows_locked(gop);
        }
        const uint64_t release_started_ns = steady_clock_now_ns();
        for (size_t i = 0; i < gop.packets.size(); ++i) {
            const BufferedPacket& packet = gop.packets[i];
            if (writer_) {
                const bool accepted = writer_->push_packet(
                    const_cast<uint8_t*>(packet.bytes.data()),
                    static_cast<int>(packet.bytes.size()),
                    static_cast<int64_t>(merged_pts_counter_++),
                    gop.gop_index,
                    i + 1 == gop.packets.size(),
                    release_started_ns);
                if (!accepted || writer_->has_queue_overflowed() ||
                    writer_->writer_thread_failed()) {
                    fail_locked(
                        writer_->has_queue_overflowed()
                            ? "merged MP4 writer queue exceeded its hard limit"
                            : (!accepted
                                   ? "merged MP4 writer rejected an encoded packet"
                                   : "merged MP4 writer thread failed"));
                }
            }
            if (rolling_enabled_ && clip_writer_) {
                const bool accepted = clip_writer_->push_packet(
                    const_cast<uint8_t*>(packet.bytes.data()),
                    static_cast<int>(packet.bytes.size()),
                    static_cast<int64_t>(current_clip_pts_counter_++),
                    gop.gop_index,
                    i + 1 == gop.packets.size(),
                    release_started_ns);
                if (!accepted || clip_writer_->has_queue_overflowed() ||
                    clip_writer_->writer_thread_failed()) {
                    fail_locked(
                        clip_writer_->has_queue_overflowed()
                            ? "rolling MP4 writer queue exceeded its hard limit"
                            : (!accepted
                                   ? "rolling MP4 writer rejected an encoded packet"
                                   : "rolling MP4 writer thread failed"));
                }
            }
        }
        if (rolling_enabled_ && current_clip_index_ >= 0) {
            current_clip_summary_.gops_released++;
        }
        gops_released_++;
    }

    void finish_writer_locked()
    {
        if (!writer_) {
            return;
        }
        writer_->quit_thread();
        writer_->join_thread();
        writer_latency_ = writer_->latency_stats();
        const FFmpegWriterPacketWriteStats packet_stats =
            writer_->packet_write_stats();
        if (!rolling_enabled_) {
            packet_writes_ = packet_stats;
        }
        mp4_queue_overflowed_ = writer_->has_queue_overflowed();
        mp4_queue_overflow_events_ = writer_->queue_overflow_events();
        mp4_peak_queued_packets_ = writer_->peak_queued_packets();
        mp4_peak_queued_bytes_ = writer_->peak_queued_bytes();
        const bool writer_failed = writer_->writer_thread_failed();
        const bool packet_writes_incomplete =
            !orange::recording::packet_writes_balanced(packet_stats);
        failed_ = failed_ || mp4_queue_overflowed_ || writer_failed ||
            packet_writes_incomplete;
        if ((mp4_queue_overflowed_ || writer_failed || packet_writes_incomplete) &&
            error_message_.empty()) {
            error_message_ = mp4_queue_overflowed_
                ? "merged MP4 writer queue overflowed"
                : (packet_writes_incomplete
                       ? "merged MP4 writer packet-write accounting is incomplete"
                       : "merged MP4 writer thread failed");
        }
        writer_.reset();
        request_content_digest_receipt(options_, mp4_path_);
    }

    void note_first_descriptor_locked(const FrameDescriptor& desc)
    {
        if (have_first_desc_) {
            return;
        }
        first_desc_ = desc;
        have_first_desc_ = true;
    }

    Options options_;
    uint32_t gop_length_ = 1;
    std::string mp4_path_;
    std::string mp4_keyframe_path_;
    std::string metadata_path_;
    mutable std::mutex mutex_;
    std::map<uint64_t, PendingGop> pending_gops_;
    orange::external_recorder::ipc::SubmittedFrameIdentityRegistry submitted_identities_;
    std::unique_ptr<FFmpegWriter> writer_;
    std::unique_ptr<FFmpegWriter> clip_writer_;
    std::unique_ptr<orange::external_recorder::FrameMetadataCsvWriter>
        clip_metadata_;
    orange::external_recorder::FrameMetadataCsvWriter session_frame_metadata_;
    std::vector<RollingClipOutputSummary> clip_summaries_;
    RollingClipOutputSummary current_clip_summary_;
    int current_clip_index_ = -1;
    uint64_t current_clip_pts_counter_ = 0;
    bool rolling_enabled_ = false;
    bool session_mp4_enabled_ = true;
    uint64_t clip_span_frames_ = 0;
    uint64_t clip_span_gops_ = 0;
    uint64_t target_frame_count_ = 0;
    uint64_t terminal_tail_coalesce_frames_ = 0;
    uint64_t terminal_tail_coalesced_frames_ = 0;
    uint64_t next_gop_to_release_ = 0;
    uint64_t merged_pts_counter_ = 0;
    orange::recording::PacketWriteStats packet_writes_;
    uint64_t gops_released_ = 0;
    uint64_t frame_identities_submitted_ = 0;
    uint64_t frame_identities_returned_ = 0;
    uint64_t frame_identity_mismatches_ = 0;
    uint64_t pending_bytes_ = 0;
    uint64_t peak_pending_gops_ = 0;
    uint64_t peak_pending_bytes_ = 0;
    uint64_t peak_frontier_age_ms_ = 0;
    bool failed_ = false;
    bool mp4_queue_overflowed_ = false;
    uint64_t mp4_queue_overflow_events_ = 0;
    size_t mp4_peak_queued_packets_ = 0;
    size_t mp4_peak_queued_bytes_ = 0;
    bool rolling_mp4_queue_overflowed_ = false;
    uint64_t rolling_mp4_queue_overflow_events_ = 0;
    size_t rolling_mp4_peak_queued_packets_ = 0;
    size_t rolling_mp4_peak_queued_bytes_ = 0;
    FFmpegWriterLatencyStats writer_latency_;
    std::string error_message_;
    FrameDescriptor first_desc_;
    bool have_first_desc_ = false;
};

struct EncodeWorkItem {
    uint64_t source_frame_index = 0;
    FrameDescriptor desc;
    size_t slot_index = 0;
    std::chrono::steady_clock::time_point enqueued_at;
};

// PREPARED is sent only after every shard worker finished its preparation
// warm-up (readiness means completed work, 2026-09-21).
struct PreparedReply {
    std::string line;
    std::atomic<int> remaining{0};
};

struct DirectSourceWorkItem {
    uint64_t source_frame_index = 0;
    FrameDescriptor desc;
    void* source_ptr = nullptr;
    std::chrono::steady_clock::time_point enqueued_at;
    // Early peer staging: index into the staging set when the intake thread
    // already queued the peer copy into a recorder-owned buffer (the pool
    // entry was released at enqueue), else SIZE_MAX.
    size_t early_staging_index = SIZE_MAX;
    // Create the encoder for desc's geometry and do nothing else (client
    // hello carried the frame size); see prewarm_encoder().
    bool prewarm_only = false;
    // Preparation warm-up: one real peer pull of source_ptr into a staging
    // buffer after the encoder exists, then (last worker) send prepared_line.
    bool prewarm_peer_stage = false;
    std::shared_ptr<struct PreparedReply> prepared_reply;
    bool ack_ready = false;
    bool source_released = false;
    bool source_release_safe = true;
    bool source_copy_pending = false;
    bool owner_staged = false;  // frame arrived in an exported slot; no pull, no RELEASE, STAGEFREE on retire
};

class ExternalEncodeWorker {
public:
    explicit ExternalEncodeWorker(Options options, MergedGopOutput* merged_output = nullptr)
        : options_(std::move(options)),
          merged_output_(merged_output) {}

    ~ExternalEncodeWorker()
    {
        stop();
        (void)cudaSetDevice(options_.gpu_id);
#ifdef ORANGE_NVENC_NATIVE_ARRAY_INPUT
        // A failed asynchronous copy or kernel may still target a native array
        // after the worker exits. Quiesce it before unregistering or destroying storage.
        if (native_copy_stream_) { cuStreamSynchronize(native_copy_stream_); }
#endif
        if (stage_stream_) {
            if (stage_stream_device_ >= 0) {
                (void)cudaSetDevice(stage_stream_device_);
            }
            (void)cudaStreamSynchronize(stage_stream_);
            (void)cudaSetDevice(options_.gpu_id);
        }
        release_slots();
        // NvEncoder owns every external registration. Destroy it before the
        // registered arrays and staging allocations that back those handles.
        encoder_.reset();
        if (stream_) {
            cudaStreamDestroy(stream_);
            stream_ = nullptr;
        }
#ifdef ORANGE_NVENC_NATIVE_ARRAY_INPUT
        if (native_copy_event_) { cuEventDestroy(native_copy_event_); }
        if (native_copy_stream_) { cuStreamDestroy(native_copy_stream_); }
        native_copy_event_ = nullptr;
        native_copy_stream_ = nullptr;
        for (const auto& surface : native_surfaces_) {
            if (surface.y_surface) { cuSurfObjectDestroy(surface.y_surface); }
            if (surface.parent) { cuArrayDestroy(surface.parent); }
        }
        native_surfaces_.clear();
        if (native_kernel_module_) { cuModuleUnload(native_kernel_module_); }
        native_kernel_function_ = nullptr;
        native_kernel_module_ = nullptr;
#endif
        for (void* ptr : staging_buffers_) {
            cudaFree(ptr);
        }
        staging_buffers_.clear();
        if (stage_stream_device_ >= 0) {
            (void)cudaSetDevice(stage_stream_device_);
        }
        for (cudaEvent_t event : staging_events_) {
            if (event) {
                cudaEventDestroy(event);
            }
        }
        staging_events_.clear();
        for (cudaEvent_t event : staging_start_events_) {
            if (event) {
                cudaEventDestroy(event);
            }
        }
        staging_start_events_.clear();
        if (stage_stream_) {
            cudaStreamDestroy(stage_stream_);
            stage_stream_ = nullptr;
        }
        stage_stream_device_ = -1;
    }

    void start()
    {
        if (running_) {
            return;
        }
        running_ = true;
        worker_ = std::thread(&ExternalEncodeWorker::run, this);
    }

    // Encoder warm-up at client hello: queue a work item that only runs
    // initialize_encoder() on the worker thread, so the NVENC session, the
    // registered slots and the streams exist before the first FRAME. Without
    // it the first frame waited about 0.4 s for the encoder and 30 to 50
    // frames backed up behind it on every start (2026-09-04).
    void prewarm_encoder(const FrameDescriptor& desc)
    {
        if (!(options_.direct_input_source && options_.deferred_source_release)) {
            return;  // only the direct-source loop consumes these items
        }
        std::lock_guard<std::mutex> lock(mutex_);
        DirectSourceWorkItem item;
        item.desc = desc;
        item.enqueued_at = std::chrono::steady_clock::now();
        item.prewarm_only = true;
        direct_source_queue_.push_front(item);
        cv_.notify_all();
    }

    void set_protocol_writer(int fd, std::mutex* mutex)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        protocol_fd_ = fd;
        protocol_write_mutex_ = mutex;
    }

    // Queue the preparation warm-up behind the hello-time encoder prewarm
    // (push_back vs the prewarm's push_front) so early_stage_enabled_ is
    // known when it runs. Returns false when this worker takes no part.
    bool queue_prewarm_peer_stage(const FrameDescriptor& desc, void* imported_ptr,
                                  const std::shared_ptr<PreparedReply>& reply)
    {
        if (!(options_.direct_input_source && options_.deferred_source_release) || !imported_ptr) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        DirectSourceWorkItem item;
        item.desc = desc;
        item.source_ptr = imported_ptr;
        item.enqueued_at = std::chrono::steady_clock::now();
        item.prewarm_peer_stage = true;
        item.prepared_reply = reply;
        direct_source_queue_.push_back(item);
        cv_.notify_all();
        return true;
    }

    // One real peer pull (the early-peer-stage path) into a staging buffer,
    // then release it: pays the lazy peer mapping, the first staging
    // allocation and the copy engine's first touch before the first frame.
    // prewarm_detach_slots() cannot do this in direct-input mode.
    void prewarm_early_peer_stage(const FrameDescriptor& desc, const void* imported_ptr)
    {
        if (!early_stage_enabled_ || early_peer_prewarmed_ || !imported_ptr || desc.bytes == 0) {
            return;
        }
        const auto started = std::chrono::steady_clock::now();
        int intake_device = -1;
        check_cuda(cudaGetDevice(&intake_device), "cudaGetDevice(external prewarm peer stage)");
        struct RestoreDevice {
            int device;
            ~RestoreDevice() { if (device >= 0) { cudaSetDevice(device); } }
        } restore_device{intake_device};
        check_cuda(cudaSetDevice(options_.gpu_id), "cudaSetDevice(external prewarm peer stage)");
        ensure_peer_access(desc.source_gpu_id);
        const size_t index = acquire_staging_buffer_locked(desc, /*allow_unregistered=*/true);
        if (index == SIZE_MAX) {
            std::cout << "external_recorder_ipc_probe prewarm peer stage: no staging buffer available" << std::endl;
            return;
        }
        const bool push = options_.early_stage_push && desc.source_gpu_id >= 0;
        const int copy_device = push ? desc.source_gpu_id : options_.gpu_id;
        check_cuda(cudaSetDevice(copy_device), "cudaSetDevice(external prewarm peer stage copy device)");
        if (push) {
            ensure_push_peer_access(desc.source_gpu_id);
        }
        ensure_stage_stream();
        ensure_staging_events(index);
        if (push) {
            check_cuda(
                cudaMemcpyPeerAsync(
                    staging_buffers_[index], options_.gpu_id, imported_ptr, desc.source_gpu_id,
                    static_cast<size_t>(desc.bytes), stage_stream_),
                "cudaMemcpyPeerAsync(external prewarm peer stage push)");
        } else {
            check_cuda(
                cudaMemcpyAsync(
                    staging_buffers_[index], imported_ptr, static_cast<size_t>(desc.bytes),
                    cudaMemcpyDeviceToDevice, stage_stream_),
                "cudaMemcpyAsync(external prewarm peer stage)");
        }
        check_cuda(cudaEventRecord(staging_events_[index], stage_stream_), "cudaEventRecord(external prewarm peer stage)");
        check_cuda(cudaEventSynchronize(staging_events_[index]), "cudaEventSynchronize(external prewarm peer stage)");
        release_staging_buffer(index);
        early_peer_prewarmed_ = true;
        std::cout << "external_recorder_ipc_probe prewarmed early peer stage"
                  << " gpu_id=" << options_.gpu_id << " source_gpu=" << desc.source_gpu_id
                  << " bytes=" << desc.bytes << " push=" << (push ? "true" : "false")
                  << " ms=" << ns_to_ms(elapsed_ns(started)) << std::endl;
    }

    // One real picture through NVENC on this shard during preparation, then
    // EOS; the output is discarded (it never reaches the writer, the frame
    // index or the identity proof). This pays the engine's first-picture
    // work (hardware context, reference and bitstream buffers, the staging
    // slot's registration and first map) before any camera frame: on every
    // run since 10-06 the peer shard's first real picture cost 2.7-6.4 ms at
    // recording frame 26 against 0.1 ms afterwards, coincident with the
    // camera frame 28 loss on 2010093 (2026-10-08). Native-input shards skip
    // it (their first picture already costs 0.1 ms). The next real picture
    // is forced IDR with SPS/PPS so the GOP phase restarts there.
    void prewarm_first_picture(const FrameDescriptor& desc_in)
    {
        if (!options_.prewarm_first_picture || first_picture_prewarmed_ || native_local_enabled_ ||
            !encoder_ || desc_in.width == 0 || desc_in.height == 0) {
            return;
        }
        FrameDescriptor desc = desc_in;
        if (desc.bytes == 0) {
            desc.bytes = static_cast<uint64_t>(desc.width) * static_cast<uint64_t>(desc.height) * 3ull / 2ull;  // NV12
        }
        if (desc.pool_bytes == 0) {
            desc.pool_bytes = desc.bytes;
        }
        if (options_.split_submit || harvest_thread_.joinable()) {
            std::cout << "external_recorder_ipc_probe prewarm first picture skipped: split harvest active" << std::endl;
            return;
        }
        const auto started = std::chrono::steady_clock::now();
        int intake_device = -1;
        check_cuda(cudaGetDevice(&intake_device), "cudaGetDevice(external prewarm first picture)");
        struct RestoreDevice {
            int device;
            ~RestoreDevice() { if (device >= 0) { cudaSetDevice(device); } }
        } restore_device{intake_device};
        check_cuda(cudaSetDevice(options_.gpu_id), "cudaSetDevice(external prewarm first picture)");
        // Two input paths exist: shards with external slots (registered
        // staging buffers: the pushed and pulled full-frame shards) and shards
        // that copy into the encoder's own input frames (the crop recorders,
        // no slots exported). Warm whichever this shard uses.
        const bool via_slots = external_slots_enabled_;
        size_t index = SIZE_MAX;
        void* scratch = nullptr;
        auto cleanup = [&]() {
            if (index != SIZE_MAX) { release_staging_buffer(index); index = SIZE_MAX; }
            if (scratch) { (void)cudaFree(scratch); scratch = nullptr; }
        };
        if (via_slots) {
            index = acquire_staging_buffer_locked(desc, /*allow_unregistered=*/true);
            if (index == SIZE_MAX) {
                std::cout << "external_recorder_ipc_probe prewarm first picture: no staging buffer available" << std::endl;
                return;
            }
        }
        try {
            while (!encoder_->WaitForNextInputFrameAvailable(100)) {
                if (stopping_requested() || failed()) {
                    cleanup();
                    return;
                }
            }
            if (via_slots) {
                ensure_staging_registered(index, desc);
                encoder_->SetNextInputRegisteredResource(staging_registered_[index]);
            } else {
                check_cuda(cudaMalloc(&scratch, static_cast<size_t>(desc.bytes)), "cudaMalloc(external prewarm first picture scratch)");
                check_cuda(cudaMemset(scratch, 0, static_cast<size_t>(desc.bytes)), "cudaMemset(external prewarm first picture scratch)");
                FrameDescriptor local = desc;
                local.source_gpu_id = options_.gpu_id;  // the scratch lives on this shard's die
                const NvEncInputFrame* input_frame = encoder_->GetNextInputFrame();
                if (!input_frame || !input_frame->inputPtr) {
                    throw std::runtime_error("NvEncoder returned no input frame for the warm-up");
                }
                prepare_input_frame_from_source(local, scratch, *input_frame);
                check_cuda(cudaStreamSynchronize(stream_), "cudaStreamSynchronize(external prewarm first picture input)");
            }
            NV_ENC_PIC_PARAMS pic_params = {NV_ENC_PIC_PARAMS_VER};
            pic_params.frameIdx = 0;
            pic_params.inputTimeStamp = 0;
            pic_params.inputDuration = 1;
            std::vector<std::vector<uint8_t>> packets;
            std::vector<uint64_t> output_timestamps;
            NvEncoderEncodeFrameTiming timing;
            uint64_t fetch_ns = 0;
            const auto encode_start = std::chrono::steady_clock::now();
            encoder_->EncodeFrame(packets, &pic_params, nullptr, &output_timestamps, &fetch_ns, &timing);
            const double encode_ms = ns_to_ms(elapsed_ns(encode_start));
            const auto drain_start = std::chrono::steady_clock::now();
            encoder_->EndEncode(packets, nullptr, &output_timestamps, &fetch_ns, &timing);
            const double drain_ms = ns_to_ms(elapsed_ns(drain_start));
            size_t discarded_bytes = 0;
            for (const auto& packet : packets) {
                discarded_bytes += packet.size();
            }
            const std::string input_path = via_slots ? ("slot=" + std::to_string(index)) : "encoder_input";
            cleanup();
            first_picture_prewarmed_ = true;
            force_idr_next_.store(true, std::memory_order_release);
            std::cout << "external_recorder_ipc_probe prewarmed first picture gpu_id=" << options_.gpu_id
                      << " " << input_path << " encode_ms=" << encode_ms << " drain_ms=" << drain_ms
                      << " discarded_bytes=" << discarded_bytes
                      << " total_ms=" << ns_to_ms(elapsed_ns(started))
                      << " (next real picture forced IDR)" << std::endl;
        } catch (const std::exception& e) {
            cleanup();
            std::cerr << "external_recorder_ipc_probe prewarm first picture failed: " << e.what()
                      << " (first real picture stays cold)" << std::endl;
        }
    }

    // After the first-picture warm-up the next real picture must open a
    // fresh GOP: force IDR and repeat the parameter sets.
    void apply_forced_idr_after_prewarm(NV_ENC_PIC_PARAMS* pic_params)
    {
        if (pic_params && force_idr_next_.exchange(false, std::memory_order_acq_rel)) {
            pic_params->encodePicFlags |= NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
            std::cout << "external_recorder_ipc_probe forced IDR on the first real picture after the warm-up"
                      << " gpu_id=" << options_.gpu_id << std::endl;
        }
    }

    void finish_prepared_reply(const std::shared_ptr<PreparedReply>& reply)
    {
        if (!reply) {
            return;
        }
        if (reply->remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            int fd = -1;
            std::mutex* write_mutex = nullptr;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                fd = protocol_fd_;
                write_mutex = protocol_write_mutex_;
            }
            if (fd >= 0 && write_mutex) {
                const bool sent = write_protocol_line(fd, write_mutex, reply->line);
                std::cout << "external_recorder_ipc_probe PREPARED " << (sent ? "sent" : "SEND FAILED")
                          << " after peer-stage warm-up: " << reply->line << std::flush;
            } else {
                std::cerr << "external_recorder_ipc_probe: no protocol writer for PREPARED" << std::endl;
            }
        }
    }

    bool uses_deferred_source_release() const
    {
        return options_.direct_input_source && options_.deferred_source_release;
    }

    void notify_deferred_ack_sent(uint64_t recording_frame_id)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto item = std::find_if(direct_source_queue_.begin(), direct_source_queue_.end(),
                [&](const DirectSourceWorkItem& queued) {
                    return !queued.prewarm_only && queued.desc.recording_frame_id == recording_frame_id;
                });
            if (item == direct_source_queue_.end()) {
                throw std::runtime_error("Deferred ACK has no pending recorder work item");
            }
            item->ack_ready = true;
        }
        cv_.notify_one();
    }

    void stop()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
        // Intake writes ACK before it marks the queued item ready. If the
        // worker fails in that interval, its failure drain can miss the newly
        // ACKed item. Main calls stop after intake has ended, so drain once
        // more after joining the worker to close that race.
        if (uses_deferred_source_release()) {
            (void)cudaSetDevice(options_.gpu_id);
            release_acknowledged_queued_sources();
        }
        running_ = false;
    }

    bool should_encode(std::chrono::steady_clock::time_point now)
    {
        if (!options_.encode) {
            return false;
        }
        if (options_.encode_max_fps == 0) {
            return true;
        }
        const auto period =
            std::chrono::nanoseconds(1000000000LL / static_cast<int64_t>(options_.encode_max_fps));
        if (!have_next_encode_time_) {
            next_encode_time_ = now;
            have_next_encode_time_ = true;
        }
        if (now < next_encode_time_) {
            return false;
        }
        do {
            next_encode_time_ += period;
        } while (next_encode_time_ < now - period);
        return true;
    }

    bool detach_and_enqueue(const FrameDescriptor& desc,
                            void* imported_ptr,
                            uint64_t source_frame_index,
                            Sample* sample)
    {
        if (options_.direct_input_source) {
            if (options_.deferred_source_release) {
                return enqueue_direct_source(desc, imported_ptr, source_frame_index, sample);
            }
            return submit_direct_input(desc, imported_ptr, source_frame_index, sample);
        }

        check_cuda(cudaSetDevice(options_.gpu_id), "cudaSetDevice(external detach shard)");
        ensure_copy_stream();
        const size_t slot_index = acquire_free_slot(desc.bytes);
        if (slot_index == kInvalidSlot) {
            if (sample) {
                sample->encode_dropped = true;
                sample->detach_copied = false;
                sample->encode_queue_depth = queue_depth();
            }
            frames_dropped_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        DeviceSlot& slot = slots_[slot_index];
        check_cuda(
            cudaMemcpyAsync(
                slot.ptr,
                imported_ptr,
                desc.bytes,
                cudaMemcpyDeviceToDevice,
                copy_stream_),
            "cudaMemcpyAsync(external encode detach slot)");
        check_cuda(
            cudaEventRecord(slot.detach_ready_event, copy_stream_),
            "cudaEventRecord(external detach slot ready)");
        slot.detach_ready_recorded = true;
        check_cuda(
            cudaEventSynchronize(slot.detach_ready_event),
            "cudaEventSynchronize(external detach slot ready)");

        {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.push_back(
                EncodeWorkItem{
                    source_frame_index,
                    desc,
                    slot_index,
                    std::chrono::steady_clock::now()});
            if (sample) {
                sample->encode_enqueued = true;
                sample->encode_queue_depth = queue_.size();
            }
        }
        cv_.notify_one();
        return true;
    }

    uint64_t frames_encoded() const { return frames_encoded_.load(std::memory_order_relaxed); }
    uint64_t frames_dropped() const { return frames_dropped_.load(std::memory_order_relaxed); }
    bool failed() const { return failed_.load(std::memory_order_acquire); }
    int gpu_id() const { return options_.gpu_id; }
    int shard_id() const { return options_.shard_id; }

    EncodeSummary summary() const
    {
        EncodeSummary out;
        out.native_local_requested = options_.native_local_input;
        out.native_local_resolved = native_local_enabled_;
        out.native_frames = native_frames_;
        if (native_local_enabled_) {
            out.native_update = options_.native_local_kernel_ptx.empty()
                ? "copy"
                : "kernel";
            out.native_source_release_boundary =
                options_.native_local_kernel_ptx.empty()
                    ? "copy_complete"
                    : "kernel_complete";
        }
        out.assigned_gpu_id = options_.gpu_id;
        out.assigned_shard_id = options_.shard_id;
        out.routing_policy = options_.routing_policy;
        if (has_first_desc_) {
            out.camera_serial = first_desc_.camera_serial;
            out.stream_id = first_desc_.stream_id;
            out.source_gpu_id = first_desc_.source_gpu_id;
            out.width = first_desc_.width;
            out.height = first_desc_.height;
            out.pixel_format = first_desc_.pixel_format;
        }
        out.frames_encoded = frames_encoded();
        out.frames_dropped = frames_dropped();
        out.source_releases_sent =
            source_releases_sent_.load(std::memory_order_relaxed);
        out.source_release_failures =
            source_release_failures_.load(std::memory_order_relaxed);
        out.returned_packets = returned_packets_;
        out.returned_bytes = returned_bytes_;
        out.raw_packets = raw_packets_;
        out.raw_bytes = raw_bytes_;
        out.mp4_packet_writes = mp4_packet_writes_;
        out.flush_packets = flush_packets_;
        out.flush_bytes = flush_bytes_;
        out.failed = failed();
        out.mp4_queue_overflowed = mp4_queue_overflowed_;
        out.mp4_queue_overflow_events = mp4_queue_overflow_events_;
        out.mp4_peak_queued_packets = mp4_peak_queued_packets_;
        out.mp4_peak_queued_bytes = mp4_peak_queued_bytes_;
        out.latency_samples_observed = enqueue_age_samples_.observed_count();
        out.latency_samples_retained = enqueue_age_samples_.retained_count();
        out.latency_sample_capacity = enqueue_age_samples_.capacity();
        out.enqueue_age_p95_ms = enqueue_age_samples_.percentile(95.0);
        out.prepare_p95_ms = prepare_samples_.percentile(95.0);
        out.slot_reuse_wait_p95_ms = slot_reuse_wait_samples_.percentile(95.0);
        out.encode_total_p95_ms = encode_total_samples_.percentile(95.0);
        out.encode_picture_p95_ms = encode_picture_samples_.percentile(95.0);
        out.lock_bitstream_p95_ms = lock_bitstream_samples_.percentile(95.0);
        out.bitstream_fetch_p95_ms = bitstream_fetch_samples_.percentile(95.0);
        out.mp4_push_mean_ms = writer_latency_.push_packet_total.mean_ms();
        out.mp4_push_max_ms = writer_latency_.push_packet_total.max_ms();
        out.mp4_write_mean_ms = writer_latency_.packet_write.mean_ms();
        out.mp4_write_max_ms = writer_latency_.packet_write.max_ms();
        out.prewarm_slots = prewarmed_slots_;
        out.prewarm_ms = prewarm_ms_;
        out.prewarm_peer_copy = prewarm_peer_copy_;
        out.encode_csv_path = options_.encode_csv_path;
        out.bitstream_out_path = options_.bitstream_out_path;
        out.mp4_path = options_.mp4_out_path;
        out.mp4_keyframe_path = resolved_mp4_keyframe_path_;
        out.frame_metadata = frame_metadata_.summary();
        out.mp4_retained = file_exists(options_.mp4_out_path);
        out.importance_map = importance_map_;
        return out;
    }

    void prewarm_detach_slots(uint64_t bytes, const void* peer_source_ptr)
    {
        if (options_.direct_input_source) {
            return;
        }
        if (options_.encode_prewarm_slots == 0) {
            return;
        }
        if (prewarmed_) {
            prewarm_peer_source(peer_source_ptr);
            return;
        }
        const auto started = std::chrono::steady_clock::now();
        check_cuda(cudaSetDevice(options_.gpu_id), "cudaSetDevice(external prewarm shard)");
        const uint32_t requested_slots =
            std::min(options_.encode_prewarm_slots, options_.encode_queue_depth);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ensure_slot_pool_locked();
            for (uint32_t i = 0; i < requested_slots; ++i) {
                const size_t free_index = free_slots_.size() - 1 - i;
                const size_t slot_index = free_slots_[free_index];
                ensure_slot_allocated_locked(slot_index, bytes);
                if (i == 0) {
                    peer_warm_slot_index_ = slot_index;
                }
            }
        }
        prewarmed_slots_ = requested_slots;
        prewarm_ms_ = ns_to_ms(elapsed_ns(started));
        prewarmed_ = true;
        prewarm_peer_source(peer_source_ptr);
        std::cout << "external_recorder_ipc_probe prewarmed"
                  << " gpu_id=" << options_.gpu_id
                  << " shard_id=" << options_.shard_id
                  << " slots=" << prewarmed_slots_
                  << " bytes=" << bytes
                  << " peer_copy=" << (prewarm_peer_copy_ ? "true" : "false")
                  << " prewarm_ms=" << prewarm_ms_
                  << std::endl;
    }

private:
    static constexpr size_t kInvalidSlot = std::numeric_limits<size_t>::max();

    void apply_importance_map(NV_ENC_PIC_PARAMS* pic_params)
    {
        if (!pic_params || !importance_map_.enabled()) {
            return;
        }
        pic_params->qpDeltaMap = importance_map_.values.data();
        pic_params->qpDeltaMapSize =
            static_cast<uint32_t>(importance_map_.size_bytes());
    }

    void ensure_copy_stream()
    {
        if (copy_stream_) {
            return;
        }
        check_cuda(
            cudaStreamCreateWithFlags(&copy_stream_, cudaStreamNonBlocking),
            "cudaStreamCreateWithFlags(external detach copy)");
    }

    void prewarm_peer_source(const void* peer_source_ptr)
    {
        if (!options_.encode_prewarm_peer_copy ||
            !peer_source_ptr ||
            prewarm_peer_copy_ ||
            peer_warm_slot_index_ == kInvalidSlot) {
            return;
        }
        void* peer_warm_slot = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            peer_warm_slot = slots_[peer_warm_slot_index_].ptr;
        }
        if (!peer_warm_slot) {
            return;
        }
        check_cuda(cudaSetDevice(options_.gpu_id), "cudaSetDevice(external prewarm peer)");
        check_cuda(
            cudaMemcpy(
                peer_warm_slot,
                peer_source_ptr,
                1,
                cudaMemcpyDeviceToDevice),
            "cudaMemcpy(external prewarm peer)");
        prewarm_peer_copy_ = true;
    }

    void ensure_slot_pool_locked()
    {
        if (!slots_.empty()) {
            return;
        }
        slots_.resize(options_.encode_queue_depth);
        free_slots_.clear();
        free_slots_.reserve(slots_.size());
        for (size_t i = 0; i < slots_.size(); ++i) {
            free_slots_.push_back(i);
        }
    }

    void ensure_slot_allocated_locked(size_t slot_index, uint64_t bytes)
    {
        DeviceSlot& slot = slots_[slot_index];
        if (!slot.detach_ready_event) {
            check_cuda(
                cudaEventCreateWithFlags(&slot.detach_ready_event, cudaEventDisableTiming),
                "cudaEventCreateWithFlags(external detach ready)");
        }
        if (!slot.slot_reusable_event) {
            check_cuda(
                cudaEventCreateWithFlags(&slot.slot_reusable_event, cudaEventDisableTiming),
                "cudaEventCreateWithFlags(external slot reusable)");
        }
        if (!slot.allocated || slot.bytes < bytes) {
            if (slot.ptr) {
                cudaFree(slot.ptr);
                slot.ptr = nullptr;
            }
            check_cuda(cudaMalloc(&slot.ptr, bytes), "cudaMalloc(external encode slot)");
            slot.bytes = bytes;
            slot.allocated = true;
        }
    }

    size_t acquire_free_slot(uint64_t bytes)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ensure_slot_pool_locked();
        if (free_slots_.empty()) {
            return kInvalidSlot;
        }
        const size_t slot_index = free_slots_.back();
        free_slots_.pop_back();
        ensure_slot_allocated_locked(slot_index, bytes);
        return slot_index;
    }

    void release_slot(size_t slot_index)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        DeviceSlot& slot = slots_[slot_index];
        slot.detach_ready_recorded = false;
        slot.slot_reusable_recorded = false;
        free_slots_.push_back(slot_index);
    }

    uint64_t queue_depth() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (options_.direct_input_source && options_.deferred_source_release) {
            return direct_source_queue_.size();
        }
        return queue_.size();
    }

    bool stopping_requested() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return stopping_;
    }

    void release_slots()
    {
        if (!slots_.empty() || copy_stream_ || direct_input_ready_event_) {
            cudaSetDevice(options_.gpu_id);
        }
        if (copy_stream_) {
            cudaStreamDestroy(copy_stream_);
            copy_stream_ = nullptr;
        }
        if (direct_input_ready_event_) {
            cudaEventDestroy(direct_input_ready_event_);
            direct_input_ready_event_ = nullptr;
        }
        for (auto& slot : slots_) {
            if (slot.ptr) {
                cudaFree(slot.ptr);
                slot.ptr = nullptr;
            }
            if (slot.detach_ready_event) {
                cudaEventDestroy(slot.detach_ready_event);
                slot.detach_ready_event = nullptr;
            }
            if (slot.slot_reusable_event) {
                cudaEventDestroy(slot.slot_reusable_event);
                slot.slot_reusable_event = nullptr;
            }
            slot.bytes = 0;
            slot.allocated = false;
            slot.detach_ready_recorded = false;
            slot.slot_reusable_recorded = false;
        }
    }

#ifdef ORANGE_NVENC_NATIVE_ARRAY_INPUT
    void initialize_native_surfaces(const FrameDescriptor& desc)
    {
        check_cu(cuStreamCreate(&native_copy_stream_, CU_STREAM_NON_BLOCKING), "cuStreamCreate(native recorder update)");
        check_cu(cuEventCreate(&native_copy_event_, CU_EVENT_DISABLE_TIMING), "cuEventCreate(native recorder update)");
        if (!options_.native_local_kernel_ptx.empty()) {
            check_cu(
                cuModuleLoad(
                    &native_kernel_module_,
                    options_.native_local_kernel_ptx.c_str()),
                "cuModuleLoad(native recorder kernel PTX)");
            check_cu(
                cuModuleGetFunction(
                    &native_kernel_function_,
                    native_kernel_module_,
                    "orange_native_nv12_write_luma"),
                "cuModuleGetFunction(orange_native_nv12_write_luma)");
        }
        // Storage width: the pitch the driver gives a linear NV12 frame of
        // this size. An array declared at the visible width encodes sheared
        // (4512 wide: PSNR 7.8 dB); declared at that pitch it is exact (4512 ->
        // 4608, docs/nvenc_input_layout_journal.md).
        {
            CUdeviceptr pitch_probe = 0;
            size_t pitch = 0;
            check_cu(
                cuMemAllocPitch(
                    &pitch_probe,
                    &pitch,
                    static_cast<size_t>(desc.width),
                    static_cast<size_t>(desc.height) * 3 / 2,
                    16),
                "cuMemAllocPitch(native recorder storage width)");
            check_cu(cuMemFree(pitch_probe), "cuMemFree(native recorder storage width)");
            native_storage_width_ = pitch;
        }
        const size_t storage_width = native_storage_width_;
        native_surfaces_.reserve(encoder_->GetEncoderBufferCount());
        std::vector<uint8_t> y_padding(storage_width * static_cast<size_t>(desc.height), 0);
        std::vector<uint8_t> neutral_uv(storage_width * static_cast<size_t>(desc.height / 2), 128);
        for (int i = 0; i < encoder_->GetEncoderBufferCount(); ++i) {
            native_surfaces_.emplace_back();
            auto& surface = native_surfaces_.back();
            CUDA_ARRAY3D_DESCRIPTOR allocation{};
            allocation.Width = storage_width;
            allocation.Height = desc.height;
            allocation.Format = CU_AD_FORMAT_NV12;
            allocation.NumChannels = 3;
            allocation.Flags = CUDA_ARRAY3D_VIDEO_ENCODE_DECODE | CUDA_ARRAY3D_SURFACE_LDST;
            check_cu(cuArray3DCreate(&surface.parent, &allocation), "cuArray3DCreate(native recorder)");
            check_cu(cuArrayGetPlane(&surface.y, surface.parent, 0), "cuArrayGetPlane(native recorder Y)");
            check_cu(cuArrayGetPlane(&surface.uv, surface.parent, 1), "cuArrayGetPlane(native recorder UV)");
            if (native_kernel_function_) {
                CUDA_RESOURCE_DESC resource{};
                resource.resType = CU_RESOURCE_TYPE_ARRAY;
                resource.res.array.hArray = surface.y;
                check_cu(
                    cuSurfObjectCreate(&surface.y_surface, &resource),
                    "cuSurfObjectCreate(native recorder Y)");
            }
            CUDA_MEMCPY2D fill{};
            fill.srcMemoryType = CU_MEMORYTYPE_HOST;
            fill.srcHost = y_padding.data();
            fill.srcPitch = storage_width;
            fill.dstMemoryType = CU_MEMORYTYPE_ARRAY;
            fill.dstArray = surface.y;
            fill.WidthInBytes = storage_width;
            fill.Height = desc.height;
            check_cu(cuMemcpy2D(&fill), "cuMemcpy2D(native recorder Y initialize)");
            fill.srcHost = neutral_uv.data();
            fill.dstArray = surface.uv;
            fill.Height = desc.height / 2;
            check_cu(cuMemcpy2D(&fill), "cuMemcpy2D(native recorder UV initialize)");
            surface.registered = encoder_->RegisterExternalResource(
                reinterpret_cast<void*>(surface.parent), NV_ENC_INPUT_RESOURCE_TYPE_CUDAARRAY,
                static_cast<int>(storage_width));
        }
        std::cout << "external_recorder_ipc_probe input_backend=native_nv12_array"
                  << " gpu=" << options_.gpu_id << " visible=" << desc.width << "x" << desc.height
                  << " storage_width=" << storage_width << " register_pitch=" << storage_width
                  << " input_pitch=" << storage_width << " native_update="
                  << (native_kernel_function_ ? "kernel" : "copy")
                  << " source_release_boundary="
                  << (native_kernel_function_ ? "kernel_complete" : "copy_complete")
                  << " cuda_header=" << CUDA_VERSION << " nvenc_header=" << NVENCAPI_MAJOR_VERSION
                  << "." << NVENCAPI_MINOR_VERSION << std::endl;
    }
#endif

    void initialize_encoder(const FrameDescriptor& desc, const bool record_first_desc = true)
    {
        if (record_first_desc && !has_first_desc_) {
            first_desc_ = desc;
            has_first_desc_ = true;
        }
        if (encoder_) {
            return;
        }
        if (desc.width <= 0 || desc.height <= 0 ||
            (desc.width % 2) != 0 || (desc.height % 2) != 0) {
            throw std::runtime_error("External NVENC requires positive even frame dimensions");
        }

        check_cu(cuInit(0), "cuInit");
        check_cuda(cudaSetDevice(options_.gpu_id), "cudaSetDevice(encode worker)");
        check_cuda(cudaFree(nullptr), "cudaFree(0)");
        check_cu(cuCtxGetCurrent(&cu_context_), "cuCtxGetCurrent");
        if (!cu_context_) {
            throw std::runtime_error("No current CUDA context in external encode worker");
        }
        check_cuda(
            cudaStreamCreateWithFlags(&stream_, cudaStreamNonBlocking),
            "cudaStreamCreateWithFlags(external encode)");

        encoder_ = std::make_unique<NvEncoderCuda>(
            cu_context_,
            static_cast<uint32_t>(desc.width),
            static_cast<uint32_t>(desc.height),
            NV_ENC_BUFFER_FORMAT_NV12,
            options_.extra_output_delay);

        NV_ENC_INITIALIZE_PARAMS initialize_params = {NV_ENC_INITIALIZE_PARAMS_VER};
        NV_ENC_CONFIG encode_config = {NV_ENC_CONFIG_VER};
        configure_encoder_params(
            options_,
            static_cast<uint32_t>(desc.width),
            static_cast<uint32_t>(desc.height),
            &initialize_params,
            &encode_config,
            encoder_.get());
        const uint32_t qp_block_size = options_.codec == "hevc" ? 32U : 16U;
        std::string importance_map_error;
        if (!orange::encoding::build_circle_qp_delta_map(
                options_.importance_map,
                static_cast<uint32_t>(desc.width),
                static_cast<uint32_t>(desc.height),
                qp_block_size,
                &importance_map_,
                &importance_map_error)) {
            throw std::runtime_error(
                "Failed to build encoder importance map: " + importance_map_error);
        }
        // Registered-source mode applies per shard: only the shard on the
        // source GPU can encode from the pool buffer. Other shards keep
        // owned NVENC input buffers and the copy path.
        // Registered-source mode needs a source the encoder can register:
        // the analytics process's NV12-shaped pool on this same GPU. A crop
        // stream (its own buffers, not pool-shaped) or a source on another
        // GPU keeps owned input buffers and the copy path. Without the
        // nv12_pool condition a crop recorder on the detect die prepared
        // external slots and then had no input frame for the copy fallback
        // (2026-09-04).
        // Native arrays are filled from the analytics process's NV12-shaped
        // pool on this GPU; offline input (no pool) keeps owned buffers.
        native_local_enabled_ =
            options_.native_local_input && desc.source_gpu_id == options_.gpu_id && desc.nv12_pool;
        registered_mode_enabled_ =
            options_.registered_source &&
            desc.source_gpu_id == options_.gpu_id &&
            desc.nv12_pool;
        // Early peer staging: an other-GPU shard also runs on external input
        // slots, fed from recorder-owned NV12 staging buffers that the intake
        // thread fills at descriptor arrival. Every frame of such a shard is
        // staged (external mode has no owned input frames to copy into).
        early_stage_enabled_ =
            options_.early_peer_stage &&
            options_.registered_source &&
            desc.nv12_pool &&
            desc.source_gpu_id != options_.gpu_id;
        external_slots_enabled_ = registered_mode_enabled_ || early_stage_enabled_ || native_local_enabled_;
        if (external_slots_enabled_) {
            encoder_->SetExternalInputBufferMode(true);
        }
        encoder_->CreateEncoder(&initialize_params);
        if (external_slots_enabled_) {
            encoder_->PrepareExternalRegisteredSlots();
#ifdef ORANGE_NVENC_NATIVE_ARRAY_INPUT
            if (native_local_enabled_) { initialize_native_surfaces(desc); }
#endif
            std::cout << "external_recorder_ipc_probe "
                      << (native_local_enabled_ ? "native-local"
                          : registered_mode_enabled_ ? "registered-source"
                          : (options_.early_stage_push ? "early-peer-stage(push)" : "early-peer-stage(pull)"))
                      << " mode: gpu=" << options_.gpu_id
                      << " source_gpu=" << desc.source_gpu_id
                      << " encoder_buffers=" << encoder_->GetEncoderBufferCount() << std::endl;
        }
        if (early_stage_enabled_) {
            // Buffers the intake thread allocated before the encoder existed
            // (first frames arrive while the prewarm item is still running).
            register_pending_staging_buffers();
        }
        if (desc.source_gpu_id >= 0 && desc.source_gpu_id != options_.gpu_id) {
            ensure_peer_access(desc.source_gpu_id);
        }
        encoder_->SetIOCudaStreams(
            reinterpret_cast<NV_ENC_CUSTREAM_PTR>(&stream_),
            reinterpret_cast<NV_ENC_CUSTREAM_PTR>(&stream_));
        if (importance_map_.enabled()) {
            std::cout << "external_recorder_ipc_probe QP map enabled"
                      << " mode=" << importance_map_.mode
                      << " grid=" << importance_map_.grid_width
                      << "x" << importance_map_.grid_height
                      << " bytes=" << importance_map_.size_bytes()
                      << " checksum=" << importance_map_.checksum
                      << " gpu_id=" << options_.gpu_id
                      << " shard_id=" << options_.shard_id
                      << std::endl;
        }

        if (!options_.bitstream_out_path.empty()) {
            ensure_parent_directory(options_.bitstream_out_path);
            {
                orange::ScopedFsuid fsuid_guard;
                (void)fsuid_guard;
                bitstream_out_.open(
                    options_.bitstream_out_path,
                    std::ios::binary | std::ios::trunc);
            }
            if (!bitstream_out_) {
                throw std::runtime_error("Failed to open bitstream output: " +
                                         options_.bitstream_out_path);
            }
        }
        if (!options_.mp4_out_path.empty()) {
            ensure_parent_directory(options_.mp4_out_path);
            resolved_mp4_keyframe_path_ = options_.mp4_keyframe_path.empty()
                ? derive_keyframe_path(options_.mp4_out_path)
                : normalize_keyframe_sidecar_path(options_.mp4_keyframe_path);
            ensure_parent_directory(resolved_mp4_keyframe_path_);
            const AVCodecID codec_id =
                options_.codec == "h264" ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC;
            const std::vector<std::pair<std::string, std::string>> metadata_tags =
                build_external_video_metadata_tags(
                    options_,
                    desc,
                    options_.gpu_id,
                    {
                        {"routing_policy", options_.routing_policy}
                    });
            mp4_writer_ = std::make_unique<FFmpegWriter>(
                codec_id,
                desc.width,
                desc.height,
                static_cast<int>(std::max<uint32_t>(1, options_.fps)),
                options_.mp4_out_path.c_str(),
                resolved_mp4_keyframe_path_.c_str(),
                metadata_tags,
                external_writer_queue_config(options_));
            if (!mp4_writer_->is_open()) {
                throw std::runtime_error(
                    "Failed to open MP4 output: " + options_.mp4_out_path);
            }
            mp4_writer_->create_thread();
            if (options_.write_frame_metadata) {
                const std::string metadata_path =
                    options_.metadata_csv_path.empty()
                        ? orange::external_recorder::DeriveFrameMetadataPath(
                              options_.mp4_out_path)
                        : options_.metadata_csv_path;
                ensure_parent_directory(metadata_path);
                std::string metadata_error;
                orange::ScopedFsuid fsuid_guard;
                (void)fsuid_guard;
                if (!frame_metadata_.Open(metadata_path, &metadata_error)) {
                    throw std::runtime_error(metadata_error);
                }
            }
        }
        if (!options_.encode_csv_path.empty()) {
            ensure_parent_directory(options_.encode_csv_path);
            {
                orange::ScopedFsuid fsuid_guard;
                (void)fsuid_guard;
                encode_csv_.open(options_.encode_csv_path, std::ios::out | std::ios::trunc);
            }
            if (!encode_csv_) {
                throw std::runtime_error("Failed to open encode CSV: " +
                                         options_.encode_csv_path);
            }
            write_encode_csv_header(encode_csv_);
        }

        std::cout << "external_recorder_ipc_probe encoder started"
                  << " gpu_id=" << options_.gpu_id
                  << " resolution=" << desc.width << "x" << desc.height
                  << " fps=" << options_.fps
                  << " encode_max_fps=" << options_.encode_max_fps
                  << " codec=" << options_.codec
                  << " preset=" << options_.preset
                  << " tuning=" << options_.tuning
                  << " queue_depth=" << options_.encode_queue_depth
                  << std::endl;
    }

    void prepare_input_frame(const EncodeWorkItem& item,
                             const NvEncInputFrame& frame)
    {
        const auto* source = static_cast<const uint8_t*>(slots_[item.slot_index].ptr);
        prepare_input_frame_from_source(item.desc, source, frame);
    }

    void prepare_input_frame_from_source(const FrameDescriptor& desc,
                                         const void* source_ptr,
                                         const NvEncInputFrame& frame)
    {
        auto* base = static_cast<uint8_t*>(frame.inputPtr);
        const auto* source = static_cast<const uint8_t*>(source_ptr);
        if (!source) {
            throw std::runtime_error("External recorder source pointer is null");
        }
        const int width = desc.width;
        const int height = desc.height;

        check_cuda(
            cudaMemcpy2DAsync(
                base,
                frame.pitch,
                source,
                static_cast<size_t>(width),
                static_cast<size_t>(width),
                static_cast<size_t>(height),
                cudaMemcpyDeviceToDevice,
                stream_),
            "cudaMemcpy2DAsync(external Mono8 Y plane)");

        const uint32_t chroma_width =
            NvEncoder::GetChromaWidthInBytes(frame.bufferFormat, static_cast<uint32_t>(width));
        const uint32_t chroma_height =
            NvEncoder::GetChromaHeight(frame.bufferFormat, static_cast<uint32_t>(height));
        for (uint32_t plane = 0; plane < frame.numChromaPlanes; ++plane) {
            check_cuda(
                cudaMemset2DAsync(
                    base + frame.chromaOffsets[plane],
                    frame.chromaPitch,
                    128,
                    chroma_width,
                    chroma_height,
                    stream_),
                "cudaMemset2DAsync(external NV12 chroma)");
        }
    }

    void wait_for_slot_reusable(size_t slot_index)
    {
        DeviceSlot& slot = slots_[slot_index];
        if (!slot.slot_reusable_recorded || !slot.slot_reusable_event) {
            return;
        }
        check_cuda(
            cudaEventSynchronize(slot.slot_reusable_event),
            "cudaEventSynchronize(external slot reusable)");
    }

    void ensure_direct_input_ready_event()
    {
        if (direct_input_ready_event_) {
            return;
        }
        check_cuda(
            cudaEventCreateWithFlags(&direct_input_ready_event_, cudaEventDisableTiming),
            "cudaEventCreateWithFlags(external direct input ready)");
    }

    // Phase-locked submission: sleep until capture + encode_phase_ms on the
    // system clock (timestamp_sys is CLOCK_REALTIME ns at acquisition), only
    // for the local full-frame shard. Returns the time held in ms.
    double wait_for_encode_phase(const FrameDescriptor& desc)
    {
        if (options_.encode_phase_ms <= 0.0 || options_.stream_kind != "full_frame" ||
            desc.source_gpu_id != options_.gpu_id || desc.timestamp_sys == 0) {
            return 0.0;
        }
        const uint64_t target_ns = desc.timestamp_sys +
            static_cast<uint64_t>(options_.encode_phase_ms * 1e6);
        timespec now{};
        clock_gettime(CLOCK_REALTIME, &now);
        const uint64_t now_ns = static_cast<uint64_t>(now.tv_sec) * 1000000000ull + static_cast<uint64_t>(now.tv_nsec);
        if (now_ns >= target_ns) {
            return 0.0;
        }
        const uint64_t hold_ns = target_ns - now_ns;
        if (hold_ns > 50000000ull) {  // more than 50 ms: clocks disagree; do not hold
            phase_clock_skips_++;
            return 0.0;
        }
        timespec target{};
        target.tv_sec = static_cast<time_t>(target_ns / 1000000000ull);
        target.tv_nsec = static_cast<long>(target_ns % 1000000000ull);
        // Sleep to within ~150 us, then spin for the rest.
        if (hold_ns > 250000ull) {
            timespec coarse = target;
            const uint64_t coarse_ns = target_ns - 150000ull;
            coarse.tv_sec = static_cast<time_t>(coarse_ns / 1000000000ull);
            coarse.tv_nsec = static_cast<long>(coarse_ns % 1000000000ull);
            clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &coarse, nullptr);
        }
        for (;;) {
            clock_gettime(CLOCK_REALTIME, &now);
            const uint64_t t = static_cast<uint64_t>(now.tv_sec) * 1000000000ull + static_cast<uint64_t>(now.tv_nsec);
            if (t >= target_ns) {
                break;
            }
        }
        phase_waits_++;
        return static_cast<double>(hold_ns) / 1e6;
    }

    bool send_source_release(const FrameDescriptor& desc)
    {
        if (!options_.deferred_source_release) {
            return true;
        }
        int fd = -1;
        std::mutex* write_mutex = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            fd = protocol_fd_;
            write_mutex = protocol_write_mutex_;
        }
        if (fd < 0) {
            source_release_failures_.fetch_add(1, std::memory_order_relaxed);
            failed_.store(true, std::memory_order_release);
            return false;
        }
        const std::string line =
            "RELEASE " + std::to_string(desc.recording_frame_id) + " " +
            std::to_string(desc.assigned_gpu_id) + " " +
            std::to_string(desc.assigned_shard_id) + "\n";
        if (!write_protocol_line(fd, write_mutex, line)) {
            source_release_failures_.fetch_add(1, std::memory_order_relaxed);
            failed_.store(true, std::memory_order_release);
            return false;
        }
        source_releases_sent_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    bool release_source_once(DirectSourceWorkItem& item)
    {
        if (item.source_released) {
            return true;
        }
        if (!item.ack_ready || !item.source_release_safe) {
            return false;
        }
        item.source_released = send_source_release(item.desc);
        return item.source_released;
    }

    void quiesce_source_copy_after_failure(DirectSourceWorkItem& item)
    {
#ifdef ORANGE_NVENC_NATIVE_ARRAY_INPUT
        if (item.source_copy_pending && native_local_enabled_) {
            if (native_copy_stream_ &&
                cuStreamSynchronize(native_copy_stream_) == CUDA_SUCCESS) {
                item.source_copy_pending = false;
                item.source_release_safe = true;
            }
            return;
        }
#endif
        if (item.source_copy_pending && item.early_staging_index != SIZE_MAX) {
            if (quiesce_stage_stream()) {
                item.source_copy_pending = false;
                item.source_release_safe = true;
                release_staging_buffer(item.early_staging_index);
                item.early_staging_index = SIZE_MAX;
            }
            return;
        }
        if (item.source_copy_pending && stream_) {
            if (cudaStreamSynchronize(stream_) == cudaSuccess) {
                item.source_copy_pending = false;
                item.source_release_safe = true;
            }
            return;
        }
    }

    bool quiesce_stage_stream()
    {
        if (!stage_stream_) {
            return true;
        }
        if (stage_stream_device_ >= 0 &&
            cudaSetDevice(stage_stream_device_) != cudaSuccess) {
            (void)cudaGetLastError();
            (void)cudaSetDevice(options_.gpu_id);
            return false;
        }
        const cudaError_t status = cudaStreamSynchronize(stage_stream_);
        (void)cudaSetDevice(options_.gpu_id);
        if (status != cudaSuccess) {
            std::cerr << "external_recorder_ipc_probe failed to quiesce early-stage stream: "
                      << cudaGetErrorString(status) << std::endl;
            (void)cudaGetLastError();
            return false;
        }
        return true;
    }

    void release_acknowledged_queued_sources()
    {
        const bool staged_copies_safe = quiesce_stage_stream();
        std::vector<DirectSourceWorkItem> acknowledged;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto item = direct_source_queue_.begin();
            while (item != direct_source_queue_.end()) {
                if (item->prewarm_only || item->prewarm_peer_stage) {
                    item = direct_source_queue_.erase(item);
                    continue;
                }
                if (!item->ack_ready) {
                    ++item;
                    continue;
                }
                acknowledged.push_back(*item);
                item = direct_source_queue_.erase(item);
            }
        }
        for (DirectSourceWorkItem& item : acknowledged) {
            if (item.early_staging_index != SIZE_MAX) {
                if (!staged_copies_safe) {
                    continue;
                }
                release_staging_buffer(item.early_staging_index);
            }
            item.source_release_safe = true;
            (void)release_source_once(item);
            frames_dropped_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    bool enqueue_direct_source(const FrameDescriptor& desc,
                               void* imported_ptr,
                               uint64_t source_frame_index,
                               Sample* sample)
    {
        if (!imported_ptr) {
            frames_dropped_.fetch_add(1, std::memory_order_relaxed);
            if (sample) {
                sample->encode_dropped = true;
                sample->detach_copied = false;
                sample->encode_queue_depth = queue_depth();
            }
            return false;
        }
        if (stopping_requested() || failed()) {
            frames_dropped_.fetch_add(1, std::memory_order_relaxed);
            if (sample) {
                sample->encode_dropped = true;
                sample->detach_copied = false;
                sample->encode_queue_depth = queue_depth();
            }
            return false;
        }
        // Early peer staging: queue the peer copy now, on the intake thread,
        // so it runs while this frame waits for an NVENC input slot. The
        // encoder may not exist yet (prewarm in flight); the staging buffer is
        // registered with NVENC by the worker on first use.
        size_t early_staging_index = SIZE_MAX;
        bool owner_staged = false;
        if (desc.staged_index >= 0) {
            // Owner push: the analytics process already copied this frame
            // into one of the slots exported by export_owner_push_slots().
            if (desc.source_gpu_id == options_.gpu_id ||
                owner_slot_indices_.count(static_cast<size_t>(desc.staged_index)) == 0) {
                throw std::runtime_error(
                    "owner push: staged frame " + std::to_string(desc.recording_frame_id) +
                    " routed to shard gpu " + std::to_string(options_.gpu_id) +
                    " which does not own slot " + std::to_string(desc.staged_index));
            }
            early_staging_index = static_cast<size_t>(desc.staged_index);
            owner_staged = true;
            owner_staged_frames_.fetch_add(1, std::memory_order_relaxed);
        }
        const bool stage_early =
            !owner_staged &&
            options_.early_peer_stage &&
            options_.registered_source &&
            desc.nv12_pool &&
            desc.source_gpu_id != options_.gpu_id;
        if (stage_early) {
            // The intake thread's current device is the source GPU (it
            // imports the pool handles there); switch to the shard GPU for
            // the copy and restore it before returning, or the next handle
            // import lands in the wrong context and the same-GPU shard's
            // NVENC registration fails (error 23, 2026-09-17).
            int intake_device = -1;
            check_cuda(cudaGetDevice(&intake_device), "cudaGetDevice(external early peer stage)");
            struct RestoreDevice {
                int device;
                ~RestoreDevice() { if (device >= 0) { cudaSetDevice(device); } }
            } restore_device{intake_device};
            check_cuda(cudaSetDevice(options_.gpu_id), "cudaSetDevice(external early peer stage)");
            ensure_peer_access(desc.source_gpu_id);
            early_staging_index = acquire_staging_buffer_locked(desc, /*allow_unregistered=*/true);
            if (early_staging_index == SIZE_MAX) {
                early_stage_exhausted_.fetch_add(1, std::memory_order_relaxed);
                frames_dropped_.fetch_add(1, std::memory_order_relaxed);
                if (sample) {
                    sample->encode_dropped = true;
                    sample->detach_copied = false;
                    sample->encode_queue_depth = queue_depth();
                }
                return false;
            }
            // Pull (default): the shard GPU's copy engine reads the peer
            // frame. Push: the source GPU's copy engine writes it. The stream
            // and the per-buffer events live on the copying device.
            const bool push = options_.early_stage_push && desc.source_gpu_id >= 0;
            const int copy_device = push ? desc.source_gpu_id : options_.gpu_id;
            check_cuda(cudaSetDevice(copy_device), "cudaSetDevice(external early stage copy device)");
            if (push) {
                ensure_push_peer_access(desc.source_gpu_id);
            }
            ensure_stage_stream();
            ensure_staging_events(early_staging_index);
            const auto copy_start = std::chrono::steady_clock::now();
            check_cuda(
                cudaEventRecord(staging_start_events_[early_staging_index], stage_stream_),
                "cudaEventRecord(external early peer stage start)");
            if (push) {
                check_cuda(
                    cudaMemcpyPeerAsync(
                        staging_buffers_[early_staging_index],
                        options_.gpu_id,
                        imported_ptr,
                        desc.source_gpu_id,
                        static_cast<size_t>(desc.bytes),
                        stage_stream_),
                    "cudaMemcpyPeerAsync(external early stage push)");
            } else {
                check_cuda(
                    cudaMemcpyAsync(
                        staging_buffers_[early_staging_index],
                        imported_ptr,
                        static_cast<size_t>(desc.bytes),
                        cudaMemcpyDeviceToDevice,
                        stage_stream_),
                    "cudaMemcpyAsync(external early peer stage)");
            }
            check_cuda(
                cudaEventRecord(staging_events_[early_staging_index], stage_stream_),
                "cudaEventRecord(external early peer stage)");
            if (sample) {
                sample->copy_ms = elapsed_ms(copy_start);
                sample->detach_copied = true;
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (direct_source_queue_.size() >= options_.encode_queue_depth) {
                frames_dropped_.fetch_add(1, std::memory_order_relaxed);
                if (sample) {
                    sample->encode_dropped = true;
                    sample->detach_copied = false;
                    sample->encode_queue_depth = direct_source_queue_.size();
                }
                if (early_staging_index != SIZE_MAX) {
                    // The intake thread will ACK and RELEASE this dropped
                    // descriptor. Finish its peer read before the producer is
                    // allowed to recycle the source allocation.
                    check_cuda(
                        cudaEventSynchronize(staging_events_[early_staging_index]),
                        "cudaEventSynchronize(dropped early peer stage)");
                    release_staging_buffer(early_staging_index);
                }
                return false;
            }
            DirectSourceWorkItem item{
                source_frame_index,
                desc,
                imported_ptr,
                std::chrono::steady_clock::now()};
            item.early_staging_index = early_staging_index;
            item.owner_staged = owner_staged;
            item.source_release_safe = early_staging_index == SIZE_MAX || owner_staged;
            item.source_copy_pending = early_staging_index != SIZE_MAX && !owner_staged;
            item.source_released = owner_staged;  // the owner released its pool buffer itself
            direct_source_queue_.push_back(item);
            if (sample) {
                sample->encode_enqueued = true;
                sample->encode_queue_depth = direct_source_queue_.size();
            }
        }
        return true;
    }

    bool submit_direct_input(const FrameDescriptor& desc,
                             void* imported_ptr,
                             uint64_t source_frame_index,
                             Sample* sample)
    {
        check_cuda(cudaSetDevice(options_.gpu_id), "cudaSetDevice(external direct input shard)");
        initialize_encoder(desc);
        ensure_direct_input_ready_event();

        EncodeSample encode_sample;
        encode_sample.encode_index = frames_encoded_.load(std::memory_order_relaxed);
        encode_sample.source_frame_index = source_frame_index;
        encode_sample.camera_serial = desc.camera_serial;
        encode_sample.session_id = desc.session_id;
        encode_sample.stream_id = desc.stream_id;
        encode_sample.recording_frame_id = desc.recording_frame_id;
        encode_sample.local_frame_id = desc.local_frame_id;
        encode_sample.gop_index = desc.gop_index;
        encode_sample.frame_index_within_gop = desc.frame_index_within_gop;
        encode_sample.source_gpu_id = desc.source_gpu_id;
        encode_sample.assigned_gpu_id = desc.assigned_gpu_id;
        encode_sample.assigned_shard_id = desc.assigned_shard_id;
        encode_sample.routing_policy = desc.routing_policy;
        encode_sample.bytes = desc.bytes;

        const auto prepare_start = std::chrono::steady_clock::now();
        while (!encoder_->WaitForNextInputFrameAvailable(100)) {
            if (stopping_requested() || failed()) {
                frames_dropped_.fetch_add(1, std::memory_order_relaxed);
                if (sample) {
                    sample->encode_dropped = true;
                    sample->detach_copied = false;
                    sample->encode_queue_depth = queue_depth();
                }
                return false;
            }
        }

        const NvEncInputFrame* input_frame = encoder_->GetNextInputFrame();
        if (!input_frame || !input_frame->inputPtr) {
            throw std::runtime_error("NvEncoder returned no direct input frame");
        }
        prepare_input_frame_from_source(desc, imported_ptr, *input_frame);
        check_cuda(
            cudaEventRecord(direct_input_ready_event_, stream_),
            "cudaEventRecord(external direct input ready)");
        check_cuda(
            cudaEventSynchronize(direct_input_ready_event_),
            "cudaEventSynchronize(external direct input ready)");
        encode_sample.prepare_ms = ns_to_ms(elapsed_ns(prepare_start));

        if (merged_output_) {
            merged_output_->note_submitted(desc);
        }

        NV_ENC_PIC_PARAMS pic_params = {NV_ENC_PIC_PARAMS_VER};
        pic_params.frameIdx = static_cast<uint32_t>(encode_sample.encode_index & 0xffffffffu);
        pic_params.inputTimeStamp = desc.recording_frame_id;
        pic_params.inputDuration = 1;
        apply_forced_idr_after_prewarm(&pic_params);
        apply_importance_map(&pic_params);

        NvEncoderEncodeFrameTiming timing;
        const auto submit_start = std::chrono::steady_clock::now();
        encoder_->SubmitFrameOnly(&pic_params, &timing);
        encode_sample.encode_total_ms = ns_to_ms(elapsed_ns(submit_start));
        encode_sample.encode_picture_ms = ns_to_ms(timing.encode_picture_ns);
        encode_sample.completion_wait_ms = ns_to_ms(timing.completion_wait_ns);
        encode_sample.lock_bitstream_ms = ns_to_ms(timing.lock_bitstream_ns);
        encode_sample.bitstream_copy_ms = ns_to_ms(timing.bitstream_copy_ns);
        encode_sample.unlock_bitstream_ms = ns_to_ms(timing.unlock_bitstream_ns);
        encode_sample.unmap_input_resource_ms = ns_to_ms(timing.unmap_input_resource_ns);
        encode_sample.bitstream_fetch_ms = ns_to_ms(timing.bitstream_fetch_ns);
        encode_sample.output_packets = timing.output_packets;
        encode_sample.output_bytes = timing.output_bytes;

        if (encode_csv_) {
            write_encode_csv_row(encode_csv_, encode_sample);
            if ((encode_sample.encode_index % 60) == 0) {
                encode_csv_.flush();
            }
        }
        record_encode_sample(encode_sample);
        write_frame_metadata(desc);
        frames_encoded_.fetch_add(1, std::memory_order_relaxed);

        {
            std::lock_guard<std::mutex> lock(mutex_);
            last_desc_ = desc;
            has_last_desc_ = true;
            direct_harvest_wake_ = true;
            if (sample) {
                sample->encode_enqueued = true;
                sample->encode_queue_depth = queue_.size();
            }
        }
        cv_.notify_one();
        return true;
    }

    void push_packet_to_outputs(const std::vector<uint8_t>& packet, bool flush_packet)
    {
        if (packet.empty()) {
            return;
        }
        if (bitstream_out_) {
            bitstream_out_.write(
                reinterpret_cast<const char*>(packet.data()),
                static_cast<std::streamsize>(packet.size()));
            raw_packets_++;
            raw_bytes_ += packet.size();
        }
        if (mp4_writer_) {
            const bool accepted = mp4_writer_->push_packet(
                const_cast<uint8_t*>(packet.data()),
                static_cast<int>(packet.size()),
                mp4_pts_counter_++);
            if (!accepted || mp4_writer_->has_queue_overflowed() ||
                mp4_writer_->writer_thread_failed()) {
                failed_.store(true, std::memory_order_release);
                throw std::runtime_error(
                    mp4_writer_->has_queue_overflowed()
                        ? "external shard MP4 writer queue exceeded its hard limit"
                        : (!accepted
                               ? "external shard MP4 writer rejected an encoded packet"
                               : "external shard MP4 writer thread failed"));
            }
            mp4_packet_writes_.submissions_accepted++;
        }
        if (flush_packet) {
            flush_packets_++;
            flush_bytes_ += packet.size();
        }
    }

    void record_encode_sample(const EncodeSample& sample)
    {
        returned_packets_ += sample.returned_packets;
        returned_bytes_ += sample.returned_bytes;
        enqueue_age_samples_.observe(sample.enqueue_age_ms);
        prepare_samples_.observe(sample.prepare_ms);
        slot_reuse_wait_samples_.observe(sample.slot_reuse_wait_ms);
        encode_total_samples_.observe(sample.encode_total_ms);
        encode_picture_samples_.observe(sample.encode_picture_ms);
        if (options_.split_submit) {
            return;  // the harvest thread observes lock and fetch times
        }
        lock_bitstream_samples_.observe(sample.lock_bitstream_ms);
        bitstream_fetch_samples_.observe(sample.bitstream_fetch_ms);
    }

    void write_frame_metadata(const FrameDescriptor& desc)
    {
        if (!frame_metadata_.is_open()) {
            return;
        }
        std::string error;
        if (!frame_metadata_.Write(
                orange::external_recorder::FrameMetadataRecord{
                    desc.recording_frame_id,
                    desc.local_frame_id,
                    desc.gop_index,
                    desc.frame_index_within_gop,
                    desc.timestamp,
                    desc.timestamp_sys,
                    desc.source_gpu_id,
                    desc.assigned_gpu_id,
                    desc.assigned_shard_id,
                    desc.bytes},
                &error)) {
            throw std::runtime_error(error);
        }
        if ((frame_metadata_.summary().rows_written % 60) == 0 &&
            !frame_metadata_.Flush(&error)) {
            throw std::runtime_error(error);
        }
    }

    void finish_frame_metadata()
    {
        std::string error;
        if (!frame_metadata_.Close(&error)) {
            throw std::runtime_error(error);
        }
    }

    void finish_mp4_writer()
    {
        if (!mp4_writer_) {
            return;
        }
        mp4_writer_->quit_thread();
        mp4_writer_->join_thread();
        writer_latency_ = mp4_writer_->latency_stats();
        const FFmpegWriterPacketWriteStats packet_stats =
            mp4_writer_->packet_write_stats();
        mp4_packet_writes_ = packet_stats;
        mp4_queue_overflowed_ = mp4_writer_->has_queue_overflowed();
        mp4_queue_overflow_events_ = mp4_writer_->queue_overflow_events();
        mp4_peak_queued_packets_ = mp4_writer_->peak_queued_packets();
        mp4_peak_queued_bytes_ = mp4_writer_->peak_queued_bytes();
        const bool packet_writes_incomplete =
            !orange::recording::packet_writes_balanced(packet_stats);
        if (mp4_queue_overflowed_ || mp4_writer_->writer_thread_failed() ||
            packet_writes_incomplete) {
            failed_.store(true, std::memory_order_release);
        }
        mp4_writer_.reset();
        request_content_digest_receipt(options_, options_.mp4_out_path);
    }

    void encode_one_direct_source(DirectSourceWorkItem& item)
    {
        initialize_encoder(item.desc);
        last_desc_ = item.desc;
        has_last_desc_ = true;
        ensure_direct_input_ready_event();

        EncodeSample sample;
        sample.encode_index = frames_encoded_.load(std::memory_order_relaxed);
        sample.source_frame_index = item.source_frame_index;
        sample.camera_serial = item.desc.camera_serial;
        sample.session_id = item.desc.session_id;
        sample.stream_id = item.desc.stream_id;
        sample.recording_frame_id = item.desc.recording_frame_id;
        sample.local_frame_id = item.desc.local_frame_id;
        sample.gop_index = item.desc.gop_index;
        sample.frame_index_within_gop = item.desc.frame_index_within_gop;
        sample.source_gpu_id = item.desc.source_gpu_id;
        sample.assigned_gpu_id = item.desc.assigned_gpu_id;
        sample.assigned_shard_id = item.desc.assigned_shard_id;
        sample.routing_policy = item.desc.routing_policy;
        sample.bytes = item.desc.bytes;
        sample.enqueue_age_ms = elapsed_ms(item.enqueued_at);

        const auto prepare_start = std::chrono::steady_clock::now();
        // Registered-source path (lever 2c): no copy. The pool buffer is
        // NV12-shaped on the source GPU; register it with NVENC once and
        // point the next input slot at it. The source is released only after
        // NVENC has unmapped it (release_registered_sources below).
        const bool registered_eligible =
            registered_mode_enabled_ &&
            item.desc.nv12_pool &&
            item.desc.source_gpu_id == options_.gpu_id;
        // Copy fallback: the ingress hit its deferred-release cap, so encode
        // this frame from a recorder-owned staging buffer (registered with
        // NVENC once) and release the pool entry immediately. Recording
        // pressure costs a copy, never a frame.
        const bool use_staging = registered_eligible && item.desc.copy_release;
        const bool use_registered = registered_eligible && !use_staging;
        const bool use_early_staged = item.early_staging_index != SIZE_MAX;
        if (use_early_staged && !early_stage_enabled_) {
            release_staging_buffer(item.early_staging_index);
            throw std::runtime_error("early-staged frame reached a shard without external input slots");
        }
        if (options_.registered_source && !registered_eligible && !use_early_staged &&
            !registered_fallback_logged_) {
            registered_fallback_logged_ = true;
            std::cout << "external_recorder_ipc_probe registered-source fallback to copy:"
                      << " nv12_pool=" << (item.desc.nv12_pool ? 1 : 0)
                      << " source_gpu=" << item.desc.source_gpu_id
                      << " encode_gpu=" << options_.gpu_id << std::endl;
        }
#ifdef ORANGE_NVENC_NATIVE_ARRAY_INPUT
        if (native_local_enabled_) {
            while (!encoder_->WaitForNextInputFrameAvailable(100)) {
                if (stopping_requested() || failed()) {
                    (void)release_source_once(item);
                    frames_dropped_.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
            const auto slot = encoder_->GetNextInputFrameIndex();
            const auto& surface = native_surfaces_.at(slot);
            item.source_copy_pending = true;
            item.source_release_safe = false;
            if (native_kernel_function_) {
                if (!surface.y_surface) {
                    throw std::runtime_error(
                        "Native recorder kernel Y surface object is unavailable");
                }
                CUsurfObject output = surface.y_surface;
                CUdeviceptr input = reinterpret_cast<CUdeviceptr>(item.source_ptr);
                size_t source_pitch = static_cast<size_t>(item.desc.width);
                uint32_t width = static_cast<uint32_t>(item.desc.width);
                uint32_t height = static_cast<uint32_t>(item.desc.height);
                void* arguments[] = {&output, &input, &source_pitch, &width, &height};
                constexpr uint32_t kBytesPerThread = 16;
                constexpr uint32_t kBlockX = 32;
                constexpr uint32_t kBlockY = 8;
                const uint32_t grid_x =
                    (width + kBytesPerThread * kBlockX - 1) /
                    (kBytesPerThread * kBlockX);
                const uint32_t grid_y = (height + kBlockY - 1) / kBlockY;
                check_cu(
                    cuLaunchKernel(
                        native_kernel_function_,
                        grid_x,
                        grid_y,
                        1,
                        kBlockX,
                        kBlockY,
                        1,
                        0,
                        native_copy_stream_,
                        arguments,
                        nullptr),
                    "cuLaunchKernel(native recorder Y update)");
            } else {
                CUDA_MEMCPY2D copy{};
                copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
                copy.srcDevice = reinterpret_cast<CUdeviceptr>(item.source_ptr);
                copy.srcPitch = static_cast<size_t>(item.desc.width);
                copy.dstMemoryType = CU_MEMORYTYPE_ARRAY;
                copy.dstArray = surface.y;
                copy.WidthInBytes = static_cast<size_t>(item.desc.width);
                copy.Height = static_cast<size_t>(item.desc.height);
                check_cu(
                    cuMemcpy2DAsync(&copy, native_copy_stream_),
                    "cuMemcpy2DAsync(native recorder Y)");
            }
            check_cu(cuEventRecord(native_copy_event_, native_copy_stream_), "cuEventRecord(native recorder update)");
            check_cu(cuEventSynchronize(native_copy_event_), "cuEventSynchronize(native recorder update)");
            item.source_copy_pending = false;
            item.source_release_safe = true;
            if (!release_source_once(item)) {
                throw std::runtime_error("Failed source RELEASE after native input update completed");
            }
            encoder_->SetNextInputRegisteredResource(surface.registered);
            native_frames_++;
            sample.prepare_ms = ns_to_ms(elapsed_ns(prepare_start));
        } else
#endif
        if (use_early_staged) {
            // The peer copy was queued at descriptor arrival; wait for an
            // input slot, then for the copy (usually already landed), release
            // the pool entry and point NVENC at the staging buffer.
            while (!encoder_->WaitForNextInputFrameAvailable(100)) {
                if (stopping_requested() || failed()) {
                    quiesce_source_copy_after_failure(item);
                    (void)release_source_once(item);
                    frames_dropped_.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
            const size_t staging_index = item.early_staging_index;
            const auto copy_wait_start = std::chrono::steady_clock::now();
            if (!item.owner_staged) {
                check_cuda(
                    cudaEventSynchronize(staging_events_[staging_index]),
                    "cudaEventSynchronize(external early peer stage)");
            }
            item.source_copy_pending = false;
            item.source_release_safe = true;
            sample.stage_wait_ms = ns_to_ms(elapsed_ns(copy_wait_start));
            if (!item.owner_staged) {
                float copy_ms = 0.0f;
                if (cudaEventElapsedTime(
                        &copy_ms,
                        staging_start_events_[staging_index],
                        staging_events_[staging_index]) == cudaSuccess) {
                    sample.stage_copy_ms = copy_ms;
                } else {
                    (void)cudaGetLastError();
                }
            }
            sample.prepare_ms = ns_to_ms(elapsed_ns(prepare_start));
            if (!release_source_once(item)) {
                release_staging_buffer(staging_index);
                throw std::runtime_error("failed to send external source RELEASE (early peer stage)");
            }
            ensure_staging_registered(staging_index, item.desc);
            encoder_->SetNextInputRegisteredResource(staging_registered_[staging_index]);
            {
                std::lock_guard<std::mutex> lock(staging_mutex_);
                staging_in_flight_[item.desc.recording_frame_id] = staging_index;
            }
            early_stage_frames_++;
            if (early_stage_frames_ == 1) {
                std::cout << "external_recorder_ipc_probe early peer stage: first staged frame recording_frame "
                          << item.desc.recording_frame_id << " (" << item.desc.bytes << " bytes)"
                          << " stage_wait_ms=" << sample.stage_wait_ms
                          << " stage_copy_ms=" << sample.stage_copy_ms << std::endl;
            }
        } else if (use_registered) {
            while (!encoder_->WaitForNextInputFrameAvailable(100)) {
                if (stopping_requested() || failed()) {
                    (void)release_source_once(item);
                    frames_dropped_.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
            NV_ENC_REGISTERED_PTR registered = nullptr;
            const auto it = registered_sources_.find(item.source_ptr);
            if (it == registered_sources_.end()) {
                registered = encoder_->RegisterExternalResource(
                    item.source_ptr,
                    NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR,
                    item.desc.width);
                registered_sources_.emplace(item.source_ptr, registered);
                std::cout << "external_recorder_ipc_probe registered pool buffer #"
                          << registered_sources_.size() << " with NVENC" << std::endl;
            } else {
                registered = it->second;
            }
            sample.phase_wait_ms = wait_for_encode_phase(item.desc);
            encoder_->SetNextInputRegisteredResource(registered);
            {
                std::lock_guard<std::mutex> lock(registered_mutex_);
                registered_in_flight_[item.desc.recording_frame_id] = item.desc;
            }
            // This lease is now owned by registered_in_flight_. Even an
            // encode exception must unmap/unregister before releasing it.
            item.source_release_safe = false;
            registered_source_frames_++;
            sample.prepare_ms = ns_to_ms(elapsed_ns(prepare_start));
        } else if (use_staging) {
            while (!encoder_->WaitForNextInputFrameAvailable(100)) {
                if (stopping_requested() || failed()) {
                    (void)release_source_once(item);
                    frames_dropped_.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
            const size_t staging_index = acquire_staging_buffer_locked(item.desc, /*allow_unregistered=*/false);
            if (staging_index == SIZE_MAX) {
                throw std::runtime_error("copy-fallback staging exhausted; NVENC is not returning outputs");
            }
            item.source_copy_pending = true;
            item.source_release_safe = false;
            check_cuda(
                cudaMemcpyAsync(
                    staging_buffers_[staging_index],
                    item.source_ptr,
                    static_cast<size_t>(item.desc.bytes),
                    cudaMemcpyDeviceToDevice,
                    stream_),
                "cudaMemcpyAsync(external copy-fallback staging Y plane)");
            check_cuda(
                cudaEventRecord(direct_input_ready_event_, stream_),
                "cudaEventRecord(external copy-fallback staged)");
            check_cuda(
                cudaEventSynchronize(direct_input_ready_event_),
                "cudaEventSynchronize(external copy-fallback staged)");
            item.source_copy_pending = false;
            item.source_release_safe = true;
            sample.prepare_ms = ns_to_ms(elapsed_ns(prepare_start));
            if (!release_source_once(item)) {
                release_staging_buffer(staging_index);
                throw std::runtime_error("failed to send external source RELEASE (copy fallback)");
            }
            ensure_staging_registered(staging_index, item.desc);
            encoder_->SetNextInputRegisteredResource(staging_registered_[staging_index]);
            {
                std::lock_guard<std::mutex> lock(staging_mutex_);
                staging_in_flight_[item.desc.recording_frame_id] = staging_index;
            }
            copy_fallback_frames_++;
            if (copy_fallback_frames_ == 1) {
                std::cout << "external_recorder_ipc_probe copy fallback: first staged frame recording_frame "
                          << item.desc.recording_frame_id << " (" << item.desc.bytes << " bytes)" << std::endl;
            }
        } else {
            registered_fallback_frames_ += options_.registered_source ? 1 : 0;
            const NvEncInputFrame* input_frame = encoder_->GetNextInputFrame();
            if (!input_frame || !input_frame->inputPtr) {
                throw std::runtime_error("NvEncoder returned no direct source input frame");
            }
            item.source_copy_pending = true;
            item.source_release_safe = false;
            prepare_input_frame_from_source(item.desc, item.source_ptr, *input_frame);
            check_cuda(
                cudaEventRecord(direct_input_ready_event_, stream_),
                "cudaEventRecord(external direct source copied)");
            check_cuda(
                cudaEventSynchronize(direct_input_ready_event_),
                "cudaEventSynchronize(external direct source copied)");
            item.source_copy_pending = false;
            item.source_release_safe = true;
            sample.prepare_ms = ns_to_ms(elapsed_ns(prepare_start));
            if (!release_source_once(item)) {
                throw std::runtime_error("failed to send external source RELEASE");
            }
        }
        if (merged_output_) {
            merged_output_->note_submitted(item.desc);
        }

        NV_ENC_PIC_PARAMS pic_params = {NV_ENC_PIC_PARAMS_VER};
        pic_params.frameIdx = static_cast<uint32_t>(sample.encode_index & 0xffffffffu);
        pic_params.inputTimeStamp = item.desc.recording_frame_id;
        pic_params.inputDuration = 1;
        apply_forced_idr_after_prewarm(&pic_params);
        if (native_local_enabled_) { pic_params.inputPitch = static_cast<uint32_t>(native_storage_width_); }
        apply_importance_map(&pic_params);

        if (options_.split_submit) {
            // Submit only; the harvest thread locks this frame's bitstream
            // later, pushes the packets and releases the source. The slot
            // wait below is a no-op on the registered and staged paths (they
            // waited before choosing the input) and covers the copy fallback.
            while (!encoder_->WaitForNextInputFrameAvailable(100)) {
                if (stopping_requested() || failed()) {
                    frames_dropped_.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
            NvEncoderEncodeFrameTiming submit_timing;
            const auto submit_start = std::chrono::steady_clock::now();
            encoder_->SubmitFrameOnly(&pic_params, &submit_timing);
            sample.encode_total_ms = ns_to_ms(elapsed_ns(submit_start));
            sample.encode_picture_ms = ns_to_ms(submit_timing.encode_picture_ns);
            if (encode_csv_) {
                write_encode_csv_row(encode_csv_, sample);
                if ((sample.encode_index % 60) == 0) {
                    encode_csv_.flush();
                }
            }
            record_encode_sample(sample);
            write_frame_metadata(item.desc);
            frames_encoded_.fetch_add(1, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(harvest_mutex_);
                harvest_wake_ = true;
            }
            harvest_cv_.notify_one();
            return;
        }

        std::vector<std::vector<uint8_t>> packets;
        std::vector<uint64_t> output_timestamps;
        NvEncoderEncodeFrameTiming timing;
        uint64_t fetch_ns = 0;
        const auto encode_start = std::chrono::steady_clock::now();
        encoder_->EncodeFrame(
            packets,
            &pic_params,
            nullptr,
            &output_timestamps,
            &fetch_ns,
            &timing);
        sample.encode_total_ms = ns_to_ms(elapsed_ns(encode_start));
        release_registered_sources(output_timestamps);
        sample.encode_picture_ms = ns_to_ms(timing.encode_picture_ns);
        sample.completion_wait_ms = ns_to_ms(timing.completion_wait_ns);
        sample.lock_bitstream_ms = ns_to_ms(timing.lock_bitstream_ns);
        sample.bitstream_copy_ms = ns_to_ms(timing.bitstream_copy_ns);
        sample.unlock_bitstream_ms = ns_to_ms(timing.unlock_bitstream_ns);
        sample.unmap_input_resource_ms = ns_to_ms(timing.unmap_input_resource_ns);
        sample.bitstream_fetch_ms = ns_to_ms(fetch_ns > 0 ? fetch_ns : timing.bitstream_fetch_ns);
        sample.output_packets = timing.output_packets;
        sample.output_bytes = timing.output_bytes;
        sample.returned_packets = static_cast<uint32_t>(packets.size());
        if (merged_output_) {
            merged_output_->submit_packets(packets, output_timestamps);
        }
        for (const auto& packet : packets) {
            sample.returned_bytes += packet.size();
            push_packet_to_outputs(packet, false);
        }
        if (bitstream_out_ && !bitstream_out_) {
            throw std::runtime_error("Failed while writing bitstream output");
        }
        if (encode_csv_) {
            write_encode_csv_row(encode_csv_, sample);
            if ((sample.encode_index % 60) == 0) {
                encode_csv_.flush();
            }
        }
        record_encode_sample(sample);
        write_frame_metadata(item.desc);
        frames_encoded_.fetch_add(1, std::memory_order_relaxed);
    }

    // Registered-source mode: NVENC has unmapped the input of every frame
    // whose bitstream was just returned (outputTimeStamp == recording_frame_id),
    // so those pool buffers can go back to the acquisition pool now.
    void release_registered_sources(const std::vector<uint64_t>& output_timestamps)
    {
        std::lock_guard<std::mutex> registered_lock(registered_mutex_);
        if (registered_in_flight_.empty() && staging_in_flight_empty()) {
            return;
        }
        for (const uint64_t recording_frame_id : output_timestamps) {
            if (recycle_staged_frame(recording_frame_id)) {
                continue;
            }
            const auto it = registered_in_flight_.find(recording_frame_id);
            if (it == registered_in_flight_.end()) {
                continue;
            }
            if (!send_source_release(it->second)) {
                // The ingress may already have closed the socket at drain; it
                // returns held entries itself after its shutdown timeout, so
                // a failed RELEASE is not fatal to the encode.
                registered_release_failures_++;
                if (registered_release_failures_ == 1) {
                    std::cerr << "external_recorder_ipc_probe registered-source RELEASE send failed for recording_frame "
                              << recording_frame_id << " (ingress socket closed?)" << std::endl;
                }
                registered_in_flight_.erase(it);
                continue;
            }
            registered_releases_sent_++;
            if (registered_releases_sent_ == 1) {
                std::cout << "external_recorder_ipc_probe registered-source first RELEASE sent for recording_frame "
                          << recording_frame_id << " (in flight " << registered_in_flight_.size() << ")" << std::endl;
            }
            registered_in_flight_.erase(it);
        }
    }

    void release_all_registered_sources()
    {
        {
            std::lock_guard<std::mutex> registered_lock(registered_mutex_);
            for (const auto& entry : registered_in_flight_) {
                (void)send_source_release(entry.second);
            }
            registered_in_flight_.clear();
        }
        std::lock_guard<std::mutex> lock(staging_mutex_);
        for (const auto& entry : staging_in_flight_) {
            if (owner_slot_indices_.count(entry.second) == 0) {
                staging_free_.push_back(entry.second);
            }
        }
        staging_in_flight_.clear();
    }

    bool staging_in_flight_empty()
    {
        std::lock_guard<std::mutex> lock(staging_mutex_);
        return staging_in_flight_.empty();
    }

    bool recycle_staged_frame(const uint64_t recording_frame_id)
    {
        size_t index = SIZE_MAX;
        {
            std::lock_guard<std::mutex> lock(staging_mutex_);
            const auto staged = staging_in_flight_.find(recording_frame_id);
            if (staged == staging_in_flight_.end()) {
                return false;
            }
            index = staged->second;
            staging_in_flight_.erase(staged);
            if (owner_slot_indices_.count(index) == 0) {
                staging_free_.push_back(index);
                return true;
            }
        }
        return_owner_slot(index);
        return true;
    }

    void release_staging_buffer(const size_t index)
    {
        if (owner_slot_indices_.count(index)) {
            return_owner_slot(index);
            return;
        }
        std::lock_guard<std::mutex> lock(staging_mutex_);
        staging_free_.push_back(index);
    }

    // Owner push: hand a slot back to the analytics process once NVENC has
    // retired it (the input was unmapped before the bitstream came back).
    void return_owner_slot(const size_t index)
    {
        int fd = -1;
        std::mutex* write_mutex = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            fd = protocol_fd_;
            write_mutex = protocol_write_mutex_;
        }
        if (fd < 0) {
            return;
        }
        if (write_protocol_line(fd, write_mutex, "STAGEFREE " + std::to_string(index) + "\n")) {
            stagefree_sent_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // Owner push: allocate the exported slots on this (peer) shard and tell
    // the analytics process about them. Runs on the worker thread at prewarm,
    // after the encoder exists, so the slots are registered like any staging
    // buffer on first use. Local shards and crop recorders export nothing.
    void export_owner_push_slots(const FrameDescriptor& desc)
    {
        if (!options_.owner_push || owner_slots_exported_ ||
            options_.stream_kind != "full_frame" ||
            desc.source_gpu_id < 0 || desc.source_gpu_id == options_.gpu_id ||
            !desc.nv12_pool) {
            return;
        }
        // Export at the client hello (prewarm), before any frame flows: the
        // pool buffer is width x height x 3/2 bytes, which the hello carries,
        // so the analytics imports the slots during warmup instead of
        // stalling its handoff thread mid-stream (2026-09-19).
        owner_slots_exported_ = true;
        int fd = -1;
        std::mutex* write_mutex = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            fd = protocol_fd_;
            write_mutex = protocol_write_mutex_;
        }
        if (fd < 0) {
            std::cerr << "external_recorder_ipc_probe owner push: no protocol writer at prewarm; slots not exported" << std::endl;
            return;
        }
        check_cuda(cudaSetDevice(options_.gpu_id), "cudaSetDevice(owner push slots)");
        const size_t shard_count = std::max<size_t>(1, options_.shard_count);
        for (uint32_t i = 0; i < options_.owner_push_slots; ++i) {
            const size_t index = acquire_staging_buffer_locked(desc, /*allow_unregistered=*/true);
            if (index == SIZE_MAX) {
                break;
            }
            cudaIpcMemHandle_t handle{};
            check_cuda(cudaIpcGetMemHandle(&handle, staging_buffers_[index]), "cudaIpcGetMemHandle(owner push slot)");
            owner_slot_indices_.insert(index);
            const size_t nv12_bytes = desc.pool_bytes > 0
                ? static_cast<size_t>(desc.pool_bytes)
                : static_cast<size_t>(desc.width) * static_cast<size_t>(desc.height) * 3 / 2;
            const std::string line =
                "STAGE " + std::to_string(options_.shard_id) + " " + std::to_string(shard_count) + " " +
                std::to_string(options_.gpu_id) + " " + std::to_string(index) + " " +
                ipc_handle_to_hex(handle) + " " + std::to_string(nv12_bytes) + " " +
                std::to_string(options_.gop_route_offset) + "\n";
            if (!write_protocol_line(fd, write_mutex, line)) {
                throw std::runtime_error("owner push: failed to send STAGE line");
            }
        }
        std::cout << "external_recorder_ipc_probe owner push: exported " << owner_slot_indices_.size()
                  << " staging slots on gpu " << options_.gpu_id << " (shard " << options_.shard_id
                  << " of " << shard_count << ")" << std::endl;
    }

    // Staging buffers: NV12-shaped buffers on the encode GPU, the same size
    // and layout as the pool buffers, each registered with NVENC once. Used
    // by the copy fallback (encode thread) and by early peer staging (intake
    // thread fills, encode thread consumes), so the set is under
    // staging_mutex_. NVENC can hold at most its buffer count of inputs, so
    // the set grows on demand to that bound plus the queue depth (early
    // staged frames wait in direct_source_queue_ holding a buffer) and is
    // recycled when the frame's bitstream returns. Returns SIZE_MAX when
    // exhausted. allow_unregistered lets the intake thread allocate before
    // the encoder exists; the worker registers on first use.
    size_t acquire_staging_buffer_locked(const FrameDescriptor& desc, const bool allow_unregistered)
    {
        std::lock_guard<std::mutex> lock(staging_mutex_);
        if (!staging_free_.empty()) {
            const size_t index = staging_free_.back();
            staging_free_.pop_back();
            return index;
        }
        const size_t encoder_buffers = encoder_
            ? static_cast<size_t>(encoder_->GetEncoderBufferCount())
            : 0;
        // Owner-push slots are reserved out of this same set at the client
        // hello and never serve the pull path, so they extend the bound:
        // with 16 slots against the old bound of 34 the startup pull path
        // (the first peer GOP arrives before the analytics has imported the
        // slots) ran out of buffers and dropped frames 44-50 (2026-09-21).
        const size_t owner_slots = options_.owner_push ? static_cast<size_t>(options_.owner_push_slots) : 0;
        const size_t limit =
            std::max<size_t>(encoder_buffers + 2, options_.encode_queue_depth + 2) + owner_slots;
        if (staging_buffers_.size() >= limit) {
            return SIZE_MAX;
        }
        if (!encoder_ && !allow_unregistered) {
            return SIZE_MAX;
        }
        // The FRAME byte count is the Y plane; the registration needs the
        // full NV12-shaped allocation (Y + chroma at 128), like the pool.
        const size_t nv12_bytes = desc.pool_bytes > 0
            ? static_cast<size_t>(desc.pool_bytes)
            : static_cast<size_t>(desc.width) * static_cast<size_t>(desc.height) * 3 / 2;
        if (nv12_bytes < static_cast<size_t>(desc.bytes)) {
            throw std::runtime_error("staging: pool_bytes smaller than the Y plane");
        }
        void* ptr = nullptr;
        check_cuda(
            cudaMalloc(&ptr, nv12_bytes),
            "cudaMalloc(external staging)");
        // Synchronous memset: the chroma plane must be grey before any copy
        // or NVENC read, and the caller's stream is not necessarily stream_.
        check_cuda(
            cudaMemset(ptr, 128, nv12_bytes),
            "cudaMemset(external staging chroma)");
        staging_buffers_.push_back(ptr);
        // Early-staging events are created on first use, on the device that
        // issues the copy (ensure_staging_events).
        staging_events_.push_back(nullptr);
        staging_start_events_.push_back(nullptr);
        staging_registered_.push_back(nullptr);
        staging_width_.push_back(desc.width);
        std::cout << "external_recorder_ipc_probe staging buffer #"
                  << staging_buffers_.size() << " (" << nv12_bytes << " bytes) allocated on gpu "
                  << options_.gpu_id << (encoder_ ? "" : " (encoder not yet created)") << std::endl;
        return staging_buffers_.size() - 1;
    }

    // Encode thread only: register a staging buffer with NVENC on first use.
    void ensure_staging_registered(const size_t index, const FrameDescriptor& desc)
    {
        if (staging_registered_[index]) {
            return;
        }
        staging_registered_[index] = encoder_->RegisterExternalResource(
            staging_buffers_[index], NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR, desc.width);
        std::cout << "external_recorder_ipc_probe staging buffer #" << (index + 1)
                  << " registered with NVENC" << std::endl;
    }

    // Peer access from this shard's GPU (current device) to the source GPU.
    // Idempotent; the primary context is shared by the intake and encode
    // threads, so enabling it once from either thread covers both.
    void ensure_peer_access(const int source_gpu_id)
    {
        if (!options_.peer_access || source_gpu_id < 0 || source_gpu_id == options_.gpu_id) {
            return;
        }
        if (peer_access_checked_.exchange(true)) {
            return;
        }
        int can_access = 0;
        const cudaError_t can_err = cudaDeviceCanAccessPeer(&can_access, options_.gpu_id, source_gpu_id);
        if (can_err != cudaSuccess || !can_access) {
            (void)cudaGetLastError();
            std::cout << "external_recorder_ipc_probe peer access: gpu " << options_.gpu_id
                      << " cannot access peer gpu " << source_gpu_id << " (copies stay on the default path)"
                      << std::endl;
            return;
        }
        const cudaError_t err = cudaDeviceEnablePeerAccess(source_gpu_id, 0);
        if (err == cudaErrorPeerAccessAlreadyEnabled) {
            (void)cudaGetLastError();
        } else if (err != cudaSuccess) {
            (void)cudaGetLastError();
            std::cout << "external_recorder_ipc_probe peer access: enable failed for gpu " << options_.gpu_id
                      << " -> " << source_gpu_id << ": " << cudaGetErrorString(err) << std::endl;
            return;
        }
        std::cout << "external_recorder_ipc_probe peer access enabled: gpu " << options_.gpu_id
                  << " -> source gpu " << source_gpu_id << std::endl;
    }

    // Intake thread, current device = the copying device.
    void ensure_stage_stream()
    {
        if (stage_stream_) {
            return;
        }
        check_cuda(
            cudaGetDevice(&stage_stream_device_),
            "cudaGetDevice(external early stage stream)");
        check_cuda(
            cudaStreamCreateWithFlags(&stage_stream_, cudaStreamNonBlocking),
            "cudaStreamCreateWithFlags(external early stage)");
    }

    void ensure_staging_events(const size_t index)
    {
        if (staging_events_[index]) {
            return;
        }
        check_cuda(cudaEventCreate(&staging_events_[index]), "cudaEventCreate(external staging)");
        check_cuda(cudaEventCreate(&staging_start_events_[index]), "cudaEventCreate(external staging start)");
    }

    // Push mode: peer access from the source GPU (current device) to this
    // shard's GPU, so cudaMemcpyPeerAsync takes the direct PCIe path.
    void ensure_push_peer_access(const int source_gpu_id)
    {
        if (push_peer_access_checked_.exchange(true)) {
            return;
        }
        int can_access = 0;
        if (cudaDeviceCanAccessPeer(&can_access, source_gpu_id, options_.gpu_id) != cudaSuccess || !can_access) {
            (void)cudaGetLastError();
            std::cout << "external_recorder_ipc_probe early stage push: gpu " << source_gpu_id
                      << " cannot access peer gpu " << options_.gpu_id << std::endl;
            return;
        }
        const cudaError_t err = cudaDeviceEnablePeerAccess(options_.gpu_id, 0);
        if (err != cudaSuccess && err != cudaErrorPeerAccessAlreadyEnabled) {
            (void)cudaGetLastError();
            std::cout << "external_recorder_ipc_probe early stage push: enable peer access failed for gpu "
                      << source_gpu_id << " -> " << options_.gpu_id << ": " << cudaGetErrorString(err) << std::endl;
            return;
        }
        (void)cudaGetLastError();
        std::cout << "external_recorder_ipc_probe early stage push: peer access enabled gpu " << source_gpu_id
                  << " -> shard gpu " << options_.gpu_id << std::endl;
    }

    void register_pending_staging_buffers()
    {
        std::lock_guard<std::mutex> lock(staging_mutex_);
        for (size_t i = 0; i < staging_buffers_.size(); ++i) {
            if (!staging_registered_[i]) {
                staging_registered_[i] = encoder_->RegisterExternalResource(
                    staging_buffers_[i], NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR, staging_width_[i]);
            }
        }
    }

    bool harvest_direct_packets(bool output_delay)
    {
        if (!encoder_) {
            return false;
        }
        std::vector<std::vector<uint8_t>> packets;
        std::vector<uint64_t> output_timestamps;
        NvEncoderEncodeFrameTiming timing;
        uint64_t fetch_ns = 0;
        encoder_->HarvestEncodedPackets(
            packets,
            output_delay,
            nullptr,
            &output_timestamps,
            &fetch_ns,
            &timing);
        if (packets.empty()) {
            return false;
        }

        if (merged_output_) {
            merged_output_->submit_packets(packets, output_timestamps);
        }
        for (const auto& packet : packets) {
            returned_bytes_ += packet.size();
            push_packet_to_outputs(packet, false);
        }
        returned_packets_ += packets.size();
        lock_bitstream_samples_.observe(ns_to_ms(timing.lock_bitstream_ns));
        bitstream_fetch_samples_.observe(
            ns_to_ms(fetch_ns > 0 ? fetch_ns : timing.bitstream_fetch_ns));
        return true;
    }

    void encode_one(const EncodeWorkItem& item)
    {
        initialize_encoder(item.desc);
        last_desc_ = item.desc;
        has_last_desc_ = true;
        EncodeSample sample;
        sample.encode_index = frames_encoded_.load(std::memory_order_relaxed);
        sample.source_frame_index = item.source_frame_index;
        sample.camera_serial = item.desc.camera_serial;
        sample.session_id = item.desc.session_id;
        sample.stream_id = item.desc.stream_id;
        sample.recording_frame_id = item.desc.recording_frame_id;
        sample.local_frame_id = item.desc.local_frame_id;
        sample.gop_index = item.desc.gop_index;
        sample.frame_index_within_gop = item.desc.frame_index_within_gop;
        sample.source_gpu_id = item.desc.source_gpu_id;
        sample.assigned_gpu_id = item.desc.assigned_gpu_id;
        sample.assigned_shard_id = item.desc.assigned_shard_id;
        sample.routing_policy = item.desc.routing_policy;
        sample.bytes = item.desc.bytes;
        sample.enqueue_age_ms = elapsed_ms(item.enqueued_at);

        const auto prepare_start = std::chrono::steady_clock::now();
        const NvEncInputFrame* input_frame = encoder_->GetNextInputFrame();
        if (!input_frame || !input_frame->inputPtr) {
            throw std::runtime_error("NvEncoder returned no input frame");
        }
        DeviceSlot& slot = slots_[item.slot_index];
        if (slot.detach_ready_recorded && slot.detach_ready_event) {
            check_cuda(
                cudaStreamWaitEvent(stream_, slot.detach_ready_event, 0),
                "cudaStreamWaitEvent(external detach ready)");
        }
        prepare_input_frame(item, *input_frame);
        if (slot.slot_reusable_event) {
            check_cuda(
                cudaEventRecord(slot.slot_reusable_event, stream_),
                "cudaEventRecord(external slot reusable)");
            slot.slot_reusable_recorded = true;
        }
        sample.prepare_ms = ns_to_ms(elapsed_ns(prepare_start));

        NV_ENC_PIC_PARAMS pic_params = {NV_ENC_PIC_PARAMS_VER};
        pic_params.frameIdx = static_cast<uint32_t>(sample.encode_index & 0xffffffffu);
        pic_params.inputTimeStamp = item.desc.recording_frame_id;
        pic_params.inputDuration = 1;
        apply_forced_idr_after_prewarm(&pic_params);
        apply_importance_map(&pic_params);

        // The merger's pending-GOP budget covers work submitted to NVENC,
        // not descriptors waiting in this worker's separately bounded queue.
        // In particular, all-intra crop recording uses GOP=1; registering at
        // enqueue time made an ordinary queue burst look like unbounded
        // encoder output retention.
        if (merged_output_) {
            merged_output_->note_submitted(item.desc);
        }

        std::vector<std::vector<uint8_t>> packets;
        std::vector<uint64_t> output_timestamps;
        NvEncoderEncodeFrameTiming timing;
        uint64_t fetch_ns = 0;
        const auto encode_start = std::chrono::steady_clock::now();
        encoder_->EncodeFrame(
            packets,
            &pic_params,
            nullptr,
            &output_timestamps,
            &fetch_ns,
            &timing);
        sample.encode_total_ms = ns_to_ms(elapsed_ns(encode_start));
        sample.encode_picture_ms = ns_to_ms(timing.encode_picture_ns);
        sample.completion_wait_ms = ns_to_ms(timing.completion_wait_ns);
        sample.lock_bitstream_ms = ns_to_ms(timing.lock_bitstream_ns);
        sample.bitstream_copy_ms = ns_to_ms(timing.bitstream_copy_ns);
        sample.unlock_bitstream_ms = ns_to_ms(timing.unlock_bitstream_ns);
        sample.unmap_input_resource_ms = ns_to_ms(timing.unmap_input_resource_ns);
        sample.bitstream_fetch_ms = ns_to_ms(fetch_ns > 0 ? fetch_ns : timing.bitstream_fetch_ns);
        sample.output_packets = timing.output_packets;
        sample.output_bytes = timing.output_bytes;
        sample.returned_packets = static_cast<uint32_t>(packets.size());
        const auto slot_wait_start = std::chrono::steady_clock::now();
        wait_for_slot_reusable(item.slot_index);
        sample.slot_reuse_wait_ms = ns_to_ms(elapsed_ns(slot_wait_start));
        if (merged_output_) {
            merged_output_->submit_packets(packets, output_timestamps);
        }
        for (const auto& packet : packets) {
            sample.returned_bytes += packet.size();
            push_packet_to_outputs(packet, false);
        }
        if (bitstream_out_ && !bitstream_out_) {
            throw std::runtime_error("Failed while writing bitstream output");
        }
        if (encode_csv_) {
            write_encode_csv_row(encode_csv_, sample);
            if ((sample.encode_index % 60) == 0) {
                encode_csv_.flush();
            }
        }
        record_encode_sample(sample);
        write_frame_metadata(item.desc);
        frames_encoded_.fetch_add(1, std::memory_order_relaxed);
    }

    void flush_encoder()
    {
        if (!encoder_) {
            return;
        }
        std::vector<std::vector<uint8_t>> packets;
        std::vector<uint64_t> output_timestamps;
        NvEncoderEncodeFrameTiming timing;
        uint64_t fetch_ns = 0;
        encoder_->EndEncode(packets, nullptr, &output_timestamps, &fetch_ns, &timing);
        release_registered_sources(output_timestamps);
        release_all_registered_sources();
        if (merged_output_) {
            merged_output_->submit_packets(packets, output_timestamps);
        }
        for (const auto& packet : packets) {
            push_packet_to_outputs(packet, true);
        }
        if (bitstream_out_) {
            bitstream_out_.flush();
        }
        if (encode_csv_) {
            encode_csv_.flush();
        }
        finish_mp4_writer();
        finish_frame_metadata();
    }

    // Split harvest (options_.split_submit): drain every bitstream NVENC has
    // finished (output delay respected), release the sources, push packets.
    bool harvest_split_packets(bool output_delay)
    {
        if (!encoder_) {
            return false;
        }
        std::vector<std::vector<uint8_t>> packets;
        std::vector<uint64_t> output_timestamps;
        NvEncoderEncodeFrameTiming timing;
        uint64_t fetch_ns = 0;
        encoder_->HarvestEncodedPackets(
            packets,
            output_delay,
            nullptr,
            &output_timestamps,
            &fetch_ns,
            &timing);
        if (packets.empty()) {
            return false;
        }
        release_registered_sources(output_timestamps);
        if (merged_output_) {
            merged_output_->submit_packets(packets, output_timestamps);
        }
        for (const auto& packet : packets) {
            returned_bytes_ += packet.size();
            push_packet_to_outputs(packet, false);
        }
        returned_packets_ += packets.size();
        split_harvest_calls_++;
        split_harvest_packets_ += packets.size();
        lock_bitstream_samples_.observe(ns_to_ms(timing.lock_bitstream_ns));
        bitstream_fetch_samples_.observe(
            ns_to_ms(fetch_ns > 0 ? fetch_ns : timing.bitstream_fetch_ns));
        return true;
    }

    void run_split_harvest()
    {
        try {
            check_cuda(cudaSetDevice(options_.gpu_id), "cudaSetDevice(split harvest)");
            for (;;) {
                {
                    std::unique_lock<std::mutex> lock(harvest_mutex_);
                    harvest_cv_.wait(lock, [&]() { return harvest_stop_ || harvest_wake_; });
                    harvest_wake_ = false;
                    if (harvest_stop_) {
                        break;
                    }
                }
                while (harvest_split_packets(true)) {
                }
            }
            while (harvest_split_packets(true)) {
            }
        } catch (const std::exception& ex) {
            failed_.store(true, std::memory_order_release);
            std::cerr << "external_recorder_ipc_probe split harvest failed: "
                      << ex.what() << std::endl;
        }
    }

    void start_split_harvest()
    {
        if (!options_.split_submit || harvest_thread_.joinable()) {
            return;
        }
        harvest_thread_ = std::thread(&ExternalEncodeWorker::run_split_harvest, this);
    }

    void stop_split_harvest()
    {
        if (!harvest_thread_.joinable()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(harvest_mutex_);
            harvest_stop_ = true;
        }
        harvest_cv_.notify_all();
        harvest_thread_.join();
    }

    void run_direct_source()
    {
        start_split_harvest();
        try {
            while (true) {
                DirectSourceWorkItem item;
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    cv_.wait(lock, [&]() {
                        return stopping_ || (!direct_source_queue_.empty() &&
                            (direct_source_queue_.front().prewarm_only || direct_source_queue_.front().prewarm_peer_stage ||
                             direct_source_queue_.front().ack_ready));
                    });
                    if (direct_source_queue_.empty()) {
                        if (stopping_) {
                            break;
                        }
                        continue;
                    }
                    if (!direct_source_queue_.front().prewarm_only && !direct_source_queue_.front().prewarm_peer_stage &&
                        !direct_source_queue_.front().ack_ready) {
                        // Intake failed before ACK. Do not RELEASE or read that source.
                        break;
                    }
                    item = direct_source_queue_.front();
                    direct_source_queue_.pop_front();
                }
                if (item.prewarm_only) {
                    const auto prewarm_start = std::chrono::steady_clock::now();
                    initialize_encoder(item.desc, /*record_first_desc=*/false);
                    export_owner_push_slots(item.desc);
                    std::cout << "external_recorder_ipc_probe encoder prewarmed at hello in "
                              << ns_to_ms(elapsed_ns(prewarm_start)) << " ms ("
                              << item.desc.width << "x" << item.desc.height << ")" << std::endl;
                    // The hello descriptor is the only preparation-time item every
                    // shard of every recorder runs with width/height (the
                    // peer-stage item carries bytes only, and crop recorders have
                    // no peer-stage item), so the first-picture warm-up lives here.
                    try {
                        prewarm_first_picture(item.desc);
                    } catch (const std::exception& e) {
                        std::cerr << "external_recorder_ipc_probe prewarm first picture failed: " << e.what() << std::endl;
                    }
                    continue;
                }
                if (item.prewarm_peer_stage) {
                    try {
                        prewarm_early_peer_stage(item.desc, item.source_ptr);
                        std::cout << "external_recorder_ipc_probe peer-stage warm-up done on shard gpu_id=" << options_.gpu_id << std::endl;
                    } catch (const std::exception& e) {
                        std::cerr << "external_recorder_ipc_probe prewarm peer stage failed: " << e.what() << std::endl;
                    }
                    try {
                        prewarm_first_picture(item.desc);
                    } catch (const std::exception& e) {
                        std::cerr << "external_recorder_ipc_probe prewarm first picture failed: " << e.what() << std::endl;
                    }
                    finish_prepared_reply(item.prepared_reply);
                    continue;
                }
                if (!owner_slots_exported_) {
                    export_owner_push_slots(item.desc);
                }
                try {
                    encode_one_direct_source(item);
                } catch (...) {
                    quiesce_source_copy_after_failure(item);
                    (void)release_source_once(item);
                    throw;
                }
            }
            stop_split_harvest();
            flush_encoder();
            release_acknowledged_queued_sources();
            std::cout << "external_recorder_ipc_probe direct-source encoder complete"
                      << " encoded=" << frames_encoded()
                      << " dropped=" << frames_dropped()
                      << " split_submit=" << (options_.split_submit ? 1 : 0)
                      << " split_harvest_calls=" << split_harvest_calls_
                      << " split_harvest_packets=" << split_harvest_packets_
                      << " owner_staged_frames=" << owner_staged_frames_.load(std::memory_order_relaxed)
                      << " stagefree_sent=" << stagefree_sent_.load(std::memory_order_relaxed)
                      << " native_frames=" << native_frames_
                      << " native_update="
                      << (native_local_enabled_
                              ? (options_.native_local_kernel_ptx.empty() ? "copy" : "kernel")
                              : "none")
                      << " registered_frames=" << registered_source_frames_
                      << " registered_releases=" << registered_releases_sent_
                      << " registered_release_failures=" << registered_release_failures_
                      << " fallback_frames=" << registered_fallback_frames_
                      << " copy_fallback_frames=" << copy_fallback_frames_
                      << " phase_waits=" << phase_waits_
                      << " phase_clock_skips=" << phase_clock_skips_
                      << " early_stage_frames=" << early_stage_frames_
                      << " early_stage_exhausted=" << early_stage_exhausted_.load(std::memory_order_relaxed)
                      << " staging_buffers=" << staging_buffers_.size()
                      << std::endl;
        } catch (const std::exception& ex) {
            failed_.store(true, std::memory_order_release);
            std::cerr << "external_recorder_ipc_probe direct-source encoder failed: "
                      << ex.what() << std::endl;
            stop_split_harvest();
            // Retire every mapped/registered input before returning any lease
            // managed by registered_in_flight_. Queued acknowledged work was
            // never submitted and can be released after its early copy lands.
#ifdef ORANGE_NVENC_NATIVE_ARRAY_INPUT
            if (native_copy_stream_) { (void)cuStreamSynchronize(native_copy_stream_); }
#endif
            (void)quiesce_stage_stream();
            encoder_.reset();
            release_all_registered_sources();
            release_acknowledged_queued_sources();
        }
    }

    void run_direct_harvest()
    {
        try {
            while (true) {
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    cv_.wait(lock, [&]() {
                        return stopping_ || direct_harvest_wake_;
                    });
                    const bool stop_requested = stopping_;
                    direct_harvest_wake_ = false;
                    if (stop_requested) {
                        break;
                    }
                }
                while (harvest_direct_packets(true)) {
                }
            }
            while (harvest_direct_packets(true)) {
            }
            flush_encoder();
            std::cout << "external_recorder_ipc_probe direct-input encoder complete"
                      << " encoded=" << frames_encoded()
                      << " dropped=" << frames_dropped()
                      << std::endl;
        } catch (const std::exception& ex) {
            failed_.store(true, std::memory_order_release);
            std::cerr << "external_recorder_ipc_probe direct-input encoder failed: "
                      << ex.what() << std::endl;
        }
    }

    void run()
    {
        if (options_.direct_input_source && options_.deferred_source_release) {
            run_direct_source();
            return;
        }
        if (options_.direct_input_source) {
            run_direct_harvest();
            return;
        }
        try {
            while (true) {
                EncodeWorkItem item;
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    cv_.wait(lock, [&]() { return stopping_ || !queue_.empty(); });
                    if (queue_.empty()) {
                        if (stopping_) {
                            break;
                        }
                        continue;
                    }
                    item = queue_.front();
                    queue_.pop_front();
                }
                encode_one(item);
                release_slot(item.slot_index);
            }
            flush_encoder();
            std::cout << "external_recorder_ipc_probe encoder complete"
                      << " encoded=" << frames_encoded()
                      << " dropped=" << frames_dropped()
                      << std::endl;
        } catch (const std::exception& ex) {
            failed_.store(true, std::memory_order_release);
            std::cerr << "external_recorder_ipc_probe encoder failed: "
                      << ex.what() << std::endl;
        }
    }

    Options options_;
    MergedGopOutput* merged_output_ = nullptr;
    std::thread worker_;
    bool running_ = false;
    bool stopping_ = false;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<EncodeWorkItem> queue_;
    std::deque<DirectSourceWorkItem> direct_source_queue_;
    std::vector<DeviceSlot> slots_;
    std::vector<size_t> free_slots_;
    bool have_next_encode_time_ = false;
    std::chrono::steady_clock::time_point next_encode_time_;
    CUcontext cu_context_ = nullptr;
    cudaStream_t stream_ = nullptr;
    cudaStream_t copy_stream_ = nullptr;
    cudaEvent_t direct_input_ready_event_ = nullptr;
    std::unique_ptr<NvEncoderCuda> encoder_;
    // Registered-source mode: NVENC registration per distinct imported pool
    // pointer (wrapper-owned, unregistered at teardown) and the descriptors of
    // frames NVENC still holds, keyed by recording_frame_id (= inputTimeStamp).
    std::unordered_map<const void*, NV_ENC_REGISTERED_PTR> registered_sources_;
    std::unordered_map<uint64_t, FrameDescriptor> registered_in_flight_;
    std::mutex registered_mutex_;  // registered_in_flight_: submit thread inserts, harvest thread erases
    // Split submit/harvest thread state (options_.split_submit).
    std::thread harvest_thread_;
    std::mutex harvest_mutex_;
    std::condition_variable harvest_cv_;
    bool harvest_wake_ = false;
    bool harvest_stop_ = false;
    uint64_t split_harvest_calls_ = 0;
    uint64_t split_harvest_packets_ = 0;
    // Owner push slot bookkeeping (see export_owner_push_slots).
    std::unordered_set<size_t> owner_slot_indices_;
    bool owner_slots_exported_ = false;
    std::atomic<uint64_t> owner_staged_frames_{0};
    std::atomic<uint64_t> stagefree_sent_{0};
    uint64_t registered_source_frames_ = 0;
    uint64_t registered_releases_sent_ = 0;
    uint64_t registered_release_failures_ = 0;
    uint64_t registered_fallback_frames_ = 0;
    bool registered_fallback_logged_ = false;
    bool registered_mode_enabled_ = false;
    bool native_local_enabled_ = false;
    size_t native_storage_width_ = 0;  // array width and NVENC pitch, from initialize_native_surfaces
    uint64_t native_frames_ = 0;
#ifdef ORANGE_NVENC_NATIVE_ARRAY_INPUT
    struct NativeSurface {
        CUarray parent = nullptr;
        CUarray y = nullptr;
        CUarray uv = nullptr;
        CUsurfObject y_surface = 0;
        NV_ENC_REGISTERED_PTR registered = nullptr;
    };
    std::vector<NativeSurface> native_surfaces_;
    CUstream native_copy_stream_ = nullptr;
    CUevent native_copy_event_ = nullptr;
    CUmodule native_kernel_module_ = nullptr;
    CUfunction native_kernel_function_ = nullptr;
#endif
    bool early_stage_enabled_ = false;
    bool early_peer_prewarmed_ = false;
    bool first_picture_prewarmed_ = false;
    std::atomic<bool> force_idr_next_{false};
    bool external_slots_enabled_ = false;
    // Staging buffers (see acquire_staging_buffer_locked); shared between
    // the intake thread (early peer staging) and the encode thread.
    std::mutex staging_mutex_;
    std::vector<void*> staging_buffers_;
    std::vector<NV_ENC_REGISTERED_PTR> staging_registered_;
    std::vector<cudaEvent_t> staging_events_;
    std::vector<cudaEvent_t> staging_start_events_;
    cudaStream_t stage_stream_ = nullptr;  // early staging copies (intake thread)
    int stage_stream_device_ = -1;
    std::atomic<bool> peer_access_checked_{false};
    std::atomic<bool> push_peer_access_checked_{false};
    std::vector<uint32_t> staging_width_;
    std::vector<size_t> staging_free_;
    std::unordered_map<uint64_t, size_t> staging_in_flight_;
    uint64_t copy_fallback_frames_ = 0;
    uint64_t early_stage_frames_ = 0;
    uint64_t phase_waits_ = 0;
    uint64_t phase_clock_skips_ = 0;
    std::atomic<uint64_t> early_stage_exhausted_{0};
    std::unique_ptr<FFmpegWriter> mp4_writer_;
    std::ofstream bitstream_out_;
    std::ofstream encode_csv_;
    orange::external_recorder::FrameMetadataCsvWriter frame_metadata_;
    int64_t mp4_pts_counter_ = 0;
    uint64_t returned_packets_ = 0;
    uint64_t returned_bytes_ = 0;
    uint64_t raw_packets_ = 0;
    uint64_t raw_bytes_ = 0;
    orange::recording::PacketWriteStats mp4_packet_writes_;
    uint64_t flush_packets_ = 0;
    uint64_t flush_bytes_ = 0;
    bool mp4_queue_overflowed_ = false;
    uint64_t mp4_queue_overflow_events_ = 0;
    size_t mp4_peak_queued_packets_ = 0;
    size_t mp4_peak_queued_bytes_ = 0;
    FFmpegWriterLatencyStats writer_latency_;
    std::string resolved_mp4_keyframe_path_;
    BoundedLatencySamples enqueue_age_samples_;
    BoundedLatencySamples prepare_samples_;
    BoundedLatencySamples slot_reuse_wait_samples_;
    BoundedLatencySamples encode_total_samples_;
    BoundedLatencySamples encode_picture_samples_;
    BoundedLatencySamples lock_bitstream_samples_;
    BoundedLatencySamples bitstream_fetch_samples_;
    bool prewarmed_ = false;
    uint64_t prewarmed_slots_ = 0;
    double prewarm_ms_ = 0.0;
    bool prewarm_peer_copy_ = false;
    size_t peer_warm_slot_index_ = kInvalidSlot;
    bool direct_harvest_wake_ = false;
    int protocol_fd_ = -1;
    std::mutex* protocol_write_mutex_ = nullptr;
    std::atomic<uint64_t> frames_encoded_{0};
    std::atomic<uint64_t> frames_dropped_{0};
    std::atomic<uint64_t> source_releases_sent_{0};
    std::atomic<uint64_t> source_release_failures_{0};
    std::atomic<bool> failed_{false};
    orange::encoding::QpDeltaMap importance_map_;
    FrameDescriptor first_desc_;
    bool has_first_desc_ = false;
    FrameDescriptor last_desc_;
    bool has_last_desc_ = false;
};

std::vector<int> effective_shard_gpu_ids(const Options& options)
{
    if (!options.shard_gpu_ids.empty()) {
        return options.shard_gpu_ids;
    }
    return {options.gpu_id};
}

Options make_shard_options(const Options& base,
                           size_t shard_index,
                           size_t shard_count,
                           int gpu_id,
                           bool persist_shard_mp4)
{
    Options out = base;
    out.gpu_id = gpu_id;
    out.shard_id = static_cast<int>(shard_index);
    out.shard_count = shard_count;
    if (shard_count > 1) {
        out.routing_policy = "gop_modulo";
        const std::string suffix = shard_suffix(shard_index, gpu_id);
        out.encode_csv_path = add_suffix_to_path_stem(base.encode_csv_path, suffix);
        out.bitstream_out_path = add_suffix_to_path_stem(base.bitstream_out_path, suffix);
        out.mp4_out_path = add_suffix_to_path_stem(base.mp4_out_path, suffix);
        out.mp4_keyframe_path = add_suffix_to_path_stem(base.mp4_keyframe_path, suffix);
    }
    if (!persist_shard_mp4) {
        out.mp4_out_path.clear();
        out.mp4_keyframe_path.clear();
    }
    out.shard_gpu_ids.clear();
    return out;
}

void write_summary_json(const Options& options,
                        const std::string& session_id,
                        const std::string& stream_id,
                        uint64_t frames_received,
                        uint64_t acks_sent,
                        uint64_t detach_copied,
                        uint64_t opened_handles,
                        uint64_t encode_enqueued,
                        uint64_t encode_skipped,
                        uint64_t encode_dropped,
                        uint64_t encode_queue_high_water,
                        const BoundedLatencySamples& detach_total_samples,
                        const BoundedLatencySamples& detach_open_samples,
                        const BoundedLatencySamples& detach_copy_samples,
                        const EncodeSummary* encode_summary,
                        const std::vector<EncodeSummary>& shard_summaries,
                        const MergedOutputSummary* merged_summary,
                        const IpcProtocolState& protocol_state)
{
    if (options.summary_json_path.empty()) {
        return;
    }
    ensure_parent_directory(options.summary_json_path);
    std::ofstream out;
    {
        orange::ScopedFsuid fsuid_guard;
        (void)fsuid_guard;
        out.open(options.summary_json_path, std::ios::out | std::ios::trunc);
    }
    if (!out) {
        throw std::runtime_error("Failed to open summary JSON: " + options.summary_json_path);
    }

    const EncodeSummary empty_encode_summary;
    const EncodeSummary& enc = encode_summary ? *encode_summary : empty_encode_summary;
    const MergedOutputSummary empty_merged_summary;
    const MergedOutputSummary& merged =
        merged_summary ? *merged_summary : empty_merged_summary;
    const bool rolling_clips_authoritative = merged.rolling.enabled;
    const std::string output_mp4_path =
        rolling_clips_authoritative
            ? std::string()
            : (merged.enabled ? merged.mp4_path : enc.mp4_path);
    const std::string output_mp4_keyframe_path =
        rolling_clips_authoritative
            ? std::string()
            : (merged.enabled ? merged.mp4_keyframe_path : enc.mp4_keyframe_path);
    const orange::external_recorder::FrameMetadataSummary empty_frame_metadata;
    const orange::external_recorder::FrameMetadataSummary& frame_metadata =
        rolling_clips_authoritative
            ? empty_frame_metadata
            : (merged.enabled ? merged.frame_metadata : enc.frame_metadata);
    const std::string output_metadata_path = frame_metadata.path;
    const std::string representative_mp4_path =
        rolling_clips_authoritative && !merged.rolling.clips.empty()
            ? merged.rolling.clips.front().mp4_path
            : output_mp4_path;
    const std::string metadata_camera_serial =
        merged.enabled && !merged.camera_serial.empty()
            ? merged.camera_serial
            : (!enc.camera_serial.empty() ? enc.camera_serial : stream_id);
    const std::string metadata_stream_id =
        !stream_id.empty()
            ? stream_id
            : (merged.enabled && !merged.stream_id.empty() ? merged.stream_id : enc.stream_id);
    const int metadata_width =
        merged.enabled && merged.width > 0 ? merged.width : enc.width;
    const int metadata_height =
        merged.enabled && merged.height > 0 ? merged.height : enc.height;
    const int metadata_source_gpu_id =
        merged.enabled && merged.source_gpu_id >= 0
            ? merged.source_gpu_id
            : enc.source_gpu_id;
    const int metadata_encode_gpu_id = enc.assigned_gpu_id;
    const VideoEncodeProfile video_metadata_profile =
        build_external_video_encode_profile(
            options,
            metadata_camera_serial,
            metadata_width,
            metadata_height,
            metadata_source_gpu_id,
            metadata_encode_gpu_id);
    const uint64_t aggregate_payload_bytes = merged.enabled
        ? merged.packet_writes.bytes_written
        : enc.returned_bytes;
    uint64_t aggregate_container_bytes = 0;
    if (rolling_clips_authoritative) {
        for (const RollingClipOutputSummary& clip : merged.rolling.clips) {
            aggregate_container_bytes += file_size_or_zero(clip.mp4_path);
        }
    } else {
        aggregate_container_bytes = file_size_or_zero(output_mp4_path);
    }
    const nlohmann::json aggregate_encoding_budget =
        external_recording_encoding_budget_json(
            options,
            metadata_width,
            metadata_height,
            enc.frames_encoded,
            aggregate_payload_bytes,
            aggregate_container_bytes,
            merged.enabled
                ? "external_recorder.merged_output.bytes_written"
                : "external_recorder.external_encode.returned_bytes",
            rolling_clips_authoritative
                ? "sum_of_authoritative_rolling_clip_mp4_file_sizes"
                : "authoritative_mp4_file_size");
    const bool mp4_metadata_supplied =
        options.encode && !representative_mp4_path.empty();
    const nlohmann::json video_metadata =
        build_video_metadata_json(
            video_metadata_profile,
            representative_mp4_path,
            metadata_stream_id,
            mp4_metadata_supplied,
            mp4_metadata_supplied,
            mp4_metadata_supplied
                ? "metadata tags supplied to MP4 writer"
                : "MP4 metadata was not attempted for this recorder run");
    out << std::fixed << std::setprecision(6);
    out << "{\n";
    out << "  \"schema_id\": \"orange.external_recorder.summary\",\n";
    out << "  \"schema_version\": 2,\n";
    out << "  \"tool\": \"external_recorder_ipc_probe\",\n";
    out << "  \"session_id\": \"" << json_escape(session_id) << "\",\n";
    out << "  \"stream_id\": \"" << json_escape(stream_id) << "\",\n";
    out << "  \"stream_kind\": \"" << json_escape(options.stream_kind) << "\",\n";
    out << "  \"output_kind\": \"" << json_escape(options.output_kind) << "\",\n";
    out << "  \"socket_path\": \"" << json_escape(options.socket_path) << "\",\n";
    out << "  \"gpu_id\": " << options.gpu_id << ",\n";
    out << "  \"assigned_gpu_id\": " << enc.assigned_gpu_id << ",\n";
    out << "  \"assigned_shard_id\": " << enc.assigned_shard_id << ",\n";
    out << "  \"routing_policy\": \"" << json_escape(options.routing_policy) << "\",\n";
    out << "  \"shard_count\": " << shard_summaries.size() << ",\n";
    out << "  \"encode\": " << (options.encode ? "true" : "false") << ",\n";
    out << "  \"direct_input_source\": "
        << (options.direct_input_source ? "true" : "false") << ",\n";
    out << "  \"deferred_source_release\": "
        << (options.deferred_source_release ? "true" : "false") << ",\n";
    out << "  \"registered_source\": "
        << (options.registered_source ? "true" : "false") << ",\n";
    out << "  \"split_submit\": "
        << (options.split_submit ? "true" : "false") << ",\n";
    out << "  \"preserve_shard_mp4s\": "
        << (options.preserve_shard_mp4s ? "true" : "false") << ",\n";
    out << "  \"authoritative_video_output\": {\n";
    out << "    \"mode\": \""
        << (rolling_clips_authoritative ? "rolling_clips" : "single_mp4")
        << "\",\n";
    out << "    \"session_mp4_written\": "
        << (merged.enabled || (!merged.coordinator_enabled && !enc.mp4_path.empty())
                ? "true" : "false")
        << ",\n";
    out << "    \"frame_metadata_written\": "
        << (!output_metadata_path.empty() && frame_metadata.rows_written > 0
                ? "true" : "false")
        << ",\n";
    out << "    \"shard_mp4s_requested\": "
        << (options.preserve_shard_mp4s ? "true" : "false") << "\n";
    out << "  },\n";
    write_ipc_protocol_json(out, protocol_state, "  ");
    out << ",\n";
    out << "  \"codec\": \"" << json_escape(options.codec) << "\",\n";
    out << "  \"preset\": \"" << json_escape(options.preset) << "\",\n";
    out << "  \"tuning\": \"" << json_escape(options.tuning) << "\",\n";
    out << "  \"rate_control_mode\": \"" << json_escape(options.rate_control_mode) << "\",\n";
    out << "  \"quality_value\": " << options.quality_value << ",\n";
    out << "  \"rate_control\": "
        << json_dump_for_inline_value(rate_control_summary_json(options), "  ")
        << ",\n";
    out << "  \"fps\": " << options.fps << ",\n";
    out << "  \"resolved_gop_length\": " << encoder_resolved_gop_length(options) << ",\n";
    out << "  \"routing_gop_period\": " << options.gop << ",\n";
    {
        const orange::media_digest::ReceiptCounters receipts = options.content_digest_hasher
            ? options.content_digest_hasher->counters()
            : orange::media_digest::ReceiptCounters{};
        out << "  \"content_digest_receipts\": {"
            << "\"enabled\": " << (options.content_digest_receipts ? "true" : "false")
            << ", \"requested\": " << receipts.requested
            << ", \"written\": " << receipts.written
            << ", \"abandoned\": " << receipts.abandoned
            << ", \"failed\": " << receipts.failed
            << ", \"queue_capacity\": " << options.content_digest_queue_capacity
            << ", \"finish_wait_ms\": " << options.content_digest_finish_wait_ms
            << "},\n";
    }
    out << "  \"recording_config_fingerprint_scope\": \""
        << orange::external_recorder::ipc::kRecordingConfigFingerprintScope
        << "\",\n";
    out << "  \"recording_config_fingerprint\": \""
        << orange::external_recorder::ipc::build_recording_config_fingerprint(
               static_cast<int>(options.fps),
               static_cast<int>(options.gop))
        << "\",\n";
    out << "  \"max_pending_gops\": " << options.max_pending_gops << ",\n";
    out << "  \"max_pending_bytes\": " << options.max_pending_bytes << ",\n";
    out << "  \"max_pending_frontier_age_ms\": "
        << options.max_pending_frontier_age_ms << ",\n";
    out << "  \"max_writer_queue_packets\": "
        << options.max_writer_queue_packets << ",\n";
    out << "  \"max_writer_queue_bytes\": "
        << options.max_writer_queue_bytes << ",\n";
    out << "  \"encode_max_fps\": " << options.encode_max_fps << ",\n";
    out << "  \"encode_queue_depth\": " << options.encode_queue_depth << ",\n";
    out << "  \"encode_prewarm_slots\": " << options.encode_prewarm_slots << ",\n";
    out << "  \"encode_prewarm_bytes\": " << options.encode_prewarm_bytes << ",\n";
    out << "  \"encode_prewarm_peer_copy\": "
        << (options.encode_prewarm_peer_copy ? "true" : "false") << ",\n";
    out << "  \"importance_map\": "
        << json_dump_for_inline_value(
               importance_map_summary_json(
                   options, enc.importance_map, shard_summaries),
               "  ")
        << ",\n";
    out << "  \"recording_control\": {\n";
    out << "    \"record_for_seconds\": " << options.record_for_seconds << ",\n";
    out << "    \"clip_seconds\": " << options.clip_seconds << "\n";
    out << "  },\n";
    write_duration_safety_limit_json(out, options, "  ");
    out << ",\n";
    out << "  \"rollover\": {\n";
    out << "    \"requested\": " << (options.clip_seconds > 0 ? "true" : "false") << ",\n";
    out << "    \"status\": \""
        << (options.clip_seconds > 0 ? "completed" : "not_requested") << "\",\n";
    out << "    \"implementation\": \""
        << (options.clip_seconds > 0
                ? "external_recorder_gop_boundary_writer_rotation"
                : "none") << "\",\n";
    out << "    \"seamless_writer_switch\": "
        << (options.clip_seconds > 0 ? "true" : "false") << ",\n";
    out << "    \"records_during_rollover\": "
        << (options.clip_seconds > 0 ? "true" : "false") << ",\n";
    out << "    \"boundary\": \"gop_first_recording_frame_id\"\n";
    out << "  },\n";
    out << "  \"frames_received\": " << frames_received << ",\n";
    out << "  \"acks_sent\": " << acks_sent << ",\n";
    out << "  \"detach_copied\": " << detach_copied << ",\n";
    out << "  \"opened_handles\": " << opened_handles << ",\n";
    out << "  \"encode_enqueued\": " << encode_enqueued << ",\n";
    out << "  \"encode_skipped\": " << encode_skipped << ",\n";
    out << "  \"encode_dropped\": " << encode_dropped << ",\n";
    out << "  \"encode_queue_high_water\": " << encode_queue_high_water << ",\n";
    out << "  \"frames_encoded\": " << enc.frames_encoded << ",\n";
    out << "  \"native_local_requested\": " << (options.native_local_input ? "true" : "false") << ",\n";
    out << "  \"native_update_requested\": ";
    if (options.native_local_input) {
        out << "\""
            << (options.native_local_kernel_ptx.empty() ? "copy" : "kernel")
            << "\",\n";
    } else {
        out << "null,\n";
    }
    out << "  \"native_update\": ";
    if (enc.native_local_resolved) {
        out << "\"" << json_escape(enc.native_update) << "\",\n";
    } else {
        out << "null,\n";
    }
    out << "  \"native_source_release_boundary\": ";
    if (enc.native_local_resolved) {
        out << "\"" << json_escape(enc.native_source_release_boundary) << "\",\n";
    } else {
        out << "null,\n";
    }
    out << "  \"native_frames\": " << enc.native_frames << ",\n";
    out << "  \"encoding_budget\": "
        << json_dump_for_inline_value(aggregate_encoding_budget, "  ")
        << ",\n";
    out << "  \"frame_metadata\": {\n";
    out << "    \"path\": \"" << json_escape(output_metadata_path) << "\",\n";
    out << "    \"rows_written\": " << frame_metadata.rows_written << ",\n";
    out << "    \"first_recording_frame_id\": "
        << frame_metadata.first_recording_frame_id << ",\n";
    out << "    \"last_recording_frame_id\": "
        << frame_metadata.last_recording_frame_id << ",\n";
    out << "    \"recording_frame_id_gaps\": "
        << frame_metadata.recording_frame_id_gaps << ",\n";
    out << "    \"zero_camera_timestamp_rows\": "
        << frame_metadata.zero_camera_timestamp_rows << ",\n";
    out << "    \"zero_system_timestamp_rows\": "
        << frame_metadata.zero_system_timestamp_rows << "\n";
    out << "  },\n";
    out << "  \"frame_identity_proof\": "
        << json_dump_for_inline_value(
               frame_identity_proof_json(
                   merged, enc, encode_skipped, encode_dropped),
               "  ")
        << ",\n";
    out << "  \"worker_failed\": " << ((enc.failed || merged.failed) ? "true" : "false") << ",\n";
    out << "  \"external_encode\": {\n";
    out << "    \"frames_dropped\": " << enc.frames_dropped << ",\n";
    out << "    \"source_releases_sent\": " << enc.source_releases_sent << ",\n";
    out << "    \"source_release_failures\": " << enc.source_release_failures << ",\n";
    out << "    \"returned_packets\": " << enc.returned_packets << ",\n";
    out << "    \"returned_bytes\": " << enc.returned_bytes << ",\n";
    out << "    \"raw_packets\": " << enc.raw_packets << ",\n";
    out << "    \"raw_bytes\": " << enc.raw_bytes << ",\n";
    out << "    \"mp4_packets\": " << enc.mp4_packet_writes.packets_written << ",\n";
    out << "    \"mp4_bytes\": " << enc.mp4_packet_writes.bytes_written << ",\n";
    out << "    \"mp4_packet_submissions_accepted\": "
        << enc.mp4_packet_writes.submissions_accepted << ",\n";
    out << "    \"mp4_packet_submissions_rejected\": "
        << enc.mp4_packet_writes.submissions_rejected << ",\n";
    out << "    \"mp4_packet_write_attempts\": "
        << enc.mp4_packet_writes.write_attempts << ",\n";
    out << "    \"mp4_packet_write_failures\": "
        << enc.mp4_packet_writes.write_failures << ",\n";
    out << "    \"mp4_first_packet_write_error_code\": ";
    if (enc.mp4_packet_writes.first_write_error_code == 0) {
        out << "null,\n";
    } else {
        out << enc.mp4_packet_writes.first_write_error_code << ",\n";
    }
    out << "    \"flush_packets\": " << enc.flush_packets << ",\n";
    out << "    \"flush_bytes\": " << enc.flush_bytes << ",\n";
    out << "    \"enqueue_age_p95_ms\": " << enc.enqueue_age_p95_ms << ",\n";
    out << "    \"prepare_p95_ms\": " << enc.prepare_p95_ms << ",\n";
    out << "    \"slot_reuse_wait_p95_ms\": " << enc.slot_reuse_wait_p95_ms << ",\n";
    out << "    \"encode_total_p95_ms\": " << enc.encode_total_p95_ms << ",\n";
    out << "    \"encode_picture_p95_ms\": " << enc.encode_picture_p95_ms << ",\n";
    out << "    \"lock_bitstream_p95_ms\": " << enc.lock_bitstream_p95_ms << ",\n";
    out << "    \"bitstream_fetch_p95_ms\": " << enc.bitstream_fetch_p95_ms << ",\n";
    out << "    \"mp4_push_mean_ms\": " << enc.mp4_push_mean_ms << ",\n";
    out << "    \"mp4_push_max_ms\": " << enc.mp4_push_max_ms << ",\n";
    out << "    \"mp4_write_mean_ms\": " << enc.mp4_write_mean_ms << ",\n";
    out << "    \"mp4_write_max_ms\": " << enc.mp4_write_max_ms << ",\n";
    out << "    \"latency_sampling\": {\n";
    out << "      \"policy\": \"deterministic_reservoir\",\n";
    out << "      \"observed\": " << enc.latency_samples_observed << ",\n";
    out << "      \"retained\": " << enc.latency_samples_retained << ",\n";
    out << "      \"capacity\": " << enc.latency_sample_capacity << "\n";
    out << "    },\n";
    out << "    \"prewarm_slots\": " << enc.prewarm_slots << ",\n";
    out << "    \"prewarm_ms\": " << enc.prewarm_ms << ",\n";
    out << "    \"prewarm_peer_copy\": " << (enc.prewarm_peer_copy ? "true" : "false") << ",\n";
    out << "    \"mp4_queue_overflowed\": " << (enc.mp4_queue_overflowed ? "true" : "false") << ",\n";
    out << "    \"mp4_queue_overflow_events\": " << enc.mp4_queue_overflow_events << ",\n";
    out << "    \"mp4_peak_queued_packets\": " << enc.mp4_peak_queued_packets << ",\n";
    out << "    \"mp4_peak_queued_bytes\": " << enc.mp4_peak_queued_bytes << "\n";
    out << "  },\n";
    out << "  \"external_encode_shards\": [\n";
    for (size_t i = 0; i < shard_summaries.size(); ++i) {
        const EncodeSummary& shard = shard_summaries[i];
        out << "    {\n";
        out << "      \"assigned_gpu_id\": " << shard.assigned_gpu_id << ",\n";
        out << "      \"assigned_shard_id\": " << shard.assigned_shard_id << ",\n";
        out << "      \"routing_policy\": \"" << json_escape(shard.routing_policy) << "\",\n";
        out << "      \"frames_encoded\": " << shard.frames_encoded << ",\n";
        out << "      \"native_local_requested\": " << (shard.native_local_requested ? "true" : "false") << ",\n";
        out << "      \"input_backend\": \"" << (shard.native_local_resolved ? "native_nv12_array" : "linear") << "\",\n";
        out << "      \"native_update\": ";
        if (shard.native_local_resolved) {
            out << "\"" << json_escape(shard.native_update) << "\",\n";
        } else {
            out << "null,\n";
        }
        out << "      \"native_frames\": " << shard.native_frames << ",\n";
        out << "      \"native_source_release_boundary\": ";
        if (shard.native_local_resolved) {
            out << "\"" << json_escape(shard.native_source_release_boundary) << "\",\n";
        } else {
            out << "null,\n";
        }
        out << "      \"frames_dropped\": " << shard.frames_dropped << ",\n";
        out << "      \"source_releases_sent\": " << shard.source_releases_sent << ",\n";
        out << "      \"source_release_failures\": " << shard.source_release_failures << ",\n";
        out << "      \"returned_packets\": " << shard.returned_packets << ",\n";
        out << "      \"returned_bytes\": " << shard.returned_bytes << ",\n";
        out << "      \"mp4_packets\": " << shard.mp4_packet_writes.packets_written << ",\n";
        out << "      \"mp4_bytes\": " << shard.mp4_packet_writes.bytes_written << ",\n";
        out << "      \"mp4_packet_submissions_accepted\": "
            << shard.mp4_packet_writes.submissions_accepted << ",\n";
        out << "      \"mp4_packet_submissions_rejected\": "
            << shard.mp4_packet_writes.submissions_rejected << ",\n";
        out << "      \"mp4_packet_write_attempts\": "
            << shard.mp4_packet_writes.write_attempts << ",\n";
        out << "      \"mp4_packet_write_failures\": "
            << shard.mp4_packet_writes.write_failures << ",\n";
        out << "      \"mp4_first_packet_write_error_code\": ";
        if (shard.mp4_packet_writes.first_write_error_code == 0) {
            out << "null,\n";
        } else {
            out << shard.mp4_packet_writes.first_write_error_code << ",\n";
        }
        out << "      \"slot_reuse_wait_p95_ms\": " << shard.slot_reuse_wait_p95_ms << ",\n";
        out << "      \"encode_total_p95_ms\": " << shard.encode_total_p95_ms << ",\n";
        out << "      \"encode_picture_p95_ms\": " << shard.encode_picture_p95_ms << ",\n";
        out << "      \"lock_bitstream_p95_ms\": " << shard.lock_bitstream_p95_ms << ",\n";
        out << "      \"prewarm_slots\": " << shard.prewarm_slots << ",\n";
        out << "      \"prewarm_ms\": " << shard.prewarm_ms << ",\n";
        out << "      \"prewarm_peer_copy\": "
            << (shard.prewarm_peer_copy ? "true" : "false") << ",\n";
        out << "      \"importance_map_enabled\": "
            << (shard.importance_map.enabled() ? "true" : "false") << ",\n";
        out << "      \"importance_map_checksum\": \""
            << json_escape(shard.importance_map.checksum) << "\",\n";
        out << "      \"worker_failed\": " << (shard.failed ? "true" : "false") << ",\n";
        out << "      \"mp4_queue_overflowed\": "
            << (shard.mp4_queue_overflowed ? "true" : "false") << ",\n";
        out << "      \"mp4_queue_overflow_events\": "
            << shard.mp4_queue_overflow_events << ",\n";
        out << "      \"mp4_peak_queued_packets\": "
            << shard.mp4_peak_queued_packets << ",\n";
        out << "      \"mp4_peak_queued_bytes\": "
            << shard.mp4_peak_queued_bytes << ",\n";
        out << "      \"latency_sampling\": {\n";
        out << "        \"policy\": \"deterministic_reservoir\",\n";
        out << "        \"observed\": " << shard.latency_samples_observed << ",\n";
        out << "        \"retained\": " << shard.latency_samples_retained << ",\n";
        out << "        \"capacity\": " << shard.latency_sample_capacity << "\n";
        out << "      },\n";
        out << "      \"encode_csv\": \"" << json_escape(shard.encode_csv_path) << "\",\n";
        out << "      \"raw_bitstream\": \"" << json_escape(shard.bitstream_out_path) << "\",\n";
        out << "      \"mp4\": \"" << json_escape(shard.mp4_path) << "\",\n";
        out << "      \"mp4_keyframe\": \"" << json_escape(shard.mp4_keyframe_path) << "\",\n";
        out << "      \"mp4_retention\": {\n";
        out << "        \"status\": \"" << json_escape(shard.mp4_retention_status) << "\",\n";
        out << "        \"retained\": " << (shard.mp4_retained ? "true" : "false") << ",\n";
        out << "        \"removed_after_merge\": "
            << (shard.mp4_removed_after_merge ? "true" : "false") << ",\n";
        out << "        \"error_message\": \""
            << json_escape(shard.mp4_retention_error) << "\"\n";
        out << "      }\n";
        out << "    }" << (i + 1 < shard_summaries.size() ? "," : "") << "\n";
    }
    out << "  ],\n";
    out << "  \"merged_output\": {\n";
    out << "    \"coordinator_enabled\": "
        << (merged.coordinator_enabled ? "true" : "false") << ",\n";
    out << "    \"enabled\": " << (merged.enabled ? "true" : "false") << ",\n";
    out << "    \"failed\": " << (merged.failed ? "true" : "false") << ",\n";
    out << "    \"packets_written\": " << merged.packet_writes.packets_written << ",\n";
    out << "    \"bytes_written\": " << merged.packet_writes.bytes_written << ",\n";
    out << "    \"packet_submissions_accepted\": "
        << merged.packet_writes.submissions_accepted << ",\n";
    out << "    \"packet_submissions_rejected\": "
        << merged.packet_writes.submissions_rejected << ",\n";
    out << "    \"packet_write_attempts\": "
        << merged.packet_writes.write_attempts << ",\n";
    out << "    \"packet_write_failures\": "
        << merged.packet_writes.write_failures << ",\n";
    out << "    \"first_packet_write_error_code\": ";
    if (merged.packet_writes.first_write_error_code == 0) {
        out << "null,\n";
    } else {
        out << merged.packet_writes.first_write_error_code << ",\n";
    }
    out << "    \"gops_released\": " << merged.gops_released << ",\n";
    out << "    \"frame_identities_submitted\": "
        << merged.frame_identities_submitted << ",\n";
    out << "    \"frame_identities_returned\": "
        << merged.frame_identities_returned << ",\n";
    out << "    \"frame_identity_mismatches\": "
        << merged.frame_identity_mismatches << ",\n";
    out << "    \"outstanding_frame_identities\": "
        << merged.outstanding_frame_identities << ",\n";
    out << "    \"pending_gops\": " << merged.pending_gops << ",\n";
    out << "    \"pending_bytes\": " << merged.pending_bytes << ",\n";
    out << "    \"peak_pending_gops\": " << merged.peak_pending_gops << ",\n";
    out << "    \"peak_pending_bytes\": " << merged.peak_pending_bytes << ",\n";
    out << "    \"frontier_age_ms\": " << merged.frontier_age_ms << ",\n";
    out << "    \"peak_frontier_age_ms\": "
        << merged.peak_frontier_age_ms << ",\n";
    out << "    \"mp4_queue_overflowed\": " << (merged.mp4_queue_overflowed ? "true" : "false") << ",\n";
    out << "    \"mp4_queue_overflow_events\": " << merged.mp4_queue_overflow_events << ",\n";
    out << "    \"mp4_queued_packets\": " << merged.mp4_queued_packets << ",\n";
    out << "    \"mp4_queued_bytes\": " << merged.mp4_queued_bytes << ",\n";
    out << "    \"mp4_peak_queued_packets\": " << merged.mp4_peak_queued_packets << ",\n";
    out << "    \"mp4_peak_queued_bytes\": " << merged.mp4_peak_queued_bytes << ",\n";
    out << "    \"rolling_mp4_queue_overflowed\": "
        << (merged.rolling_mp4_queue_overflowed ? "true" : "false") << ",\n";
    out << "    \"rolling_mp4_queue_overflow_events\": "
        << merged.rolling_mp4_queue_overflow_events << ",\n";
    out << "    \"rolling_mp4_queued_packets\": "
        << merged.rolling_mp4_queued_packets << ",\n";
    out << "    \"rolling_mp4_queued_bytes\": "
        << merged.rolling_mp4_queued_bytes << ",\n";
    out << "    \"rolling_mp4_peak_queued_packets\": "
        << merged.rolling_mp4_peak_queued_packets << ",\n";
    out << "    \"rolling_mp4_peak_queued_bytes\": "
        << merged.rolling_mp4_peak_queued_bytes << ",\n";
    out << "    \"mp4_push_mean_ms\": " << merged.mp4_push_mean_ms << ",\n";
    out << "    \"mp4_push_max_ms\": " << merged.mp4_push_max_ms << ",\n";
    out << "    \"mp4_write_mean_ms\": " << merged.mp4_write_mean_ms << ",\n";
    out << "    \"mp4_write_max_ms\": " << merged.mp4_write_max_ms << ",\n";
    out << "    \"mp4\": \"" << json_escape(merged.mp4_path) << "\",\n";
    out << "    \"mp4_keyframe\": \"" << json_escape(merged.mp4_keyframe_path) << "\",\n";
    out << "    \"metadata\": \""
        << json_escape(merged.frame_metadata.path) << "\",\n";
    out << "    \"metadata_rows\": "
        << merged.frame_metadata.rows_written << ",\n";
    out << "    \"metadata_recording_frame_id_gaps\": "
        << merged.frame_metadata.recording_frame_id_gaps << ",\n";
    out << "    \"error_message\": \"" << json_escape(merged.error_message) << "\"\n";
    out << "  },\n";
    out << "  \"rolling_output\": {\n";
    out << "    \"enabled\": " << (merged.rolling.enabled ? "true" : "false") << ",\n";
    out << "    \"implementation\": \"" << json_escape(merged.rolling.implementation) << "\",\n";
    out << "    \"record_for_seconds\": " << merged.rolling.record_for_seconds << ",\n";
    out << "    \"clip_seconds\": " << merged.rolling.clip_seconds << ",\n";
    out << "    \"clip_span_frames\": " << merged.rolling.clip_span_frames << ",\n";
    out << "    \"clip_span_gops\": " << merged.rolling.clip_span_gops << ",\n";
    out << "    \"target_frame_count\": " << merged.rolling.target_frame_count << ",\n";
    out << "    \"terminal_tail_coalesce_frames\": "
        << merged.rolling.terminal_tail_coalesce_frames << ",\n";
    out << "    \"terminal_tail_coalesced_frames\": "
        << merged.rolling.terminal_tail_coalesced_frames << ",\n";
    out << "    \"clip_count\": " << merged.rolling.clips.size() << ",\n";
    out << "    \"clips\": [\n";
    for (size_t i = 0; i < merged.rolling.clips.size(); ++i) {
        const RollingClipOutputSummary& clip = merged.rolling.clips[i];
        out << "      {\n";
        out << "        \"clip_index\": " << clip.clip_index << ",\n";
        out << "        \"clip_id\": \"" << json_escape(clip.clip_id) << "\",\n";
        out << "        \"directory\": \"" << json_escape(clip.directory) << "\",\n";
        out << "        \"mp4\": \"" << json_escape(clip.mp4_path) << "\",\n";
        out << "        \"metadata\": \"" << json_escape(clip.metadata_path) << "\",\n";
        out << "        \"keyframes\": \"" << json_escape(clip.keyframe_path) << "\",\n";
        out << "        \"first_recording_frame_id\": "
            << clip.first_recording_frame_id << ",\n";
        out << "        \"last_recording_frame_id\": "
            << clip.last_recording_frame_id << ",\n";
        out << "        \"recording_frame_id_gaps\": "
            << clip.recording_frame_id_gaps << ",\n";
        out << "        \"frame_count\": " << clip.frame_count << ",\n";
        out << "        \"packets_written\": " << clip.packet_writes.packets_written << ",\n";
        out << "        \"bytes_written\": " << clip.packet_writes.bytes_written << ",\n";
        out << "        \"packet_submissions_accepted\": "
            << clip.packet_writes.submissions_accepted << ",\n";
        out << "        \"packet_submissions_rejected\": "
            << clip.packet_writes.submissions_rejected << ",\n";
        out << "        \"packet_write_attempts\": "
            << clip.packet_writes.write_attempts << ",\n";
        out << "        \"packet_write_failures\": "
            << clip.packet_writes.write_failures << ",\n";
        out << "        \"first_packet_write_error_code\": ";
        if (clip.packet_writes.first_write_error_code == 0) {
            out << "null,\n";
        } else {
            out << clip.packet_writes.first_write_error_code << ",\n";
        }
        out << "        \"encoding_budget\": "
            << json_dump_for_inline_value(
                   external_recording_encoding_budget_json(
                       options,
                       metadata_width,
                       metadata_height,
                       clip.frame_count,
                       clip.packet_writes.bytes_written,
                       file_size_or_zero(clip.mp4_path),
                       "external_recorder.rolling_output.clips[].bytes_written",
                       "authoritative_rolling_clip_mp4_file_size"),
                   "        ")
            << ",\n";
        out << "        \"gops_released\": " << clip.gops_released << ",\n";
        out << "        \"failed\": " << (clip.failed ? "true" : "false") << ",\n";
        out << "        \"file_sizes\": {\n";
        out << "          \"mp4_bytes\": " << file_size_or_zero(clip.mp4_path) << ",\n";
        out << "          \"metadata_bytes\": " << file_size_or_zero(clip.metadata_path) << ",\n";
        out << "          \"keyframe_bytes\": " << file_size_or_zero(clip.keyframe_path) << "\n";
        out << "        }\n";
        out << "      }" << (i + 1 < merged.rolling.clips.size() ? "," : "") << "\n";
    }
    out << "    ]\n";
    out << "  },\n";
    out << "  \"detach_timing\": {\n";
    out << "    \"total_p95_ms\": " << detach_total_samples.percentile(95.0) << ",\n";
    out << "    \"open_handle_p95_ms\": " << detach_open_samples.percentile(95.0) << ",\n";
    out << "    \"copy_p95_ms\": " << detach_copy_samples.percentile(95.0) << ",\n";
    out << "    \"sampling\": {\n";
    out << "      \"policy\": \"deterministic_reservoir\",\n";
    out << "      \"observed\": " << detach_total_samples.observed_count() << ",\n";
    out << "      \"retained\": " << detach_total_samples.retained_count() << ",\n";
    out << "      \"capacity\": " << detach_total_samples.capacity() << "\n";
    out << "    }\n";
    out << "  },\n";
    out << "  \"outputs\": {\n";
    out << "    \"detach_csv\": \"" << json_escape(options.csv_path) << "\",\n";
    out << "    \"encode_csv\": \"" << json_escape(options.encode_csv_path) << "\",\n";
    out << "    \"gop_routing_csv\": \"" << json_escape(options.gop_routing_csv_path) << "\",\n";
    out << "    \"raw_bitstream\": \"" << json_escape(options.bitstream_out_path) << "\",\n";
    out << "    \"mp4\": \"" << json_escape(output_mp4_path) << "\",\n";
    out << "    \"mp4_keyframe\": \"" << json_escape(output_mp4_keyframe_path) << "\",\n";
    out << "    \"metadata\": \"" << json_escape(output_metadata_path) << "\"\n";
    out << "  },\n";
    out << "  \"output_file_sizes\": {\n";
    out << "    \"detach_csv_bytes\": " << file_size_or_zero(options.csv_path) << ",\n";
    out << "    \"encode_csv_bytes\": " << file_size_or_zero(options.encode_csv_path) << ",\n";
    out << "    \"gop_routing_csv_bytes\": " << file_size_or_zero(options.gop_routing_csv_path) << ",\n";
    out << "    \"raw_bitstream_bytes\": " << file_size_or_zero(options.bitstream_out_path) << ",\n";
    out << "    \"mp4_bytes\": " << file_size_or_zero(output_mp4_path) << ",\n";
    out << "    \"mp4_keyframe_bytes\": " << file_size_or_zero(output_mp4_keyframe_path) << ",\n";
    out << "    \"metadata_bytes\": " << file_size_or_zero(output_metadata_path) << "\n";
    out << "  },\n";
    out << "  \"video_metadata\": "
        << json_dump_for_inline_value(video_metadata, "  ")
        << ",\n";
    const ProcessMemorySnapshot process_memory = collect_process_memory_snapshot();
    out << "  \"process_memory\": {\n";
    out << "    \"rss_kib\": " << process_memory.rss_kib << ",\n";
    out << "    \"peak_rss_kib\": " << process_memory.peak_rss_kib << "\n";
    out << "  },\n";
    const StoragePreflightSnapshot storage = collect_storage_preflight(options);
    write_storage_preflight_json(out, storage, "  ");
    out << "\n";
    out << "}\n";
}

}  // namespace

namespace {

// Offline grey outside the box: walks the recording's crop_meta.csv from its
// first row, so the rule's state at the first input frame is what it would have
// been in the recording, and fills each input frame before it is encoded.
class OfflineOutsideFill {
public:
    explicit OfflineOutsideFill(const Options& options)
        : width_(static_cast<int>(options.offline_width)),
          height_(static_cast<int>(options.offline_height)),
          meta_path_(options.offline_crop_meta),
          summary_path_(options.offline_reencode_output + ".kept_region_summary.json")
    {
        namespace kr = orange::crop_kept_region;
        orange::ScopedFsuid fsuid_guard;
        (void)fsuid_guard;
        std::ifstream declaration(options.offline_outside_fill);
        if (!declaration) {
            throw std::runtime_error("cannot open " + options.offline_outside_fill);
        }
        fill_ = kr::parse_outside_fill(nlohmann::json::parse(declaration));
        meta_.open(meta_path_);
        if (!meta_) {
            throw std::runtime_error("cannot open " + meta_path_);
        }
        reader_ = std::make_unique<kr::CropMetaReader>(meta_);
        for (int64_t i = 0; i < options.offline_crop_meta_first_frame; ++i) {
            step();
        }
        std::ofstream copy(options.offline_reencode_output + ".outside_fill.json", std::ios::trunc);
        copy << kr::to_json(fill_).dump(2) << '\n';
        record_.open(options.offline_reencode_output + ".kept_region.csv", std::ios::trunc);
        record_ << kr::kRecordHeader << '\n';
        if (!copy.flush() || !record_) {
            throw std::runtime_error("cannot write the kept-region files next to " + options.offline_reencode_output);
        }
    }

    void apply(uint8_t* luma)
    {
        namespace kr = orange::crop_kept_region;
        const kr::Result result = step();
        const size_t bytes = static_cast<size_t>(width_) * static_cast<size_t>(height_);
        const bool black = std::all_of(luma, luma + bytes, [](uint8_t v) { return v == 0; });
        // Orange writes an all-black picture exactly on blank rows, so a
        // difference means the frames and the rows are not aligned.
        if (black != row_.blank_frame) {
            fail(black ? "the picture is black but the row is not blank" : "the row is blank but the picture is not black");
        }
        if (result.reason != kr::Reason::kNoCrop) {
            if (row_.input.crop.w != width_ || row_.input.crop.h != height_) {
                fail("crop size differs from the input frame size");
            }
            kr::fill_outside(luma, static_cast<size_t>(width_), width_, height_, result.kept,
                             static_cast<uint8_t>(fill_.fill_luma));
        }
        record_ << kr::record_row(row_.input.recording_frame_id, row_.crop_video_frame_index, result) << '\n';
        counts_.add(result.reason);
    }

    void finish()
    {
        orange::ScopedFsuid fsuid_guard;
        (void)fsuid_guard;
        std::ofstream summary(summary_path_, std::ios::trunc);
        summary << orange::crop_kept_region::summary_json(fill_, counts_).dump(2) << '\n';
        if (!record_.flush() || !summary.flush()) {
            throw std::runtime_error("kept-region record write failed");
        }
    }

    std::string counts_text() const { return counts_.to_json().dump(); }

private:
    orange::crop_kept_region::Result step()
    {
        if (!reader_->next(&row_)) {
            throw std::runtime_error(meta_path_ + " ends before the input");
        }
        const auto result = orange::crop_kept_region::decide(fill_.params, row_.input, state_);
        state_ = result.next;
        return result;
    }

    [[noreturn]] void fail(const std::string& what) const
    {
        throw std::runtime_error("crop_video_frame_index " + std::to_string(row_.crop_video_frame_index) + ": " + what);
    }

    int width_;
    int height_;
    std::string meta_path_;
    std::string summary_path_;
    std::ifstream meta_;
    std::ofstream record_;
    std::unique_ptr<orange::crop_kept_region::CropMetaReader> reader_;
    orange::crop_kept_region::OutsideFill fill_;
    orange::crop_kept_region::State state_;
    orange::crop_kept_region::CropMetaRow row_;
    orange::crop_kept_region::ReasonCounts counts_;
};

}  // namespace

// Offline re-encode: the encoder is configured by configure_encoder_params()
// from the same Options as a live shard, so VPS/SPS/PPS match the recording
// and the packets can replace samples of the recorded MP4 GOP for GOP. Every
// GOP starts with a forced IDR plus parameter sets, as in the live recorder.
int run_offline_reencode(const Options& options)
{
    const uint32_t width = options.offline_width;
    const uint32_t height = options.offline_height;
    if (width == 0 || height == 0 || (width % 2) != 0 || (height % 2) != 0) {
        throw std::runtime_error("offline re-encode needs an even, non-zero frame size");
    }
    check_cuda(cudaSetDevice(options.gpu_id), "cudaSetDevice(offline)");
    check_cuda(cudaFree(nullptr), "cudaFree(0)");
    CUcontext context = nullptr;
    check_cu(cuCtxGetCurrent(&context), "cuCtxGetCurrent(offline)");

    NvEncoderCuda encoder(context, width, height, NV_ENC_BUFFER_FORMAT_NV12, options.extra_output_delay);
    NV_ENC_INITIALIZE_PARAMS initialize_params = {NV_ENC_INITIALIZE_PARAMS_VER};
    NV_ENC_CONFIG encode_config = {NV_ENC_CONFIG_VER};
    configure_encoder_params(options, width, height, &initialize_params, &encode_config, &encoder);
    // Offline experiments: spatial AQ and a per-picture QP delta map. A
    // recording never reaches this function, so neither can change one.
    if (options.offline_aq >= 0) {
        encode_config.rcParams.enableAQ = options.offline_aq ? 1U : 0U;
        encode_config.rcParams.aqStrength = options.offline_aq ? options.offline_aq_strength : 0U;
    }
    const uint32_t qp_block = options.codec == "hevc" ? 32U : 16U;
    const size_t qp_grid_bytes =
        static_cast<size_t>((width + qp_block - 1) / qp_block) * ((height + qp_block - 1) / qp_block);
    FILE* qp_map_input = nullptr;
    // One buffer per picture, kept until the encoder is destroyed: pictures
    // are submitted ahead of their output (extra_output_delay), and nothing
    // says when the encoder has finished reading a map.
    std::deque<std::vector<int8_t>> qp_maps;
    if (!options.offline_qp_delta_map.empty()) {
        qp_map_input = std::fopen(options.offline_qp_delta_map.c_str(), "rb");
        if (!qp_map_input) {
            throw std::runtime_error("cannot open offline QP delta map " + options.offline_qp_delta_map);
        }
        encode_config.rcParams.qpMapMode = NV_ENC_QP_MAP_DELTA;
    }
    encoder.CreateEncoder(&initialize_params);
    encoder.FillInputFrameChromaPlanes(128);
    const uint32_t gop = std::max<uint32_t>(1, encode_config.gopLength);

    FILE* input = options.offline_reencode_input == "-"
        ? stdin
        : std::fopen(options.offline_reencode_input.c_str(), "rb");
    if (!input) {
        throw std::runtime_error("cannot open offline input " + options.offline_reencode_input);
    }
    std::ofstream output(options.offline_reencode_output, std::ios::binary | std::ios::trunc);
    std::ofstream frames_csv(options.offline_reencode_output + ".frames.csv", std::ios::trunc);
    if (!output || !frames_csv) {
        throw std::runtime_error("cannot open offline output " + options.offline_reencode_output);
    }
    frames_csv << "video_frame_index,bytes\n";

    std::unique_ptr<OfflineOutsideFill> outside_fill;
    if (!options.offline_outside_fill.empty()) {
        outside_fill = std::make_unique<OfflineOutsideFill>(options);
    }
    const size_t luma_bytes = static_cast<size_t>(width) * height;
    size_t frame_bytes = luma_bytes;
    if (options.offline_input_format == "yuv420p") {
        frame_bytes = luma_bytes + luma_bytes / 2;
    } else if (options.offline_input_format != "gray") {
        throw std::runtime_error("--offline-input-format must be gray or yuv420p");
    }
    std::vector<uint8_t> luma(frame_bytes);
    uint64_t submitted = 0;
    uint64_t written = 0;
    auto write_packets = [&](const std::vector<std::vector<uint8_t>>& packets) {
        // No B-frames: one packet per frame, in order (the output delay only
        // pipelines submission; EndEncode drains the rest).
        for (const auto& packet : packets) {
            output.write(reinterpret_cast<const char*>(packet.data()),
                         static_cast<std::streamsize>(packet.size()));
            frames_csv << written++ << ',' << packet.size() << '\n';
        }
        if (!output) {
            throw std::runtime_error("offline output write failed");
        }
    };
    while (std::fread(luma.data(), 1, frame_bytes, input) == frame_bytes) {
        if (outside_fill) {
            outside_fill->apply(luma.data());
        }
        const NvEncInputFrame* frame = encoder.GetNextInputFrame();
        if (!frame || !frame->inputPtr) {
            throw std::runtime_error("NvEncoder returned no input frame");
        }
        check_cuda(cudaMemcpy2D(frame->inputPtr, frame->pitch, luma.data(), width,
                                width, height, cudaMemcpyHostToDevice),
                   "cudaMemcpy2D(offline luma)");
        NV_ENC_PIC_PARAMS pic_params = {NV_ENC_PIC_PARAMS_VER};
        pic_params.frameIdx = static_cast<uint32_t>(submitted & 0xffffffffu);
        pic_params.inputTimeStamp = submitted;
        pic_params.inputDuration = 1;
        if ((submitted % gop) == 0) {
            pic_params.encodePicFlags |= NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
        }
        if (qp_map_input) {
            qp_maps.emplace_back(qp_grid_bytes);
            std::vector<int8_t>& qp_map = qp_maps.back();
            if (std::fread(qp_map.data(), 1, qp_grid_bytes, qp_map_input) != qp_grid_bytes) {
                throw std::runtime_error(
                    "offline QP delta map ends before the input: frame " + std::to_string(submitted) +
                    " needs " + std::to_string(qp_grid_bytes) + " bytes");
            }
            pic_params.qpDeltaMap = qp_map.data();
            pic_params.qpDeltaMapSize = static_cast<uint32_t>(qp_grid_bytes);
        }
        std::vector<std::vector<uint8_t>> packets;
        encoder.EncodeFrame(packets, &pic_params);
        write_packets(packets);
        ++submitted;
    }
    if (qp_map_input) {
        std::fclose(qp_map_input);
    }
    std::vector<std::vector<uint8_t>> packets;
    encoder.EndEncode(packets);
    write_packets(packets);
    encoder.DestroyEncoder();
    if (outside_fill) {
        outside_fill->finish();
    }
    if (input != stdin) {
        std::fclose(input);
    }
    output.flush();
    frames_csv.flush();
    std::cout << "external_recorder_ipc_probe offline re-encode complete frames_in=" << submitted
              << " packets_out=" << written << " gop=" << gop << " preset=" << options.preset
              << " bitrate=" << options.bitrate_bps << " max_bitrate=" << options.max_bitrate_bps
              << " aq=" << encode_config.rcParams.enableAQ
              << " aq_strength=" << encode_config.rcParams.aqStrength
              << " qp_delta_map=" << (options.offline_qp_delta_map.empty() ? "off" : "on")
              << " qp_map_block=" << qp_block << " qp_map_grid_bytes=" << qp_grid_bytes
              << (outside_fill ? std::string(" outside_fill=on profile=") + external_profile_name(options) +
                                     " kept_reason_counts=" + outside_fill->counts_text()
                               : std::string())
              << std::endl;
    return (written == submitted && output) ? 0 : 1;
}

int main(int argc, char** argv)
{
    int listen_fd = -1;
    int client_fd = -1;
    Options options;
    std::unique_ptr<orange::media_digest::ContentDigestHasher> content_digest_hasher;
    IpcProtocolState protocol_state;
    uint64_t status_heartbeat_sequence = 0;
    try {
        options = parse_options(argc, argv);
        if (!options.offline_reencode_output.empty()) {
            return run_offline_reencode(options);
        }
        if (options.content_digest_receipts) {
            content_digest_hasher = std::make_unique<orange::media_digest::ContentDigestHasher>(
                options.content_digest_queue_capacity);
            content_digest_hasher->start();
            options.content_digest_hasher = content_digest_hasher.get();
        }
        const orange::external_recorder::DurationSafetyLimit duration_limit =
            duration_safety_limit(options);
        std::signal(SIGINT, signal_handler);
        std::signal(SIGTERM, signal_handler);
        std::signal(SIGSEGV, crash_handler);
        std::signal(SIGBUS, crash_handler);
        std::signal(SIGABRT, crash_handler);

        const StoragePreflightSnapshot initial_storage =
            collect_storage_preflight(options);
        if (!initial_storage.ok) {
            const std::string message =
                storage_preflight_error_message(initial_storage);
            (void)write_recorder_status_json(
                options,
                options.session_id,
                options.stream_id,
                "failed",
                ++status_heartbeat_sequence,
                0,
                0,
                0,
                0,
                0,
                0,
                0,
                0,
                0,
                true,
                message,
                rolling_status_from_progress(options, 0),
                protocol_state,
                nullptr,
                &initial_storage);
            throw std::runtime_error(message);
        }
        if (initial_storage.low_space) {
            std::cerr << "external_recorder_ipc_probe storage warning: available bytes "
                         "below low-space threshold"
                      << std::endl;
        }

        check_cuda(cudaSetDevice(options.gpu_id), "cudaSetDevice");
        check_cuda(cudaFree(nullptr), "cudaFree(0)");

        std::unique_ptr<MergedGopOutput> merged_output;
        // Workers retain non-owning pointers to the merger and protocol mutex.
        // Keep both alive through worker joins, including exceptional unwinding.
        std::mutex protocol_write_mutex;
        std::vector<std::unique_ptr<ExternalEncodeWorker>> encode_workers;
        bool encode_workers_prewarmed = false;
        bool encode_workers_peer_prewarmed = false;
        if (options.encode) {
            const std::vector<int> shard_gpu_ids = effective_shard_gpu_ids(options);
            if (!options.mp4_out_path.empty()) {
                merged_output = std::make_unique<MergedGopOutput>(options);
            }
            encode_workers.reserve(shard_gpu_ids.size());
            for (size_t shard_index = 0; shard_index < shard_gpu_ids.size(); ++shard_index) {
                const bool persist_shard_mp4 =
                    !merged_output || options.preserve_shard_mp4s;
                Options shard_options = make_shard_options(
                    options,
                    shard_index,
                    shard_gpu_ids.size(),
                    shard_gpu_ids[shard_index],
                    persist_shard_mp4);
                if (merged_output) {
                    // The GOP-order coordinator owns the one authoritative
                    // frame-clock sidecar; shard writers must not duplicate it.
                    shard_options.write_frame_metadata = false;
                    shard_options.metadata_csv_path.clear();
                }
                if (merged_output && shard_gpu_ids.size() == 1 && persist_shard_mp4) {
                    const std::string suffix =
                        shard_suffix(shard_index, shard_gpu_ids[shard_index]);
                    shard_options.mp4_out_path =
                        add_suffix_to_path_stem(options.mp4_out_path, suffix);
                    shard_options.mp4_keyframe_path =
                        add_suffix_to_path_stem(options.mp4_keyframe_path, suffix);
                }
                auto worker = std::make_unique<ExternalEncodeWorker>(
                    std::move(shard_options),
                    merged_output.get());
                worker->start();
                if (options.encode_prewarm_bytes > 0 &&
                    options.encode_prewarm_slots > 0) {
                    worker->prewarm_detach_slots(options.encode_prewarm_bytes, nullptr);
                    encode_workers_prewarmed = true;
                }
                encode_workers.push_back(std::move(worker));
            }
        }

        listen_fd = create_listen_socket(options.socket_path);
        std::cout << "external_recorder_ipc_probe listening"
                  << " socket=" << options.socket_path
                  << " gpu_id=" << options.gpu_id << std::endl;
        (void)write_recorder_status_json(
            options,
            options.session_id,
            options.stream_id,
            "listening",
            ++status_heartbeat_sequence,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            false,
            {},
            rolling_status_from_progress(options, 0),
            protocol_state);

        client_fd = accept(listen_fd, nullptr, nullptr);
        if (client_fd < 0) {
            throw std::runtime_error("accept() failed: " + std::string(std::strerror(errno)));
        }
        std::cout << "external_recorder_ipc_probe connected" << std::endl;
        if (!write_protocol_line(
                client_fd,
                &protocol_write_mutex,
                orange::external_recorder::ipc::build_recorder_hello_line(
                    options.session_id,
                    options.stream_id,
                    static_cast<int>(options.fps),
                    static_cast<int>(options.gop)))) {
            throw std::runtime_error("failed to send external recorder protocol hello");
        }
        protocol_state.recorder_hello_sent = true;
        for (auto& worker : encode_workers) {
            if (worker) {
                worker->set_protocol_writer(client_fd, &protocol_write_mutex);
            }
        }
        (void)write_recorder_status_json(
            options,
            options.session_id,
            options.stream_id,
            "connected",
            ++status_heartbeat_sequence,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            false,
            {},
            rolling_status_from_progress(options, 0),
            protocol_state);

        std::ofstream csv;
        if (!options.csv_path.empty()) {
            ensure_parent_directory(options.csv_path);
            {
                orange::ScopedFsuid fsuid_guard;
                (void)fsuid_guard;
                csv.open(options.csv_path);
            }
            if (!csv) {
                throw std::runtime_error("Failed to open CSV: " + options.csv_path);
            }
            write_csv_header(csv);
        }
        std::ofstream gop_routing_csv;
        if (!options.gop_routing_csv_path.empty()) {
            ensure_parent_directory(options.gop_routing_csv_path);
            {
                orange::ScopedFsuid fsuid_guard;
                (void)fsuid_guard;
                gop_routing_csv.open(options.gop_routing_csv_path);
            }
            if (!gop_routing_csv) {
                throw std::runtime_error("Failed to open GOP routing CSV: " +
                                         options.gop_routing_csv_path);
            }
            write_gop_routing_csv_header(gop_routing_csv);
        }

        std::unordered_map<std::string, ImportedHandle> imported_handles;
        uint64_t prepare_generation = 0;
        uint64_t prepare_imported = 0;
        uint64_t prepare_failed = 0;
        void* prepare_warm_source_ptr = nullptr;
        FrameDescriptor prepare_warm_desc;
        void* owned_device_buffer = nullptr;
        uint64_t owned_device_buffer_bytes = 0;
        uint64_t frame_count = 0;
        uint64_t ack_count = 0;
        uint64_t detach_copied_count = 0;
        uint64_t opened_handles_count = 0;
        uint64_t encode_enqueued_count = 0;
        uint64_t encode_skipped_count = 0;
        uint64_t encode_dropped_count = 0;
        uint64_t encode_queue_high_water = 0;
        std::string observed_session_id = options.session_id;
        std::string observed_stream_id = options.stream_id;
        BoundedLatencySamples detach_total_samples;
        BoundedLatencySamples detach_open_samples;
        BoundedLatencySamples detach_copy_samples;
        auto collect_encode_progress =
            [&encode_workers](uint64_t* frames_encoded,
                              uint64_t* frames_dropped,
                              bool* worker_failed) {
                uint64_t encoded = 0;
                uint64_t dropped = 0;
                bool failed = false;
                for (const auto& worker : encode_workers) {
                    if (!worker) {
                        continue;
                    }
                    encoded += worker->frames_encoded();
                    dropped += worker->frames_dropped();
                    failed = failed || worker->failed();
                }
                if (frames_encoded) {
                    *frames_encoded = encoded;
                }
                if (frames_dropped) {
                    *frames_dropped = dropped;
                }
                if (worker_failed) {
                    *worker_failed = failed;
                }
            };
        auto write_status =
            [&](const std::string& status,
                const std::string& error_message = {},
                bool send_protocol_status = true) {
                uint64_t frames_encoded = 0;
                uint64_t frames_dropped = 0;
                bool worker_failed = false;
                collect_encode_progress(&frames_encoded, &frames_dropped, &worker_failed);
                RollingStatusSnapshot rolling_status =
                    rolling_status_from_progress(options, frame_count);
                RecorderBufferHealthSnapshot buffer_health;
                if (merged_output) {
                    const MergedOutputSummary merged_summary = merged_output->summary();
                    buffer_health.pending_gops = merged_summary.pending_gops;
                    buffer_health.pending_bytes = merged_summary.pending_bytes;
                    buffer_health.peak_pending_gops = merged_summary.peak_pending_gops;
                    buffer_health.peak_pending_bytes = merged_summary.peak_pending_bytes;
                    buffer_health.frontier_age_ms = merged_summary.frontier_age_ms;
                    buffer_health.peak_frontier_age_ms =
                        merged_summary.peak_frontier_age_ms;
                    buffer_health.merged_writer_queued_packets =
                        merged_summary.mp4_queued_packets;
                    buffer_health.merged_writer_queued_bytes =
                        merged_summary.mp4_queued_bytes;
                    buffer_health.merged_writer_peak_queued_packets =
                        merged_summary.mp4_peak_queued_packets;
                    buffer_health.merged_writer_peak_queued_bytes =
                        merged_summary.mp4_peak_queued_bytes;
                    buffer_health.rolling_writer_queued_packets =
                        merged_summary.rolling_mp4_queued_packets;
                    buffer_health.rolling_writer_queued_bytes =
                        merged_summary.rolling_mp4_queued_bytes;
                    buffer_health.rolling_writer_peak_queued_packets =
                        merged_summary.rolling_mp4_peak_queued_packets;
                    buffer_health.rolling_writer_peak_queued_bytes =
                        merged_summary.rolling_mp4_peak_queued_bytes;
                    buffer_health.writer_queue_overflowed =
                        merged_summary.mp4_queue_overflowed ||
                        merged_summary.rolling_mp4_queue_overflowed;
                    const std::vector<RollingClipOutputSummary>& clips =
                        merged_summary.rolling.clips;
                    rolling_status.completed_clip_count = clips.size();
                    if (!clips.empty()) {
                        const RollingClipOutputSummary& last_clip = clips.back();
                        rolling_status.last_completed_clip_index =
                            last_clip.clip_index;
                        rolling_status.last_completed_clip_first_recording_frame_id =
                            last_clip.first_recording_frame_id;
                        rolling_status.last_completed_clip_last_recording_frame_id =
                            last_clip.last_recording_frame_id;
                        rolling_status.last_completed_clip_frame_count =
                            last_clip.frame_count;
                        rolling_status.last_completed_clip_packets_written =
                            last_clip.packet_writes.packets_written;
                        rolling_status.last_rollover_status =
                            last_clip.failed ? "failed" : "completed";
                    }
                }
                const uint64_t heartbeat_sequence = ++status_heartbeat_sequence;
                const std::string protocol_session_id =
                    observed_session_id.empty() ? options.session_id : observed_session_id;
                const std::string protocol_stream_id =
                    observed_stream_id.empty() ? options.stream_id : observed_stream_id;
                if (send_protocol_status &&
                    !write_recorder_status_protocol_line(
                        client_fd,
                        &protocol_write_mutex,
                        &protocol_state,
                        protocol_session_id,
                        protocol_stream_id,
                        status,
                        heartbeat_sequence,
                        frame_count,
                        ack_count,
                        frames_encoded,
                        encode_dropped_count,
                        worker_failed)) {
                    std::cerr << "Failed to send recorder status protocol line"
                              << std::endl;
                }
                (void)write_recorder_status_json(
                    options,
                    observed_session_id,
                    observed_stream_id,
                    status,
                    heartbeat_sequence,
                    frame_count,
                    ack_count,
                    detach_copied_count,
                    encode_enqueued_count,
                    encode_skipped_count,
                    encode_dropped_count,
                    encode_queue_high_water,
                    frames_encoded,
                    frames_dropped,
                    worker_failed,
                    error_message,
                    rolling_status,
                    protocol_state,
                    &buffer_health);
            };
        auto last_status_write = std::chrono::steady_clock::now();
        auto mark_intake_end = [&](const char* reason, bool clean) {
            if (protocol_state.descriptor_intake_end_reason == "reading_descriptors" ||
                protocol_state.descriptor_intake_end_reason == "not_started") {
                protocol_state.descriptor_intake_end_reason =
                    reason ? reason : "unknown";
                protocol_state.descriptor_intake_completed_cleanly = clean;
            }
        };
        auto fail_if_encode_worker_failed = [&]() {
            for (const auto& worker : encode_workers) {
                if (worker && worker->failed()) {
                    mark_intake_end("encoder_worker_failed", false);
                    throw std::runtime_error(
                        "external encoder worker failed; refusing further frame intake");
                }
            }
        };

        protocol_state.descriptor_intake_end_reason = "reading_descriptors";
        while (!g_stop_requested.load(std::memory_order_acquire) &&
               (options.max_frames == 0 || frame_count < options.max_frames)) {
            std::string line;
            if (!read_line(client_fd, &line)) {
                mark_intake_end("socket_eof", false);
                break;
            }
            fail_if_encode_worker_failed();
            if (orange::external_recorder::ipc::starts_with_kind(
                    line,
                    orange::external_recorder::ipc::kClientHelloKind)) {
                if (protocol_state.client_hello_received) {
                    throw std::runtime_error(
                        "duplicate external recorder client protocol hello");
                }
                orange::external_recorder::ipc::HelloFields client_hello;
                if (!orange::external_recorder::ipc::parse_client_hello_line(
                        line,
                        &client_hello)) {
                    throw std::runtime_error(
                        "invalid external recorder client protocol hello: " +
                        client_hello.error);
                }
                const std::string expected_role =
                    options.stream_kind == "crop" ? "orange_crop" : "orange_full_frame";
                if (client_hello.role != expected_role) {
                    throw std::runtime_error(
                        "external recorder client role mismatch: peer=" +
                        client_hello.role + " expected=" + expected_role);
                }
                if (!options.session_id.empty() &&
                    client_hello.session_id !=
                        orange::external_recorder::ipc::token_value(options.session_id)) {
                    throw std::runtime_error(
                        "external recorder client session mismatch: peer=" +
                        client_hello.session_id + " expected=" + options.session_id);
                }
                if (!options.stream_id.empty() &&
                    client_hello.stream_id !=
                        orange::external_recorder::ipc::token_value(options.stream_id)) {
                    throw std::runtime_error(
                        "external recorder client stream mismatch: peer=" +
                        client_hello.stream_id + " expected=" + options.stream_id);
                }
                std::string identity_error;
                if (!orange::external_recorder::ipc::validate_recording_config_identity(
                        client_hello,
                        static_cast<int>(options.fps),
                        static_cast<int>(options.gop),
                        &identity_error)) {
                    throw std::runtime_error(
                        "external recorder client recording-config identity rejected: " +
                        identity_error);
                }
                protocol_state.client_hello_received = true;
                write_status("connected");
                if (client_hello.frame_width > 0 && client_hello.frame_height > 0) {
                    FrameDescriptor prewarm_desc;
                    prewarm_desc.camera_serial = client_hello.camera_serial;
                    prewarm_desc.session_id = client_hello.session_id;
                    prewarm_desc.stream_id = client_hello.stream_id;
                    prewarm_desc.width = client_hello.frame_width;
                    prewarm_desc.height = client_hello.frame_height;
                    prewarm_desc.source_gpu_id = client_hello.source_gpu_id;
                    prewarm_desc.nv12_pool = client_hello.nv12_pool;
                    for (auto& worker : encode_workers) {
                        if (worker) {
                            worker->prewarm_encoder(prewarm_desc);
                        }
                    }
                    std::cout << "external_recorder_ipc_probe client hello carries "
                              << client_hello.frame_width << "x" << client_hello.frame_height
                              << " source_gpu=" << client_hello.source_gpu_id
                              << "; prewarming " << encode_workers.size() << " encoder(s)" << std::endl;
                }
                continue;
            }
            if (orange::external_recorder::ipc::starts_with_kind(
                    line,
                    orange::external_recorder::ipc::kClientControlKind)) {
                orange::external_recorder::ipc::ClientControlFields control;
                if (!orange::external_recorder::ipc::parse_client_control_line(
                        line,
                        &control)) {
                    throw std::runtime_error(
                        "invalid external recorder client control line: " +
                        control.error);
                }
                protocol_state.client_control_messages_received++;
                protocol_state.last_client_control_command = control.command;
                protocol_state.last_client_control_reason = control.reason;
                if (control.command ==
                    orange::external_recorder::ipc::kClientControlDrain) {
                    protocol_state.client_drain_messages_received++;
                    if (!protocol_state.client_drain_received) {
                        protocol_state.client_drain_first_frame_count = frame_count;
                    }
                    protocol_state.client_drain_received = true;
                    protocol_state.client_control_state = "draining";
                    write_status("drain_requested", {}, false);
                    continue;
                }
                if (control.command ==
                    orange::external_recorder::ipc::kClientControlFinalize) {
                    protocol_state.client_finalize_messages_received++;
                    protocol_state.client_finalize_received = true;
                    protocol_state.client_finalize_frame_count = frame_count;
                    protocol_state.client_control_state = "finalize_requested";
                    mark_intake_end("client_finalize", true);
                    write_status("finalize_requested", {}, false);
                    break;
                }
                throw std::runtime_error(
                    "unsupported external recorder client control command: " +
                    control.command);
            }

            if (!protocol_state.client_hello_received) {
                throw std::runtime_error(
                    "external recorder FRAME received before validated CLIENT_HELLO");
            }

            // Preparation handshake (2026-09-21): import every announced source
            // pool buffer now, prewarm the detach slots on the first one, and
            // answer PREPARED after the last, so the first frames of a start
            // never pay cudaIpcOpenMemHandle or the slot prewarm.
            if (line.rfind("PREPARE ", 0) == 0) {
                std::istringstream pin(line);
                std::string kind, session, stream, hex;
                uint64_t generation = 0, index = 0, count = 0, bytes = 0;
                int source_gpu = -1;
                pin >> kind >> session >> stream >> generation >> index >> count >> bytes >> source_gpu >> hex;
                if (!pin || count == 0 || hex.empty()) {
                    throw std::runtime_error("malformed PREPARE line: " + line);
                }
                if (generation != prepare_generation) {
                    prepare_generation = generation;
                    prepare_imported = 0;
                    prepare_failed = 0;
                }
                bool ok = true;
                if (imported_handles.find(hex) == imported_handles.end()) {
                    cudaIpcMemHandle_t handle{};
                    void* imported_ptr = nullptr;
                    if (!hex_to_ipc_handle(hex, &handle)) {
                        ok = false;
                    } else {
                        const cudaError_t status = cudaIpcOpenMemHandle(
                            &imported_ptr, handle, cudaIpcMemLazyEnablePeerAccess);
                        if (status != cudaSuccess) {
                            ok = false;
                            std::cerr << "external_recorder_ipc_probe PREPARE: cudaIpcOpenMemHandle failed for buffer "
                                      << index << ": " << cudaGetErrorString(status) << std::endl;
                        } else {
                            imported_handles.emplace(hex, ImportedHandle{imported_ptr});
                        }
                    }
                }
                if (ok) {
                    ++prepare_imported;
                    if (!encode_workers.empty() && options.encode_prewarm_slots > 0 && !encode_workers_prewarmed) {
                        const void* peer_source_ptr =
                            options.encode_prewarm_peer_copy ? imported_handles[hex].ptr : nullptr;
                        for (auto& worker : encode_workers) {
                            if (worker) {
                                worker->prewarm_detach_slots(bytes, peer_source_ptr);
                            }
                        }
                        encode_workers_prewarmed = true;
                        encode_workers_peer_prewarmed = peer_source_ptr != nullptr;
                    }
                } else {
                    ++prepare_failed;
                }
                if (ok && !prepare_warm_source_ptr) {
                    prepare_warm_source_ptr = imported_handles[hex].ptr;
                    prepare_warm_desc = FrameDescriptor{};
                    prepare_warm_desc.source_gpu_id = source_gpu;
                    prepare_warm_desc.bytes = bytes;
                    prepare_warm_desc.pool_bytes = bytes;
                    prepare_warm_desc.nv12_pool = true;
                }
                if (index + 1 == count) {
                    const std::string prepared_line =
                        "PREPARED " + session + " " + stream + " " + std::to_string(generation) + " " +
                        std::to_string(prepare_imported) + " " + std::to_string(prepare_failed) + "\n";
                    // Warm the peer pull on every shard worker first; the last
                    // worker to finish sends PREPARED. Without a worker taking
                    // part (or nothing imported), reply now.
                    auto reply = std::make_shared<PreparedReply>();
                    reply->line = prepared_line;
                    int queued = 0;
                    if (prepare_warm_source_ptr && prepare_failed == 0) {
                        for (auto& worker : encode_workers) {
                            if (worker) {
                                ++queued;
                            }
                        }
                        reply->remaining.store(queued, std::memory_order_release);
                        int accepted = 0;
                        for (auto& worker : encode_workers) {
                            if (worker && worker->queue_prewarm_peer_stage(prepare_warm_desc, prepare_warm_source_ptr, reply)) {
                                ++accepted;
                            }
                        }
                        // Workers that took no part still count down so the
                        // reply is not stranded.
                        for (int i = accepted; i < queued; ++i) {
                            if (reply->remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                                queued = 0;  // nobody accepted: reply below
                            }
                        }
                    }
                    if (queued == 0) {
                        if (!write_protocol_line(client_fd, &protocol_write_mutex, prepared_line)) {
                            throw std::runtime_error("PREPARE: failed to send PREPARED line");
                        }
                        std::cout << "external_recorder_ipc_probe PREPARED sent immediately: " << prepared_line << std::flush;
                    }
                    std::cout << "external_recorder_ipc_probe prepared " << prepare_imported << "/" << count
                              << " source buffers (failed " << prepare_failed << ")"
                              << (queued ? "; peer-stage warm-up queued, PREPARED follows it" : "") << std::endl;
                }
                continue;
            }

            FrameDescriptor desc;
            if (!parse_frame_descriptor(line, &desc)) {
                std::cerr << "Malformed frame descriptor: " << line << std::endl;
                mark_intake_end("malformed_descriptor", false);
                break;
            }
            if (duration_limit.enabled &&
                frame_count >= duration_limit.ceiling_frame_count) {
                protocol_state.duration_safety_ceiling_exceeded = true;
                protocol_state.duration_safety_rejected_descriptor_ordinal =
                    frame_count + 1;
                protocol_state.duration_safety_rejected_recording_frame_id =
                    desc.recording_frame_id;
                mark_intake_end("duration_safety_ceiling_exceeded", false);
                const std::string message =
                    "recording duration safety ceiling exceeded before normal "
                    "client finalization: accepted=" +
                    std::to_string(frame_count) +
                    " target=" +
                    std::to_string(duration_limit.target_frame_count) +
                    " grace=" +
                    std::to_string(duration_limit.grace_frame_count) +
                    " ceiling=" +
                    std::to_string(duration_limit.ceiling_frame_count) +
                    " rejected_recording_frame_id=" +
                    std::to_string(desc.recording_frame_id);
                std::cerr << "external_recorder_ipc_probe: " << message
                          << std::endl;
                write_status("duration_safety_ceiling_exceeded", message, false);
                break;
            }
            std::string grouping_error;
            if (!orange::external_recorder::ipc::validate_frame_grouping(
                    desc.recording_frame_id,
                    desc.gop_index,
                    desc.frame_index_within_gop,
                    options.gop,
                    &grouping_error)) {
                throw std::runtime_error(
                    "external recorder descriptor rejected: " + grouping_error);
            }
            apply_descriptor_defaults(options, &desc);
            ExternalEncodeWorker* target_encode_worker = nullptr;
            if (!encode_workers.empty()) {
                const size_t target_shard =
                    static_cast<size_t>((desc.gop_index + options.gop_route_offset) % encode_workers.size());
                target_encode_worker = encode_workers[target_shard].get();
                desc.assigned_gpu_id = target_encode_worker->gpu_id();
                desc.assigned_shard_id = target_encode_worker->shard_id();
                desc.routing_policy = options.routing_policy;
            } else {
                desc.assigned_gpu_id = options.gpu_id;
                desc.assigned_shard_id = options.shard_id;
            }
            if (observed_session_id.empty()) {
                observed_session_id = desc.session_id;
            }
            if (observed_stream_id.empty()) {
                observed_stream_id = desc.stream_id;
            }

            Sample sample;
            sample.frame_index = frame_count;
            sample.camera_serial = desc.camera_serial;
            sample.session_id = desc.session_id;
            sample.stream_id = desc.stream_id;
            sample.recording_frame_id = desc.recording_frame_id;
            sample.local_frame_id = desc.local_frame_id;
            sample.gop_index = desc.gop_index;
            sample.frame_index_within_gop = desc.frame_index_within_gop;
            sample.source_gpu_id = desc.source_gpu_id;
            sample.assigned_gpu_id = desc.assigned_gpu_id;
            sample.assigned_shard_id = desc.assigned_shard_id;
            sample.routing_policy = desc.routing_policy;
            sample.bytes = desc.bytes;

            const auto total_start = std::chrono::steady_clock::now();
            const bool should_detach_copy =
                !target_encode_worker || target_encode_worker->should_encode(total_start);
            bool release_deferred_by_worker = false;

            if (should_detach_copy) {
                auto handle_it = imported_handles.find(desc.handle_hex);
                if (handle_it == imported_handles.end()) {
                    const auto open_start = std::chrono::steady_clock::now();
                    cudaIpcMemHandle_t handle{};
                    if (!hex_to_ipc_handle(desc.handle_hex, &handle)) {
                        throw std::runtime_error("Invalid CUDA IPC handle hex");
                    }
                    void* imported_ptr = nullptr;
                    check_cuda(
                        cudaIpcOpenMemHandle(
                            &imported_ptr,
                            handle,
                            cudaIpcMemLazyEnablePeerAccess),
                        "cudaIpcOpenMemHandle");
                    sample.open_handle_ms = elapsed_ms(open_start);
                    sample.opened_handle = true;
                    handle_it = imported_handles.emplace(
                        desc.handle_hex,
                        ImportedHandle{imported_ptr}).first;
                }

                if (!encode_workers.empty() &&
                    options.encode_prewarm_slots > 0 &&
                    (!encode_workers_prewarmed ||
                     (options.encode_prewarm_peer_copy && !encode_workers_peer_prewarmed))) {
                    const void* peer_source_ptr =
                        options.encode_prewarm_peer_copy ? handle_it->second.ptr : nullptr;
                    for (auto& worker : encode_workers) {
                        if (worker) {
                            worker->prewarm_detach_slots(desc.bytes, peer_source_ptr);
                        }
                    }
                    encode_workers_prewarmed = true;
                    encode_workers_peer_prewarmed = peer_source_ptr != nullptr;
                }

                const auto copy_start = std::chrono::steady_clock::now();
                if (target_encode_worker) {
                    const bool worker_accepted = target_encode_worker->detach_and_enqueue(
                        desc,
                        handle_it->second.ptr,
                        frame_count,
                        &sample);
                    release_deferred_by_worker =
                        options.deferred_source_release &&
                        target_encode_worker->uses_deferred_source_release() &&
                        worker_accepted &&
                        sample.encode_enqueued &&
                        !sample.encode_dropped;
                } else {
                    if (desc.bytes > owned_device_buffer_bytes) {
                        if (owned_device_buffer) {
                            cudaFree(owned_device_buffer);
                            owned_device_buffer = nullptr;
                            owned_device_buffer_bytes = 0;
                        }
                        check_cuda(
                            cudaMalloc(&owned_device_buffer, desc.bytes),
                            "cudaMalloc(owned detach buffer)");
                        owned_device_buffer_bytes = desc.bytes;
                    }
                    check_cuda(
                        cudaMemcpy(
                            owned_device_buffer,
                            handle_it->second.ptr,
                            desc.bytes,
                            cudaMemcpyDeviceToDevice),
                        "cudaMemcpy(detach copy)");
                }
                sample.copy_ms = elapsed_ms(copy_start);
            } else {
                sample.detach_copied = false;
                sample.encode_skipped = true;
            }
            fail_if_encode_worker_failed();
            sample.total_ms = elapsed_ms(total_start);

            if (!write_protocol_line(
                    client_fd,
                    &protocol_write_mutex,
                    "ACK " + std::to_string(desc.recording_frame_id) + " " +
                        std::to_string(desc.assigned_gpu_id) + " " +
                        std::to_string(desc.assigned_shard_id) +
                        (options.deferred_source_release && desc.staged_index < 0 ? " deferred_release" : "") +
                        "\n")) {
                mark_intake_end("ack_write_failed", false);
                break;
            }
            if (release_deferred_by_worker && target_encode_worker) {
                target_encode_worker->notify_deferred_ack_sent(desc.recording_frame_id);
            }
            if (options.deferred_source_release && !release_deferred_by_worker && desc.staged_index < 0) {
                if (!write_protocol_line(
                        client_fd,
                        &protocol_write_mutex,
                        "RELEASE " + std::to_string(desc.recording_frame_id) + " " +
                            std::to_string(desc.assigned_gpu_id) + " " +
                            std::to_string(desc.assigned_shard_id) + "\n")) {
                    mark_intake_end("release_write_failed", false);
                    break;
                }
            }
            ++ack_count;
            if (sample.detach_copied) {
                ++detach_copied_count;
            }
            if (sample.opened_handle) {
                ++opened_handles_count;
            }
            if (sample.encode_enqueued) {
                ++encode_enqueued_count;
            }
            if (sample.encode_skipped) {
                ++encode_skipped_count;
            }
            if (sample.encode_dropped) {
                ++encode_dropped_count;
            }
            encode_queue_high_water =
                std::max<uint64_t>(encode_queue_high_water, sample.encode_queue_depth);
            detach_total_samples.observe(sample.total_ms);
            detach_open_samples.observe(sample.open_handle_ms);
            detach_copy_samples.observe(sample.copy_ms);
            if (csv) {
                write_csv_row(csv, sample);
                if ((frame_count % 60) == 0) {
                    csv.flush();
                }
            }
            if (gop_routing_csv) {
                write_gop_routing_csv_row(gop_routing_csv, sample);
                if ((frame_count % 60) == 0) {
                    gop_routing_csv.flush();
                }
            }
            ++frame_count;
            const auto status_now = std::chrono::steady_clock::now();
            if (status_now - last_status_write >= std::chrono::seconds(1)) {
                write_status("running");
                last_status_write = status_now;
            }
        }
        if (protocol_state.descriptor_intake_end_reason == "reading_descriptors") {
            if (options.max_frames > 0 && frame_count >= options.max_frames) {
                mark_intake_end("max_frames_reached", true);
            } else if (g_stop_requested.load(std::memory_order_acquire)) {
                mark_intake_end("stop_requested", false);
            } else {
                mark_intake_end("loop_exited", false);
            }
        }

        write_status("finalizing", {}, false);
        for (auto& worker : encode_workers) {
            if (worker) {
                worker->stop();
            }
        }
        if (merged_output) {
            merged_output->finish();
        }
        if (csv) {
            csv.flush();
        }
        if (gop_routing_csv) {
            gop_routing_csv.flush();
        }
        std::vector<EncodeSummary> shard_summaries;
        shard_summaries.reserve(encode_workers.size());
        for (const auto& worker : encode_workers) {
            if (worker) {
                shard_summaries.push_back(worker->summary());
            }
        }
        MergedOutputSummary merged_summary =
            merged_output ? merged_output->summary() : MergedOutputSummary{};
        EncodeSummary encode_summary = aggregate_encode_summaries(shard_summaries);
        std::string authoritative_output_error;
        if (!encode_workers.empty()) {
            const uint64_t packets_written = merged_output
                ? merged_summary.packet_writes.packets_written
                : encode_summary.mp4_packet_writes.packets_written;
            bool authoritative_output_valid =
                packets_written == encode_summary.frames_encoded;
            if (!authoritative_output_valid) {
                authoritative_output_error =
                    "authoritative video packet count does not match frames_encoded: packets=" +
                    std::to_string(packets_written) + " frames_encoded=" +
                    std::to_string(encode_summary.frames_encoded);
            } else if (!merged_summary.rolling.enabled) {
                authoritative_output_valid =
                    orange::external_recorder::ValidateAuthoritativeFrameMetadata(
                        merged_output
                            ? merged_summary.frame_metadata
                            : encode_summary.frame_metadata,
                        encode_summary.frames_encoded,
                        packets_written,
                        &authoritative_output_error);
            }
            if (!authoritative_output_valid) {
                if (merged_output) {
                    merged_summary.failed = true;
                    if (merged_summary.error_message.empty()) {
                        merged_summary.error_message = authoritative_output_error;
                    } else {
                        merged_summary.error_message +=
                            "; " + authoritative_output_error;
                    }
                } else if (!shard_summaries.empty()) {
                    shard_summaries.front().failed = true;
                }
            }
        }
        apply_shard_mp4_retention(
            options,
            merged_summary,
            protocol_state.descriptor_intake_completed_cleanly,
            &shard_summaries);
        encode_summary = aggregate_encode_summaries(shard_summaries);
        if (content_digest_hasher) {
            // After the recorder's own finalization: bounded wait, then the
            // rest is abandoned (the sealer hashes those files itself).
            content_digest_hasher->finish(
                std::chrono::milliseconds(options.content_digest_finish_wait_ms));
        }
        write_summary_json(
            options,
            observed_session_id,
            observed_stream_id,
            frame_count,
            ack_count,
            detach_copied_count,
            opened_handles_count,
            encode_enqueued_count,
            encode_skipped_count,
            encode_dropped_count,
            encode_queue_high_water,
            detach_total_samples,
            detach_open_samples,
            detach_copy_samples,
            encode_workers.empty() ? nullptr : &encode_summary,
            shard_summaries,
            merged_output ? &merged_summary : nullptr,
            protocol_state);
        bool any_worker_failed = encode_summary.failed;
        if (merged_output && merged_summary.failed) {
            any_worker_failed = true;
        }
        if (!encode_workers.empty()) {
            for (const auto& worker : encode_workers) {
                if (!worker) {
                    continue;
                }
                any_worker_failed = any_worker_failed || worker->failed();
            }
        }
        const bool intake_failed =
            !protocol_state.descriptor_intake_completed_cleanly;
        std::string terminal_error;
        if (intake_failed) {
            terminal_error =
                "descriptor intake ended without clean finalize: " +
                protocol_state.descriptor_intake_end_reason;
        }
        if (!authoritative_output_error.empty()) {
            if (!terminal_error.empty()) {
                terminal_error += "; ";
            }
            terminal_error += authoritative_output_error;
        }
        write_status(
            (any_worker_failed || intake_failed) ? "failed" : "completed",
            terminal_error,
            false);
        const bool had_encode_workers = !encode_workers.empty();
        const uint64_t final_frames_encoded = encode_summary.frames_encoded;
        const uint64_t final_frames_dropped = encode_summary.frames_dropped;
        const int exit_code = (any_worker_failed || intake_failed) ? 1 : 0;
        // Everything the client and the session need is on disk now (status
        // "completed", summary, MP4s and sidecars, CSVs). Close the IPC
        // sockets FIRST so the client sees an orderly end of stream and its
        // drain completes; a teardown crash after this point can no longer
        // turn a complete recording into a forced finalize (2026-10-10: three
        // full-frame recorders died with SIGSEGV in a libnvcuvid-internal
        // thread while the encoder workers were destroyed, after every byte
        // was written; the GUI's 60 s drain then timed out and forced
        // finalize with the frame mapping unsealed).
        if (client_fd >= 0) {
            close(client_fd);
            client_fd = -1;
        }
        if (listen_fd >= 0) {
            close(listen_fd);
            listen_fd = -1;
            unlink(options.socket_path.c_str());
        }
        std::cout << "external_recorder_ipc_probe complete frames=" << frame_count;
        if (had_encode_workers) {
            std::cout << " encoded=" << final_frames_encoded
                      << " encode_dropped=" << final_frames_dropped
                      << " worker_failed=" << (any_worker_failed ? "true" : "false");
        }
        std::cout << std::endl;
        // Default: exit here without the encoder / CUDA teardown. The driver
        // reclaims the NVENC sessions, contexts and IPC mappings at process
        // exit, and the orderly path is where the libnvcuvid thread faults.
        // ORANGE_EXTERNAL_RECORDER_ORDERLY_TEARDOWN=1 restores it for debugging.
        if (!env_flag_enabled("ORANGE_EXTERNAL_RECORDER_ORDERLY_TEARDOWN", false)) {
            std::cout.flush();
            std::cerr.flush();
            std::_Exit(exit_code);
        }
        // Worker destruction unregisters every imported-pointer resource.
        // Keep the CUDA IPC mappings alive until those registrations are gone.
        encode_workers.clear();
        (void)cudaSetDevice(options.gpu_id);
        for (auto& [handle_hex, imported] : imported_handles) {
            (void)handle_hex;
            if (imported.ptr) {
                cudaIpcCloseMemHandle(imported.ptr);
            }
        }
        if (owned_device_buffer) {
            cudaFree(owned_device_buffer);
        }
        return exit_code;
    } catch (const std::exception& ex) {
        (void)write_recorder_status_json(
            options,
            options.session_id,
            options.stream_id,
            "failed",
            ++status_heartbeat_sequence,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            0,
            true,
            ex.what(),
            rolling_status_from_progress(options, 0),
            protocol_state);
        if (client_fd >= 0) {
            close(client_fd);
        }
        if (listen_fd >= 0) {
            close(listen_fd);
        }
        std::cerr << "external_recorder_ipc_probe failed: " << ex.what() << std::endl;
        return 1;
    }
}
