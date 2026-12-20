#ifndef ORANGE_CAMERA
#define ORANGE_CAMERA

#ifndef  EMERGENT_SDK
#include <EmergentCameraAPIs.h>
#include <emergentframe.h>
#include <EvtParamAttribute.h>
#include <gigevisiondeviceinfo.h>
#endif

#include <emergentcameradef.h>
#include <emergentgigevisiondef.h>
#include <EvtParamAttribute.h>
#include <unistd.h>
#include <cstdint>
#include <string>
#include <algorithm>
#include <stdexcept>
#include <vector>
#include <utility>

#include "image_levels_expectation.h"
#include <numeric>
#include "encoder_pipeline.h"
#include "json.hpp"

struct CameraGpioNodeConfig {
    std::string name;
    std::string type = "enum";
    std::string value_string;
    bool value_bool = false;
    uint32_t value_uint = 0;
};

struct CameraRigIoConnection {
    std::string purpose;
    std::string direction;
    std::string camera_line;
    int physical_pin = -1;
    std::string reference_line;
    int reference_pin = -1;
    std::string electrical;
    std::string active_level;
    std::string inactive_level;
    std::string normal_output_mode;
    bool normal_polarity = false;
    std::string controlled_device;
    double nominal_wavelength_nm = 0.0;
    bool verified = false;
    std::string notes;
};

struct CameraRigIoOutputState {
    bool valid = false;
    std::string camera_line;
    std::string mode_node;
    std::string mode;
    std::string polarity_node;
    bool has_polarity = false;
    bool polarity = false;
};

struct CameraCropPipelineConfig {
    static constexpr int kDefaultCropSizePx = 384;
    static constexpr int kMinCropSizePx = 32;
    static constexpr int kMaxCropSizePx = 2048;
    static constexpr int kDefaultPreviewMaxFps = 15;
    static constexpr int kMaxPreviewMaxFps = 240;

    int crop_size_px = kDefaultCropSizePx;
    int preview_max_fps = kDefaultPreviewMaxFps;

    // Arena-groups phase 0b harness (2026-12-19): fixed rectangles cut from
    // every frame, each recorded as its own external stream
    // ("<serial><suffix>"). Set only by a headless spec
    // (fixed.crop_recording.fixed_regions); never read from or written to
    // camera config files. Empty in production.
    struct FixedRegion {
        std::string suffix;          // stream suffix, e.g. "_arena1"; must start with '_'
        int x = 0;
        int y = 0;
        int width = 0;
        int height = 0;
        bool on_paired_die = false;  // slots and recorder on the card's other die
        std::string profile;         // "arena" (GOP + VBR) or "crop" (all-intra QP)
        int pool_gpu_id = -1;        // resolved at setup: GPU that holds the slots
        int recorder_gpu_id = -1;    // resolved at setup: GPU that runs the recorder
    };
    std::vector<FixedRegion> fixed_regions;
};

struct CameraLensConfig {
    bool configured = false;
    bool present = false;
    std::string manufacturer;
    std::string model;
    std::string serial;
    std::string mount;
    double focal_length_mm = 0.0;
    double aperture_f_number = 0.0;
    std::string focus_control;
    std::string iris_control;
    std::string notes;
};

struct CameraOpticalFilterConfig {
    std::string id;
    std::string manufacturer;
    std::string model;
    std::string label;
    std::string type;
    std::string thread_size;
    std::string state;
    std::string runtime_role;
    double cutoff_wavelength_nm = 0.0;
    double center_wavelength_nm = 0.0;
    double min_wavelength_nm = 0.0;
    double max_wavelength_nm = 0.0;
    double bandwidth_fwhm_nm = 0.0;
    std::string notes;
};

struct CameraOpticsConfig {
    CameraLensConfig lens;
    std::vector<CameraOpticalFilterConfig> filter_stack;
};

inline int sanitize_camera_crop_size_px(int requested_size_px)
{
    int size = requested_size_px > 0
        ? requested_size_px
        : CameraCropPipelineConfig::kDefaultCropSizePx;
    size = std::clamp(
        size,
        CameraCropPipelineConfig::kMinCropSizePx,
        CameraCropPipelineConfig::kMaxCropSizePx);
    if ((size % 2) != 0) {
        --size;
    }
    return std::max(size, CameraCropPipelineConfig::kMinCropSizePx);
}

