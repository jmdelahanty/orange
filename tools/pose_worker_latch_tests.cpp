// tools/pose_worker_latch_tests.cpp
//
// A pose or crop error reaches the worker's fatal-error latch (the GUI banner
// and the headless verdict), and changes nothing else. The real PoseWorker and
// CropProducerWorker run over a fake CUDA runtime and a fake TensorRT
// (tools/fake_pose_gpu.h); no GPU, no camera. The test thread plays the YOLO
// thread: it calls EnqueueDeviceStage and ProcessEntryInline.
#include "fake_pose_gpu.h"

#include "NvEncoder/NvCodecUtils.h"
#include "crop_and_encode_worker.h"
#include "crop_preview_worker.h"
#include "crop_producer_worker.h"
#include "json.hpp"
#include "pose_worker.h"
#include "timing/log_writer.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

// What the linked sources need from the rest of the program.
simplelogger::Logger* logger = simplelogger::LoggerFactory::CreateConsoleLogger();
bool make_folder(std::string path)
{
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return !ec;
}
std::string build_model_id_from_path(const std::string&) { return "fake_pose"; }
// The crop producer runs without these two workers here.
bool CropAndEncodeWorker::TryEnqueueJob(CropEncodeJob*) { std::abort(); }
CropPreviewCadence::Decision CropPreviewWorker::EvaluateOffer(bool) { std::abort(); }
bool CropPreviewWorker::TryEnqueuePreview(CropPreviewJob*) { std::abort(); }

namespace {

void check(bool value, const std::string& message)
{
    if (!value) throw std::runtime_error(message);
}

bool contains(const std::string& text, const std::string& part)
{
    return text.find(part) != std::string::npos;
}

std::string g_root;
int g_case = 0;

// One camera's pose worker, crop producer and one frame, recording.
struct Rig {
    CameraParams camera{};
    SafeQueue<WORKER_ENTRY*> recycle;
    DetectRoi roi{};
    std::vector<unsigned char> image = std::vector<unsigned char>(512 * 512);
    WORKER_ENTRY entry{};
    std::string folder = g_root + "/" + std::to_string(++g_case);
    std::unique_ptr<CropProducerWorker> crops;
    std::unique_ptr<PoseWorker> pose;

    explicit Rig(bool device_stage, bool graphs = true)
    {
        fake_gpu::fail("", 0);
        setenv("ORANGE_POSE_DEVICE_GRAPH", graphs ? "1" : "0", 1);
        camera.camera_serial = "latch";
        camera.width = camera.height = 512;
        roi.valid = 1;
        entry.width = entry.height = 512;
        entry.d_image = image.data();
        entry.d_detect_roi = &roi;
        entry.recording_folder = folder;
        entry.detections.resize(1);
        entry.detections[0].rect = {200.0f, 200.0f, 40.0f, 40.0f};
        entry.detections[0].prob = 0.9f;
        crops = std::make_unique<CropProducerWorker>("Crops", &camera, recycle, nullptr, 256);
        pose = std::make_unique<PoseWorker>("Pose", &camera, crops->GetCropProducer());
        crops->SetPoseWorker(pose.get(), !device_stage);
        std::string error;
        if (device_stage) check(pose->EnableDeviceStage(fake_gpu::kInputPx, &error), "device stage: " + error);
        pose->RotateRecordingFolder(folder);
    }

    ~Rig()
    {
        fake_gpu::fail("", 0);
        pose->StopThread();  // a failed check must not hang the test
    }

    void next_frame() { entry.frame_id = entry.camera_frame_id = ++entry.recording_frame_id; }

    int device_frame()
    {
        next_frame();
        return pose->EnqueueDeviceStage(&entry, entry.d_image, 512, reinterpret_cast<cudaStream_t>(0x50), nullptr);
    }

    void crop_frame()
    {
        next_frame();
        crops->ProcessEntryInline(&entry);
    }

