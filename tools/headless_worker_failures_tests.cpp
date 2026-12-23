// tools/headless_worker_failures_tests.cpp
//
// A headless run in which a worker latched an exception ends as `fail`, with a
// reason naming the worker, the camera and the message
// (src/headless_worker_failures.h). Real worker threads (CThreadWorker over
// COffThreadMachine) with a stand-in job; no camera, no GPU. The order is the
// client's shutdown order: stop the thread, read the latch, destroy the worker.
#include "headless_worker_failures.h"
#include "threadworker.h"

#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using orange::headless::WorkerFailures;

void check(bool value, const std::string& message)
{
    if (!value) throw std::runtime_error(message);
}

bool contains(const std::string& text, const std::string& part)
{
    return text.find(part) != std::string::npos;
}

// Throws on every negative item and keeps running, as the pipeline workers do.
class StandInWorker final : public CThreadWorker<int> {
public:
    explicit StandInWorker(const char* name) : CThreadWorker<int>(name) {}

private:
    bool WorkerFunction(int* item) override
    {
        if (*item < 0) throw std::runtime_error("job " + std::to_string(*item) + " \"failed\"\nin CUDA");
        return false;
    }
};

// Runs the jobs, stops the thread (which drains the queue), checks the latch,
// destroys the worker.
void run_and_check(const char* role, const std::string& camera, const std::string& name,
                   std::vector<int> jobs, WorkerFailures* failures)
{
    auto worker = std::make_unique<StandInWorker>(name.c_str());
    check(worker->StartThread() == 0, "worker did not start");
    for (int& job : jobs) check(worker->PutObjectToQueueIn(&job), "job not queued");
    worker->StopThread();
    failures->Check(role, camera, worker.get());
}

nlohmann::json passing_run()
{
    return {{"status", "completed"}, {"pass_fail", "pass"}};
}

void healthy_workers_leave_the_verdict_alone()
{
    WorkerFailures failures;
    failures.Check("pose", "2010093", nullptr);  // a run without a pose stage
    run_and_check("yolo", "2010093", "Yolo_Cam_2010093", {1, 2, 3}, &failures);
    check(failures.empty() && failures.Reason().empty(), "a healthy worker was reported");

    nlohmann::json row = {{"pass_fail", "pass"}, {"reason", "meets current policy"}};
    nlohmann::json run = passing_run();
    failures.ApplyToCameraRow("2010093", &row);
    check(!failures.ApplyToRun(&run), "a healthy run was failed");
    check(row == nlohmann::json({{"pass_fail", "pass"}, {"reason", "meets current policy"}}),
          "a healthy camera row changed");
    check(run == passing_run(), "a healthy run entry changed");
}

void latched_workers_fail_the_run()
{
    WorkerFailures failures;
    std::ostringstream captured;
    std::streambuf* const old_buffer = std::cerr.rdbuf(captured.rdbuf());
    try {
        run_and_check("yolo", "2010093", "Yolo_Cam_2010093", {1, -2, 3, -4, -5}, &failures);
        run_and_check("yolo", "2010094", "Yolo_Cam_2010094", {1, 2}, &failures);
        run_and_check("pose", "2010095", "Pose_Cam_2010095", {-7}, &failures);
    } catch (...) {
        std::cerr.rdbuf(old_buffer);
        throw;
    }
    std::cerr.rdbuf(old_buffer);

    const std::string log = captured.str();
    size_t lines = 0;
    for (char c : log) lines += c == '\n';
    check(lines == 2 && contains(log, "camera 2010093") && contains(log, "camera 2010095"),
          "expected one stderr line per latched worker, got:\n" + log);

    nlohmann::json run = passing_run();
    check(failures.ApplyToRun(&run), "the run did not fail");
    const std::string reason = run.value("reason", "");
    check(run.value("pass_fail", "") == "fail", "run pass_fail is not fail");
    check(run.value("status", "") == "completed", "the recording completed; status must stay");
    check(contains(reason, "yolo worker, camera 2010093 (Yolo_Cam_2010093): job -2 'failed' in CUDA"),
          "the reason does not name worker, camera and first message: " + reason);
    check(contains(reason, "[+2 more]"), "the further errors are not counted: " + reason);
    check(contains(reason, "pose worker, camera 2010095"), "the second worker is missing: " + reason);
    check(!contains(reason, "2010094"), "a healthy camera is named: " + reason);
    check(reason.find_first_of("\"\n") == std::string::npos, "the reason would break the CSV: " + reason);

    nlohmann::json bad = {{"pass_fail", "pass"}, {"reason", "meets current policy"}};
    nlohmann::json good = bad;
    failures.ApplyToCameraRow("2010093", &bad);
    failures.ApplyToCameraRow("2010094", &good);
    check(bad.value("pass_fail", "") == "fail" && contains(bad.value("reason", ""), "2010093") &&
              !contains(bad.value("reason", ""), "2010095"),
          "the failed camera's row is wrong: " + bad.dump());
    check(good.value("pass_fail", "") == "pass", "the healthy camera's row was failed");

    // A run that failed for another reason too keeps that reason.
    nlohmann::json failed = {{"status", "failed"}, {"reason", "recording session returned nonzero exit code"}};
    check(failures.ApplyToRun(&failed), "the run did not fail");
    check(failed.value("reason", "").rfind("recording session returned nonzero exit code; worker exception: ", 0) == 0,
          "the earlier reason was lost: " + failed.dump());
}

}  // namespace

int main()
{
    try {
        healthy_workers_leave_the_verdict_alone();
        latched_workers_fail_the_run();
    } catch (const std::exception& ex) {
        std::cerr << "[FAIL] " << ex.what() << std::endl;
        return 1;
    }
    std::cout << "headless_worker_failures_tests passed" << std::endl;
    return 0;
}