inline int sanitize_camera_crop_preview_max_fps(int requested_max_fps)
{
    if (requested_max_fps <= 0) {
        return 0;
    }
    return std::clamp(
        requested_max_fps,
        1,
        CameraCropPipelineConfig::kMaxPreviewMaxFps);
}

struct CameraParams{
    // Owned recording pool buffers (pointer, bytes), filled after the camera's
    // CameraResources are initialized; the recording ingress pre-exports them
    // to the external recorder before recording starts (2026-09-21).
    std::vector<std::pair<unsigned char*, size_t>> recording_pool_buffers;
    unsigned int width;
    unsigned int height;
    unsigned int frame_rate;
    unsigned int gain;
    unsigned int exposure;
    unsigned int iris;
    unsigned int focus;
    std::string pixel_format;
    std::string color_temp;
    int gpu_id;
    int configured_gpu_id = -1;
    bool gpu_id_runtime_overridden = false;
    int camera_id;
    std::string camera_name;
    std::string camera_serial;
    int num_cameras;
    bool gpu_direct;
    bool focus_uart_bootstrap = false;
    bool lens_control_enabled = true;
    // EF-mount feedback (IrisCurrent/FocusCurrent/LensBusy). The mount drops
    // writes issued while busy; these record what the glass actually reports.
    bool lens_feedback_available = false;
    unsigned int iris_current = 0;
    unsigned int focus_current = 0;
    bool lens_busy = false;
    double iris_settle_ms = -1.0;
    double focus_settle_ms = -1.0;
    double lens_busy_wait_ms_max = 0.0;
    int lens_write_retries = 0;
    int lens_write_failures = 0;
    // Periodic IrisCurrent/FocusCurrent/LensBusy reads from the GUI thread
    // (beside the sensor-temperature poll; ORANGE_LENS_WATCH_INTERVAL_S,
    // default 1 s, 0 disables), never on the acquisition thread: three
    // control-channel reads beside the decimated PTP latch cost a frame.
    // Catches a mount that re-initializes or a counter that moves mid-stream.
    double lens_watch_interval_s = 0.0;
    double lens_watch_last_poll_s = -1.0;
    // >0 while Orange itself is moving the lens (exposure-check re-home), so
    // the watch records the new position without counting it as a fault.
    // Plain int: written by the re-home thread, read by the GUI poll; a torn
    // read is impossible on this target and the worst case is one poll late.
    int lens_watch_suppress = 0;
    // Sensor temperature sampled by the same GUI-thread poll (SensTemp,
    // Int32, camera units) so brightness drift can be set against sensor
    // temperature in the snapshot: LED warm-up and sensor response both
    // scale the whole image, only the temperature separates them.
    bool sens_temp_watch_valid = false;
    int sens_temp_watch_first = 0;
    int sens_temp_watch_last = 0;
    int sens_temp_watch_min = 0;
    int sens_temp_watch_max = 0;
    uint64_t sens_temp_watch_reads = 0;
    uint64_t lens_watch_reads = 0;
    uint64_t lens_watch_changes = 0;
    uint64_t lens_watch_last_change_frame = 0;
    unsigned int lens_watch_first_iris_current = 0;
    unsigned int lens_watch_first_focus_current = 0;
    bool need_reorder;
    std::string config_schema_id;
    int config_schema_version = 0;
    std::string device_model;
    std::string camera_scan_type = "unknown";
    std::string gpio_connector_variant = "unknown";
    std::string gpio_pinout_access = "unknown";
    std::string gpio_recipe;
    std::string sync_mode = "free_run";
    bool trigger_enabled = false;
    std::string trigger_selector = "AcquisitionStart";
    std::string trigger_source = "Software";
    std::string trigger_activation = "RisingEdge";
    std::string ptp_mode;
    std::string ptp_gate_acquisition_mode = "multiframe";
    unsigned long long ptp_gate_offset_ns = 0;
    std::string acquisition_buffer_mode = "auto";
    std::vector<CameraGpioNodeConfig> gpio_nodes;
    std::vector<CameraRigIoConnection> rig_io_connections;
    CameraOpticsConfig optics;
    orange::image_levels::CameraExpectation image_levels;
    CameraRecordingConfig recording;
    CameraCropPipelineConfig crop_pipeline;
    unsigned int gain_max; 
    unsigned int gain_min;
    unsigned int gain_inc;
    unsigned int exposure_max; 
    unsigned int exposure_min;
    unsigned int exposure_inc;
    unsigned int iris_max; 
    unsigned int iris_min;
    unsigned int iris_inc;    
    unsigned int frame_rate_max; 
    unsigned int frame_rate_min;
    unsigned int frame_rate_inc;
    unsigned int width_max; 
    unsigned int width_min;
    unsigned int width_inc;
    unsigned int height_max; 
    unsigned int height_min;
    unsigned int height_inc;
    unsigned int offsetx;
    unsigned int offsety;
    unsigned int offsetx_max; 
    unsigned int offsetx_min;
    unsigned int offsetx_inc;
    unsigned int offsety_max; 
    unsigned int offsety_min;
    unsigned int offsety_inc;
    unsigned int focus_max; 
    unsigned int focus_min;
    unsigned int focus_inc;
    bool color;
    int sens_temp;
    int sens_temp_max; 
    int sens_temp_min;
    std::string config_path;
    // Getter-only, post-configuration GenICam readback. This is deliberately
    // separate from the requested camera config fields above.
    nlohmann::json sensor_pipeline_state = nlohmann::json::object();
};


