// tools/detect_roi_tests.cpp
//
// Checks that the device-side crop-origin selection (src/detect_roi.cu)
// agrees field for field with an independent transcription of the existing
// CPU path: YOLOv8::postprocess (un-letterbox and clamp) followed by
// CropProducerWorker::ProcessEntryImpl (highest score, centre, clamp).
// The oracle below is written from those two functions, not from
// detect_roi.h, so a shared mistake cannot pass.
//
// Needs one CUDA device. Cameras are not touched.

#include "detect_roi.h"
#include "pose_crop_from_roi.h"
#include "fused_frame_args.h"

#include <cuda_runtime_api.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond, msg)                                                    \
    do {                                                                          \
        if (!(cond)) {                                                            \
            ++g_failures;                                                         \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);   \
        }                                                                         \
    } while (0)

#define CUDA_OK(call)                                                             \
    do {                                                                          \
        const cudaError_t err__ = (call);                                         \
        if (err__ != cudaSuccess) {                                               \
            std::fprintf(stderr, "CUDA error %s at %s:%d: %s\n", #call, __FILE__, \
                         __LINE__, cudaGetErrorString(err__));                    \
            std::exit(2);                                                         \
        }                                                                         \
    } while (0)

struct Rect { float x, y, width, height; };
struct Object { Rect rect; int label; float prob; };

template <typename T>
T clampv(T v, T lo, T hi) { return std::min(std::max(v, lo), hi); }

// Transcribed from YOLOv8::postprocess (src/yolov8_det.cpp).
std::vector<Object> oracle_postprocess(const int* num_dets, const float* boxes, const float* scores,
                                       const int* labels, float dw, float dh, float inv_ratio,
                                       float original_img_w, float original_img_h, int binding_capacity)
{
    std::vector<Object> objs;
    int detections_to_process = num_dets[0];
    const int MAX_REASONABLE_DETS = 1000;
    if (detections_to_process < 0 || detections_to_process > MAX_REASONABLE_DETS) {
        detections_to_process = MAX_REASONABLE_DETS;
    }
    // postprocess itself would read past the binding here; the test buffers
    // are sized to the binding, so mirror the kernel's bound.
    detections_to_process = std::min(detections_to_process, binding_capacity);
    for (int i = 0; i < detections_to_process; i++) {
        const float* ptr = boxes + i * 4;
        float x0_letterboxed = *ptr++;
        float y0_letterboxed = *ptr++;
        float x1_letterboxed = *ptr++;
        float y1_letterboxed = *ptr;
        float x0_resized = x0_letterboxed - dw;
        float y0_resized = y0_letterboxed - dh;
        float x1_resized = x1_letterboxed - dw;
        float y1_resized = y1_letterboxed - dh;
        float x0_original = clampv(x0_resized * inv_ratio, 0.f, original_img_w);
        float y0_original = clampv(y0_resized * inv_ratio, 0.f, original_img_h);
        float x1_original = clampv(x1_resized * inv_ratio, 0.f, original_img_w);
        float y1_original = clampv(y1_resized * inv_ratio, 0.f, original_img_h);
        Object obj;
        obj.rect.x = x0_original;
        obj.rect.y = y0_original;
        obj.rect.width = x1_original - x0_original;
        obj.rect.height = y1_original - y0_original;
        obj.prob = scores[i];
        obj.label = labels[i];
        objs.push_back(obj);
    }
    return objs;
}

// Transcribed from orange::analytics_mask::evaluate_box_centroid
// (src/yolo_spatial_mask.h) and the in-place compaction in YoloWorker that
// drops detections outside the centroid gate when the mask policy enforces it.
struct OracleGate { bool enabled = false; float cx = 0.f, cy = 0.f, radius = 0.f; };

std::vector<Object> oracle_gate_filter(const std::vector<Object>& detections, const OracleGate& gate)
{
    if (!gate.enabled) return detections;
    std::vector<Object> kept;
    for (const Object& detection : detections) {
        const float centroid_x = detection.rect.x + detection.rect.width * 0.5f;
        const float centroid_y = detection.rect.y + detection.rect.height * 0.5f;
        const float dx = centroid_x - gate.cx;
        const float dy = centroid_y - gate.cy;
        const float distance = std::sqrt(dx * dx + dy * dy);
        const float signed_boundary_distance_px = gate.radius - distance;
        const bool inside = signed_boundary_distance_px >= 0.0f;
        if (inside) kept.push_back(detection);
    }
    return kept;
}

// Transcribed from CropProducerWorker::ProcessEntryImpl.
struct OracleCrop { bool has_detection; int ix, iy; float prob; int label; Rect rect; };

