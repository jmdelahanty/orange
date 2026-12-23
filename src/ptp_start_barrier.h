#pragma once

// The PTP start barrier without the camera SDK, so it can be tested with
// plain threads (tools/ptp_start_barrier_tests.cpp). start_ptp_sync in
// video_capture.cpp is the only production caller of Arrive and WaitForGate,
// and grab_frames_after_countdown there of CountDownToGate.

#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>

namespace orange::ptp_start_barrier {

inline void SetError(std::string* error_out, const std::string& message)
{
    if (error_out && error_out->empty()) {
        *error_out = message;
    }
}

// Counts this camera in and returns its arrival index in *index_out. The
// atomic add picks the last camera, so exactly one camera reads its clock and
// publishes the gate time, however the threads arrive. Returns false when
// that clock reads 0: no gate time is published and the start must fail.
template <typename ReadCameraTimeNs>
bool Arrive(uint64_t* counter,
            unsigned long long* gate_time_ns,
            const uint64_t num_cameras,
            const unsigned long long delay_ns,
            ReadCameraTimeNs&& read_camera_time_ns,
            uint64_t* index_out,
            std::string* error_out)
{
    const uint64_t index = __atomic_fetch_add(counter, uint64_t{1}, __ATOMIC_ACQ_REL);
    *index_out = index;
    if (index + 1 != num_cameras) {
        return true;
    }
    const unsigned long long camera_time_ns = read_camera_time_ns();
    if (camera_time_ns == 0) {
        SetError(error_out, "PTP start barrier: the camera's PTP time could not be read, so there is no gate time");
        return false;
    }
    __atomic_store_n(gate_time_ns, camera_time_ns + delay_ns, __ATOMIC_RELEASE);
    return true;
}

// Waits for the gate time itself, not for the camera count: the count is
// complete before the last camera has read its clock.
template <typename Aborted, typename KeepRunning>
bool WaitForGate(const uint64_t* counter,
                 const unsigned long long* gate_time_ns,
                 const uint64_t num_cameras,
                 const std::chrono::milliseconds timeout,
                 Aborted&& aborted,
                 KeepRunning&& keep_running,
                 std::string* error_out)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (__atomic_load_n(gate_time_ns, __ATOMIC_ACQUIRE) == 0) {
        if (aborted()) {
            SetError(error_out, "another camera aborted the PTP start");
            return false;
        }
        if (!keep_running()) {
            SetError(error_out, "stream stopped at the PTP start barrier");
            return false;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            SetError(error_out,
                "PTP start barrier: " + std::to_string(__atomic_load_n(counter, __ATOMIC_ACQUIRE)) + " of " +
                std::to_string(num_cameras) + " cameras arrived within " +
                std::to_string(std::chrono::duration_cast<std::chrono::seconds>(timeout).count()) +
                " s and no gate time was set");
            return false;
        }
        usleep(10);
    }
    return true;
}

// Last check before the gate registers are written, for the local barrier and
// for a gate time sent by the network controller. A camera given gate time 0
// would start on its own, not with the others.
inline bool CheckGateTime(const unsigned long long gate_time_ns, std::string* error_out)
{
    if (gate_time_ns != 0) {
        return true;
    }
    SetError(error_out, "PTP gate time is 0: the cameras would start unsynchronized");
    return false;
}

// What the camera answered when the two gate registers were written and read
// back. The *_error fields are SDK return codes, 0 is success.
struct GateRegisterAnswers {
    int write_high_error = 0;
    int write_low_error = 0;
    int read_high_error = 0;
    int read_low_error = 0;
    unsigned long long readback_ns = 0;
};