std::string get_evt_error_string(EVT_ERROR error);
bool get_camera_string_param(Emergent::CEmergentCamera* camera, const char* name, std::string* out_value);
bool get_camera_uint32_param_range(Emergent::CEmergentCamera* camera,
                                   const char* name,
                                   unsigned int* min_out,
                                   unsigned int* max_out,
                                   unsigned int* inc_out = nullptr);

#define check_camera_errors(err, camera_serial) __check_camera_errors(err, camera_serial, __FILE__, __LINE__)

inline void __check_camera_errors(EVT_ERROR err, const char *camera_serial, const char *file, const int line) {
  if (EVT_SUCCESS != err) {
    const std::string error_string = get_evt_error_string(err);
    const std::string message =
        std::string(camera_serial) +
        " checkCameraErrors() Driver API error = " +
        std::to_string(static_cast<int>(err)) +
        " \"" + error_string + "\" from file <" +
        file + ">, line " + std::to_string(line) + ".";
    fprintf(stderr, "%s\n", message.c_str());
    throw std::runtime_error(message);
  }
}


struct CameraEmergent{
    Emergent::CEmergentCamera camera;
    Emergent::CEmergentFrame* evt_frame;
    int evt_frame_count = 0;
    Emergent::CEmergentFrame frame_recv;
    Emergent::CEmergentFrame frame_reorder;
};

struct PTPParams{
    unsigned long long ptp_global_time; 
    unsigned long long ptp_stop_time;
    uint64_t ptp_counter;
    uint64_t ptp_stop_counter;
    bool network_sync = false;
    bool ptp_start_reached = false;
    bool ptp_stop_reached = false;
    bool network_set_stop_ptp = false;
    bool network_set_start_ptp = false;
    // Set by the first camera whose PTP start fails; the others leave the
    // start barrier instead of waiting for it.
    bool ptp_start_aborted = false;
};

void print_camera_device_struct(GigEVisionDeviceInfo* device_info, int camera_idx);
void configure_factory_defaults(Emergent::CEmergentCamera* camera, CameraParams *camera_params);
void close_camera(Emergent::CEmergentCamera* camera, CameraParams *camera_params);
void open_camera_with_params(Emergent::CEmergentCamera* camera,
                             GigEVisionDeviceInfo* device_info,
                             CameraParams* camera_params,
                             const char* context = nullptr);
void update_camera_params(Emergent::CEmergentCamera *camera, GigEVisionDeviceInfo *device_info, CameraParams *camera_params);
void allocate_frame_buffer(
    Emergent::CEmergentCamera* camera,
    Emergent::CEmergentFrame* evt_frame,
    CameraParams* camera_params,
    int buffer_size,
    int buffer_mode = EVT_FRAME_BUFFER_ZERO_COPY);