OracleCrop oracle_crop(const std::vector<Object>& detections, int width, int height, int crop_width, int crop_height)
{
    OracleCrop c{};
    c.has_detection = !detections.empty();
    if (!c.has_detection) return c;
    const Object best_detection = *std::max_element(
        detections.begin(), detections.end(),
        [](const Object& a, const Object& b) { return a.prob < b.prob; });
    const float cx = best_detection.rect.x + best_detection.rect.width * 0.5f;
    const float cy = best_detection.rect.y + best_detection.rect.height * 0.5f;
    c.ix = std::clamp(static_cast<int>(cx) - crop_width / 2, 0, width - crop_width);
    c.iy = std::clamp(static_cast<int>(cy) - crop_height / 2, 0, height - crop_height);
    c.prob = best_detection.prob;
    c.label = best_detection.label;
    c.rect = best_detection.rect;
    return c;
}

struct Case {
    std::string name;
    int src_w, src_h, inp_w, inp_h, crop;
    int pose_crop = 0;  // 0 = single crop
    OracleGate gate;    // spatial-mask centroid gate (off by default)
    int capacity;
    int num_dets;
    std::vector<float> boxes;   // capacity * 4
    std::vector<float> scores;  // capacity
    std::vector<int> labels;    // capacity
};

DetectRoiParams params_for(const Case& c, float* dw_out, float* dh_out, float* inv_out)
{
    // YOLOv8::preprocess_gpu letterbox arithmetic.
    const float r = std::min(static_cast<float>(c.inp_h) / c.src_h, static_cast<float>(c.inp_w) / c.src_w);
    DetectRoiParams p;
    p.inv_ratio = 1.0f / r;
    p.dw = (c.inp_w - c.src_w * r) / 2.0f;
    p.dh = (c.inp_h - c.src_h * r) / 2.0f;
    p.src_w = static_cast<float>(c.src_w);
    p.src_h = static_cast<float>(c.src_h);
    p.src_w_int = c.src_w;
    p.src_h_int = c.src_h;
    p.crop_w = c.crop;
    p.crop_h = c.crop;
    p.pose_crop_w = c.pose_crop;
    p.pose_crop_h = c.pose_crop;
    p.max_dets = c.capacity;
    p.centroid_gate = c.gate.enabled ? 1 : 0;
    p.gate_cx = c.gate.cx;
    p.gate_cy = c.gate.cy;
    p.gate_radius = c.gate.radius;
    *dw_out = p.dw; *dh_out = p.dh; *inv_out = p.inv_ratio;
    return p;
}

bool same_float(float a, float b) { return std::memcmp(&a, &b, sizeof(float)) == 0 || a == b; }

void check_case(const Case& c, cudaStream_t stream)
{
    float dw, dh, inv;
    const DetectRoiParams p = params_for(c, &dw, &dh, &inv);

    // Oracle.
    const std::vector<Object> raw_objs = oracle_postprocess(&c.num_dets, c.boxes.data(), c.scores.data(),
                                                            c.labels.data(), dw, dh, inv, p.src_w, p.src_h, c.capacity);
    const std::vector<Object> objs = oracle_gate_filter(raw_objs, c.gate);
    const int oracle_gated = static_cast<int>(raw_objs.size() - objs.size());
    const OracleCrop oc = oracle_crop(objs, c.src_w, c.src_h, c.crop, c.crop);
    const int pose_size = c.pose_crop > 0 ? c.pose_crop : c.crop;
    const OracleCrop op = oracle_crop(objs, c.src_w, c.src_h, pose_size, pose_size);

    // Host reference.
    const DetectRoi host = compute_detect_roi_host(&c.num_dets, c.boxes.data(), c.scores.data(), c.labels.data(), p);

    // Device.
    int* d_num = nullptr; float* d_boxes = nullptr; float* d_scores = nullptr; int* d_labels = nullptr; DetectRoi* d_out = nullptr;
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_num), sizeof(int)));
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_boxes), c.boxes.size() * sizeof(float)));
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_scores), c.scores.size() * sizeof(float)));
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_labels), c.labels.size() * sizeof(int)));
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_out), sizeof(DetectRoi)));
    CUDA_OK(cudaMemcpyAsync(d_num, &c.num_dets, sizeof(int), cudaMemcpyHostToDevice, stream));
    CUDA_OK(cudaMemcpyAsync(d_boxes, c.boxes.data(), c.boxes.size() * sizeof(float), cudaMemcpyHostToDevice, stream));
    CUDA_OK(cudaMemcpyAsync(d_scores, c.scores.data(), c.scores.size() * sizeof(float), cudaMemcpyHostToDevice, stream));
    CUDA_OK(cudaMemcpyAsync(d_labels, c.labels.data(), c.labels.size() * sizeof(int), cudaMemcpyHostToDevice, stream));
    CUDA_OK(cudaMemsetAsync(d_out, 0xCD, sizeof(DetectRoi), stream));
    launch_detect_roi_kernel(d_num, d_boxes, d_scores, d_labels, d_out, p, stream);
    CUDA_OK(cudaGetLastError());
    DetectRoi dev;
    CUDA_OK(cudaMemcpyAsync(&dev, d_out, sizeof(DetectRoi), cudaMemcpyDeviceToHost, stream));
    CUDA_OK(cudaStreamSynchronize(stream));
    CUDA_OK(cudaFree(d_num)); CUDA_OK(cudaFree(d_boxes)); CUDA_OK(cudaFree(d_scores)); CUDA_OK(cudaFree(d_labels)); CUDA_OK(cudaFree(d_out));

    auto report = [&](const char* what, const DetectRoi& r) {
        char msg[512];
        std::snprintf(msg, sizeof msg,
                      "%s [%s]: oracle has=%d ix=%d iy=%d prob=%.9g label=%d rect=(%.9g,%.9g,%.9g,%.9g) | got valid=%d crop=(%d,%d) score=%.9g label=%d box=(%.9g,%.9g,%.9g,%.9g) n=%d best=%d",
                      what, c.name.c_str(), oc.has_detection ? 1 : 0, oc.ix, oc.iy, oc.prob, oc.label,
                      oc.rect.x, oc.rect.y, oc.rect.width, oc.rect.height,
                      r.valid, r.crop_x, r.crop_y, r.score, r.label, r.box_x, r.box_y, r.box_w, r.box_h, r.num_dets, r.best_index);
        return std::string(msg);
    };

    const DetectRoi* results[2] = {&host, &dev};
    for (const DetectRoi* pair : results) {
        const DetectRoi& r = *pair;
        const char* what = (pair == &host) ? "host" : "device";
        EXPECT_TRUE((r.valid == 1) == oc.has_detection, report(what, r).c_str());
        EXPECT_TRUE(r.crop_w == c.crop && r.crop_h == c.crop, report(what, r).c_str());
        EXPECT_TRUE(r.num_gated == oracle_gated, report(what, r).c_str());
        if (!oc.has_detection) continue;
        EXPECT_TRUE(r.crop_x == oc.ix && r.crop_y == oc.iy, report(what, r).c_str());
        EXPECT_TRUE(r.pose_crop_w == pose_size && r.pose_crop_h == pose_size, report(what, r).c_str());
        EXPECT_TRUE(r.pose_crop_x == op.ix && r.pose_crop_y == op.iy, report(what, r).c_str());
        EXPECT_TRUE(same_float(r.score, oc.prob), report(what, r).c_str());
        EXPECT_TRUE(r.label == oc.label, report(what, r).c_str());
        EXPECT_TRUE(same_float(r.box_x, oc.rect.x) && same_float(r.box_y, oc.rect.y) &&
                    same_float(r.box_w, oc.rect.width) && same_float(r.box_h, oc.rect.height),
                    report(what, r).c_str());
    }
    // Device and host reference must be bit-identical to each other too.
    EXPECT_TRUE(std::memcmp(&host, &dev, sizeof(DetectRoi)) == 0, report("host-vs-device", dev).c_str());
}