// The camera must confirm the gate time. An unreadable gate is refused like a
// wrong one: nothing else would show that this camera waits for another time.
inline bool CheckGateRegisters(const unsigned long long gate_time_ns,
                               const GateRegisterAnswers& answers,
                               std::string* error_out)
{
    if (answers.write_high_error != 0 || answers.write_low_error != 0) {
        SetError(error_out, "PTP gate time could not be written to the camera (SDK error high=" +
                                std::to_string(answers.write_high_error) +
                                " low=" + std::to_string(answers.write_low_error) + ")");
        return false;
    }
    if (answers.read_high_error != 0 || answers.read_low_error != 0) {
        SetError(error_out, "PTP gate time was written but could not be read back from the camera (SDK error high=" +
                                std::to_string(answers.read_high_error) +
                                " low=" + std::to_string(answers.read_low_error) + ")");
        return false;
    }
    if (answers.readback_ns != gate_time_ns) {
        SetError(error_out, "PTP gate time differs in the camera: wrote " + std::to_string(gate_time_ns) +
                                " ns, read back " + std::to_string(answers.readback_ns) + " ns");
        return false;
    }
    return true;
}

// Waits until the camera's clock passes the gate time. The first good clock
// read must still be before the gate: otherwise nothing shows that the camera
// was armed in time, and it may not have started with the others.
// read_camera_time_ns(&time_ns) returns an SDK error code, 0 is success. A
// failed read is retried until the timeout and never used as a time.
template <typename ReadCameraTimeNs, typename KeepRunning, typename PrintSecondsLeft>
bool CountDownToGate(const unsigned long long gate_time_ns,
                     const std::chrono::milliseconds timeout,
                     ReadCameraTimeNs&& read_camera_time_ns,
                     KeepRunning&& keep_running,
                     PrintSecondsLeft&& print_seconds_left,
                     std::string* error_out)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    bool gate_seen_ahead = false;
    unsigned long long failed_reads = 0;
    bool last_read_failed = false;
    int last_read_error = 0;
    unsigned long long next_print_ns = 0;
    while (true) {
        if (!keep_running()) {
            SetError(error_out, "stream stopped during the PTP gate countdown");
            return false;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            const std::string within = " within " +
                std::to_string(std::chrono::duration_cast<std::chrono::seconds>(timeout).count()) + " s";
            SetError(error_out, last_read_failed
                ? "camera PTP clock could not be read during the gate countdown" + within + " (" +
                      std::to_string(failed_reads) + " failed reads, last SDK error " +
                      std::to_string(last_read_error) + ")"
                : "camera PTP time did not reach the gate time" + within);
            return false;
        }
        unsigned long long camera_time_ns = 0;
        last_read_error = read_camera_time_ns(&camera_time_ns);
        last_read_failed = last_read_error != 0 || camera_time_ns == 0;
        if (last_read_failed) {
            ++failed_reads;
            usleep(1000);
            continue;
        }
        if (!gate_seen_ahead && camera_time_ns >= gate_time_ns) {
            char late_ms[32];
            std::snprintf(late_ms, sizeof(late_ms), "%.3f",
                          static_cast<double>(camera_time_ns - gate_time_ns) / 1e6);
            SetError(error_out, std::string("PTP gate time had already passed by ") + late_ms +
                " ms at the first clock read of the countdown (" + std::to_string(failed_reads) +
                " failed reads before it): this camera may not have started with the others");
            return false;
        }
        gate_seen_ahead = true;
        if (camera_time_ns > gate_time_ns) {
            return true;
        }
        if (camera_time_ns > next_print_ns) {
            print_seconds_left((gate_time_ns - camera_time_ns) / 1000000000);
            next_print_ns = camera_time_ns + 1000000000;  // 1 s
        }
    }
}

enum class ArrivalWait { kAllArrived, kStopped, kTimedOut };

// The headless client's wait for every camera thread to reach the barrier.
template <typename Stop>
ArrivalWait WaitForArrivals(const uint64_t* counter,
                            const uint64_t num_cameras,
                            const std::chrono::milliseconds timeout,
                            Stop&& stop)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (__atomic_load_n(counter, __ATOMIC_ACQUIRE) != num_cameras) {
        if (stop()) {
            return ArrivalWait::kStopped;
        }
        if (std::chrono::steady_clock::now() > deadline) {
            return ArrivalWait::kTimedOut;
        }
        usleep(10);
    }
    return ArrivalWait::kAllArrived;
}

}  // namespace orange::ptp_start_barrier
