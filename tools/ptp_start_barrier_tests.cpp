// PTP start barrier: every camera thread must leave it with the same nonzero
// gate time, however the threads arrive.
//
// The barrier before 2026-12-22 read the count, then added to it. When the
// last cameras arrived together none saw itself as the last, no gate time was
// set, and all of them started with gate time 0.
// ORANGE_PTP_BARRIER_TEST_OLD_LOGIC builds the hammer against that logic, to
// show that it catches the race; it is never defined in the build.

#include "ptp_start_barrier.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace barrier = orange::ptp_start_barrier;

namespace {

constexpr int kCameras = 4;
constexpr unsigned long long kDelayNs = 3000000000ULL;
constexpr unsigned long long kCameraTimeNs = 1795444875896283794ULL;

void require(bool condition, const std::string& message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

struct Shared {
    uint64_t counter = 0;
    unsigned long long gate_ns = 0;
    std::atomic<bool> aborted{false};
    std::atomic<int> clock_reads{0};
};

struct CameraResult {
    bool ok = false;
    unsigned long long gate_ns = 0;
    std::string error;
};

template <typename ReadClock>
CameraResult start_camera(Shared* shared, ReadClock&& read_clock, std::chrono::milliseconds timeout)
{
    CameraResult result;
#ifdef ORANGE_PTP_BARRIER_TEST_OLD_LOGIC
    (void)timeout;
    if (__atomic_load_n(&shared->counter, __ATOMIC_RELAXED) == kCameras - 1) {
        __atomic_store_n(&shared->gate_ns, kDelayNs + read_clock(), __ATOMIC_RELAXED);
    }
    __sync_fetch_and_add(&shared->counter, 1);
    while (__atomic_load_n(&shared->counter, __ATOMIC_RELAXED) != kCameras) {
        usleep(10);
    }
    result.ok = true;
#else
    uint64_t index = 0;
    result.ok =
        barrier::Arrive(&shared->counter, &shared->gate_ns, kCameras, kDelayNs, read_clock, &index, &result.error) &&
        barrier::WaitForGate(&shared->counter, &shared->gate_ns, kCameras, timeout,
                             [&] { return shared->aborted.load(); }, [] { return true; }, &result.error);
    if (!result.ok) {
        shared->aborted = true;  // as acquire_frames does
    }
#endif
    result.gate_ns = __atomic_load_n(&shared->gate_ns, __ATOMIC_RELAXED);
    return result;
}

void test_simultaneous_arrivals_share_one_gate()
{
    constexpr int kRounds = 20000;
    std::vector<Shared> rounds(kRounds);
    std::vector<std::vector<CameraResult>> results(kRounds, std::vector<CameraResult>(kCameras));
    std::vector<std::atomic<int>> latches(kRounds);
    for (auto& latch : latches) latch = 0;

    std::vector<std::thread> threads;
    for (int camera = 0; camera < kCameras; ++camera) {
        threads.emplace_back([&, camera] {
            for (int round = 0; round < kRounds; ++round) {
                Shared& shared = rounds[round];
                // Start latch: spin until every thread is in this round.
                latches[round].fetch_add(1);
                for (int spins = 0; latches[round].load(std::memory_order_acquire) != kCameras; ++spins) {
                    if (spins > 20000) std::this_thread::yield();
                }
                results[round][camera] = start_camera(
                    &shared,
                    // A different time per read: two reads cannot look like one.
                    [&] { return kCameraTimeNs + static_cast<unsigned long long>(shared.clock_reads.fetch_add(1)); },
                    std::chrono::seconds(30));
            }
        });
    }
    for (auto& thread : threads) thread.join();

    int zero_gate = 0;
    int unequal = 0;
    int wrong_reads = 0;
    int failed = 0;
    for (int round = 0; round < kRounds; ++round) {
        const auto& cameras = results[round];
        zero_gate += std::any_of(cameras.begin(), cameras.end(), [](const auto& c) { return c.gate_ns == 0; });
        unequal += std::any_of(cameras.begin(), cameras.end(),
                               [&](const auto& c) { return c.gate_ns != cameras[0].gate_ns; });
        failed += std::any_of(cameras.begin(), cameras.end(), [](const auto& c) { return !c.ok; });
        wrong_reads += rounds[round].clock_reads.load() != 1;
    }
    std::cout << "simultaneous arrivals: rounds=" << kRounds << " zero_gate=" << zero_gate
              << " unequal=" << unequal << " not_one_clock_read=" << wrong_reads
              << " failed=" << failed << std::endl;
    require(zero_gate == 0, "a camera left the barrier with gate time 0");
    require(unequal == 0, "cameras left the barrier with different gate times");
    require(wrong_reads == 0, "the gate time was not computed exactly once");
    require(failed == 0, "a normal start failed at the barrier");
    require(rounds[0].gate_ns == kCameraTimeNs + kDelayNs, "gate time is not camera time plus delay");
}

#ifndef ORANGE_PTP_BARRIER_TEST_OLD_LOGIC
void test_no_release_before_the_gate_is_set()
{
    // The count is complete while the last camera still reads its clock.
    Shared shared;
    std::vector<CameraResult> results(kCameras);
    std::vector<std::thread> threads;
    for (int camera = 0; camera < kCameras; ++camera) {
        threads.emplace_back([&, camera] {
            results[camera] = start_camera(&shared, [] {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                return kCameraTimeNs;
            }, std::chrono::seconds(30));
        });
    }
    for (auto& thread : threads) thread.join();
    for (const auto& result : results) {
        require(result.ok && result.gate_ns == kCameraTimeNs + kDelayNs,
                "a camera was released before the gate time was set");
    }
}

void test_unreadable_clock_fails_every_camera()
{
    Shared shared;
    std::vector<CameraResult> results(kCameras);
    std::vector<std::thread> threads;
    const auto begin = std::chrono::steady_clock::now();
    for (int camera = 0; camera < kCameras; ++camera) {
        threads.emplace_back([&, camera] {
            results[camera] = start_camera(&shared, [] { return 0ULL; }, std::chrono::seconds(30));
        });
    }
    for (auto& thread : threads) thread.join();
    require(std::chrono::steady_clock::now() - begin < std::chrono::seconds(10),
            "an unreadable clock must fail at once, not at the timeout");
    int clock_errors = 0;
    for (const auto& result : results) {
        require(!result.ok && result.gate_ns == 0, "a start without a readable clock was reported good");
        require(!result.error.empty(), "a failed start has no reason");
        clock_errors += result.error.find("could not be read") != std::string::npos;
    }
    require(clock_errors == 1, "exactly one camera must report the unreadable clock");
}

void test_barrier_timeout_and_stop()
{
    Shared shared;
    const CameraResult alone = start_camera(&shared, [] { return kCameraTimeNs; }, std::chrono::milliseconds(20));
    require(!alone.ok && alone.error.find("1 of 4 cameras arrived") != std::string::npos,
            "a missing camera must time out: " + alone.error);

    std::string error;
    require(!barrier::WaitForGate(&shared.counter, &shared.gate_ns, kCameras, std::chrono::seconds(30),
                                  [] { return false; }, [] { return false; }, &error) &&
                error == "stream stopped at the PTP start barrier",
            "a stream stop must end the wait");
}

void test_zero_gate_guard()
{
    std::string error;
    require(!barrier::CheckGateTime(0, &error) && error.find("gate time is 0") != std::string::npos,
            "gate time 0 must be refused with a reason");
    error.clear();
    require(barrier::CheckGateTime(kCameraTimeNs, &error) && error.empty(), "a real gate time must pass");
}

void test_headless_arrival_wait()
{
    uint64_t counter = 2;
    const auto never = [] { return false; };
    require(barrier::WaitForArrivals(&counter, kCameras, std::chrono::milliseconds(20), never) ==
                barrier::ArrivalWait::kTimedOut,
            "a missing camera must end the headless wait");
    require(barrier::WaitForArrivals(&counter, kCameras, std::chrono::seconds(30), [] { return true; }) ==
                barrier::ArrivalWait::kStopped,
            "an aborted start must end the headless wait");
    counter = kCameras;
    require(barrier::WaitForArrivals(&counter, kCameras, std::chrono::seconds(30), never) ==
                barrier::ArrivalWait::kAllArrived,
            "all cameras arrived");
}
#endif

}  // namespace

int main()
{
    try {
        test_simultaneous_arrivals_share_one_gate();
#ifndef ORANGE_PTP_BARRIER_TEST_OLD_LOGIC
        test_no_release_before_the_gate_is_set();
        test_unreadable_clock_fails_every_camera();
        test_barrier_timeout_and_stop();
        test_zero_gate_guard();
        test_headless_arrival_wait();
#endif
    } catch (const std::exception& ex) {
        std::cerr << "ptp_start_barrier_tests failed: " << ex.what() << std::endl;
        return 1;
    }
    std::cout << "ptp_start_barrier_tests passed" << std::endl;
    return 0;
}