    // Stops the pose thread (which works off its queue) and reads its log.
    std::vector<nlohmann::json> finish()
    {
        pose->StopThread();
        pose->CloseRecording();
        check(orange::timing::LogWriter::Instance().FlushAll(std::chrono::seconds(5)), "log flush");
        std::vector<nlohmann::json> rows;
        std::ifstream log(folder + "/Camlatch_pose_events.jsonl");
        for (std::string line; std::getline(log, line);) {
            nlohmann::json row = nlohmann::json::parse(line);
            if (row.value("event_kind", "") == "pose_result") rows.push_back(row.at("pose"));
        }
        return rows;
    }
};

void check_latch(const COffThreadMachine& worker, int count, const std::string& step, const std::string& cause)
{
    check(worker.HasFatalError(), "not latched: " + step);
    const std::string message = worker.GetFatalErrorMessage();
    check(message.rfind(step + ": ", 0) == 0, "the message does not name the step '" + step + "': " + message);
    check(contains(message, cause), "the message does not carry '" + cause + "': " + message);
    check(worker.GetFatalErrorCount() == count,
          step + ": counted " + std::to_string(worker.GetFatalErrorCount()) + ", expected " + std::to_string(count));
}

void check_rows(const std::vector<nlohmann::json>& rows, size_t total, size_t failed, const std::string& cause)
{
    size_t seen = 0;
    for (const auto& row : rows) {
        const std::string status = row.at("status");
        if (status != "failed") {
            check(status == "no_result", "unexpected row status " + status);
            continue;
        }
        ++seen;
        check(contains(row.value("error", std::string()), cause), "failed row without its cause: " + row.dump());
    }
    check(rows.size() == total && seen == failed,
          std::to_string(rows.size()) + " rows, " + std::to_string(seen) + " failed; expected " +
              std::to_string(total) + " and " + std::to_string(failed));
}

void normal_outcomes_do_not_latch()
{
    {
        Rig rig(true);
        for (int i = 0; i < 8; ++i) {  // no thread yet: the ring fills
            rig.roi.valid = i % 2;     // half the frames have no detection
            check(rig.device_frame() == 1, "a healthy frame was not queued");
        }
        check(rig.device_frame() == 0, "the ninth frame should find every slot busy");
        fake_gpu::fail("cudaEventElapsedTime", 3);  // timing only, the result is good
        rig.pose->StartThread();
        check_rows(rig.finish(), 8, 0, "");
        check(!rig.pose->HasFatalError(), "a normal outcome was latched (device stage)");
        check(rig.device_frame() == -2, "a stopped worker takes no frame");
        check(!rig.pose->HasFatalError(), "a stopped queue was latched");
    }
    {
        Rig rig(false);
        rig.pose->SetMaxQueueSize(2);
        for (int i = 0; i < 4; ++i) rig.crop_frame();  // two too many
        rig.pose->StartThread();
        check_rows(rig.finish(), 2, 0, "");
        check(!rig.pose->HasFatalError(), "a normal outcome was latched (crop path)");
        check(!rig.crops->HasFatalError(), "a healthy crop was latched");
    }
}

// The YOLO thread's half: the frame gets -2 as before, and later frames run.
void device_stage_enqueue(const char* function, bool graphs, const std::string& step, const std::string& cause)
{
    Rig rig(true, graphs);
    rig.pose->StartThread();
    fake_gpu::fail(function, 3);
    for (int i = 0; i < 3; ++i) check(rig.device_frame() == -2, "a failed enqueue returns -2");
    for (int i = 0; i < 5; ++i) check(rig.device_frame() == 1, "the slots are given back");
    check_rows(rig.finish(), 5, 0, "");
    check_latch(*rig.pose, 3, step, cause);
}

// The pose thread's half: a failed row as before, plus the latch.
void device_stage_result()
{
    Rig rig(true);
    for (int i = 0; i < 6; ++i) check(rig.device_frame() == 1, "queued");
    fake_gpu::fail("cudaSetDevice", 2);
    rig.pose->StartThread();
    check_rows(rig.finish(), 6, 2, "cudaErrorFake");
    check_latch(*rig.pose, 2, "pose device stage result failed", "cudaErrorFake");
}

void crop_path_inference(const char* function, const std::string& cause)
{
    Rig rig(false);
    for (int i = 0; i < 6; ++i) rig.crop_frame();
    fake_gpu::fail(function, 2);
    rig.pose->StartThread();
    check_rows(rig.finish(), 6, 2, cause);
    check_latch(*rig.pose, 2, "pose TensorRT inference failed", cause);
}

void crop_production()
{
    Rig rig(false);
    rig.pose->StartThread();
    fake_gpu::fail("cudaMemcpy2DAsync", 2);
    for (int i = 0; i < 6; ++i) rig.crop_frame();
    check_rows(rig.finish(), 4, 0, "");
    check_latch(*rig.crops, 2, "crop production failed", "cudaErrorFake");
    check(!rig.pose->HasFatalError(), "the crop error belongs to the crop producer");
}

}  // namespace

int main()
{
    g_root = (std::filesystem::temp_directory_path() / "pose_worker_latch_XXXXXX").string();
    int result = 0;
    try {
        check(mkdtemp(g_root.data()) != nullptr, "temporary directory");
        const std::string engine = g_root + "/engine";
        std::ofstream(engine) << "fake";
        setenv("ORANGE_POSE_ENGINE_PATH", engine.c_str(), 1);
        setenv("ORANGE_POSE_MODE", "real", 1);
        unsetenv("ORANGE_POSE_SKELETON_PATH");
        unsetenv("ORANGE_POSE_DEVICE_SLOTS");

        normal_outcomes_do_not_latch();
        device_stage_enqueue("cudaMemcpyAsync", true, "pose device stage launch failed", "cudaErrorFake");
        device_stage_enqueue("cudaGraphLaunch", true, "pose device stage enqueue failed", "graph_launch_failed");
        device_stage_enqueue("enqueueV3", false, "pose device stage enqueue failed", "enqueue_failed");
        device_stage_result();
        crop_path_inference("cudaMemcpyAsync", "cudaErrorFake");
        crop_path_inference("enqueueV3", "enqueue_failed");
        crop_production();
        std::cout << "pose_worker_latch_tests: all passed" << std::endl;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << std::endl;
        result = 1;
    }
    std::error_code ec;
    std::filesystem::remove_all(g_root, ec);
    return result;
}
