// The external recorder's socket and its receive buffer belong to the handoff
// worker thread. At a recorder stop the GUI/headless main thread and the
// acquisition thread both ask RecordingIngress::IsDrained() while that worker
// is still reading RELEASE lines; the answer must come from the counters, never
// from a read of the socket (2026-12-22: it polled the socket, so up to three
// threads shared the unlocked receive buffer).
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
#include <cstdlib>
#include <iostream>
#include <memory>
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
}  // namespace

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
cudaError_t cudaIpcGetMemHandle(cudaIpcMemHandle_t* handle, void*) { *handle = cudaIpcMemHandle_t{}; return cudaSuccess; }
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

}  // namespace

int main()
{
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
        for (int round = 0; round < kRounds; ++round) {
            drain_round(socket_path);
        }
        require(g_recv_by_worker.load() > 0, "the recv() counter was not in the path");
        std::cout << "recording_ingress_drain_tests passed" << std::endl;
    } catch (const std::exception& error) {
        std::cerr << "recording_ingress_drain_tests FAILED: " << error.what() << std::endl;
        result = 1;
    }
    unlink(socket_path.c_str());
    rmdir(folder);
    return result;
}
