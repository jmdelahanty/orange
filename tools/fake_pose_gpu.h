// tools/fake_pose_gpu.h
//
// Stands in for the CUDA runtime and for TensorRT so that the real
// src/pose_worker.cpp, src/crop_producer.cpp and src/crop_producer_worker.cpp
// run in a unit test with no GPU and no vendor library linked. Device memory is
// host memory, streams run at once and the pose engine never finds a
// pose. fake_gpu::fail("cudaGraphLaunch", n)
// makes the next n calls of that function fail. Include it in one file only.
//
// The long override lists are the pure virtual functions of TensorRT 10.0's
// NvInferImpl.h; a TensorRT upgrade that adds one breaks this file's build.
#pragma once

#include "NvInfer.h"
#include "NvInferPlugin.h"
#include "detect_roi.h"
#include "fused_frame_args.h"
#include "kernel.cuh"
#include "optimized_yolo_preprocess.h"
#include "pose_crop_from_roi.h"

#include <EmergentCameraAPIs.h>
#include <cuda_runtime_api.h>

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

namespace fake_gpu {

inline std::mutex fail_mutex;
inline std::string fail_function;
inline int fail_count = 0;

inline void fail(const char* function, int count)
{
    std::lock_guard<std::mutex> lock(fail_mutex);
    fail_function = function;
    fail_count = count;
}

inline bool fails(const char* function)
{
    std::lock_guard<std::mutex> lock(fail_mutex);
    if (fail_count <= 0 || fail_function != function) return false;
    --fail_count;
    return true;
}

inline cudaError_t result(const char* function)
{
    return fails(function) ? cudaErrorLaunchFailure : cudaSuccess;
}

inline constexpr int kInputPx = 192;
inline constexpr int kCandidates = 4;

using namespace nvinfer1;

inline bool is_input(const char* name) { return std::strcmp(name, "images") == 0; }

inline Dims tensor_shape(const char* name)
{
    Dims dims{};
    if (is_input(name)) {
        dims.nbDims = 4;
        dims.d[0] = 1; dims.d[1] = 3; dims.d[2] = kInputPx; dims.d[3] = kInputPx;
    } else {
        dims.nbDims = 3;
        dims.d[0] = 1; dims.d[1] = 5 + 3 * 3; dims.d[2] = kCandidates;
    }
    return dims;
}

struct ContextImpl final : apiv::VExecutionContext {
    IExecutionContext* self = nullptr;
    IExecutionContext* getPImpl() noexcept override { return self; }
    void setDebugSync(bool) noexcept override {}
    bool getDebugSync() const noexcept override { return {}; }
    void setProfiler(IProfiler*) noexcept override {}
    IProfiler* getProfiler() const noexcept override { return {}; }
    ICudaEngine const& getEngine() const noexcept override { std::abort(); }
    void setName(char const*) noexcept override {}
    char const* getName() const noexcept override { return {}; }
    void setDeviceMemory(void*) noexcept override {}
    int32_t getOptimizationProfile() const noexcept override { return {}; }
    bool allInputDimensionsSpecified() const noexcept override { return {}; }
    bool allInputShapesSpecified() const noexcept override { return {}; }
    void setErrorRecorder(IErrorRecorder*) noexcept override {}
    IErrorRecorder* getErrorRecorder() const noexcept override { return {}; }
    bool executeV2(void* const*) noexcept override { return {}; }
    bool setOptimizationProfileAsync(int32_t, cudaStream_t) noexcept override { return {}; }
    void setEnqueueEmitsProfile(bool) noexcept override {}
    bool getEnqueueEmitsProfile() const noexcept override { return {}; }
    bool reportToProfiler() const noexcept override { return {}; }
    bool setInputShape(char const*, Dims const&) noexcept override { return true; }
    Dims getTensorShape(char const* tensorName) const noexcept override { return tensor_shape(tensorName); }
    Dims getTensorStrides(char const*) const noexcept override { return {}; }
    bool setTensorAddress(char const*, void*) noexcept override { return true; }
    void const* getTensorAddress(char const*) const noexcept override { return {}; }
    bool setInputTensorAddress(char const*, void const*) noexcept override { return {}; }
    bool setOutputTensorAddress(char const*, void*) noexcept override { return {}; }
    int32_t inferShapes(int32_t, char const**) noexcept override { return {}; }
    bool setInputConsumedEvent(cudaEvent_t) noexcept override { return {}; }
    cudaEvent_t getInputConsumedEvent() const noexcept override { return {}; }
    void* getOutputTensorAddress(char const*) const noexcept override { return {}; }
    bool setOutputAllocator(char const*, IOutputAllocator*) noexcept override { return {}; }
    IOutputAllocator* getOutputAllocator(char const*) noexcept override { return {}; }
    int64_t getMaxOutputSize(char const*) const noexcept override { return {}; }
    bool setTemporaryStorageAllocator(IGpuAllocator*) noexcept override { return {}; }
    IGpuAllocator* getTemporaryStorageAllocator() const noexcept override { return {}; }
    bool enqueueV3(cudaStream_t) noexcept override { return !fails("enqueueV3"); }
    void setPersistentCacheLimit(size_t) noexcept override {}
    size_t getPersistentCacheLimit() const noexcept override { return {}; }
    bool setNvtxVerbosity(ProfilingVerbosity) noexcept override { return {}; }
    ProfilingVerbosity getNvtxVerbosity() const noexcept override { return {}; }
    void setAuxStreams(cudaStream_t*, int32_t) noexcept override {}
    bool setDebugListener(IDebugListener*) noexcept override { return {}; }
    IDebugListener* getDebugListener() noexcept override { return {}; }
    bool setTensorDebugState(char const*, bool) noexcept override { return {}; }
    bool getDebugState(char const*) const noexcept override { return {}; }
    bool setAllTensorsDebugState(bool) noexcept override { return {}; }
    size_t updateDeviceMemorySizeForShapes() noexcept override { return {}; }
};

struct Context final : IExecutionContext {
    Context() { impl.self = this; mImpl = &impl; }
    ContextImpl impl;
};

struct EngineImpl final : apiv::VCudaEngine {
    ICudaEngine* self = nullptr;
    ICudaEngine* getPImpl() noexcept override { return self; }
    int32_t getNbLayers() const noexcept override { return {}; }
    IHostMemory* serialize() const noexcept override { return {}; }
    IExecutionContext* createExecutionContext(ExecutionContextAllocationStrategy) noexcept override { return new Context; }
    IExecutionContext* createExecutionContextWithoutDeviceMemory() noexcept override { return {}; }
    size_t getDeviceMemorySize() const noexcept override { return {}; }
    bool isRefittable() const noexcept override { return {}; }
    char const* getName() const noexcept override { return {}; }
    int32_t getNbOptimizationProfiles() const noexcept override { return {}; }
    int32_t const* getProfileTensorValues(char const*, int32_t, OptProfileSelector) const noexcept override { return {}; }
    EngineCapability getEngineCapability() const noexcept override { return {}; }
    void setErrorRecorder(IErrorRecorder*) noexcept override {}
    IErrorRecorder* getErrorRecorder() const noexcept override { return {}; }
    bool hasImplicitBatchDimension() const noexcept override { return {}; }
    TacticSources getTacticSources() const noexcept override { return {}; }
    ProfilingVerbosity getProfilingVerbosity() const noexcept override { return {}; }
    IEngineInspector* createEngineInspector() const noexcept override { return {}; }
    Dims getTensorShape(char const* tensorName) const noexcept override { return tensor_shape(tensorName); }
    DataType getTensorDataType(char const*) const noexcept override { return DataType::kFLOAT; }
    TensorLocation getTensorLocation(char const*) const noexcept override { return {}; }
    bool isShapeInferenceIO(char const*) const noexcept override { return {}; }
    TensorIOMode getTensorIOMode(char const* tensorName) const noexcept override { return is_input(tensorName) ? TensorIOMode::kINPUT : TensorIOMode::kOUTPUT; }
    int32_t getTensorBytesPerComponent(char const*) const noexcept override { return {}; }
    int32_t getTensorComponentsPerElement(char const*) const noexcept override { return {}; }
    TensorFormat getTensorFormat(char const*) const noexcept override { return {}; }
    char const* getTensorFormatDesc(char const*) const noexcept override { return {}; }
    int32_t getTensorVectorizedDim(char const*) const noexcept override { return {}; }
    Dims getProfileShape(char const*, int32_t, OptProfileSelector) const noexcept override { return {}; }
    int32_t getNbIOTensors() const noexcept override { return 2; }
    char const* getIOTensorName(int32_t index) const noexcept override { return index == 0 ? "images" : "output0"; }
    HardwareCompatibilityLevel getHardwareCompatibilityLevel() const noexcept override { return {}; }
    int32_t getNbAuxStreams() const noexcept override { return {}; }
    int32_t getTensorBytesPerComponentV2(char const*, int32_t) const noexcept override { return {}; }
    int32_t getTensorComponentsPerElementV2(char const*, int32_t) const noexcept override { return {}; }
    TensorFormat getTensorFormatV2(char const*, int32_t) const noexcept override { return {}; }
    char const* getTensorFormatDescV2(char const*, int32_t) const noexcept override { return {}; }
    int32_t getTensorVectorizedDimV2(char const*, int32_t) const noexcept override { return {}; }
    ISerializationConfig* createSerializationConfig() noexcept override { return {}; }
    IHostMemory* serializeWithConfig(ISerializationConfig&) const noexcept override { return {}; }
    size_t getDeviceMemorySizeForProfile(int32_t) const noexcept override { return {}; }
    IRefitter* createRefitter(ILogger&) noexcept override { return {}; }
    bool setWeightStreamingBudget(int64_t) noexcept override { return {}; }
    int64_t getWeightStreamingBudget() const noexcept override { return {}; }
    int64_t getMinimumWeightStreamingBudget() const noexcept override { return {}; }
    int64_t getStreamableWeightsSize() const noexcept override { return {}; }
    bool isDebugTensor(char const*) const noexcept override { return {}; }
};

struct Engine final : ICudaEngine {
    Engine() { impl.self = this; mImpl = &impl; }
    EngineImpl impl;
};

struct RuntimeImpl final : apiv::VRuntime {
    IRuntime* self = nullptr;
    IRuntime* getPImpl() noexcept override { return self; }
    ICudaEngine* deserializeCudaEngine(void const*, std::size_t) noexcept override { return new Engine; }
    ICudaEngine* deserializeCudaEngine(IStreamReader&) noexcept override { return {}; }
    void setDLACore(int32_t) noexcept override {}
    int32_t getDLACore() const noexcept override { return {}; }
    int32_t getNbDLACores() const noexcept override { return {}; }
    void setGpuAllocator(IGpuAllocator*) noexcept override {}
    void setErrorRecorder(IErrorRecorder*) noexcept override {}
    IErrorRecorder* getErrorRecorder() const noexcept override { return {}; }
    ILogger* getLogger() const noexcept override { return {}; }
    bool setMaxThreads(int32_t) noexcept override { return {}; }
    int32_t getMaxThreads() const noexcept override { return {}; }
    void setTemporaryDirectory(char const*) noexcept override {}
    char const* getTemporaryDirectory() const noexcept override { return {}; }
    void setTempfileControlFlags(TempfileControlFlags) noexcept override {}
    TempfileControlFlags getTempfileControlFlags() const noexcept override { return {}; }
    IPluginRegistry& getPluginRegistry() noexcept override { std::abort(); }
    void setPluginRegistryParent(IPluginRegistry*) noexcept override {}
    IRuntime* loadRuntime(char const*) noexcept override { return {}; }
    void setEngineHostCodeAllowed(bool) noexcept override {}
    bool getEngineHostCodeAllowed() const noexcept override { return {}; }
};

struct Runtime final : IRuntime {
    Runtime() { impl.self = this; mImpl = &impl; }
    RuntimeImpl impl;
};

}  // namespace fake_gpu

