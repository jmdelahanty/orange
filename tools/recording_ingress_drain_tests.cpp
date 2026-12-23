// The external recorder's socket and its receive buffer belong to the handoff
// worker thread. At a recorder stop the GUI/headless main thread and the
// acquisition thread both ask RecordingIngress::IsDrained() while that worker
// is still reading RELEASE lines; the answer must come from the counters, never
// from a read of the socket (2026-12-22: it polled the socket, so up to three
// threads shared the unlocked receive buffer).
//
// The same ownership holds for ResetConnection(), which the GUI thread calls at
// every stop and record start while the worker keeps running (2026-12-23: it
// closed the socket and rewrote the session strings from the GUI thread). The
// reset_* cases below cover it.
//
// Runs the real RecordingIngress and its real worker against a stub recorder on
// a real AF_UNIX socket. No GPU, camera or recorder: the CUDA, SDK, encoder and
// startup-audit symbols the object needs are defined below, and the frames carry
// fake pointers that nothing dereferences. recv() is defined here to count calls
// per caller; the stub recorder uses read(), so every recv() is the client's.
//
// Also a ThreadSanitizer target (docs/thread_sanitizer_runbook.md).

#include "encoder_preprocess_worker.h"
#include "external_recorder_endpoint_overrides.h"
#include "external_recorder_ipc_protocol.h"
#include "recording_ingress.h"
#include "recording_startup_audit.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
thread_local bool t_asks_drain_state = false;  // set on the main/acquisition stand-ins
std::atomic<uint64_t> g_recv_by_asking_threads{0};
std::atomic<uint64_t> g_recv_by_worker{0};

thread_local bool t_resets = false;  // set around ResetConnection() on the GUI stand-in
std::atomic<uint64_t> g_close_by_resetting_thread{0};

// Holds the worker inside cudaIpcGetMemHandle (a frame with a new buffer).
std::mutex g_stuck_mutex;
std::condition_variable g_stuck_cv;
bool g_hold_worker = false;
bool g_worker_held = false;
}  // namespace

extern "C" int close(int fd)
{
    if (t_resets) {
        g_close_by_resetting_thread.fetch_add(1, std::memory_order_relaxed);
    }
    return static_cast<int>(syscall(SYS_close, fd));
}

extern "C" ssize_t recv(int fd, void* buffer, size_t bytes, int flags)
{
    (t_asks_drain_state ? g_recv_by_asking_threads : g_recv_by_worker)
        .fetch_add(1, std::memory_order_relaxed);
    return syscall(SYS_recvfrom, fd, buffer, bytes, flags, nullptr, nullptr);
}

// --- Symbols recording_ingress.cpp needs that this test must not provide for real ---

extern "C" {
cudaError_t cudaDeviceEnablePeerAccess(int, unsigned int) { return cudaSuccess; }
cudaError_t cudaDeviceGetPCIBusId(char* out, int len, int) { if (out && len > 0) out[0] = '\0'; return cudaSuccess; }
cudaError_t cudaDeviceGetStreamPriorityRange(int*, int*) { return cudaErrorNotSupported; }
cudaError_t cudaEventCreateWithFlags(cudaEvent_t*, unsigned int) { return cudaErrorNotSupported; }
cudaError_t cudaEventQuery(cudaEvent_t) { return cudaSuccess; }
cudaError_t cudaEventRecord(cudaEvent_t, cudaStream_t) { return cudaErrorNotSupported; }
cudaError_t cudaEventSynchronize(cudaEvent_t) { return cudaSuccess; }
cudaError_t cudaFree(void*) { return cudaSuccess; }
const char* cudaGetErrorString(cudaError_t) { return "stub"; }
cudaError_t cudaGetLastError(void) { return cudaSuccess; }
cudaError_t cudaIpcCloseMemHandle(void*) { return cudaSuccess; }
cudaError_t cudaIpcGetMemHandle(cudaIpcMemHandle_t* handle, void*)
{
    *handle = cudaIpcMemHandle_t{};
    std::unique_lock<std::mutex> lock(g_stuck_mutex);
    g_worker_held = g_hold_worker;
    g_stuck_cv.wait(lock, [] { return !g_hold_worker; });
    g_worker_held = false;
    return cudaSuccess;
}
cudaError_t cudaIpcOpenMemHandle(void**, cudaIpcMemHandle_t, unsigned int) { return cudaErrorNotSupported; }
cudaError_t cudaMalloc(void**, size_t) { return cudaErrorNotSupported; }
cudaError_t cudaMemcpyPeerAsync(void*, int, const void*, int, size_t, cudaStream_t) { return cudaErrorNotSupported; }
cudaError_t cudaMemset(void*, int, size_t) { return cudaErrorNotSupported; }
cudaError_t cudaSetDevice(int) { return cudaSuccess; }
cudaError_t cudaStreamCreateWithPriority(cudaStream_t*, unsigned int, int) { return cudaErrorNotSupported; }
cudaError_t cudaStreamSynchronize(cudaStream_t) { return cudaSuccess; }
}