void set_frame_buffer(Emergent::CEmergentFrame* evt_frame, CameraParams* camera_params);
void destroy_frame_buffer(Emergent::CEmergentCamera* camera, Emergent::CEmergentFrame* evt_frame, int buffer_size, CameraParams *camera_params);
void ptp_camera_sync(Emergent::CEmergentCamera* camera, CameraParams *camera_params);
void ptp_sync_off(Emergent::CEmergentCamera *camera, CameraParams *camera_params);
bool camera_sync_mode_uses_ptp(const CameraParams* camera_params);
bool build_gpio_recipe_preview_nodes(const CameraParams* camera_params,
                                     std::vector<CameraGpioNodeConfig>* nodes_out,
                                     std::string* error_out);
bool read_rig_io_output_diagnostic_state(Emergent::CEmergentCamera* camera,
                                         const CameraParams* camera_params,
                                         const CameraRigIoConnection& connection,
                                         CameraRigIoOutputState* state_out,
                                         std::string* status_out);
bool set_rig_io_output_diagnostic(Emergent::CEmergentCamera* camera,
                                  const CameraParams* camera_params,
                                  const CameraRigIoConnection& connection,
                                  bool active,
                                  std::string* status_out);
bool restore_rig_io_output_diagnostic_state(Emergent::CEmergentCamera* camera,
                                            const CameraParams* camera_params,
                                            const CameraRigIoOutputState& state,
                                            std::string* status_out);
bool restore_rig_io_output_normal_mode(Emergent::CEmergentCamera* camera,
                                       const CameraParams* camera_params,
                                       const CameraRigIoConnection& connection,
                                       std::string* status_out);
void quick_print_camera(GigEVisionDeviceInfo* device_info, int camera_idx);
unsigned long long get_current_PTP_time(Emergent::CEmergentCamera* camera);
void test_gpo_manual_toggle(Emergent::CEmergentCamera* camera);
void change_camera_ip_persistent(GigEVisionDeviceInfo* device_info, Emergent::CEmergentCamera* camera, const char* new_ip, CameraParams *camera_params);
void update_color_temperature(Emergent::CEmergentCamera *camera, std::string color_string, CameraParams *camera_params);
void update_gain_value(Emergent::CEmergentCamera* camera, int gain_val, CameraParams* camera_params);
// Writes Exposure when it lies in the camera's current range; false (logged) otherwise.
bool update_exposure_value(Emergent::CEmergentCamera* camera, int exposure_val, CameraParams* camera_params);
void update_exposure_framerate_value(Emergent::CEmergentCamera *camera, int exposure_val, int* frame_rate_val, CameraParams *camera_params);
// Writes FrameRate; true only when the camera reads back the requested rate.
// Out of range for the current size and exposure, the camera keeps its rate.
bool update_frame_rate_value(Emergent::CEmergentCamera* camera, int frame_rate_val, CameraParams* camera_params);
void update_width_value(Emergent::CEmergentCamera* camera, int width_val, CameraParams* camera_params);
void update_height_value(Emergent::CEmergentCamera* camera, int height_val, CameraParams* camera_params);
void update_offsetX_value(Emergent::CEmergentCamera* camera, int OFFSET_X_VAL, CameraParams* camera_params);
void update_offsetY_value(Emergent::CEmergentCamera* camera, int OFFSET_Y_VAL, CameraParams* camera_params);
void update_focus_value(Emergent::CEmergentCamera* camera, int focus_value, CameraParams* camera_params);
void update_iris_value(Emergent::CEmergentCamera* camera, int iris_value, CameraParams* camera_params);
// Read IrisCurrent/FocusCurrent/LensBusy into camera_params (no writes).
bool refresh_lens_feedback(Emergent::CEmergentCamera* camera, CameraParams* camera_params);
// Periodic lens feedback poll for a streaming camera (GUI thread). Logs the
// first sample and any change; updates iris_current/focus_current/lens_busy.
void lens_watch_poll(Emergent::CEmergentCamera* camera, CameraParams* camera_params, double now_s);
int scan_cameras(int max_cameras, GigEVisionDeviceInfo *device_info);
void allocate_frame_reorder_buffer(Emergent::CEmergentCamera* camera, Emergent::CEmergentFrame* frame_reorder, CameraParams* camera_params);
void camera_open_stream(Emergent::CEmergentCamera* camera,
                        CameraParams *camera_params,
                        const char* context = nullptr);
void sort_cameras_ip(GigEVisionDeviceInfo *device_info, GigEVisionDeviceInfo *sorted_device_info, int cam_count);
void get_senstemp_value(Emergent::CEmergentCamera *camera, CameraParams *camera_params);
#endif
