// src/worker_step_failure.h
//
// "<step>: <error>" for COffThreadMachine::NoteWorkerException, built in a
// fixed buffer: a catch on a per-frame path must not allocate (and so throw)
// before it has given back what the frame holds. A longer text is cut.
#pragma once

#include <cstdio>

namespace orange {

class WorkerStepFailure {
public:
    WorkerStepFailure(const char* step, const char* error) noexcept
    {
        std::snprintf(text_, sizeof(text_), "%s: %s", step, error);
    }
    const char* what() const noexcept { return text_; }

private:
    char text_[512];
};

}  // namespace orange