Case make_case(const std::string& name, int src_w, int src_h, int inp, int crop, int capacity, int num_dets, std::mt19937& rng,
               bool edge_boxes = false)
{
    Case c;
    c.name = name; c.src_w = src_w; c.src_h = src_h; c.inp_w = inp; c.inp_h = inp; c.crop = crop;
    c.capacity = capacity; c.num_dets = num_dets;
    c.boxes.assign(capacity * 4, 0.0f);
    c.scores.assign(capacity, 0.0f);
    c.labels.assign(capacity, 0);
    std::uniform_real_distribution<float> coord(edge_boxes ? -40.0f : 0.0f, edge_boxes ? inp + 40.0f : static_cast<float>(inp));
    std::uniform_real_distribution<float> score(0.05f, 0.99f);
    std::uniform_int_distribution<int> label(0, 3);
    for (int i = 0; i < capacity; ++i) {
        float a = coord(rng), b = coord(rng), x = coord(rng), y = coord(rng);
        c.boxes[i * 4 + 0] = std::min(a, x); c.boxes[i * 4 + 2] = std::max(a, x);
        c.boxes[i * 4 + 1] = std::min(b, y); c.boxes[i * 4 + 3] = std::max(b, y);
        c.scores[i] = score(rng);
        c.labels[i] = label(rng);
    }
    return c;
}

