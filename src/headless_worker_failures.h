// headless_worker_failures.h
//
// What a headless run does with a latched worker error (COffThreadMachine::
// HasFatalError), kept in one place. Policy: the worker and the recording go
// on to their normal end, and every finalize step runs; then the run's verdict
// is `fail` with a reason naming the worker, the camera and the message. This
// is the way a camera frame-id gap fails a run, not the way a dead camera
// thread does (that one skips the recorder finalize).
//
// Control thread only. Check() each worker once, after its thread has stopped
// (errors during the drain count too) and before it is destroyed.
#pragma once

#include "json.hpp"
#include "offthreadmachine.h"

#include <iostream>
#include <string>
#include <vector>

namespace orange::headless {

class WorkerFailures {
public:
    // Null and healthy workers are ignored. A latched one is kept and gets one
    // stderr line.
    void Check(const char* role, const std::string& camera_serial, const COffThreadMachine* worker)
    {
        if (!worker || !worker->HasFatalError()) return;
        std::string text = std::string(role) + " worker, camera " + camera_serial;
        if (worker->GetThreadName()[0] != '\0') text += std::string(" (") + worker->GetThreadName() + ")";
        const std::string message = worker->GetFatalErrorMessage();
        text += ": " + (message.empty() ? std::string("no message recorded") : message);
        const int further = worker->GetFatalErrorCount() - 1;
        if (further > 0) text += " [+" + std::to_string(further) + " more]";
        // The reason also goes into a quoted field of the results CSV.
        for (char& c : text) {
            if (c == '"') c = '\'';
            else if (c == '\n' || c == '\r') c = ' ';
        }
        std::cerr << "[headless][worker_fatal] " << text << std::endl;
        failures_.push_back({camera_serial, std::move(text)});
    }

    bool empty() const { return failures_.empty(); }

    // Empty = no failure. With a camera serial: that camera's workers only.
    std::string Reason(const std::string& camera_serial = std::string()) const
    {
        std::string reason;
        for (const auto& failure : failures_) {
            if (!camera_serial.empty() && failure.camera_serial != camera_serial) continue;
            reason += (reason.empty() ? "worker exception: " : "; ") + failure.text;
        }
        return reason;
    }

    // One camera's row of runs.json and the results CSV.
    void ApplyToCameraRow(const std::string& camera_serial, nlohmann::json* row) const
    {
        const std::string reason = Reason(camera_serial);
        if (reason.empty()) return;
        (*row)["pass_fail"] = "fail";
        (*row)["reason"] = reason;
    }

    // The run's entry in runs.json; a reason already there is kept in front.
    // True = the run failed (the process then exits nonzero).
    bool ApplyToRun(nlohmann::json* run_entry) const
    {
        if (failures_.empty()) return false;
        const std::string earlier = run_entry->value("reason", std::string());
        (*run_entry)["pass_fail"] = "fail";
        (*run_entry)["reason"] = earlier.empty() ? Reason() : earlier + "; " + Reason();
        return true;
    }

private:
    struct Failure {
        std::string camera_serial;
        std::string text;
    };
    std::vector<Failure> failures_;
};

}  // namespace orange::headless