namespace Emergent {
CEmergentFrameBase::CEmergentFrameBase() {}
CEmergentFrame::CEmergentFrame() {}
CEmergentFrame::~CEmergentFrame() {}
EVT_ERROR EVT_CameraQueueFrame(CEmergentCamera*, CEmergentFrame*) { return EVT_SUCCESS; }
}  // namespace Emergent

double EncoderPreprocessWorker::get_hw_fps() const { return 0.0; }
uint64_t EncoderPreprocessWorker::get_hw_encode_failures() const { return 0; }
uint64_t EncoderPreprocessWorker::get_hw_slow_frames() const { return 0; }
int EncoderPreprocessWorker::get_hw_queue_depth() const { return 0; }
bool EncoderPreprocessWorker::IsDrained() { return true; }

namespace orange {
RecordingStartupAudit& RecordingStartupAudit::Instance() { static RecordingStartupAudit audit; return audit; }
void RecordingStartupAudit::Mark(const std::string&, const char*, const std::string&, uint64_t) {}
bool RecordingStartupAudit::InWindow() const { return false; }
}  // namespace orange

namespace {

namespace ipc = orange::external_recorder::ipc;
using Clock = std::chrono::steady_clock;

constexpr int kFrameRate = 100;
constexpr int kGop = 25;
constexpr int kFrames = 200;  // below the worker's 240-entry queue
constexpr int kRounds = 5;
const std::string kSerial = "drain_test";

void require(bool condition, const std::string& message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <typename Predicate>
bool wait_until(Predicate predicate, std::chrono::milliseconds limit = std::chrono::seconds(20))
{
    const auto deadline = Clock::now() + limit;
    while (!predicate()) {
        if (Clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// ACKs each FRAME as deferred_release and holds every frame, as the recorder
// does with its NVENC tail. After the client's finalize it waits for Release(),
// then sends all RELEASE lines in one burst.
class StubRecorder {
public:
    explicit StubRecorder(const std::string& path)
    {
        listen_fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        require(path.size() < sizeof(addr.sun_path), "socket path too long");
        path.copy(addr.sun_path, path.size());
        require(listen_fd_ >= 0 &&
                    bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                    listen(listen_fd_, 1) == 0,
                "stub recorder could not listen");
        thread_ = std::thread([this] { Serve(); });
    }
    ~StubRecorder()
    {
        release_.store(true);
        ::shutdown(listen_fd_, SHUT_RDWR);
        thread_.join();
        close(listen_fd_);
    }
    void Release() { release_.store(true); }
    bool finalize_received() const { return finalize_received_.load(); }

private:
    static void Send(int fd, const std::string& data)
    {
        (void)!::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
    }

    void Serve()
    {
        const int fd = accept(listen_fd_, nullptr, nullptr);
        if (fd < 0) {
            return;
        }
        Send(fd, ipc::build_recorder_hello_line("external_ipc_" + kSerial, kSerial, kFrameRate, kGop));
        std::vector<std::string> held;
        std::string buffer;
        char chunk[4096];
        ssize_t n = 0;
        while ((n = read(fd, chunk, sizeof(chunk))) > 0) {
            buffer.append(chunk, static_cast<size_t>(n));
            size_t newline = 0;
            while ((newline = buffer.find('\n')) != std::string::npos) {
                const std::string line = buffer.substr(0, newline);
                buffer.erase(0, newline + 1);
                std::istringstream in(line);
                std::string kind, camera, frame_id;
                in >> kind >> camera >> frame_id;
                if (kind == "FRAME") {
                    held.push_back(frame_id);
                    Send(fd, "ACK " + frame_id + " deferred_release\n");
                } else if (line.find("command=finalize") != std::string::npos) {
                    finalize_received_.store(true);
                    while (!release_.load()) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                    std::string burst;
                    for (const std::string& id : held) {
                        burst += "RELEASE " + id + " stub\n";
                    }
                    held.clear();
                    Send(fd, burst);
                }
            }
        }
        close(fd);
    }

    int listen_fd_ = -1;
    std::atomic<bool> release_{false};
    std::atomic<bool> finalize_received_{false};
    std::thread thread_;
};

void drain_round(const std::string& socket_path)
{
    unlink(socket_path.c_str());
    orange::external_recorder::ScopedEndpointOverride endpoint(
        "ORANGE_EXTERNAL_RECORDER_SOCKET_CAM_" + kSerial, socket_path);
    StubRecorder recorder(socket_path);

    SafeQueue<WORKER_ENTRY*> recycled;
    std::unique_ptr<WORKER_ENTRY[]> entries(new WORKER_ENTRY[kFrames]{});
    static unsigned char fake_image = 0;
    RecordingIngress ingress(nullptr, -1, -1, kGop, kFrameRate, ResolvedRecordingConfig{},
                             &recycled, "external_ipc", kSerial, 16, 16);
    ingress.start();
    require(ingress.handoff_worker() && !ingress.handoff_worker()->HasFatalError(),
            "the external IPC handoff worker's error latch is not reachable");
    for (int i = 0; i < kFrames; ++i) {
        WORKER_ENTRY& entry = entries[i];
        entry.recording_frame_id = static_cast<uint64_t>(i + 1);
        entry.frame_id = i + 1;
        entry.width = entry.height = 16;
        entry.source_buffer_bytes = 256;
        entry.d_image = &fake_image;
        entry.ref_count.store(1);
        require(ingress.SubmitFrame(&entry), "frame was not accepted");
    }

    // The stop: the main thread requests the drain, then the main and the
    // acquisition thread both ask for the state until it says drained.
    std::atomic<bool> stop_asking{false};
    std::atomic<bool> recorder_may_release{false};
    std::atomic<int> drained_too_early{0};
    std::atomic<int> saw_drained{0};
    const auto ask_until_drained = [&] {
        t_asks_drain_state = true;
        while (!stop_asking.load()) {
            const bool may_release = recorder_may_release.load();
            if (ingress.IsDrained()) {
                // Re-read: the release may have been allowed after the first load.
                if (!may_release && !recorder_may_release.load()) {
                    drained_too_early.fetch_add(1);
                }
                saw_drained.fetch_add(1);
                return;
            }
            std::this_thread::yield();
        }
    };
    ingress.request_recording_drain();
    std::thread main_thread(ask_until_drained);
    std::thread acquisition_thread(ask_until_drained);

    const bool finalized = wait_until([&] { return recorder.finalize_received(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const bool drained_while_held = ingress.IsDrained();
    recorder_may_release.store(true);
    recorder.Release();
    const bool both_drained = wait_until([&] { return saw_drained.load() == 2; });
    const std::string state = ingress.DrainStateSummary();
    stop_asking.store(true);
    main_thread.join();
    acquisition_thread.join();
    const RecordingIngressStats stats = ingress.GetStats();
    ingress.shutdown();

    std::set<uint64_t> returned;
    int returned_count = 0;
    WORKER_ENTRY* entry = nullptr;
    while (recycled.pop(entry)) {
        returned.insert(entry->recording_frame_id);
        ++returned_count;
    }

    require(g_recv_by_asking_threads.load() == 0,
            "IsDrained() read the recorder socket from a thread that does not own it (" +
                std::to_string(g_recv_by_asking_threads.load()) + " recv calls)");
    require(finalized, "the worker never sent finalize: " + state);
    require(!drained_while_held && drained_too_early.load() == 0,
            "drained was reported while the recorder still held frames");
    require(both_drained, "the drain did not complete on the worker's reads alone: " + state);
    require(stats.external_ipc_frames_acked == kFrames && stats.external_ipc_failures == 0 &&
                stats.external_ipc_ack_timeouts == 0 && stats.external_ipc_drain_ack_timeouts == 0,
            "frames were not all acknowledged: " + state);
    require(returned_count == kFrames && returned.size() == static_cast<size_t>(kFrames),
            "not every frame went back to the pool exactly once: " + std::to_string(returned_count));
}

// Accepts one connection after another, says hello with the session it is told
// to serve, streams status lines so the worker's polls keep finding bytes, and
// ACKs frames as deferred_release (never releasing them) while acks are allowed.
class ResetRecorder {
public:
    ResetRecorder(const std::string& path, const std::string& session, bool stream_status)
        : session_(session), stream_status_(stream_status)
    {
        unlink(path.c_str());
        listen_fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        path.copy(addr.sun_path, sizeof(addr.sun_path) - 1);
        require(listen_fd_ >= 0 &&
                    bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                    listen(listen_fd_, 4) == 0,
                "reset recorder could not listen");
        thread_ = std::thread([this] { Serve(); });
    }
    ~ResetRecorder()
    {
        stop_.store(true);
        ::shutdown(listen_fd_, SHUT_RDWR);
        thread_.join();
        close(listen_fd_);
    }
    void AllowAcks(bool allow) { allow_acks_.store(allow); }
    int hellos() const { return hellos_.load(); }          // client hellos naming our session
    int disconnects() const { return disconnects_.load(); }
    int frames() const { return frames_.load(); }

private:
    void Serve()
    {
        while (!stop_.load()) {
            const int fd = accept(listen_fd_, nullptr, nullptr);
            if (fd < 0) {
                return;
            }
            const auto send_line = [fd](const std::string& line) {
                return ::send(fd, line.data(), line.size(), MSG_NOSIGNAL | MSG_DONTWAIT) > 0;
            };
            send_line(ipc::build_recorder_hello_line(session_, kSerial, kFrameRate, kGop));
            std::vector<std::string> unacked;
            std::string buffer;
            uint64_t beat = 0;
            while (!stop_.load()) {
                char chunk[4096];
                const ssize_t n = syscall(SYS_recvfrom, fd, chunk, sizeof(chunk), MSG_DONTWAIT, nullptr, nullptr);
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                    disconnects_.fetch_add(1);
                    break;
                }
                buffer.append(chunk, n > 0 ? static_cast<size_t>(n) : 0);
                size_t newline = 0;
                while ((newline = buffer.find('\n')) != std::string::npos) {
                    std::istringstream in(buffer.substr(0, newline));
                    std::string kind, camera, frame_id;
                    in >> kind >> camera >> frame_id;
                    if (kind == ipc::kClientHelloKind &&
                        in.str().find("session_id=" + session_) != std::string::npos) {
                        hellos_.fetch_add(1);
                    } else if (kind == "FRAME") {
                        unacked.push_back(frame_id);
                        frames_.fetch_add(1);
                    }
                    buffer.erase(0, newline + 1);
                }
                if (allow_acks_.load()) {
                    for (const std::string& id : unacked) {
                        send_line("ACK " + id + " deferred_release\n");
                    }
                    unacked.clear();
                }
                // About one line per ms: a poll reads until the socket is empty,
                // so lines faster than it can read them would never let it end.
                if (stream_status_ && ++beat % 10 == 0) {
                    send_line(ipc::build_recorder_status_line(
                        session_, kSerial, "recording", beat, 0, 0, 0, 0, false));
                }
                usleep(100);
            }
            close(fd);
        }
    }

    const std::string session_;
    const bool stream_status_;
    int listen_fd_ = -1;
    std::atomic<bool> stop_{false};
    std::atomic<bool> allow_acks_{true};
    std::atomic<int> hellos_{0};
    std::atomic<int> disconnects_{0};
    std::atomic<int> frames_{0};
    std::thread thread_;
};

const std::string kSocketSetting = "ORANGE_EXTERNAL_RECORDER_SOCKET_CAM_" + kSerial;
const std::string kSessionSetting = "ORANGE_EXTERNAL_RECORDER_SESSION_ID_CAM_" + kSerial;

// Declare the entries before it: the worker may hold them until it is destroyed.
struct TestIngress {
    SafeQueue<WORKER_ENTRY*> recycled;
    RecordingIngress ingress{nullptr, -1, -1, kGop, kFrameRate, ResolvedRecordingConfig{},
                             &recycled, "external_ipc", kSerial, 16, 16};

    // Milliseconds the caller was held.
    double Reset()
    {
        const auto start = Clock::now();
        t_resets = true;
        ingress.reset_external_ipc_connection();
        t_resets = false;
        return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    }
    int CountRecycled()
    {
        WORKER_ENTRY* entry = nullptr;
        while (recycled.pop(entry)) {
            ++recycled_count_;
        }
        return recycled_count_;
    }

private:
    int recycled_count_ = 0;
};

void fill_entry(WORKER_ENTRY& entry, int frame, unsigned char* image)
{
    entry.recording_frame_id = static_cast<uint64_t>(frame);
    entry.frame_id = frame;
    entry.width = entry.height = 16;
    entry.source_buffer_bytes = 256;
    entry.d_image = image;
    entry.ref_count.store(1);
}

void require_owner_closes()
{
    require(g_close_by_resetting_thread.load() == 0,
            "ResetConnection() closed the recorder socket on the calling thread while the worker was running");
}

// The GUI's sequence between two recordings with owner push on: the worker
// polls a socket that keeps delivering lines, the caller resets, the next recorder
// comes up under a new session id and path, and the worker connects to it.
void reset_while_polling(const std::string& folder)
{
    setenv("ORANGE_EXTERNAL_RECORDER_OWNER_PUSH", "1", 1);
    TestIngress test;
    unsetenv("ORANGE_EXTERNAL_RECORDER_OWNER_PUSH");
    for (int i = 0; i < 5; ++i) {
        const std::string session = "session_" + std::to_string(i);
        const std::string path = folder + "/" + session + ".sock";
        {
            ResetRecorder recorder(path, session, true);
            orange::external_recorder::ScopedEndpointOverride socket(kSocketSetting, path);
            orange::external_recorder::ScopedEndpointOverride id(kSessionSetting, session);
            if (i == 0) {
                test.ingress.start();
            }
            require(wait_until([&] { return recorder.hellos() == 1; }),
                    "the worker did not connect with the refreshed session " + session);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            const double held_ms = test.Reset();
            std::cout << "reset of a polling worker held the caller " << held_ms << " ms" << std::endl;
            require(held_ms < 1000.0, "reset of a polling worker took " + std::to_string(held_ms) + " ms");
            require(wait_until([&] { return recorder.disconnects() == 1; }),
                    "the old connection was not closed by the reset");
        }
        unlink(path.c_str());
        test.Reset();  // record start: nothing connected, or a reconnect to the old recorder
    }
    test.ingress.shutdown();
    require_owner_closes();
}

// Three frames held by the recorder, a fourth waiting for its ACK when the
// reset is requested. The reset waits for that frame; nothing is counted as a
// failure and each entry goes back to the pool once.
void reset_with_frames_in_hand(const std::string& folder)
{
    const std::string path = folder + "/in_hand.sock";
    ResetRecorder recorder(path, "in_hand", false);
    orange::external_recorder::ScopedEndpointOverride socket(kSocketSetting, path);
    orange::external_recorder::ScopedEndpointOverride id(kSessionSetting, "in_hand");
    std::unique_ptr<WORKER_ENTRY[]> entries(new WORKER_ENTRY[4]{});
    TestIngress test;
    test.ingress.start();
    static unsigned char image = 0;
    const auto submit = [&](int frame) {
        fill_entry(entries[frame - 1], frame, &image);
        require(test.ingress.SubmitFrame(&entries[frame - 1]), "frame was not accepted");
    };
    for (int frame = 1; frame <= 3; ++frame) {
        submit(frame);
    }
    require(wait_until([&] { return test.ingress.GetStats().external_ipc_frames_acked == 3; }),
            "the first frames were not acknowledged");
    recorder.AllowAcks(false);
    submit(4);
    require(wait_until([&] { return recorder.frames() == 4; }), "frame 4 did not reach the recorder");
    std::thread late_ack([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        recorder.AllowAcks(true);
    });
    test.Reset();
    const RecordingIngressStats at_return = test.ingress.GetStats();
    const int recycled_at_return = test.CountRecycled();
    late_ack.join();
    require(wait_until([&] { return test.ingress.IsDrained(); }), "the worker did not finish frame 4");
    const RecordingIngressStats stats = test.ingress.GetStats();
    test.ingress.shutdown();

    require(stats.external_ipc_frames_acked == 4 && stats.external_ipc_failures == 0,
            "the reset broke the frame in hand: acked=" + std::to_string(stats.external_ipc_frames_acked) +
                " failures=" + std::to_string(stats.external_ipc_failures));
    require(at_return.deferred_release_pending == 0 && recycled_at_return == 4,
            "entries were not released when the reset returned: " + std::to_string(recycled_at_return));
    require(test.CountRecycled() == 4, "an entry went back to the pool more than once");
    require_owner_closes();
}

// No worker thread (not started yet, or joined): the caller resets at once.
void reset_without_worker()
{
    TestIngress test;
    require(test.Reset() < 200.0, "reset before the start waited for a worker that does not run");
    test.ingress.start();
    test.ingress.request_stop();
    require(test.Reset() < 200.0, "reset after the stop waited for a worker that does not run");
    require_owner_closes();
}

// A worker stuck in a driver call: the caller gives up after the bound and the
// worker does the reset when it comes back.
void reset_with_stuck_worker(const std::string& folder)
{
    const std::string path = folder + "/stuck.sock";
    ResetRecorder recorder(path, "stuck", false);
    orange::external_recorder::ScopedEndpointOverride socket(kSocketSetting, path);
    orange::external_recorder::ScopedEndpointOverride id(kSessionSetting, "stuck");
    setenv("ORANGE_EXTERNAL_RECORDER_ACK_TIMEOUT_MS", "200", 1);
    std::unique_ptr<WORKER_ENTRY[]> entries(new WORKER_ENTRY[1]{});
    TestIngress test;
    unsetenv("ORANGE_EXTERNAL_RECORDER_ACK_TIMEOUT_MS");
    test.ingress.start();
    require(wait_until([&] { return recorder.hellos() == 1; }), "the worker did not connect");
    {
        std::lock_guard<std::mutex> lock(g_stuck_mutex);
        g_hold_worker = true;
    }
    static unsigned char image = 0;
    fill_entry(entries[0], 1, &image);
    require(test.ingress.SubmitFrame(&entries[0]), "frame was not accepted");
    const bool held = wait_until([] {
        std::lock_guard<std::mutex> lock(g_stuck_mutex);
        return g_worker_held;
    });
    const double held_ms = test.Reset();
    const int disconnects_while_stuck = recorder.disconnects();
    {
        std::lock_guard<std::mutex> lock(g_stuck_mutex);
        g_hold_worker = false;
    }
    g_stuck_cv.notify_all();
    require(held, "the worker was not held");
    require(disconnects_while_stuck == 0, "the socket was closed under the stuck worker");
    require(held_ms >= 400.0 && held_ms < 1500.0,
            "the bounded wait was " + std::to_string(held_ms) + " ms, expected about 450");
    require(wait_until([&] { return recorder.disconnects() == 1 && test.CountRecycled() == 1; }),
            "the late reset was not done when the worker came back");
    require(wait_until([&] { return recorder.hellos() == 2; }), "the worker did not reconnect after the late reset");
    test.ingress.shutdown();
    require_owner_closes();
}

// IsDrained() must not say "drained" between the worker's pop and its frame
// count: every frame is back in the pool by the time drained is reported.
void drained_only_after_the_frame_in_hand()
{
    constexpr int kSingles = 1500;
    std::unique_ptr<WORKER_ENTRY[]> entries(new WORKER_ENTRY[kSingles]{});
    TestIngress test;  // no recorder: each frame fails its connect and is recycled
    test.ingress.start();
    static unsigned char image = 0;
    int early = 0;
    for (int frame = 1; frame <= kSingles; ++frame) {
        fill_entry(entries[frame - 1], frame, &image);
        require(test.ingress.SubmitFrame(&entries[frame - 1]), "frame was not accepted");
        while (!test.ingress.IsDrained()) {
        }
        if (test.CountRecycled() != frame) {
            ++early;
            require(wait_until([&] { return test.CountRecycled() == frame; }), "a frame was lost");
        }
    }
    test.ingress.shutdown();
    require(early == 0, "drained was reported with a frame in hand, " + std::to_string(early) + " of " +
                            std::to_string(kSingles) + " times");
}

}  // namespace

int main(int argc, char** argv)
{
    // One case by name (default: all).
    const std::string only = argc > 1 ? argv[1] : "";
    const auto selected = [&](const char* name) { return only.empty() || only == name; };
    // Let the stub hold every frame (the default soft cap is 32).
    setenv("ORANGE_EXTERNAL_RECORDER_MAX_DEFERRED", "4096", 1);
    char folder[] = "/tmp/orange_ingress_drain_XXXXXX";
    if (!mkdtemp(folder)) {
        std::cerr << "mkdtemp failed" << std::endl;
        return 1;
    }
    const std::string socket_path = std::string(folder) + "/recorder.sock";
    int result = 0;
    try {
        if (selected("drain")) {
            for (int round = 0; round < kRounds; ++round) {
                drain_round(socket_path);
            }
            require(g_recv_by_worker.load() > 0, "the recv() counter was not in the path");
        }
        if (selected("reset_polling")) reset_while_polling(folder);
        if (selected("reset_in_hand")) reset_with_frames_in_hand(folder);
        if (selected("reset_no_worker")) reset_without_worker();
        if (selected("reset_stuck")) reset_with_stuck_worker(folder);
        if (selected("drained_in_hand")) drained_only_after_the_frame_in_hand();
        std::cout << "recording_ingress_drain_tests passed" << std::endl;
    } catch (const std::exception& error) {
        std::cerr << "recording_ingress_drain_tests FAILED: " << error.what() << std::endl;
        result = 1;
    }
    for (const char* name : {"recorder", "in_hand", "stuck"}) {
        unlink((std::string(folder) + "/" + name + ".sock").c_str());
    }
    rmdir(folder);
    return result;
}