// Device crop against the host reference, for a synthetic mono frame.
void check_crop(const char* name, int src_w, int src_h, const DetectRoi& roi, int crop_w, int crop_h,
                std::mt19937& rng, cudaStream_t stream)
{
    std::vector<unsigned char> src(static_cast<size_t>(src_w) * src_h);
    std::uniform_int_distribution<int> byte(0, 255);
    for (unsigned char& v : src) v = static_cast<unsigned char>(byte(rng));
    std::vector<unsigned char> expected(static_cast<size_t>(crop_w) * crop_h, 0xAA);
    pose_crop_from_roi_host(src.data(), src_w, src_w, src_h, roi, expected.data(), crop_w, crop_h);

    unsigned char* d_src = nullptr; unsigned char* d_dst = nullptr; DetectRoi* d_roi = nullptr;
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_src), src.size()));
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_dst), expected.size()));
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_roi), sizeof(DetectRoi)));
    CUDA_OK(cudaMemcpyAsync(d_src, src.data(), src.size(), cudaMemcpyHostToDevice, stream));
    CUDA_OK(cudaMemcpyAsync(d_roi, &roi, sizeof(DetectRoi), cudaMemcpyHostToDevice, stream));
    CUDA_OK(cudaMemsetAsync(d_dst, 0xAA, expected.size(), stream));
    launch_pose_crop_from_roi(d_src, src_w, src_w, src_h, d_roi, d_dst, crop_w, crop_h, stream);
    CUDA_OK(cudaGetLastError());
    std::vector<unsigned char> got(expected.size());
    CUDA_OK(cudaMemcpyAsync(got.data(), d_dst, got.size(), cudaMemcpyDeviceToHost, stream));
    CUDA_OK(cudaStreamSynchronize(stream));
    CUDA_OK(cudaFree(d_src)); CUDA_OK(cudaFree(d_dst)); CUDA_OK(cudaFree(d_roi));

    char msg[256];
    std::snprintf(msg, sizeof msg, "crop %s: device output differs from host reference (valid=%d origin=%d,%d size=%dx%d)",
                  name, roi.valid, roi.pose_crop_x, roi.pose_crop_y, crop_w, crop_h);
    EXPECT_TRUE(got == expected, msg);
    // Sanity on the reference itself: an interior crop is a straight copy.
    if (roi.valid && roi.pose_crop_x >= 0 && roi.pose_crop_y >= 0 &&
        roi.pose_crop_x + crop_w <= src_w && roi.pose_crop_y + crop_h <= src_h) {
        bool straight = true;
        for (int y = 0; y < crop_h && straight; ++y)
            for (int x = 0; x < crop_w; ++x)
                if (expected[static_cast<size_t>(y) * crop_w + x] !=
                    src[static_cast<size_t>(roi.pose_crop_y + y) * src_w + roi.pose_crop_x + x]) { straight = false; break; }
        std::snprintf(msg, sizeof msg, "crop %s: host reference is not a straight copy", name);
        EXPECT_TRUE(straight, msg);
    }
}

