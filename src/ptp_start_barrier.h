#pragma once

// The PTP start barrier without the camera SDK, so it can be tested with
// plain threads (tools/ptp_start_barrier_tests.cpp). start_ptp_sync in
// video_capture.cpp is the only production caller of Arrive and WaitForGate.

#include <unistd.h>

#include <chrono>
#include <cstdint>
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