extern "C" {

void* createInferRuntime_INTERNAL(void*, int32_t) noexcept { return static_cast<nvinfer1::IRuntime*>(new fake_gpu::Runtime); }
bool initLibNvInferPlugins(void*, char const*) { return true; }

const char* cudaGetErrorName(cudaError_t) { return "cudaErrorFake"; }
const char* cudaGetErrorString(cudaError_t) { return "fake CUDA failure"; }
cudaError_t cudaGetLastError() { return cudaSuccess; }
cudaError_t cudaSetDevice(int) { return fake_gpu::result("cudaSetDevice"); }

cudaError_t cudaMalloc(void** p, size_t n) { *p = std::calloc(1, n); return cudaSuccess; }
cudaError_t cudaFree(void* p) { std::free(p); return cudaSuccess; }
cudaError_t cudaHostAlloc(void** p, size_t n, unsigned int) { *p = std::calloc(1, n); return cudaSuccess; }
cudaError_t cudaFreeHost(void* p) { std::free(p); return cudaSuccess; }
cudaError_t cudaHostGetDevicePointer(void** d, void* h, unsigned int) { *d = h; return cudaSuccess; }
cudaError_t cudaMemset(void* p, int v, size_t n) { std::memset(p, v, n); return cudaSuccess; }
cudaError_t cudaMemsetAsync(void* p, int v, size_t n, cudaStream_t) { std::memset(p, v, n); return cudaSuccess; }
cudaError_t cudaMemcpyAsync(void* d, const void* s, size_t n, cudaMemcpyKind, cudaStream_t)
{
    const cudaError_t result = fake_gpu::result("cudaMemcpyAsync");
    if (result == cudaSuccess) std::memcpy(d, s, n);
    return result;
}
cudaError_t cudaMemcpy2DAsync(void*, size_t, const void*, size_t, size_t, size_t, cudaMemcpyKind, cudaStream_t)
{
    return fake_gpu::result("cudaMemcpy2DAsync");
}

cudaError_t cudaStreamCreateWithFlags(cudaStream_t* s, unsigned int) { *s = reinterpret_cast<cudaStream_t>(0x10); return cudaSuccess; }
cudaError_t cudaStreamDestroy(cudaStream_t) { return cudaSuccess; }
cudaError_t cudaStreamSynchronize(cudaStream_t) { return fake_gpu::result("cudaStreamSynchronize"); }
cudaError_t cudaStreamWaitEvent(cudaStream_t, cudaEvent_t, unsigned int) { return fake_gpu::result("cudaStreamWaitEvent"); }
cudaError_t cudaStreamBeginCapture(cudaStream_t, cudaStreamCaptureMode) { return cudaSuccess; }
cudaError_t cudaStreamEndCapture(cudaStream_t, cudaGraph_t* g) { *g = reinterpret_cast<cudaGraph_t>(0x20); return cudaSuccess; }

cudaError_t cudaEventCreate(cudaEvent_t* e) { *e = reinterpret_cast<cudaEvent_t>(0x30); return cudaSuccess; }
cudaError_t cudaEventCreateWithFlags(cudaEvent_t* e, unsigned int) { return cudaEventCreate(e); }
cudaError_t cudaEventDestroy(cudaEvent_t) { return cudaSuccess; }
cudaError_t cudaEventRecord(cudaEvent_t, cudaStream_t) { return cudaSuccess; }
cudaError_t cudaEventRecordWithFlags(cudaEvent_t, cudaStream_t, unsigned int) { return cudaSuccess; }
cudaError_t cudaEventQuery(cudaEvent_t) { return cudaSuccess; }
cudaError_t cudaEventSynchronize(cudaEvent_t) { return fake_gpu::result("cudaEventSynchronize"); }
cudaError_t cudaEventElapsedTime(float* ms, cudaEvent_t, cudaEvent_t) { *ms = 0.4f; return fake_gpu::result("cudaEventElapsedTime"); }

cudaError_t cudaGraphInstantiate(cudaGraphExec_t* exec, cudaGraph_t, unsigned long long)
{
    *exec = reinterpret_cast<cudaGraphExec_t>(0x40);
    return cudaSuccess;
}
cudaError_t cudaGraphLaunch(cudaGraphExec_t, cudaStream_t) { return fake_gpu::result("cudaGraphLaunch"); }
cudaError_t cudaGraphDestroy(cudaGraph_t) { return cudaSuccess; }
cudaError_t cudaGraphExecDestroy(cudaGraphExec_t) { return cudaSuccess; }

void launch_optimized_yolo_preprocess(const unsigned char*, float*, int, int, int, int, bool, cudaStream_t) {}

}  // extern "C"

void launch_pose_crop_from_roi(const unsigned char*, int, int, int, const DetectRoi*, unsigned char*, int, int, cudaStream_t) {}
void launch_pose_crop_from_roi_indirect(const FusedFrameArgs*, const DetectRoi*, unsigned char*, int, int, cudaStream_t) {}
void launch_mono_roi_copy_kernel(const unsigned char*, unsigned char*, int, int, int, int, int, cudaStream_t) {}
EVT_ERROR Emergent::EVT_CameraQueueFrame(Emergent::CEmergentCamera*, Emergent::CEmergentFrame*) { return EVT_SUCCESS; }
Emergent::CEmergentFrame::CEmergentFrame() {}
Emergent::CEmergentFrame::~CEmergentFrame() {}
Emergent::CEmergentFrameBase::CEmergentFrameBase() {}