// Fused-graph indirection: the indirect preprocess, ROI selection, crop and
// copy must produce exactly what the direct launches produce.
void check_indirect(std::mt19937& rng, cudaStream_t stream, int& cases)
{
    const int src_w = 1024, src_h = 768, dst = 640, crop = 128;
    std::vector<unsigned char> src(static_cast<size_t>(src_w) * src_h);
    std::uniform_int_distribution<int> byte(0, 255);
    for (unsigned char& v : src) v = static_cast<unsigned char>(byte(rng));
    unsigned char* d_src = nullptr; unsigned char* d_copy = nullptr; float* d_a = nullptr; float* d_b = nullptr;
    FusedFrameArgs* h_args = nullptr; FusedFrameArgs* d_args = nullptr;
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_src), src.size()));
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_copy), src.size()));
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_a), static_cast<size_t>(dst) * dst * 3 * sizeof(float)));
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_b), static_cast<size_t>(dst) * dst * 3 * sizeof(float)));
    CUDA_OK(cudaHostAlloc(reinterpret_cast<void**>(&h_args), sizeof(FusedFrameArgs), cudaHostAllocMapped));
    CUDA_OK(cudaHostGetDevicePointer(reinterpret_cast<void**>(&d_args), h_args, 0));
    CUDA_OK(cudaMemcpyAsync(d_src, src.data(), src.size(), cudaMemcpyHostToDevice, stream));
    std::vector<float> a(static_cast<size_t>(dst) * dst * 3), b(a.size());

    for (int masked = 0; masked < 2; ++masked) {
        *h_args = FusedFrameArgs{};
        h_args->src_frame = d_src; h_args->src_pitch = src_w; h_args->src_width = src_w; h_args->src_height = src_h;
        h_args->mask_enabled = masked;
        h_args->mask.center_x = 500.0f; h_args->mask.center_y = 400.0f; h_args->mask.radius_squared = 300.0f * 300.0f;
        h_args->mask.outside_tensor_value = 0.2f;
        if (masked) {
            launch_optimized_yolo_preprocess_circle_masked(d_src, d_a, src_w, src_h, dst, dst, false, h_args->mask, stream);
        } else {
            launch_optimized_yolo_preprocess(d_src, d_a, src_w, src_h, dst, dst, false, stream);
        }
        launch_optimized_yolo_preprocess_indirect(d_args, d_b, src_w, src_h, dst, dst, stream);
        CUDA_OK(cudaGetLastError());
        CUDA_OK(cudaMemcpyAsync(a.data(), d_a, a.size() * sizeof(float), cudaMemcpyDeviceToHost, stream));
        CUDA_OK(cudaMemcpyAsync(b.data(), d_b, b.size() * sizeof(float), cudaMemcpyDeviceToHost, stream));
        CUDA_OK(cudaStreamSynchronize(stream));
        EXPECT_TRUE(std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0,
                    masked ? "indirect masked preprocess differs from the direct kernel"
                           : "indirect preprocess differs from the direct kernel");
        ++cases;
    }

    // ROI with indirect params, and the indirect crop, against the direct launches.
    {
        Case c = make_case("indirect_roi", src_w, src_h, dst, crop, 100, 7, rng);
        c.gate.enabled = true; c.gate.cx = 500.0f; c.gate.cy = 400.0f; c.gate.radius = 350.0f;
        float dw, dh, inv; const DetectRoiParams p = params_for(c, &dw, &dh, &inv);
        h_args->roi_params = p;
        int* d_num = nullptr; float* d_boxes = nullptr; float* d_scores = nullptr; int* d_labels = nullptr; DetectRoi* d_r1 = nullptr; DetectRoi* d_r2 = nullptr;
        CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_num), sizeof(int)));
        CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_boxes), c.boxes.size() * sizeof(float)));
        CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_scores), c.scores.size() * sizeof(float)));
        CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_labels), c.labels.size() * sizeof(int)));
        CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_r1), sizeof(DetectRoi)));
        CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_r2), sizeof(DetectRoi)));
        CUDA_OK(cudaMemcpyAsync(d_num, &c.num_dets, sizeof(int), cudaMemcpyHostToDevice, stream));
        CUDA_OK(cudaMemcpyAsync(d_boxes, c.boxes.data(), c.boxes.size() * sizeof(float), cudaMemcpyHostToDevice, stream));
        CUDA_OK(cudaMemcpyAsync(d_scores, c.scores.data(), c.scores.size() * sizeof(float), cudaMemcpyHostToDevice, stream));
        CUDA_OK(cudaMemcpyAsync(d_labels, c.labels.data(), c.labels.size() * sizeof(int), cudaMemcpyHostToDevice, stream));
        launch_detect_roi_kernel(d_num, d_boxes, d_scores, d_labels, d_r1, p, stream);
        launch_detect_roi_kernel_indirect(d_num, d_boxes, d_scores, d_labels, d_r2, &d_args->roi_params, stream);
        DetectRoi r1, r2;
        CUDA_OK(cudaMemcpyAsync(&r1, d_r1, sizeof(DetectRoi), cudaMemcpyDeviceToHost, stream));
        CUDA_OK(cudaMemcpyAsync(&r2, d_r2, sizeof(DetectRoi), cudaMemcpyDeviceToHost, stream));
        CUDA_OK(cudaStreamSynchronize(stream));
        EXPECT_TRUE(std::memcmp(&r1, &r2, sizeof(DetectRoi)) == 0, "indirect ROI params differ from the direct launch");
        ++cases;
        // Indirect crop vs direct crop from the same ROI.
        unsigned char* d_c1 = nullptr; unsigned char* d_c2 = nullptr;
        CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_c1), static_cast<size_t>(crop) * crop));
        CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_c2), static_cast<size_t>(crop) * crop));
        launch_pose_crop_from_roi(d_src, src_w, src_w, src_h, d_r1, d_c1, crop, crop, stream);
        launch_pose_crop_from_roi_indirect(d_args, d_r2, d_c2, crop, crop, stream);
        std::vector<unsigned char> c1(static_cast<size_t>(crop) * crop), c2(c1.size());
        CUDA_OK(cudaMemcpyAsync(c1.data(), d_c1, c1.size(), cudaMemcpyDeviceToHost, stream));
        CUDA_OK(cudaMemcpyAsync(c2.data(), d_c2, c2.size(), cudaMemcpyDeviceToHost, stream));
        CUDA_OK(cudaStreamSynchronize(stream));
        EXPECT_TRUE(c1 == c2, "indirect crop differs from the direct crop");
        ++cases;
        CUDA_OK(cudaFree(d_num)); CUDA_OK(cudaFree(d_boxes)); CUDA_OK(cudaFree(d_scores)); CUDA_OK(cudaFree(d_labels));
        CUDA_OK(cudaFree(d_r1)); CUDA_OK(cudaFree(d_r2)); CUDA_OK(cudaFree(d_c1)); CUDA_OK(cudaFree(d_c2));
    }

    // Indirect copy: aligned full frame, an odd byte count, and zero bytes.
    {
        const size_t sizes[] = {src.size(), src.size() - 13, 0};
        for (size_t bytes : sizes) {
            CUDA_OK(cudaMemsetAsync(d_copy, 0x5A, src.size(), stream));
            h_args->copy_src = d_src; h_args->copy_dst = d_copy; h_args->copy_bytes = bytes;
            launch_indirect_copy(d_args, stream);
            CUDA_OK(cudaGetLastError());
            std::vector<unsigned char> got(src.size());
            CUDA_OK(cudaMemcpyAsync(got.data(), d_copy, got.size(), cudaMemcpyDeviceToHost, stream));
            CUDA_OK(cudaStreamSynchronize(stream));
            bool ok = std::equal(src.begin(), src.begin() + bytes, got.begin());
            for (size_t i = bytes; i < got.size() && ok; ++i) ok = got[i] == 0x5A;
            EXPECT_TRUE(ok, "indirect copy wrote the wrong bytes");
            ++cases;
        }
    }
    CUDA_OK(cudaFree(d_src)); CUDA_OK(cudaFree(d_copy)); CUDA_OK(cudaFree(d_a)); CUDA_OK(cudaFree(d_b)); CUDA_OK(cudaFreeHost(h_args));
}

// Target filter v1 inside the ROI selection: a long synthetic sequence (fish
// random walk, far spots, gaps) through the device kernel with device state
// and through the host twin with host state must agree bit for bit.
bool same_target(const orange::target_filter::FrameOutput& a, const orange::target_filter::FrameOutput& b)
{
    return std::memcmp(&a, &b, sizeof(a)) == 0;
}

void check_target_filter_sequence(std::mt19937& rng, cudaStream_t stream, int& cases)
{
    namespace tf = orange::target_filter;
    tf::Config cfg; cfg.mode = tf::Mode::kAudit;
    DetectRoiParams p{};
    p.inv_ratio = 1.0f; p.dw = 0.0f; p.dh = 0.0f;
    p.src_w = 4512.0f; p.src_h = 4512.0f; p.src_w_int = 4512; p.src_h_int = 4512;
    p.crop_w = 384; p.crop_h = 384; p.max_dets = 1;
    p.target_filter = tf::apply(cfg, 53.56462232166547);
    tf::RegionState* d_state = nullptr;
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_state), sizeof(tf::RegionState)));
    CUDA_OK(cudaMemsetAsync(d_state, 0, sizeof(tf::RegionState), stream));
    tf::RegionState host_state{};
    int* d_num = nullptr; float* d_boxes = nullptr; float* d_scores = nullptr; int* d_labels = nullptr; DetectRoi* d_out = nullptr;
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_num), sizeof(int)));
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_boxes), 4 * sizeof(float)));
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_scores), sizeof(float)));
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_labels), sizeof(int)));
    CUDA_OK(cudaMalloc(reinterpret_cast<void**>(&d_out), sizeof(DetectRoi)));
    std::uniform_real_distribution<float> step(-3.0f, 3.0f), u(0.0f, 1.0f), pos(500.0f, 4000.0f);
    float fx = 2256.0f, fy = 2256.0f, sx = 1000.0f, sy = 3500.0f;
    long long t = 1795383821000000000LL;
    int mismatches = 0, held = 0, lost = 0, reloc = 0;
    for (int i = 0; i < 20000; ++i) {
        t += 10000000LL + static_cast<long long>(std::uniform_int_distribution<int>(-30, 30)(rng));
        fx = std::clamp(fx + step(rng), 300.0f, 4200.0f); fy = std::clamp(fy + step(rng), 300.0f, 4200.0f);
        if (u(rng) < 0.002f) { sx = pos(rng); sy = pos(rng); }
        const float r = u(rng);
        int n = 1; float cx = fx, cy = fy;
        if (r < 0.03f) n = 0;                 // gap
        else if (r < 0.08f) { cx = sx; cy = sy; }  // spot wins
        if ((i / 2000) % 5 == 4 && (i % 2000) < 150) n = 0;  // a 1.5 s dropout now and then
        if ((i / 2000) % 5 == 2 && (i % 2000) < 80 && i % 2 == 0) { n = 1; cx = sx; cy = sy; }  // alternating spot -> relocation
        const float box[4] = {cx - 20.0f, cy - 20.0f, cx + 20.0f, cy + 20.0f};
        const float score = 0.5f + 0.4f * u(rng); const int label = 0;
        p.frame_camera_timestamp_ns = t; p.frame_stream_frame_id = static_cast<unsigned long long>(i + 1);
        p.frame_recording_frame_id = static_cast<unsigned long long>(i + 1);
        CUDA_OK(cudaMemcpyAsync(d_num, &n, sizeof(int), cudaMemcpyHostToDevice, stream));
        CUDA_OK(cudaMemcpyAsync(d_boxes, box, sizeof(box), cudaMemcpyHostToDevice, stream));
        CUDA_OK(cudaMemcpyAsync(d_scores, &score, sizeof(float), cudaMemcpyHostToDevice, stream));
        CUDA_OK(cudaMemcpyAsync(d_labels, &label, sizeof(int), cudaMemcpyHostToDevice, stream));
        DetectRoiParams pd = p; pd.target_state = d_state;
        launch_detect_roi_kernel(d_num, d_boxes, d_scores, d_labels, d_out, pd, stream);
        DetectRoi dev{};
        CUDA_OK(cudaMemcpyAsync(&dev, d_out, sizeof(DetectRoi), cudaMemcpyDeviceToHost, stream));
        CUDA_OK(cudaStreamSynchronize(stream));
        DetectRoiParams ph = p; ph.target_state = &host_state;
        const DetectRoi host = compute_detect_roi_host(&n, box, &score, &label, ph);
        if (!same_target(dev.target, host.target)) {
            if (mismatches++ < 5) {
                std::fprintf(stderr, "FAIL target filter frame %d: device state %u decision %u, host state %u decision %u\n",
                             i, dev.target.state, dev.target.decision, host.target.state, host.target.decision);
            }
        }
        held += host.target.state == static_cast<uint32_t>(tf::State::kHeld);
        lost += host.target.state == static_cast<uint32_t>(tf::State::kLost);
        reloc += host.target.decision == static_cast<uint32_t>(tf::Decision::kRelocated);
        ++cases;
    }
    if (mismatches) { ++g_failures; }
    if (held == 0 || lost == 0 || reloc == 0) {
        std::fprintf(stderr, "FAIL target filter sequence did not exercise held (%d), lost (%d) and relocation (%d)\n", held, lost, reloc);
        ++g_failures;
    }
    std::printf("target filter sequence: 20000 frames, %d device/host mismatches, held %d, lost %d, relocations %d\n",
                mismatches, held, lost, reloc);
    CUDA_OK(cudaFree(d_state)); CUDA_OK(cudaFree(d_num)); CUDA_OK(cudaFree(d_boxes)); CUDA_OK(cudaFree(d_scores));
    CUDA_OK(cudaFree(d_labels)); CUDA_OK(cudaFree(d_out));
}

}  // namespace

int main()
{
    int device_count = 0;
    if (cudaGetDeviceCount(&device_count) != cudaSuccess || device_count == 0) {
        std::fprintf(stderr, "detect_roi_tests: no CUDA device available\n");
        return 2;
    }
    cudaStream_t stream = nullptr;
    CUDA_OK(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking));

    std::mt19937 rng(20260912);
    int cases = 0;

    check_target_filter_sequence(rng, stream, cases);

    // Frame geometries: the rig's 4512 square (no padding), a landscape
    // source (vertical padding), a portrait source (horizontal padding), a
    // small sensor, and a 1024 square.
    struct Geo { int w, h; } geos[] = {{4512, 4512}, {4512, 3000}, {3000, 4512}, {1920, 1080}, {1024, 1024}};
    const int crops[] = {96, 128, 256, 384};
    const int counts[] = {0, 1, 2, 3, 7, 100};

    for (const Geo& g : geos) {
        for (int crop : crops) {
            if (crop > std::min(g.w, g.h)) continue;
            for (int n : counts) {
                for (int rep = 0; rep < 8; ++rep) {
                    const bool edge = (rep % 2) == 1;
                    Case c = make_case("geo" + std::to_string(g.w) + "x" + std::to_string(g.h) + "_crop" + std::to_string(crop) +
                                       "_n" + std::to_string(n) + (edge ? "_edge" : ""), g.w, g.h, 640, crop, 100, n, rng, edge);
                    check_case(c, stream); ++cases;
                    // Same inputs with a head-sized pose crop alongside the video crop.
                    Case c2 = c; c2.name += "_pose" ; c2.pose_crop = std::max(32, crop / 2);
                    check_case(c2, stream); ++cases;
                }
            }
        }
    }

    // Ties: equal top scores at indices 0 and 2, the first must win.
    {
        Case c = make_case("ties", 4512, 4512, 640, 256, 100, 5, rng);
        c.scores[0] = 0.7f; c.scores[1] = 0.1f; c.scores[2] = 0.7f; c.scores[3] = 0.69999f; c.scores[4] = 0.2f;
        check_case(c, stream); ++cases;
        Case d = c; d.name = "ties_best_not_first"; d.scores[0] = 0.3f;
        check_case(d, stream); ++cases;
    }
    // Corrupt count: postprocess clamps to 1000, the kernel then to capacity.
    {
        Case c = make_case("corrupt_count", 4512, 4512, 640, 256, 100, 123456789, rng);
        check_case(c, stream); ++cases;
        Case d = make_case("negative_count", 4512, 4512, 640, 256, 100, -3, rng);
        check_case(d, stream); ++cases;
    }
    // Boxes that force each clamp branch of the crop origin.
    {
        Case c = make_case("corner_boxes", 4512, 4512, 640, 256, 100, 4, rng);
        const float b[4][4] = {{0, 0, 5, 5}, {635, 635, 640, 640}, {0, 635, 5, 640}, {635, 0, 640, 5}};
        for (int i = 0; i < 4; ++i) for (int k = 0; k < 4; ++k) c.boxes[i * 4 + k] = b[i][k];
        for (int i = 0; i < 4; ++i) { Case d = c; d.name = "corner_box_" + std::to_string(i); d.scores[i] = 0.99f; check_case(d, stream); ++cases; }
    }
    // Integer-boundary centres: cx exactly on .0 and just below, where an
    // FMA contraction would move the truncation.
    {
        Case c = make_case("integer_boundary", 4512, 4512, 640, 256, 100, 1, rng);
        const float inv = 4512.0f / 640.0f;
        for (int k = 0; k < 64; ++k) {
            const float centre_src = 1000.0f + k;                      // target source centre
            const float half_w_src = 17.0f + 0.25f * k;
            const float x0 = (centre_src - half_w_src) / inv;          // back to letterboxed input
            const float x1 = (centre_src + half_w_src) / inv;
            c.boxes[0] = x0; c.boxes[1] = 100.0f; c.boxes[2] = x1; c.boxes[3] = 120.0f;
            c.scores[0] = 0.9f;
            c.name = "integer_boundary_" + std::to_string(k);
            check_case(c, stream); ++cases;
        }
    }

    // Spatial-mask centroid gate: the device must select the same box the CPU
    // selects after dropping detections whose centroid is outside the circle.
    {
        std::uniform_real_distribution<float> radius_frac(0.05f, 0.7f);
        std::uniform_real_distribution<float> centre_frac(0.2f, 0.8f);
        for (const Geo& g : geos) {
            for (int rep = 0; rep < 24; ++rep) {
                const int n = counts[rep % 6];
                Case c = make_case("gate_geo" + std::to_string(g.w) + "x" + std::to_string(g.h) + "_rep" + std::to_string(rep),
                                   g.w, g.h, 640, 256, 100, n, rng, (rep % 3) == 1);
                c.gate.enabled = true;
                c.gate.cx = g.w * centre_frac(rng);
                c.gate.cy = g.h * centre_frac(rng);
                c.gate.radius = std::min(g.w, g.h) * radius_frac(rng);
                check_case(c, stream); ++cases;
                Case p = c; p.name += "_pose"; p.pose_crop = 128;
                check_case(p, stream); ++cases;
            }
        }
        // Boundary: centroids placed exactly on and just off the circle along
        // the x axis, where the >= 0 test decides.
        Case c = make_case("gate_boundary", 4512, 4512, 640, 256, 100, 1, rng);
        c.gate.enabled = true; c.gate.cx = 2256.0f; c.gate.cy = 2256.0f; c.gate.radius = 900.0f;
        const float inv = 4512.0f / 640.0f;
        for (int k = -8; k <= 8; ++k) {
            const float centre_src = 2256.0f + 900.0f + 0.25f * k;
            const float half_w_src = 12.0f;
            c.boxes[0] = (centre_src - half_w_src) / inv; c.boxes[1] = (2256.0f - 10.0f) / inv;
            c.boxes[2] = (centre_src + half_w_src) / inv; c.boxes[3] = (2256.0f + 10.0f) / inv;
            c.scores[0] = 0.9f;
            c.name = "gate_boundary_" + std::to_string(k + 8);
            check_case(c, stream); ++cases;
        }
        // Best box outside the gate, second best inside: the second must win.
        Case d = make_case("gate_best_outside", 4512, 4512, 640, 256, 100, 3, rng);
        d.gate.enabled = true; d.gate.cx = 2256.0f; d.gate.cy = 2256.0f; d.gate.radius = 500.0f;
        const float b[3][4] = {{10, 10, 30, 30}, {310, 310, 330, 330}, {600, 600, 630, 630}};
        for (int i = 0; i < 3; ++i) for (int k = 0; k < 4; ++k) d.boxes[i * 4 + k] = b[i][k];
        d.scores[0] = 0.95f; d.scores[1] = 0.6f; d.scores[2] = 0.7f;
        check_case(d, stream); ++cases;
        // Everything outside: no valid ROI, all counted as gated.
        Case e = d; e.name = "gate_all_outside"; e.gate.radius = 5.0f;
        check_case(e, stream); ++cases;
    }

    // Pose crop kernel: interior, every edge clamp, invalid ROI, and a crop
    // larger than the source (pinned origin, zero fill outside).
    {
        std::uniform_int_distribution<int> pick(0, 1000000);
        for (int rep = 0; rep < 40; ++rep) {
            const int src_w = 640 + (pick(rng) % 400);
            const int src_h = 480 + (pick(rng) % 400);
            const int crop = (rep % 4 == 0) ? 96 : (rep % 4 == 1) ? 128 : (rep % 4 == 2) ? 192 : 256;
            DetectRoi roi;
            roi.valid = 1;
            roi.pose_crop_w = crop; roi.pose_crop_h = crop;
            roi.pose_crop_x = pick(rng) % std::max(1, src_w - crop + 1);
            roi.pose_crop_y = pick(rng) % std::max(1, src_h - crop + 1);
            if (rep % 5 == 1) { roi.pose_crop_x = 0; roi.pose_crop_y = 0; }
            if (rep % 5 == 2) { roi.pose_crop_x = src_w - crop; roi.pose_crop_y = src_h - crop; }
            if (rep % 5 == 3) { roi.valid = 0; }
            check_crop(("rep" + std::to_string(rep)).c_str(), src_w, src_h, roi, crop, crop, rng, stream); ++cases;
        }
        DetectRoi big; big.valid = 1; big.pose_crop_x = 0; big.pose_crop_y = 0; big.pose_crop_w = 256; big.pose_crop_h = 256;
        check_crop("larger_than_source", 200, 150, big, 256, 256, rng, stream); ++cases;
        DetectRoi neg = big; neg.pose_crop_x = -17; neg.pose_crop_y = -3;
        check_crop("negative_origin", 640, 480, neg, 256, 256, rng, stream); ++cases;
    }

    check_indirect(rng, stream, cases);

    CUDA_OK(cudaStreamDestroy(stream));
    if (g_failures == 0) {
        std::printf("detect_roi_tests: %d cases passed\n", cases);
        return 0;
    }
    std::fprintf(stderr, "detect_roi_tests: %d failures in %d cases\n", g_failures, cases);
    return 1;
}
