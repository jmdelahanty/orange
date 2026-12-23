cmake_minimum_required(VERSION 3.19)
project(orange LANGUAGES CXX CUDA)

include(CTest)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CUDA_STANDARD 17)
set(CMAKE_CUDA_STANDARD_REQUIRED ON)

if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

option(ORANGE_ENABLE_NVTX "Enable NVTX profiling markers" OFF)
option(ORANGE_ENABLE_YOLO_PROFILE "Enable YOLO timing profile logging" OFF)
option(ORANGE_ENABLE_CUDA_DEBUG "Enable CUDA context debug logging" OFF)
option(ORANGE_USE_FAST_MATH "Enable aggressive host fast-math options outside Debug" ON)
option(ORANGE_ENABLE_TSAN "Build host concurrency tests with ThreadSanitizer" OFF)

if(ORANGE_ENABLE_TSAN)
    # TSan's shadow-memory layout conflicts with high-entropy ASLR on Linux
    # kernels >= 6.5 ("FATAL: ThreadSanitizer: unexpected memory mapping").
    # setarch -R disables ASLR for the test process only.
    set(ORANGE_TSAN_TEST_LAUNCHER setarch ${CMAKE_HOST_SYSTEM_PROCESSOR} -R)
else()
    set(ORANGE_TSAN_TEST_LAUNCHER "")
endif()

set(ORANGE_CUDA_ARCHITECTURES "86" CACHE STRING "CUDA architectures to compile for")
set(CMAKE_CUDA_ARCHITECTURES "${ORANGE_CUDA_ARCHITECTURES}" CACHE STRING "CUDA architectures" FORCE)

function(orange_pick_default_path out_var)
    foreach(candidate IN LISTS ARGN)
        if(candidate AND EXISTS "${candidate}")
            set(${out_var} "${candidate}" PARENT_SCOPE)
            return()
        endif()
    endforeach()
    set(${out_var} "" PARENT_SCOPE)
endfunction()

set(ORANGE_ROOT "/opt/orange" CACHE PATH "Orange dependency root")

set(ORANGE_EVT_ROOT "" CACHE PATH "EVT SDK root")
if(NOT ORANGE_EVT_ROOT)
    orange_pick_default_path(_evt_default "/opt/EVT/eSDK")
    set(ORANGE_EVT_ROOT "${_evt_default}" CACHE PATH "EVT SDK root" FORCE)
endif()

set(ORANGE_CUDA_ROOT "" CACHE PATH "CUDA toolkit root")
if(NOT ORANGE_CUDA_ROOT)
    orange_pick_default_path(_cuda_default "/usr/local/cuda")
    set(ORANGE_CUDA_ROOT "${_cuda_default}" CACHE PATH "CUDA toolkit root" FORCE)
endif()

set(ORANGE_FFMPEG_ROOT "" CACHE PATH "FFmpeg root containing include/ and lib/")
if(NOT ORANGE_FFMPEG_ROOT)
    orange_pick_default_path(
        _ffmpeg_default
        "${ORANGE_ROOT}/lib/ffmpeg-nvidia"
        "$ENV{HOME}/nvidia/ffmpeg/build"
        "$ENV{HOME}/nvidia/ffmpeg")
    set(ORANGE_FFMPEG_ROOT "${_ffmpeg_default}" CACHE PATH "FFmpeg root containing include/ and lib/" FORCE)
endif()

set(ORANGE_TENSORRT_ROOT "" CACHE PATH "TensorRT root containing include/ and lib/")
if(NOT ORANGE_TENSORRT_ROOT)
    orange_pick_default_path(
        _tensorrt_default
        "/usr/local/TensorRT-10.0.1.6"
        "$ENV{HOME}/nvidia/TensorRT")
    set(ORANGE_TENSORRT_ROOT "${_tensorrt_default}" CACHE PATH "TensorRT root containing include/ and lib/" FORCE)
endif()

set(ORANGE_OPENCV_ROOT "" CACHE PATH "Optional OpenCV install root")
if(NOT ORANGE_OPENCV_ROOT)
    orange_pick_default_path(
        _opencv_default
        "${ORANGE_ROOT}/lib/opencv"
        "/usr/local")
    set(ORANGE_OPENCV_ROOT "${_opencv_default}" CACHE PATH "Optional OpenCV install root" FORCE)
endif()

foreach(required_dir
        ORANGE_EVT_ROOT
        ORANGE_CUDA_ROOT
        ORANGE_FFMPEG_ROOT
        ORANGE_TENSORRT_ROOT)
    if(NOT ${required_dir})
        message(FATAL_ERROR "${required_dir} is not set. Configure it with -D${required_dir}=...")
    endif()
endforeach()

set(SRC_DIR "${CMAKE_SOURCE_DIR}/src")
set(THIRD_PARTY_DIR "${CMAKE_SOURCE_DIR}/third_party")
set(DIR_IMGUI "${THIRD_PARTY_DIR}/imgui")
set(DIR_IMGUI_BACKEND "${THIRD_PARTY_DIR}/imgui/backends")
set(DIR_IMPLOT "${THIRD_PARTY_DIR}/implot")
set(DIR_FILEBROWSER "${THIRD_PARTY_DIR}/ImGuiFileDialog")
set(DIR_ICONFONT "${THIRD_PARTY_DIR}/IconFontCppHeaders")
set(DIR_FLATBUFFERS "${THIRD_PARTY_DIR}/flatbuffers")
set(DIR_SHAMAN_IPC "${THIRD_PARTY_DIR}/shaman-ipc")
set(DIR_NVENCODER "${SRC_DIR}/NvEncoder")
set(DIR_NVENC_API "${CMAKE_SOURCE_DIR}/nvenc_api")

if(NOT EXISTS "${DIR_FLATBUFFERS}/include/flatbuffers/flatbuffers.h")
    message(FATAL_ERROR
        "Missing third_party/flatbuffers. Run `git submodule update --init --recursive` "
        "from the repo root, or use ./build.sh so the dependency is bootstrapped automatically.")
endif()

# SHAMAN v2 wire format shared with Citrus, pinned to a tagged release (jmdelahanty/shaman-ipc).
if(NOT EXISTS "${DIR_SHAMAN_IPC}/include/shaman_ipc/shaman_v2_wire.h")
    message(FATAL_ERROR
        "Missing third_party/shaman-ipc. Run `git submodule update --init third_party/shaman-ipc` "
        "from the repo root.")
endif()

set(OPENGL_GL_PREFERENCE GLVND)
find_package(OpenGL REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)  # empty-background PNG (src/empty_background.cpp)
pkg_check_modules(GLFW3 REQUIRED glfw3)

if(EXISTS "${ORANGE_OPENCV_ROOT}/lib/cmake/opencv4")
    set(OpenCV_DIR "${ORANGE_OPENCV_ROOT}/lib/cmake/opencv4")
elseif(EXISTS "${ORANGE_OPENCV_ROOT}/lib64/cmake/opencv4")
    set(OpenCV_DIR "${ORANGE_OPENCV_ROOT}/lib64/cmake/opencv4")
endif()
find_package(OpenCV REQUIRED COMPONENTS core imgproc imgcodecs videoio highgui video sfm)

find_path(ENET_INCLUDE_DIR enet/enet.h PATHS /usr/local/include /usr/include REQUIRED)
find_library(ENET_LIBRARY enet PATHS /usr/local/lib /usr/lib /usr/lib/x86_64-linux-gnu REQUIRED)

find_path(GLEW_INCLUDE_DIR GL/glew.h PATHS /usr/local/include /usr/include REQUIRED)
find_library(GLEW_LIBRARY GLEW PATHS /usr/local/lib /usr/lib /usr/lib/x86_64-linux-gnu REQUIRED)

find_path(EVT_INCLUDE_DIR EvtParamAttribute.h PATHS "${ORANGE_EVT_ROOT}/include" REQUIRED)
find_library(EVT_CAMERA_LIBRARY EmergentCamera PATHS "${ORANGE_EVT_ROOT}/lib" REQUIRED)
find_library(EVT_GENICAM_LIBRARY EmergentGenICam PATHS "${ORANGE_EVT_ROOT}/lib" REQUIRED)
find_library(EVT_GIGE_LIBRARY EmergentGigEVision PATHS "${ORANGE_EVT_ROOT}/lib" REQUIRED)

find_path(CUDA_INCLUDE_DIR cuda.h PATHS "${ORANGE_CUDA_ROOT}/include" REQUIRED)
find_library(CUDA_CUDART_LIBRARY cudart PATHS "${ORANGE_CUDA_ROOT}/lib64" REQUIRED)
find_library(CUDA_DRIVER_LIBRARY cuda PATHS "${ORANGE_CUDA_ROOT}/lib64" REQUIRED)
find_library(CUDA_NPPICC_LIBRARY nppicc PATHS "${ORANGE_CUDA_ROOT}/lib64" REQUIRED)
find_library(CUDA_NPPIDEI_LIBRARY nppidei PATHS "${ORANGE_CUDA_ROOT}/lib64" REQUIRED)
find_library(CUDA_NPPC_LIBRARY nppc PATHS "${ORANGE_CUDA_ROOT}/lib64" REQUIRED)
find_library(CUDA_NPPIG_LIBRARY nppig PATHS "${ORANGE_CUDA_ROOT}/lib64" REQUIRED)
find_library(CUDA_NPPIAL_LIBRARY nppial PATHS "${ORANGE_CUDA_ROOT}/lib64" REQUIRED)
find_library(NVIDIA_ENCODE_LIBRARY nvidia-encode PATHS "${ORANGE_CUDA_ROOT}/lib64" /usr/lib /usr/lib/x86_64-linux-gnu REQUIRED)

# NVTX markers (ORANGE_ENABLE_NVTX) use the header-only NVTX3 API
# (<nvtx3/nvToolsExt.h>, src/nvtx_profiling.h) on CUDA 12.x and 13; no
# libnvToolsExt link is needed and CUDA 13 no longer ships it.

find_path(FFMPEG_INCLUDE_DIR libavformat/avformat.h
    PATHS
        "${ORANGE_FFMPEG_ROOT}/include"
        "${ORANGE_FFMPEG_ROOT}/build/include"
    REQUIRED)
find_library(AVFORMAT_LIBRARY avformat PATHS "${ORANGE_FFMPEG_ROOT}/lib" "${ORANGE_FFMPEG_ROOT}/build/lib" REQUIRED)
find_library(SWSCALE_LIBRARY swscale PATHS "${ORANGE_FFMPEG_ROOT}/lib" "${ORANGE_FFMPEG_ROOT}/build/lib" REQUIRED)
find_library(SWRESAMPLE_LIBRARY swresample PATHS "${ORANGE_FFMPEG_ROOT}/lib" "${ORANGE_FFMPEG_ROOT}/build/lib" REQUIRED)
find_library(AVUTIL_LIBRARY avutil PATHS "${ORANGE_FFMPEG_ROOT}/lib" "${ORANGE_FFMPEG_ROOT}/build/lib" REQUIRED)
find_library(AVCODEC_LIBRARY avcodec PATHS "${ORANGE_FFMPEG_ROOT}/lib" "${ORANGE_FFMPEG_ROOT}/build/lib" REQUIRED)

find_path(TENSORRT_INCLUDE_DIR NvInfer.h PATHS "${ORANGE_TENSORRT_ROOT}/include" REQUIRED)
find_library(TENSORRT_LIBRARY nvinfer PATHS "${ORANGE_TENSORRT_ROOT}/lib" REQUIRED)
find_library(TENSORRT_PLUGIN_LIBRARY nvinfer_plugin PATHS "${ORANGE_TENSORRT_ROOT}/lib" REQUIRED)

get_filename_component(EVT_LIBRARY_DIR "${EVT_CAMERA_LIBRARY}" DIRECTORY)
get_filename_component(CUDA_LIBRARY_DIR "${CUDA_CUDART_LIBRARY}" DIRECTORY)
get_filename_component(FFMPEG_LIBRARY_DIR "${AVFORMAT_LIBRARY}" DIRECTORY)
get_filename_component(TENSORRT_LIBRARY_DIR "${TENSORRT_LIBRARY}" DIRECTORY)

# Third-party / SDK include directories. These are attached to every project
# target as SYSTEM includes (via the orange_project_warnings interface library
# below), so -Wall/-Wextra do not report warnings originating in vendored or SDK
# headers. Only ${SRC_DIR} (project code) stays on the normal -I search path.
set(ORANGE_THIRD_PARTY_INCLUDE_DIRS
    "${DIR_IMGUI}"
    "${DIR_IMGUI_BACKEND}"
    "${DIR_IMPLOT}"
    "${DIR_FILEBROWSER}"
    "${DIR_ICONFONT}"
    "${DIR_NVENCODER}"
    "${DIR_NVENC_API}/include"
    "${DIR_FLATBUFFERS}/include"
    "${ENET_INCLUDE_DIR}"
    "${GLEW_INCLUDE_DIR}"
    "${EVT_INCLUDE_DIR}"
    "${CUDA_INCLUDE_DIR}"
    "${FFMPEG_INCLUDE_DIR}"
    "${TENSORRT_INCLUDE_DIR}"
    ${OpenCV_INCLUDE_DIRS}
    ${GLFW3_INCLUDE_DIRS}
)

# Schema-first outputs (docs/schema_first_outputs_design_2026-10-12.md): C++ for each listed
# published schema, generated at configure time into the build tree; CMake re-runs when a
# schema or the generator changes.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(ORANGE_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
set(ORANGE_GENERATED_SCHEMAS
    "orange_yolo_event_v3:yolo_event_v3"
    "orange_yolo_event_v5:yolo_event_v5"
    "orange_pose_event_v3:pose_event_v3"
    "orange_tensorrt_engine_manifest_v1:tensorrt_engine_manifest_v1"
    "orange_analytics_spatial_mask_runtime_v1:spatial_mask_runtime_v1"
    "orange_analytics_spatial_mask_recording_arm_v1:spatial_mask_recording_arm_v1"
    "orange_analytics_spatial_mask_runtime_v2:spatial_mask_runtime_v2"
    "orange_analytics_spatial_mask_recording_arm_v2:spatial_mask_recording_arm_v2"
    "orange_analytics_target_filter_recording_arm_v1:target_filter_recording_arm_v1"
    "orange_recording_detect_model_v1:recording_detect_model_v1"
    "orange_recording_pose_model_v2:recording_pose_model_v2"
    "orange_recording_model_artifacts_v2:recording_model_artifacts_v2"
    "orange_image_levels_v1:image_levels_v1"
    "orange_empty_background_capture_v1:empty_background_capture_v1"
    "orange_recording_empty_background_v1:recording_empty_background_v1"
    # Version 2 drafts (proposed to Palette 2026-11-15; Orange writes version 1 until agreed).
    "orange_requester_v1:requester_v1"
    "orange_empty_background_capture_v2:empty_background_capture_v2"
    "orange_recording_empty_background_v2:recording_empty_background_v2"
    # Grey outside the larva's box, drafts (sw-5mpc, 2026-12-23): no recording writes them.
    "orange_crop_outside_fill_v1:crop_outside_fill_v1"
    "orange_crop_kept_region_v1:crop_kept_region_v1"
    "orange_external_recorder_outside_fill_v1:external_recorder_outside_fill_v1"
)
set(ORANGE_CODEGEN "${CMAKE_SOURCE_DIR}/tools/schema_codegen/codegen.py")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ORANGE_CODEGEN}")
# Every generated schema may $ref another one by file; the generator needs their namespaces.
set(ORANGE_CODEGEN_REFS "")
foreach(entry IN LISTS ORANGE_GENERATED_SCHEMAS)
    string(REPLACE ":" "=" ref "${entry}")
    list(APPEND ORANGE_CODEGEN_REFS "--ref" "${ref}")
endforeach()
foreach(entry IN LISTS ORANGE_GENERATED_SCHEMAS)
    string(REPLACE ":" ";" parts "${entry}")
    list(GET parts 0 schema_name)
    list(GET parts 1 schema_namespace)
    set(schema_file "${CMAKE_SOURCE_DIR}/docs/schemas/${schema_name}.schema.json")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${schema_file}")
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" "${ORANGE_CODEGEN}" "${schema_file}"
                "${ORANGE_GENERATED_DIR}/orange_outputs/${schema_name}.h" --namespace "${schema_namespace}"
                ${ORANGE_CODEGEN_REFS}
        RESULT_VARIABLE codegen_result)
    if(NOT codegen_result EQUAL 0)
        message(FATAL_ERROR "schema codegen failed for ${schema_name}")
    endif()
endforeach()

# Schemas Orange consumes but does not own, pinned in contracts/ (contracts/README.md): readers only.
set(ORANGE_GENERATED_CONSUMED_SCHEMAS
    "palette_canonical_onnx_model_manifest_v2:palette_canonical_onnx_manifest_v2"
)
foreach(entry IN LISTS ORANGE_GENERATED_CONSUMED_SCHEMAS)
    string(REPLACE ":" ";" parts "${entry}")
    list(GET parts 0 schema_name)
    list(GET parts 1 schema_namespace)
    set(schema_file "${CMAKE_SOURCE_DIR}/contracts/${schema_name}.schema.json")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${schema_file}")
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" "${ORANGE_CODEGEN}" "${schema_file}"
                "${ORANGE_GENERATED_DIR}/orange_outputs/${schema_name}.h" --namespace "${schema_namespace}"
        RESULT_VARIABLE codegen_result)
    if(NOT codegen_result EQUAL 0)
        message(FATAL_ERROR "schema codegen failed for ${schema_name}")
    endif()
endforeach()

set(ORANGE_COMMON_INCLUDE_DIRS
    "${SRC_DIR}"
    "${DIR_SHAMAN_IPC}/include"
    "${ORANGE_GENERATED_DIR}"
)

file(GLOB NVENCODER_SOURCES "${DIR_NVENCODER}/*.cpp")

set(IMGUI_SOURCES
    "${DIR_IMGUI}/imgui.cpp"
    "${DIR_IMGUI}/imgui_demo.cpp"
    "${DIR_IMGUI}/imgui_draw.cpp"
    "${DIR_IMGUI}/imgui_tables.cpp"
    "${DIR_IMGUI}/imgui_widgets.cpp"
    "${DIR_IMGUI}/misc/cpp/imgui_stdlib.cpp"
    "${DIR_IMGUI_BACKEND}/imgui_impl_glfw.cpp"
    "${DIR_IMGUI_BACKEND}/imgui_impl_opengl3.cpp"
)

# Keep the vendored backend source untouched, but compile its main-window
# size queries through Orange's callback-updated cache.
set_property(
    SOURCE "${DIR_IMGUI_BACKEND}/imgui_impl_glfw.cpp"
    APPEND PROPERTY COMPILE_OPTIONS
    "-include" "${SRC_DIR}/imgui_glfw_size_cache_override.h"
)

set(IMPLOT_SOURCES
    "${DIR_IMPLOT}/implot.cpp"
    "${DIR_IMPLOT}/implot_items.cpp"
    "${DIR_IMPLOT}/implot_demo.cpp"
)

set(FILEDIALOG_SOURCES
    "${DIR_FILEBROWSER}/ImGuiFileDialog.cpp"
)

# Vendored third-party sources (imgui, implot, ImGuiFileDialog, NvEncoder) are
# compiled into project targets that carry -Wall/-Wextra. Silence warnings for
# these specific sources at the source level: source-scoped COMPILE_OPTIONS are
# emitted last on the command line, so -w overrides the target's warning flags
# for exactly these files while project code stays fully warned.
set(ORANGE_VENDORED_SOURCES
    ${IMGUI_SOURCES}
    ${IMPLOT_SOURCES}
    ${FILEDIALOG_SOURCES}
    ${NVENCODER_SOURCES}
)
set_property(
    SOURCE ${ORANGE_VENDORED_SOURCES}
    APPEND PROPERTY COMPILE_OPTIONS "-w")

set(ORANGE_CUDA_SOURCES
    "${SRC_DIR}/kernel.cu"
    "${SRC_DIR}/detect_roi.cu"
    "${SRC_DIR}/pose_crop_from_roi.cu"
    "${SRC_DIR}/empty_background_median.cu"
)
if(EXISTS "${SRC_DIR}/optimized_yolo_preprocess.cu")
    list(APPEND ORANGE_CUDA_SOURCES "${SRC_DIR}/optimized_yolo_preprocess.cu")
endif()

set(ORANGE_SOURCES
    "${SRC_DIR}/orange.cpp"
    "${SRC_DIR}/network_base.cpp"
    "${SRC_DIR}/video_container_finalization.cpp"
    "${SRC_DIR}/FFmpegWriter.cpp"
    "${SRC_DIR}/camera.cpp"
    "${SRC_DIR}/camera_sensor_pipeline_state.cpp"
    "${SRC_DIR}/calibration_transaction.cpp"
    "${SRC_DIR}/camera_preview_utils.cpp"
    "${SRC_DIR}/video_capture.cpp"
    "${SRC_DIR}/acquire_frames.cpp"
    "${SRC_DIR}/gui/async_startup_worker.cpp"
    "${SRC_DIR}/gui/bounded_startup_tasks.cpp"
    "${SRC_DIR}/gui/camera_startup_controller.cpp"
    "${SRC_DIR}/gui/per_camera_stream_runtime.cpp"
    "${SRC_DIR}/gui/texture_resources.cpp"
    "${SRC_DIR}/gui/preview_staging_lock.cpp"
    "${SRC_DIR}/gui/pose_overlay.cpp"
    "${SRC_DIR}/pose_skeleton_sidecar.cpp"
    "${SRC_DIR}/model_identity.cpp"
    "${SRC_DIR}/gui/pose_overlay_draw.cpp"
    "${SRC_DIR}/gui/startup_timing.cpp"
    "${SRC_DIR}/offthreadmachine.cpp"
    "${SRC_DIR}/opengldisplay.cpp"
    "${SRC_DIR}/imgui_glfw_size_cache.cpp"
    "${SRC_DIR}/yolov8_det.cpp"
    "${SRC_DIR}/yolo_worker.cpp"
    "${SRC_DIR}/yolo_event_log.cpp"
    "${SRC_DIR}/enet_thread.cpp"
    "${SRC_DIR}/project.cpp"
    "${SRC_DIR}/image_levels.cpp"
    "${SRC_DIR}/nic_thermal_monitor.cpp"
    "${SRC_DIR}/recording_validation.cpp"
    "${SRC_DIR}/recording_encoding_budget.cpp"
    "${SRC_DIR}/recording_output_descriptor.cpp"
    "${SRC_DIR}/video_encode_profile.cpp"
    "${SRC_DIR}/recording_output_utils.cpp"
    "${SRC_DIR}/orange_local_control.cpp"
    "${SRC_DIR}/session/session_control_host.cpp"
    "${SRC_DIR}/projected_center_preflight.cpp"
    "${SRC_DIR}/global.cpp"
    "${SRC_DIR}/image_writer_worker.cpp"
    "${SRC_DIR}/citrus_recording_geometry.cpp"
    "${SRC_DIR}/recording_physical_registration.cpp"
    "${SRC_DIR}/gui/autorun.cpp"
    "${SRC_DIR}/gui/env_util.cpp"
    "${SRC_DIR}/gui/guided_capture_autorun.cpp"
    "${SRC_DIR}/gui/guided_capture_autorun_config.cpp"
    "${SRC_DIR}/gui/gui_timing_sidecar_writer.cpp"
    "${SRC_DIR}/gui/arena_centering_analysis.cpp"
    "${SRC_DIR}/gui/daily_registration_geometry.cpp"
    "${SRC_DIR}/gui/spatial_layout/commissioning_finalize_request.cpp"
    "${SRC_DIR}/gui/spatial_layout/commissioning_finalization.cpp"
    "${SRC_DIR}/gui/projected_surface_scale_analysis.cpp"
    "${SRC_DIR}/gui/projected_surface_scale_artifact.cpp"
    "${SRC_DIR}/gui/arena_centering_autorun.cpp"
    "${SRC_DIR}/gui/arena_centering_autorun_config.cpp"
    "${SRC_DIR}/gui/camera_properties_panel.cpp"
    "${SRC_DIR}/gui/image_levels_check.cpp"
    "${SRC_DIR}/gui/frame_ipc_panel.cpp"
    "${SRC_DIR}/gui/host_ptp_panel.cpp"
    "${SRC_DIR}/gui/incremental_clip_shadow.cpp"
    "${SRC_DIR}/gui/recording_finalizer.cpp"
    "${SRC_DIR}/gui/recording_panel.cpp"
    "${SRC_DIR}/gui/post_finalize_validation.cpp"
    "${SRC_DIR}/gui/registered_context_recording.cpp"
    "${SRC_DIR}/gui/empty_background_capture.cpp"
    "${SRC_DIR}/gui/recording_snapshots.cpp"
    "${SRC_DIR}/gui/session_status.cpp"
    "${SRC_DIR}/gui/session_status_render.cpp"
    "${SRC_DIR}/gui/spatial_layout/calibration_metadata.cpp"
    "${SRC_DIR}/gui/spatial_layout/calibration_transaction_bridge.cpp"
    "${SRC_DIR}/gui/spatial_layout/canvas_edit.cpp"
    "${SRC_DIR}/gui/spatial_layout/capture_panel.cpp"
    "${SRC_DIR}/gui/spatial_layout/citrus_import.cpp"
    "${SRC_DIR}/gui/spatial_layout/citrus_template_workflow.cpp"
    "${SRC_DIR}/gui/spatial_layout/calibration_workflow.cpp"
    "${SRC_DIR}/gui/spatial_layout/daily_registration_preview.cpp"
    "${SRC_DIR}/gui/spatial_layout/daily_physical_registration_preflight.cpp"
    "${SRC_DIR}/gui/spatial_layout/daily_registration_workflow.cpp"
    "${SRC_DIR}/gui/daily_registration_autorun.cpp"
    "${SRC_DIR}/daily_rim_fit.cpp"
    "${SRC_DIR}/daily_rim_fit_images.cpp"
    "${SRC_DIR}/gui/spatial_layout/daily_native_context_capture.cpp"
    "${SRC_DIR}/gui/spatial_layout/geometry.cpp"
    "${SRC_DIR}/gui/spatial_layout/group_capture_controller.cpp"
    "${SRC_DIR}/gui/spatial_layout/hough_panel.cpp"
    "${SRC_DIR}/gui/spatial_layout/layout_artifact_persistence.cpp"
    "${SRC_DIR}/gui/spatial_layout/layout_editor.cpp"
    "${SRC_DIR}/gui/spatial_layout/linked_top_rim_layout.cpp"
    "${SRC_DIR}/gui/spatial_layout/layout_state.cpp"
    "${SRC_DIR}/gui/spatial_layout/metadata_panel.cpp"
    "${SRC_DIR}/gui/spatial_layout/persistence_panel.cpp"
    "${SRC_DIR}/gui/spatial_layout/physical_registration_selection.cpp"
    "${SRC_DIR}/gui/spatial_layout/physical_registration_selection_panel.cpp"
    "${SRC_DIR}/gui/spatial_layout/physical_target_bundle.cpp"
    "${SRC_DIR}/gui/spatial_layout/preflight.cpp"
    "${SRC_DIR}/gui/spatial_layout/preview_capture.cpp"
    "${SRC_DIR}/gui/spatial_layout/preview_overlay.cpp"
    "${SRC_DIR}/gui/spatial_layout/projector_intensity_authority.cpp"
    "${SRC_DIR}/gui/spatial_layout/projection_snapshot_client.cpp"
    "${SRC_DIR}/gui/spatial_layout/runtime_builder.cpp"
    "${SRC_DIR}/gui/spatial_layout/save_job_preparation.cpp"
    "${SRC_DIR}/gui/spatial_layout/save_jobs.cpp"
    "${SRC_DIR}/gui/spatial_layout/session_capture_matrix.cpp"
    "${SRC_DIR}/gui/spatial_layout/session_review.cpp"
    "${SRC_DIR}/gui/spatial_layout/session_io.cpp"
    "${SRC_DIR}/gui/spatial_layout/standalone_physical_registration_workflow.cpp"
    "${SRC_DIR}/aperture_characterization.cpp"
    "${SRC_DIR}/calibration_image_set.cpp"
    "${SRC_DIR}/dish_top_rim_observation.cpp"
    "${SRC_DIR}/ruler_alignment.cpp"
    "${SRC_DIR}/spatial_calibration_snapshot.cpp"
    "${SRC_DIR}/spatial_layout_schema.cpp"
    "${SRC_DIR}/spatial_snapshot_worker.cpp"
    "${SRC_DIR}/empty_background_burst_worker.cpp"
    "${SRC_DIR}/spatial_layout_ui.cpp"
    "${SRC_DIR}/usaf_resolution_calibration.cpp"
    "${SRC_DIR}/usaf_resolution_ui.cpp"
    "${SRC_DIR}/crop_and_encode_worker.cpp"
    "${SRC_DIR}/crop_preview_worker.cpp"
    "${SRC_DIR}/crop_producer.cpp"
    "${SRC_DIR}/crop_producer_worker.cpp"
    "${SRC_DIR}/pose_event_log.cpp"
    "${SRC_DIR}/pose_worker.cpp"
    "${SRC_DIR}/recording_ingress.cpp"
    "${SRC_DIR}/recording_startup_audit.cpp"
    "${SRC_DIR}/external_recorder_contract_utils.cpp"
    "${SRC_DIR}/external_recorder_lifecycle.cpp"
    "${SRC_DIR}/external_recorder_supervisor.cpp"
    "${SRC_DIR}/session/external_crop_recorder_config.cpp"
    "${SRC_DIR}/session/crop_rolling_sidecars.cpp"
    "${SRC_DIR}/session/crop_rolling_outputs.cpp"
    "${SRC_DIR}/session/realtime_products.cpp"
    "${SRC_DIR}/session/model_artifacts.cpp"
    "${SRC_DIR}/session/recording_observation_binding.cpp"
    "${SRC_DIR}/session/recording_observation_finalization.cpp"
    "${SRC_DIR}/session/recording_observation_identity.cpp"
    "${SRC_DIR}/session/recording_observation_prearm.cpp"
    "${SRC_DIR}/session/recording_observation_request_artifacts.cpp"
    "${SRC_DIR}/session/recording_session.cpp"
    "${SRC_DIR}/session/recording_declaration_artifacts.cpp"
    "${SRC_DIR}/recording_context.cpp"
    "${SRC_DIR}/recording_subject_reference.cpp"
    "${SRC_DIR}/effective_configuration.cpp"
    "${SRC_DIR}/launch_configuration.cpp"
    "${SRC_DIR}/shared_recording_output.cpp"
    "${SRC_DIR}/encoder_preprocess_worker.cpp"
    "${SRC_DIR}/encoder_hw_worker.cpp"
    "${SRC_DIR}/encoder_qp_map.cpp"
    "${SRC_DIR}/modern_recording_pipeline.cpp"
    "${SRC_DIR}/pre_encoder_reference_writer.cpp"
    ${NVENCODER_SOURCES}
    ${IMGUI_SOURCES}
    ${IMPLOT_SOURCES}
    ${FILEDIALOG_SOURCES}
    ${ORANGE_CUDA_SOURCES}
)

set(ORANGE_CLIENT_SOURCES
    "${SRC_DIR}/orange_headless_client.cpp"
    "${SRC_DIR}/headless_registered_context.cpp"
    "${SRC_DIR}/headless_recording_profile.cpp"
    "${SRC_DIR}/network_base.cpp"
    "${SRC_DIR}/video_container_finalization.cpp"
    "${SRC_DIR}/FFmpegWriter.cpp"
    "${SRC_DIR}/camera.cpp"
    "${SRC_DIR}/camera_sensor_pipeline_state.cpp"
    "${SRC_DIR}/video_capture.cpp"
    "${SRC_DIR}/acquire_frames.cpp"
    "${SRC_DIR}/gui/startup_timing.cpp"
    "${SRC_DIR}/offthreadmachine.cpp"
    "${SRC_DIR}/recording_ingress.cpp"
    "${SRC_DIR}/recording_startup_audit.cpp"
    "${SRC_DIR}/external_recorder_contract_utils.cpp"
    "${SRC_DIR}/external_recorder_lifecycle.cpp"
    "${SRC_DIR}/external_recorder_supervisor.cpp"
    "${SRC_DIR}/session/external_crop_recorder_config.cpp"
    "${SRC_DIR}/session/crop_rolling_sidecars.cpp"
    "${SRC_DIR}/session/crop_rolling_outputs.cpp"
    "${SRC_DIR}/session/realtime_products.cpp"
    "${SRC_DIR}/session/model_artifacts.cpp"
    "${SRC_DIR}/session/recording_observation_binding.cpp"
    "${SRC_DIR}/session/recording_observation_finalization.cpp"
    "${SRC_DIR}/session/session_control_host.cpp"
    "${SRC_DIR}/orange_local_control.cpp"
    "${SRC_DIR}/projected_center_preflight.cpp"
    "${SRC_DIR}/session/recording_observation_identity.cpp"
    "${SRC_DIR}/session/recording_observation_prearm.cpp"
    "${SRC_DIR}/session/recording_observation_request_artifacts.cpp"
    "${SRC_DIR}/session/recording_session.cpp"
    "${SRC_DIR}/session/recording_declaration_artifacts.cpp"
    "${SRC_DIR}/recording_context.cpp"
    "${SRC_DIR}/recording_subject_reference.cpp"
    "${SRC_DIR}/effective_configuration.cpp"
    "${SRC_DIR}/launch_configuration.cpp"
    "${SRC_DIR}/recording_encoding_budget.cpp"
    "${SRC_DIR}/recording_output_descriptor.cpp"
    "${SRC_DIR}/video_encode_profile.cpp"
    "${SRC_DIR}/recording_output_utils.cpp"
    "${SRC_DIR}/shared_recording_output.cpp"
    "${SRC_DIR}/encoder_preprocess_worker.cpp"
    "${SRC_DIR}/encoder_hw_worker.cpp"
    "${SRC_DIR}/encoder_qp_map.cpp"
    "${SRC_DIR}/modern_recording_pipeline.cpp"
    "${SRC_DIR}/pre_encoder_reference_writer.cpp"
    "${SRC_DIR}/global.cpp"
    "${SRC_DIR}/project.cpp"
    "${SRC_DIR}/image_levels.cpp"
    "${SRC_DIR}/nic_thermal_monitor.cpp"
    "${SRC_DIR}/citrus_recording_geometry.cpp"
    "${SRC_DIR}/recording_physical_registration.cpp"
    "${SRC_DIR}/gui/spatial_layout/physical_registration_selection.cpp"
    "${SRC_DIR}/spatial_calibration_snapshot.cpp"
    "${SRC_DIR}/spatial_layout_schema.cpp"
    "${SRC_DIR}/spatial_snapshot_worker.cpp"
    "${SRC_DIR}/empty_background_burst_worker.cpp"
    "${SRC_DIR}/yolov8_det.cpp"
    "${SRC_DIR}/yolo_worker.cpp"
    "${SRC_DIR}/yolo_event_log.cpp"
    "${SRC_DIR}/yolo_event_log_validation.cpp"
    "${SRC_DIR}/pose_event_log_validation.cpp"
    "${SRC_DIR}/recording_validation.cpp"
    "${SRC_DIR}/crop_and_encode_worker.cpp"
    "${SRC_DIR}/crop_preview_worker.cpp"
    "${SRC_DIR}/crop_producer.cpp"
    "${SRC_DIR}/crop_producer_worker.cpp"
    "${SRC_DIR}/pose_event_log.cpp"
    "${SRC_DIR}/pose_worker.cpp"
    "${SRC_DIR}/gui/preview_staging_lock.cpp"
    "${SRC_DIR}/gui/pose_overlay.cpp"
    "${SRC_DIR}/pose_skeleton_sidecar.cpp"
    "${SRC_DIR}/model_identity.cpp"
    ${NVENCODER_SOURCES}
    ${ORANGE_CUDA_SOURCES}
    "${SRC_DIR}/gui/recording_snapshots.cpp"
    "${SRC_DIR}/gui/spatial_layout/projection_snapshot_client.cpp"
    "${SRC_DIR}/gui/spatial_layout/commissioning_finalize_request.cpp"
)

set(YOLO_OFFLINE_SOURCES
    "benchmark/yolo_offline.cpp"
    "${SRC_DIR}/yolov8_det.cpp"
    ${ORANGE_CUDA_SOURCES}
)

set(EVT_LENS_PROBE_SOURCES
    "tools/evt_lens_probe.cpp"
    "${SRC_DIR}/camera_sensor_pipeline_state.cpp"
)

set(EVT_FORCE_REBOOT_SOURCES
    "tools/evt_force_reboot.cpp"
)

set(EVT_APERTURE_CHARACTERIZE_SOURCES
    "tools/evt_aperture_characterize.cpp"
    "${SRC_DIR}/aperture_characterization.cpp"
    "${SRC_DIR}/camera.cpp"
    "${SRC_DIR}/camera_sensor_pipeline_state.cpp"
    "${SRC_DIR}/project.cpp"
    "${SRC_DIR}/image_levels.cpp"
    "${SRC_DIR}/spatial_calibration_snapshot.cpp"
    "${SRC_DIR}/spatial_layout_schema.cpp"
)

set(EVT_STREAM_SMOKE_SOURCES
    "tools/evt_stream_smoke.cpp"
    "${SRC_DIR}/camera.cpp"
    "${SRC_DIR}/camera_sensor_pipeline_state.cpp"
    "${SRC_DIR}/project.cpp"
    "${SRC_DIR}/image_levels.cpp"
    "${SRC_DIR}/spatial_calibration_snapshot.cpp"
    "${SRC_DIR}/spatial_layout_schema.cpp"
)

set(NVENC_STRESS_LOAD_SOURCES
    "tools/nvenc_stress_load.cpp"
    ${NVENCODER_SOURCES}
)

set(NV12_PREFILL_VALIDATION_SOURCES
    "tools/nv12_prefill_validation.cpp"
    ${NVENCODER_SOURCES}
)

# The external recorder tool (tools/external_recorder_ipc_probe.cpp) is built
# only as the CUDA 13 native recorder by tools/nvenc_native_probe
# (scripts/build_orange_native_recorder.sh, installed at /opt/orange/bin);
# its CUDA 12 build was retired on 2026-10-08 once the crop recorders ran on
# the native binary too.

set(EXTERNAL_RECORDER_SUPERVISOR_PLAN_SOURCES
    "tools/external_recorder_supervisor_plan.cpp"
    "${SRC_DIR}/encoder_qp_map.cpp"
    "${SRC_DIR}/external_recorder_supervisor.cpp"
)

# Project-code warning flags. Scoped to C++ compilation only ($<COMPILE_LANGUAGE:CXX>)
# so nvcc device compilation of .cu sources is untouched. Attached to every project
# target below via link_libraries(); vendored sources opt out at the source level
# (see ORANGE_VENDORED_SOURCES above). -Werror is intentionally NOT enabled here.
add_library(orange_project_warnings INTERFACE)
target_compile_options(orange_project_warnings INTERFACE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall>
    $<$<COMPILE_LANGUAGE:CXX>:-Wextra>
    # -Wmissing-field-initializers is suppressed intentionally: all ~278 hits are
    # the canonical NVENC idiom `NV_ENC_* params = { NV_ENC_*_VER };` (set the
    # version tag, zero-initialize the rest) plus a couple of designated-init
    # aggregates that deliberately leave trailing members zero. These are all
    # well-defined value-initialization, purely stylistic, and dominated the
    # warning output (100+ hits), so the whole class is disabled here rather than
    # littering every SDK struct with a full field list.
    $<$<COMPILE_LANGUAGE:CXX>:-Wno-missing-field-initializers>
)
target_include_directories(orange_project_warnings SYSTEM INTERFACE
    ${ORANGE_THIRD_PARTY_INCLUDE_DIRS}
)
link_libraries(orange_project_warnings)

# Build-time source stamp (src/build_info.h): regenerated on every build, but the
# generated file is rewritten only when the commit, branch, describe or tracked
# dirty state changes. Linked into every target below (like the warnings target),
# so any binary can report the source it was built from.
set(ORANGE_BUILD_INFO_CPP "${CMAKE_BINARY_DIR}/generated/orange_build_info.cpp")
add_custom_target(orange_build_info_stamp
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_SOURCE_DIR} -DOUTPUT=${ORANGE_BUILD_INFO_CPP}
            -P ${CMAKE_SOURCE_DIR}/cmake/write_build_info.cmake
    BYPRODUCTS ${ORANGE_BUILD_INFO_CPP}
    COMMENT "Stamping build_info (git commit and tracked dirty state)"
    VERBATIM)
set_source_files_properties(${ORANGE_BUILD_INFO_CPP} PROPERTIES GENERATED TRUE)
add_library(orange_build_info STATIC ${ORANGE_BUILD_INFO_CPP})
add_dependencies(orange_build_info orange_build_info_stamp)
target_include_directories(orange_build_info PUBLIC "${SRC_DIR}")
target_compile_features(orange_build_info PUBLIC cxx_std_17)
link_libraries(orange_build_info)

add_library(orange_recording_master_journal STATIC
    "${SRC_DIR}/recording_media_plan.cpp"
    "${SRC_DIR}/recording_context.cpp"
    "${SRC_DIR}/recording_subject_reference.cpp"
    "${SRC_DIR}/effective_configuration.cpp"
    "${SRC_DIR}/launch_configuration.cpp"
    "${SRC_DIR}/recording_media_decode.cpp"
    "${SRC_DIR}/recording_master_journal.cpp"
    "${SRC_DIR}/recording_master_acquisition.cpp"
    "${SRC_DIR}/gui_recording_evidence.cpp"
    "${SRC_DIR}/recording_master_crop_coverage.cpp"
    "${SRC_DIR}/recording_crop_only_manifest.cpp"
    "${SRC_DIR}/recording_crop_only_result.cpp"
    "${SRC_DIR}/recording_registered_context.cpp"
    "${SRC_DIR}/recording_daily_context_reuse.cpp"
    "${SRC_DIR}/daily_registered_context.cpp"
    "${SRC_DIR}/gui/spatial_layout/daily_registration_runtime_selection.cpp"
    "${SRC_DIR}/spatial_roi_session_authority_store.cpp"
    "${SRC_DIR}/session/registered_scene_context_capture_declaration.cpp")
target_include_directories(orange_recording_master_journal PUBLIC ${ORANGE_COMMON_INCLUDE_DIRS})
target_compile_features(orange_recording_master_journal PUBLIC cxx_std_17)
target_link_libraries(orange_recording_master_journal PUBLIC Threads::Threads)
target_link_libraries(orange_recording_master_journal PUBLIC ${AVFORMAT_LIBRARY} ${AVCODEC_LIBRARY} ${AVUTIL_LIBRARY})

# Rig documents pin (pancakebatter rig.yml + events ledger) for the recording start snapshot.
find_package(yaml-cpp REQUIRED)
add_library(orange_rig_config_pin STATIC "${SRC_DIR}/rig_config_pin.cpp")
target_include_directories(orange_rig_config_pin PUBLIC ${ORANGE_COMMON_INCLUDE_DIRS})
target_compile_features(orange_rig_config_pin PUBLIC cxx_std_17)
target_link_libraries(orange_rig_config_pin PUBLIC yaml-cpp)

add_library(orange_daily_registered_context INTERFACE)
target_link_libraries(orange_daily_registered_context INTERFACE orange_recording_master_journal)

add_executable(verify_crop_only_recording "tools/verify_crop_only_recording.cpp")
target_link_libraries(verify_crop_only_recording PRIVATE orange_recording_master_journal)

# Offline physical-target scale fit (the GUI's projected-surface analysis + Citrus refit) on saved
# calibration images. Build with `make physical_target_fit_cli`.
add_executable(physical_target_fit_cli EXCLUDE_FROM_ALL
    "tools/physical_target_fit_cli.cpp"
    "${SRC_DIR}/gui/projected_surface_scale_analysis.cpp"
)
target_include_directories(physical_target_fit_cli PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
target_compile_features(physical_target_fit_cli PRIVATE cxx_std_17)
target_compile_definitions(physical_target_fit_cli PRIVATE ORANGE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(physical_target_fit_cli PRIVATE ${OpenCV_LIBS})
# Known-radius daily rim fit on a saved grey PNG (docs/daily_registration_autorun_plan.md).
add_executable(daily_rim_fit_cli EXCLUDE_FROM_ALL "tools/daily_rim_fit_cli.cpp" "${SRC_DIR}/daily_rim_fit.cpp"
    "${SRC_DIR}/daily_rim_fit_images.cpp")
target_include_directories(daily_rim_fit_cli PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS} ${OpenCV_INCLUDE_DIRS})
target_link_libraries(daily_rim_fit_cli PRIVATE ${OpenCV_LIBS})

add_executable(orange ${ORANGE_SOURCES})
target_link_libraries(orange PRIVATE orange_daily_registered_context orange_rig_config_pin)
# Empty-dish background record-start block (src/empty_background.cpp, zlib PNG).
target_sources(orange PRIVATE "${SRC_DIR}/empty_background.cpp")
target_link_libraries(orange PRIVATE ZLIB::ZLIB)
add_executable(orange_client EXCLUDE_FROM_ALL ${ORANGE_CLIENT_SOURCES})
target_link_libraries(orange_client PRIVATE orange_rig_config_pin)
# Empty-dish background binding (fixed.empty_background_capture); kept out of
# ORANGE_CLIENT_SOURCES, which the host tests reuse without zlib.
target_sources(orange_client PRIVATE "${SRC_DIR}/empty_background.cpp")
target_link_libraries(orange_client PRIVATE ZLIB::ZLIB)
add_executable(yolo_offline EXCLUDE_FROM_ALL ${YOLO_OFFLINE_SOURCES})
add_executable(evt_lens_probe ${EVT_LENS_PROBE_SOURCES})
add_executable(evt_force_reboot EXCLUDE_FROM_ALL ${EVT_FORCE_REBOOT_SOURCES})
add_executable(evt_camera_ready EXCLUDE_FROM_ALL "tools/evt_camera_ready.cpp")
add_executable(evt_aperture_characterize ${EVT_APERTURE_CHARACTERIZE_SOURCES})
add_executable(evt_stream_smoke EXCLUDE_FROM_ALL ${EVT_STREAM_SMOKE_SOURCES})
add_executable(nvenc_stress_load EXCLUDE_FROM_ALL ${NVENC_STRESS_LOAD_SOURCES})
add_executable(nv12_prefill_validation EXCLUDE_FROM_ALL ${NV12_PREFILL_VALIDATION_SOURCES})
add_executable(external_recorder_supervisor_plan EXCLUDE_FROM_ALL ${EXTERNAL_RECORDER_SUPERVISOR_PLAN_SOURCES})
add_executable(nic_thermal_monitor
    "tools/nic_thermal_monitor.cpp"
    "${SRC_DIR}/nic_thermal_monitor.cpp"
)
target_include_directories(nic_thermal_monitor PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
target_compile_features(nic_thermal_monitor PRIVATE cxx_std_17)
target_link_libraries(nic_thermal_monitor PRIVATE Threads::Threads)
add_dependencies(orange nic_thermal_monitor)
add_dependencies(orange_client nic_thermal_monitor)

if(BUILD_TESTING)
    add_executable(daily_registered_context_tests "tools/daily_registered_context_tests.cpp")
    target_link_libraries(daily_registered_context_tests PRIVATE orange_daily_registered_context)
    add_test(NAME daily_registered_context_tests COMMAND daily_registered_context_tests)
    set_tests_properties(daily_registered_context_tests PROPERTIES TIMEOUT 30)
    add_executable(gui_registered_context_recording_tests
        "tools/gui_registered_context_recording_tests.cpp"
        "${SRC_DIR}/gui/registered_context_recording.cpp"
        "${DIR_IMGUI}/imgui.cpp" "${DIR_IMGUI}/imgui_draw.cpp"
        "${DIR_IMGUI}/imgui_tables.cpp" "${DIR_IMGUI}/imgui_widgets.cpp")
    target_link_libraries(gui_registered_context_recording_tests PRIVATE orange_daily_registered_context)
    add_test(NAME gui_registered_context_recording_tests COMMAND gui_registered_context_recording_tests)
    set_tests_properties(gui_registered_context_recording_tests PROPERTIES TIMEOUT 30)
    add_executable(nic_thermal_monitor_tests
        "tools/nic_thermal_monitor_tests.cpp"
        "${SRC_DIR}/nic_thermal_monitor.cpp"
    )
    target_include_directories(nic_thermal_monitor_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(nic_thermal_monitor_tests PRIVATE cxx_std_17)
    target_link_libraries(nic_thermal_monitor_tests PRIVATE Threads::Threads)
    add_dependencies(nic_thermal_monitor_tests nic_thermal_monitor)
    add_test(NAME nic_thermal_monitor_tests COMMAND nic_thermal_monitor_tests)

    add_executable(detect_roi_tests
        "tools/detect_roi_tests.cpp"
        "${SRC_DIR}/detect_roi.cu"
        "${SRC_DIR}/pose_crop_from_roi.cu"
        "${SRC_DIR}/optimized_yolo_preprocess.cu"
    )
    target_include_directories(detect_roi_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS} "${ORANGE_CUDA_ROOT}/include")
    target_compile_features(detect_roi_tests PRIVATE cxx_std_17)
    target_link_libraries(detect_roi_tests PRIVATE ${CUDA_CUDART_LIBRARY})
    add_test(NAME detect_roi_tests COMMAND detect_roi_tests)

    add_executable(headless_recording_profile_tests
        "tools/headless_recording_profile_tests.cpp"
        "${SRC_DIR}/headless_recording_profile.cpp"
    )
    target_include_directories(headless_recording_profile_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(headless_recording_profile_tests PRIVATE cxx_std_17)
    add_test(NAME headless_recording_profile_tests COMMAND headless_recording_profile_tests)

    add_executable(external_recorder_frame_metadata_tests
        "tools/external_recorder_frame_metadata_tests.cpp"
        "${SRC_DIR}/external_recorder_frame_metadata.cpp"
    )
    target_include_directories(external_recorder_frame_metadata_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(external_recorder_frame_metadata_tests PRIVATE cxx_std_17)
    add_test(NAME external_recorder_frame_metadata_tests COMMAND external_recorder_frame_metadata_tests)

    add_executable(recording_validation_tests
        "tools/recording_validation_tests.cpp"
        "${SRC_DIR}/recording_validation.cpp"
    )
    target_include_directories(recording_validation_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_validation_tests PRIVATE cxx_std_17)
    add_test(NAME recording_validation_tests COMMAND recording_validation_tests)

    add_executable(recording_output_descriptor_tests
        "tools/recording_output_descriptor_tests.cpp"
        "${SRC_DIR}/recording_output_descriptor.cpp"
    )
    target_include_directories(recording_output_descriptor_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_output_descriptor_tests PRIVATE cxx_std_17)
    add_test(NAME recording_output_descriptor_tests COMMAND recording_output_descriptor_tests)

    add_executable(recording_packet_telemetry_tests "tools/recording_packet_telemetry_tests.cpp")
    target_include_directories(recording_packet_telemetry_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_packet_telemetry_tests PRIVATE cxx_std_17)
    add_test(NAME recording_packet_telemetry_tests COMMAND recording_packet_telemetry_tests)

    add_executable(recording_master_journal_tests "tools/recording_master_journal_tests.cpp")
    add_executable(recording_registered_context_tests "tools/recording_registered_context_tests.cpp")
    target_link_libraries(recording_registered_context_tests PRIVATE orange_recording_master_journal)
    add_test(NAME recording_registered_context_tests COMMAND recording_registered_context_tests)
    set_tests_properties(recording_registered_context_tests PROPERTIES TIMEOUT 30)
    add_executable(registered_context_snapshot_tests
        "tools/registered_context_snapshot_tests.cpp"
        "${SRC_DIR}/spatial_snapshot_worker.cpp"
        "${SRC_DIR}/offthreadmachine.cpp")
    target_include_directories(registered_context_snapshot_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(registered_context_snapshot_tests PRIVATE cxx_std_17)
    target_link_libraries(registered_context_snapshot_tests PRIVATE Threads::Threads ${CUDA_CUDART_LIBRARY}
        ${OpenCV_LIBS} ${EVT_CAMERA_LIBRARY} ${EVT_GENICAM_LIBRARY} ${EVT_GIGE_LIBRARY})
    add_test(NAME registered_context_snapshot_tests COMMAND registered_context_snapshot_tests)
    set_tests_properties(registered_context_snapshot_tests PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77 LABELS "gpu")
    add_executable(recording_moving_crop_completion_tests "tools/recording_moving_crop_completion_tests.cpp")
    target_link_libraries(recording_moving_crop_completion_tests PRIVATE orange_recording_master_journal)
    target_compile_definitions(recording_moving_crop_completion_tests PRIVATE
        ORANGE_CROP_MEDIA_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tools/fixtures/crop_black_five_256_hevc.mp4.b64")
    add_test(NAME recording_moving_crop_completion_tests COMMAND recording_moving_crop_completion_tests)
    set_tests_properties(recording_moving_crop_completion_tests PROPERTIES TIMEOUT 30)
    add_executable(recording_crop_only_manifest_tests "tools/recording_crop_only_manifest_tests.cpp")
    target_link_libraries(recording_crop_only_manifest_tests PRIVATE orange_recording_master_journal)
    target_compile_definitions(recording_crop_only_manifest_tests PRIVATE
        ORANGE_CROP_MEDIA_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tools/fixtures/crop_black_five_256_hevc.mp4.b64")
    add_test(NAME recording_crop_only_manifest_tests COMMAND recording_crop_only_manifest_tests)
    add_dependencies(recording_crop_only_manifest_tests verify_crop_only_recording)
    add_test(NAME crop_only_evidence_cli_tests COMMAND recording_crop_only_manifest_tests --verify-tool $<TARGET_FILE:verify_crop_only_recording>)
    set_tests_properties(crop_only_evidence_cli_tests PROPERTIES TIMEOUT 60)
    add_test(NAME crop_only_runner_tests COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/crop_only_runner_tests.py")
    add_test(NAME commissioning_record_tests COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/commissioning_record_tests.py")
    add_test(NAME registration_accuracy_check_tests COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/registration_accuracy_check_tests.py")
    add_test(NAME source_version_tests COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/source_version_tests.py")
    add_test(NAME external_video_sanity_tests COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/external_video_sanity_tests.py")
    add_test(NAME local_control_events_contract_tests COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/local_control_events_contract_tests.py")
    add_executable(generated_outputs_tests "tools/generated_outputs_tests.cpp")
    target_include_directories(generated_outputs_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    add_test(NAME generated_outputs_tests COMMAND generated_outputs_tests
             "${CMAKE_SOURCE_DIR}/tools/fixtures/generated_outputs")
    add_test(NAME palette_canonical_manifest_tests
             COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/palette_canonical_manifest_tests.py"
             "${CMAKE_SOURCE_DIR}/tools/fixtures/palette/pose_head_192_recovered_reviewed_v001_yolo11n_100e_20260915.canonical.v2.manifest.json")
    # Empty-background v1 fixtures (agent-contracts orange-palette/empty_background_v1): the
    # generated readers and jsonschema must agree on every valid and invalid document.
    add_executable(empty_background_schema_fixture_tests "tools/empty_background_schema_fixture_tests.cpp")
    target_include_directories(empty_background_schema_fixture_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(empty_background_schema_fixture_tests PRIVATE cxx_std_17)
    add_test(NAME empty_background_schema_fixture_tests COMMAND empty_background_schema_fixture_tests
             "${CMAKE_SOURCE_DIR}/tools/fixtures/empty_background_v1" 1 "${CMAKE_SOURCE_DIR}/docs/schemas/examples")
    add_test(NAME empty_background_v2_schema_fixture_tests COMMAND empty_background_schema_fixture_tests
             "${CMAKE_SOURCE_DIR}/tools/fixtures/empty_background_v2" 2)
    add_test(NAME empty_background_schema_fixture_jsonschema_tests
             COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/empty_background_schema_fixture_tests.py")
    # Grey outside the box (sw-5mpc): the rule, its record and its draft schemas. Built with the
    # host fast-math flags on purpose, as orange and orange_client are.
    add_executable(crop_kept_region_tests "tools/crop_kept_region_tests.cpp")
    target_include_directories(crop_kept_region_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(crop_kept_region_tests PRIVATE cxx_std_17)
    target_compile_options(crop_kept_region_tests PRIVATE -Ofast -ffast-math)
    add_test(NAME crop_kept_region_tests COMMAND crop_kept_region_tests
             "${CMAKE_SOURCE_DIR}/tools/fixtures/crop_kept_region_v1")
    add_test(NAME crop_kept_region_schema_tests
             COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/crop_kept_region_schema_tests.py")
    add_executable(outputs_common_tests "tools/outputs_common_tests.cpp")
    target_include_directories(outputs_common_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_link_libraries(outputs_common_tests PRIVATE Threads::Threads)
    add_test(NAME outputs_common_tests COMMAND outputs_common_tests)
    # Output ratchet (agent-contracts frame_identity_v1 names; output surface snapshot).
    add_test(NAME output_names_check COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_output_names.py")
    add_test(NAME output_surface_check COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_output_surface.py")
    add_test(NAME output_ratchet_tests COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/output_ratchet_tests.py")
    # Writer ownership ratchet: files Orange creates as root belong to the sudo invoker.
    add_test(NAME writer_ownership_check COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_writer_ownership.py")
    add_test(NAME writer_ownership_ratchet_tests COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/writer_ownership_ratchet_tests.py")
    add_test(NAME validate_nic_port_counters_tests COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/validate_nic_port_counters_tests.py")
    add_test(NAME validate_launch_configuration_tests COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/validate_launch_configuration_tests.py")
    add_test(NAME validate_gui_yolo_declared_tests COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/validate_gui_yolo_declared_tests.py")
    add_test(NAME validate_camera_drop_window_tests COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/validate_camera_drop_window_tests.py")
    add_test(NAME run_gui_arena_centering_display_tests COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/run_gui_arena_centering_display_tests.py")
    add_test(NAME validate_camera_timestamp_continuity_tests COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/validate_camera_timestamp_continuity_tests.py")
    set_tests_properties(recording_crop_only_manifest_tests PROPERTIES TIMEOUT 30)
    add_executable(recording_master_acquisition_tests "tools/recording_master_acquisition_tests.cpp")
    add_executable(recording_media_plan_tests "tools/recording_media_plan_tests.cpp")
    target_link_libraries(recording_media_plan_tests PRIVATE orange_recording_master_journal)
    add_test(NAME recording_media_plan_tests COMMAND recording_media_plan_tests)
    set_tests_properties(recording_media_plan_tests PROPERTIES TIMEOUT 30)
    target_link_libraries(recording_master_acquisition_tests PRIVATE orange_recording_master_journal)
    add_test(NAME recording_master_acquisition_tests COMMAND recording_master_acquisition_tests)
    set_tests_properties(recording_master_acquisition_tests PROPERTIES TIMEOUT 30)
    target_link_libraries(recording_master_journal_tests PRIVATE orange_recording_master_journal)
    add_test(NAME recording_master_journal_tests COMMAND recording_master_journal_tests)
    set_tests_properties(recording_master_journal_tests PROPERTIES TIMEOUT 30)

    add_executable(recording_timing_evidence_tests "tools/recording_timing_evidence_tests.cpp")
    target_include_directories(recording_timing_evidence_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_timing_evidence_tests PRIVATE cxx_std_17)
    add_test(NAME recording_timing_evidence_tests COMMAND recording_timing_evidence_tests)
    add_executable(rolling_metadata_projection_tests "tools/rolling_metadata_projection_tests.cpp")
    target_include_directories(rolling_metadata_projection_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(rolling_metadata_projection_tests PRIVATE cxx_std_17)
    add_test(NAME rolling_metadata_projection_tests COMMAND rolling_metadata_projection_tests)

    add_executable(timing_clock_tests "tools/timing_clock_tests.cpp")
    target_include_directories(timing_clock_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(timing_clock_tests PRIVATE cxx_std_17)
    add_test(NAME timing_clock_tests COMMAND timing_clock_tests)

    add_executable(timing_log_writer_tests "tools/timing_log_writer_tests.cpp")
    target_include_directories(timing_log_writer_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(timing_log_writer_tests PRIVATE cxx_std_17)
    target_link_libraries(timing_log_writer_tests PRIVATE Threads::Threads)
    add_test(NAME timing_log_writer_tests COMMAND timing_log_writer_tests)

    add_executable(camera_stream_event_log_tests "tools/camera_stream_event_log_tests.cpp")
    target_include_directories(camera_stream_event_log_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(camera_stream_event_log_tests PRIVATE cxx_std_17)
    target_link_libraries(camera_stream_event_log_tests PRIVATE Threads::Threads)
    add_test(NAME camera_stream_event_log_tests COMMAND camera_stream_event_log_tests)

    add_executable(timing_diagnostics_index_tests "tools/timing_diagnostics_index_tests.cpp")
    target_include_directories(timing_diagnostics_index_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(timing_diagnostics_index_tests PRIVATE cxx_std_17)
    target_link_libraries(timing_diagnostics_index_tests PRIVATE Threads::Threads)
    add_test(NAME timing_diagnostics_index_tests COMMAND timing_diagnostics_index_tests)

    add_executable(acquisition_index_authority_tests
        "tools/acquisition_index_authority_tests.cpp"
        "${SRC_DIR}/session/acquisition_index_authority.cpp"
    )
    target_include_directories(acquisition_index_authority_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(acquisition_index_authority_tests PRIVATE cxx_std_17)
    add_test(NAME acquisition_index_authority_tests COMMAND acquisition_index_authority_tests)

    add_executable(recording_observation_identity_tests
        "tools/recording_observation_identity_tests.cpp"
        "${SRC_DIR}/session/recording_observation_identity.cpp"
    )
    target_include_directories(recording_observation_identity_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_observation_identity_tests PRIVATE cxx_std_17)
    add_test(NAME recording_observation_identity_tests COMMAND recording_observation_identity_tests)

    add_executable(recording_observation_binding_tests
        "tools/recording_observation_binding_tests.cpp"
        "${SRC_DIR}/session/recording_observation_binding.cpp"
        "${SRC_DIR}/recording_context.cpp"
    "${SRC_DIR}/recording_subject_reference.cpp"
    "${SRC_DIR}/effective_configuration.cpp"
    "${SRC_DIR}/launch_configuration.cpp"
        "${SRC_DIR}/session/recording_observation_finalization.cpp"
        "${SRC_DIR}/session/recording_observation_identity.cpp"
        "${SRC_DIR}/session/recording_observation_prearm.cpp"
        "${SRC_DIR}/session/recording_observation_request_artifacts.cpp"
    )
    target_include_directories(recording_observation_binding_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_observation_binding_tests PRIVATE cxx_std_17)
    target_compile_definitions(recording_observation_binding_tests PRIVATE
        ORANGE_RECEIPT_V2_EXAMPLE="${CMAKE_CURRENT_SOURCE_DIR}/tools/fixtures/citrus_receipt_v2_example.json"
        ORANGE_SUBJECT_V4_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tools/fixtures/citrus_subject_v4"
        ORANGE_DECLARATION_V2_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tools/fixtures/citrus_subject_declaration_v2")
    add_test(NAME recording_observation_binding_tests COMMAND recording_observation_binding_tests)

    # Standalone pre-arm / finalization runner for cross-repository fixture
    # pipelines (docs/synthetic_recording_bundle.md); same sources as the tests.
    add_executable(recording_observation_binding_cli
        "tools/recording_observation_binding_cli.cpp"
        "${SRC_DIR}/session/recording_observation_binding.cpp"
        "${SRC_DIR}/recording_context.cpp"
    "${SRC_DIR}/recording_subject_reference.cpp"
    "${SRC_DIR}/effective_configuration.cpp"
    "${SRC_DIR}/launch_configuration.cpp"
        "${SRC_DIR}/session/recording_observation_finalization.cpp"
        "${SRC_DIR}/session/recording_observation_identity.cpp"
        "${SRC_DIR}/session/recording_observation_prearm.cpp"
        "${SRC_DIR}/session/recording_observation_request_artifacts.cpp"
    )
    target_include_directories(recording_observation_binding_cli PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_observation_binding_cli PRIVATE cxx_std_17)
    add_test(
        NAME recording_observation_binding_cli_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/recording_observation_binding_cli_tests.py"
                "${CMAKE_BINARY_DIR}/recording_observation_binding_cli"
                "${CMAKE_BINARY_DIR}/synthetic_recording_bundle")
    set_tests_properties(recording_observation_binding_cli_tests
        PROPERTIES DEPENDS synthetic_recording_bundle_build)

    add_executable(crop_rolling_sidecars_tests
        "tools/crop_rolling_sidecars_tests.cpp"
        "${SRC_DIR}/session/crop_rolling_sidecars.cpp"
    )
    target_include_directories(crop_rolling_sidecars_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(crop_rolling_sidecars_tests PRIVATE cxx_std_17)
    add_test(NAME crop_rolling_sidecars_tests COMMAND crop_rolling_sidecars_tests)

    # Shadow-mode incremental clip splitter (stage 4). The worker core, the
    # announcement intake, the JSONL partial index, the finalize cross-check
    # comparator, and an end-to-end run of the real worker thread against
    # synthetic root CSVs. The lifecycle-facing wrappers only read plain
    # struct fields, so no external recorder sources are linked.
    add_executable(incremental_clip_shadow_tests
        "tools/incremental_clip_shadow_tests.cpp"
        "${SRC_DIR}/gui/incremental_clip_shadow.cpp"
        "${SRC_DIR}/gui/env_util.cpp"
        "${SRC_DIR}/session/crop_rolling_sidecars.cpp"
    )
    target_include_directories(incremental_clip_shadow_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(incremental_clip_shadow_tests PRIVATE cxx_std_17)
    target_link_libraries(incremental_clip_shadow_tests PRIVATE Threads::Threads)
    add_test(NAME incremental_clip_shadow_tests COMMAND incremental_clip_shadow_tests)

    set(RECORDING_SESSION_MANIFEST_TEST_SOURCES ${ORANGE_CLIENT_SOURCES})
    list(REMOVE_ITEM
         RECORDING_SESSION_MANIFEST_TEST_SOURCES
         "${SRC_DIR}/orange_headless_client.cpp")
    add_executable(recording_session_manifest_tests EXCLUDE_FROM_ALL
        "tools/recording_session_manifest_tests.cpp"
        "${SRC_DIR}/session/acquisition_index_authority.cpp"
        ${RECORDING_SESSION_MANIFEST_TEST_SOURCES}
    )
    target_include_directories(recording_session_manifest_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_session_manifest_tests PRIVATE cxx_std_17)
    add_test(
        NAME recording_session_manifest_tests_build
        COMMAND ${CMAKE_COMMAND}
                --build "${CMAKE_BINARY_DIR}"
                --target recording_session_manifest_tests)
    add_test(NAME recording_session_manifest_tests COMMAND recording_session_manifest_tests)
    set_tests_properties(recording_session_manifest_tests
        PROPERTIES DEPENDS recording_session_manifest_tests_build)

    # Synthetic recording bundle generator: runs the production snapshot,
    # geometry-contract/asset, seal, binding-request and manifest writers with
    # no camera, for clearly labelled cross-repository fixtures
    # (docs/synthetic_recording_bundle.md). Built on demand like the manifest
    # tests; the python test builds it, runs it and validates the output.
    add_executable(synthetic_recording_bundle EXCLUDE_FROM_ALL
        "tools/synthetic_recording_bundle.cpp"
        "${SRC_DIR}/calibration_image_set.cpp"
        "${SRC_DIR}/session/acquisition_index_authority.cpp"
        "${SRC_DIR}/gui/recording_snapshots.cpp"
        "${SRC_DIR}/gui/spatial_layout/commissioning_finalize_request.cpp"
        "${SRC_DIR}/gui/spatial_layout/projection_snapshot_client.cpp"
        ${RECORDING_SESSION_MANIFEST_TEST_SOURCES}
    )
    target_include_directories(synthetic_recording_bundle PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(synthetic_recording_bundle PRIVATE cxx_std_17)
    add_test(
        NAME synthetic_recording_bundle_build
        COMMAND ${CMAKE_COMMAND}
                --build "${CMAKE_BINARY_DIR}"
                --target synthetic_recording_bundle)
    add_test(
        NAME synthetic_recording_bundle_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/synthetic_recording_bundle_tests.py"
                "${CMAKE_BINARY_DIR}/synthetic_recording_bundle")
    set_tests_properties(synthetic_recording_bundle_tests
        PROPERTIES DEPENDS synthetic_recording_bundle_build)
    # Golden bytes of the snapshot models blocks (GUI, headless and synthetic bundle builders).
    add_executable(model_snapshot_golden_tests EXCLUDE_FROM_ALL
        "tools/model_snapshot_golden_tests.cpp"
        "${SRC_DIR}/calibration_image_set.cpp"
        "${SRC_DIR}/session/acquisition_index_authority.cpp"
        "${SRC_DIR}/gui/recording_snapshots.cpp"
        "${SRC_DIR}/gui/spatial_layout/commissioning_finalize_request.cpp"
        "${SRC_DIR}/gui/spatial_layout/projection_snapshot_client.cpp"
        ${RECORDING_SESSION_MANIFEST_TEST_SOURCES}
    )
    target_include_directories(model_snapshot_golden_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(model_snapshot_golden_tests PRIVATE cxx_std_17)
    add_test(
        NAME model_snapshot_golden_tests_build
        COMMAND ${CMAKE_COMMAND} --build "${CMAKE_BINARY_DIR}" --target model_snapshot_golden_tests)
    add_test(
        NAME model_snapshot_golden_tests
        COMMAND model_snapshot_golden_tests
                "${CMAKE_SOURCE_DIR}/tools/fixtures/generated_outputs/golden/model_snapshot_blocks.tsv"
                "${CMAKE_SOURCE_DIR}/tools/fixtures/generated_outputs/engine_manifests/detect_all_available_detect_training_v004_yolo11n_trt_20260520_a16_gpu5_trt100_int8mm_bo5_avg32.manifest.json"
                "${CMAKE_SOURCE_DIR}/tools/fixtures/generated_outputs/engine_manifests/pose_head_192_recovered_reviewed_v001_yolo11n_100e_20260915_a16_gpu5_trt100_fp16_bo5_avg32.manifest.json")
    set_tests_properties(model_snapshot_golden_tests PROPERTIES DEPENDS model_snapshot_golden_tests_build)
    add_test(
        NAME output_schema_validation_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/output_schema_validation_tests.py"
                "${CMAKE_BINARY_DIR}/synthetic_recording_bundle")
    set_tests_properties(output_schema_validation_tests
        PROPERTIES DEPENDS synthetic_recording_bundle_build)

    add_executable(recording_session_drain_tests EXCLUDE_FROM_ALL
        "tools/recording_session_drain_tests.cpp"
        ${RECORDING_SESSION_MANIFEST_TEST_SOURCES}
    )
    target_include_directories(recording_session_drain_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_session_drain_tests PRIVATE cxx_std_17)
    add_test(
        NAME recording_session_drain_tests_build
        COMMAND ${CMAKE_COMMAND}
                --build "${CMAKE_BINARY_DIR}"
                --target recording_session_drain_tests)
    add_test(NAME recording_session_drain_tests COMMAND recording_session_drain_tests)
    set_tests_properties(recording_session_drain_tests
        PROPERTIES DEPENDS recording_session_drain_tests_build)

    # Locks down the phased recording-run start API (prepare / supervisor
    # start / complete / abort) used by the GUI async start path plus the
    # synchronous begin_recording_run wrapper; reuses the closed source set
    # already proven to link for the recording session manifest tests.
    add_executable(recording_session_phased_start_tests EXCLUDE_FROM_ALL
        "tools/recording_session_phased_start_tests.cpp"
        ${RECORDING_SESSION_MANIFEST_TEST_SOURCES}
    )
    target_include_directories(recording_session_phased_start_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_session_phased_start_tests PRIVATE cxx_std_17)
    add_test(
        NAME recording_session_phased_start_tests_build
        COMMAND ${CMAKE_COMMAND}
                --build "${CMAKE_BINARY_DIR}"
                --target recording_session_phased_start_tests)
    add_test(NAME recording_session_phased_start_tests COMMAND recording_session_phased_start_tests)
    set_tests_properties(recording_session_phased_start_tests
        PROPERTIES DEPENDS recording_session_phased_start_tests_build)

    add_executable(recording_folder_reuse_regression_tests EXCLUDE_FROM_ALL
        "tools/recording_folder_reuse_regression_tests.cpp"
        ${RECORDING_SESSION_MANIFEST_TEST_SOURCES}
    )
    target_include_directories(recording_folder_reuse_regression_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_folder_reuse_regression_tests PRIVATE cxx_std_17)
    add_test(
        NAME recording_folder_reuse_regression_tests_build
        COMMAND ${CMAKE_COMMAND}
                --build "${CMAKE_BINARY_DIR}"
                --target recording_folder_reuse_regression_tests)
    add_test(NAME recording_folder_reuse_regression_tests COMMAND recording_folder_reuse_regression_tests)
    set_tests_properties(recording_folder_reuse_regression_tests
        PROPERTIES DEPENDS recording_folder_reuse_regression_tests_build)

    # gui/recording_finalizer.cpp calls into the recording session, external
    # recorder, ingress, and crop encoder stacks, so reuse the closed source
    # set already proven to link for the recording session manifest tests.
    add_executable(recording_finalizer_tests EXCLUDE_FROM_ALL
        "tools/recording_finalizer_tests.cpp"
        "${SRC_DIR}/gui/recording_finalizer.cpp"
        "${SRC_DIR}/gui/incremental_clip_shadow.cpp"
        "${SRC_DIR}/gui/env_util.cpp"
        ${RECORDING_SESSION_MANIFEST_TEST_SOURCES}
    )
    target_include_directories(recording_finalizer_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_finalizer_tests PRIVATE cxx_std_17)
    target_compile_definitions(recording_finalizer_tests PRIVATE
        ORANGE_CROP_MEDIA_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tools/fixtures/crop_black_five_256_hevc.mp4.b64")
    add_test(
        NAME recording_finalizer_tests_build
        COMMAND ${CMAKE_COMMAND}
                --build "${CMAKE_BINARY_DIR}"
                --target recording_finalizer_tests)
    add_test(NAME recording_finalizer_tests COMMAND recording_finalizer_tests)
    set_tests_properties(recording_finalizer_tests
        PROPERTIES DEPENDS recording_finalizer_tests_build)

    # gui/session_status.cpp needs has_gui_timepoint (gui/recording_finalizer.cpp),
    # the recording session drain path, and the external recorder lifecycle
    # stack, so reuse the closed source set already proven to link for the
    # recording session manifest tests. The ImGui renderers live in
    # gui/session_status_render.cpp (orange target only) so this test links
    # the pure builders without ImGui or display/worker objects.
    add_executable(session_status_tests EXCLUDE_FROM_ALL
        "tools/session_status_tests.cpp"
        "${SRC_DIR}/gui/session_status.cpp"
        "${SRC_DIR}/gui/recording_finalizer.cpp"
        "${SRC_DIR}/gui/incremental_clip_shadow.cpp"
        "${SRC_DIR}/gui/env_util.cpp"
        ${RECORDING_SESSION_MANIFEST_TEST_SOURCES}
    )
    target_include_directories(session_status_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(session_status_tests PRIVATE cxx_std_17)
    add_test(
        NAME session_status_tests_build
        COMMAND ${CMAKE_COMMAND}
                --build "${CMAKE_BINARY_DIR}"
                --target session_status_tests)
    add_test(NAME session_status_tests COMMAND session_status_tests)
    set_tests_properties(session_status_tests
        PROPERTIES DEPENDS session_status_tests_build)

    add_executable(video_encode_profile_tests
        "tools/video_encode_profile_tests.cpp"
        "${SRC_DIR}/video_encode_profile.cpp"
    )
    target_include_directories(video_encode_profile_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(video_encode_profile_tests PRIVATE cxx_std_17)
    add_test(NAME video_encode_profile_tests COMMAND video_encode_profile_tests)

    add_executable(post_finalize_validation_tests
        "tools/post_finalize_validation_tests.cpp"
        "${SRC_DIR}/gui/post_finalize_validation.cpp"
    )
    target_include_directories(post_finalize_validation_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(post_finalize_validation_tests PRIVATE cxx_std_17)
    add_test(NAME post_finalize_validation_tests COMMAND post_finalize_validation_tests)

    add_executable(crop_preview_cadence_tests
        "tools/crop_preview_cadence_tests.cpp"
    )
    target_include_directories(crop_preview_cadence_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(crop_preview_cadence_tests PRIVATE cxx_std_17)
    add_test(NAME crop_preview_cadence_tests COMMAND crop_preview_cadence_tests)

    add_executable(gui_display_frame_rate_tests
        "tools/gui_display_frame_rate_tests.cpp"
    )
    target_include_directories(gui_display_frame_rate_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(gui_display_frame_rate_tests PRIVATE cxx_std_17)
    add_test(NAME gui_display_frame_rate_tests COMMAND gui_display_frame_rate_tests)

    # Pose keypoint overlay (pure geometry + mailbox); not yet wired into the
    # orange target, so this test is its only consumer for now.
    add_executable(pose_skeleton_sidecar_tests
        "tools/pose_skeleton_sidecar_tests.cpp"
        "${SRC_DIR}/pose_skeleton_sidecar.cpp"
    )
    target_include_directories(pose_skeleton_sidecar_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(pose_skeleton_sidecar_tests PRIVATE cxx_std_17)
    add_test(NAME pose_skeleton_sidecar_tests COMMAND pose_skeleton_sidecar_tests)

    add_executable(intensity_histogram_stats_tests
        "tools/intensity_histogram_stats_tests.cpp"
    )
    target_include_directories(intensity_histogram_stats_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(intensity_histogram_stats_tests PRIVATE cxx_std_17)
    add_test(NAME intensity_histogram_stats_tests COMMAND intensity_histogram_stats_tests)

    add_executable(recording_context_tests
        "tools/recording_context_tests.cpp"
        "${SRC_DIR}/recording_context.cpp"
    "${SRC_DIR}/recording_subject_reference.cpp"
    "${SRC_DIR}/effective_configuration.cpp"
    "${SRC_DIR}/launch_configuration.cpp"
    )
    target_include_directories(recording_context_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_context_tests PRIVATE cxx_std_17)
    add_test(NAME recording_context_tests COMMAND recording_context_tests)

    add_executable(realtime_products_tests
        "tools/realtime_products_tests.cpp"
        "${SRC_DIR}/session/realtime_products.cpp"
    "${SRC_DIR}/session/model_artifacts.cpp"
        "${SRC_DIR}/yolo_event_log.cpp"
        "${SRC_DIR}/pose_event_log.cpp"
        "${SRC_DIR}/model_identity.cpp"
        "${SRC_DIR}/pose_skeleton_sidecar.cpp"
    )
    target_include_directories(realtime_products_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(realtime_products_tests PRIVATE cxx_std_17)
    target_link_libraries(realtime_products_tests PRIVATE Threads::Threads)
    add_test(NAME realtime_products_tests COMMAND realtime_products_tests
        "${CMAKE_SOURCE_DIR}/tools/fixtures/generated_outputs/recording_snapshot_models_excerpt.json"
        "${CMAKE_SOURCE_DIR}/tools/fixtures/generated_outputs/golden")

    add_executable(media_content_digest_tests
        "tools/media_content_digest_tests.cpp"
        "${SRC_DIR}/media_content_digest.cpp"
    )
    target_include_directories(media_content_digest_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(media_content_digest_tests PRIVATE cxx_std_17)
    target_link_libraries(media_content_digest_tests PRIVATE Threads::Threads)
    add_test(NAME media_content_digest_tests COMMAND media_content_digest_tests)

    add_executable(model_artifacts_tests
        "tools/model_artifacts_tests.cpp"
        "${SRC_DIR}/session/model_artifacts.cpp"
    )
    target_include_directories(model_artifacts_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(model_artifacts_tests PRIVATE cxx_std_17)
    add_test(NAME model_artifacts_tests COMMAND model_artifacts_tests
        "${CMAKE_SOURCE_DIR}/tools/fixtures/generated_outputs/recording_snapshot_models_excerpt.json"
        "${CMAKE_SOURCE_DIR}/tools/fixtures/generated_outputs/engine_manifests/detect_all_available_detect_training_v004_yolo11n_trt_20260520_a16_gpu5_trt100_int8mm_bo5_avg32.manifest.json"
        "${CMAKE_SOURCE_DIR}/tools/fixtures/generated_outputs/engine_manifests/pose_head_192_recovered_reviewed_v001_yolo11n_100e_20260915_a16_gpu5_trt100_fp16_bo5_avg32.manifest.json")

    add_executable(model_identity_tests
        "tools/model_identity_tests.cpp"
        "${SRC_DIR}/model_identity.cpp"
        "${SRC_DIR}/pose_skeleton_sidecar.cpp"
    )
    target_include_directories(model_identity_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(model_identity_tests PRIVATE cxx_std_17)
    add_test(NAME model_identity_tests COMMAND model_identity_tests
        "${CMAKE_SOURCE_DIR}/tools/fixtures/generated_outputs/engine_manifests/pose_head_192_recovered_reviewed_v001_yolo11n_100e_20260915_a16_gpu5_trt100_fp16_bo5_avg32.manifest.json"
        "${CMAKE_SOURCE_DIR}/tools/fixtures/palette/pose_head_192_recovered_reviewed_v001_yolo11n_100e_20260915.canonical.v2.manifest.json")

    add_executable(recording_subject_reference_tests
        "tools/recording_subject_reference_tests.cpp"
        "${SRC_DIR}/recording_subject_reference.cpp"
    "${SRC_DIR}/effective_configuration.cpp"
    "${SRC_DIR}/launch_configuration.cpp"
    )
    target_include_directories(recording_subject_reference_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_subject_reference_tests PRIVATE cxx_std_17)
    add_test(
        NAME recording_subject_reference_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/recording_subject_reference_tests.py"
                "${CMAKE_BINARY_DIR}/recording_subject_reference_tests")

    # Empty-dish background core (docs/empty_background_capture_design.md): median, levels, PNG,
    # capture writer, record-start binding; the samples it writes are validated in jsonschema.
    # Rounded output numbers as their shortest decimal text. Built with the host fast-math
    # flags on purpose (orange and orange_client use them; see src/outputs/common/decimal_round.h):
    # without them the defect it guards against does not appear.
    add_executable(decimal_rounding_tests "tools/decimal_rounding_tests.cpp" "${SRC_DIR}/image_levels.cpp")
    target_include_directories(decimal_rounding_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(decimal_rounding_tests PRIVATE cxx_std_17)
    target_compile_options(decimal_rounding_tests PRIVATE -Ofast -ffast-math)
    add_test(NAME decimal_rounding_tests COMMAND decimal_rounding_tests)

    add_executable(empty_background_tests "tools/empty_background_tests.cpp"
                   "${SRC_DIR}/empty_background.cpp" "${SRC_DIR}/image_levels.cpp")
    target_include_directories(empty_background_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(empty_background_tests PRIVATE cxx_std_17)
    target_link_libraries(empty_background_tests PRIVATE ZLIB::ZLIB)
    add_test(NAME empty_background_tests COMMAND empty_background_tests)
    add_executable(daily_rim_fit_tests "tools/daily_rim_fit_tests.cpp" "${SRC_DIR}/daily_rim_fit.cpp")
    target_include_directories(daily_rim_fit_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(daily_rim_fit_tests PRIVATE cxx_std_17)
    add_test(NAME daily_rim_fit_tests COMMAND daily_rim_fit_tests)
    add_executable(daily_rim_fit_images_tests "tools/daily_rim_fit_images_tests.cpp" "${SRC_DIR}/daily_rim_fit.cpp"
        "${SRC_DIR}/daily_rim_fit_images.cpp")
    target_include_directories(daily_rim_fit_images_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS} ${OpenCV_INCLUDE_DIRS})
    target_link_libraries(daily_rim_fit_images_tests PRIVATE ${OpenCV_LIBS})
    target_compile_features(daily_rim_fit_images_tests PRIVATE cxx_std_17)
    add_test(NAME daily_rim_fit_images_tests COMMAND daily_rim_fit_images_tests)
    add_test(NAME citrus_rig_claim_ready_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/citrus_rig_claim_ready_tests.py")
    add_test(NAME citrus_canvas_ready_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/citrus_canvas_ready_tests.py")
    add_test(NAME gui_launcher_env_forward_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/gui_launcher_env_forward_tests.py")
    add_test(NAME fish_plane_scale_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/fish_plane_scale_tests.py")
    add_test(NAME bound_runner_canvas_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/bound_runner_canvas_tests.py")
    # The burst on a GPU (device 0 only; skipped without one): GPU median == CPU median,
    # burst worker leases, refusals, WriteCapture with the GPU median.
    add_executable(empty_background_burst_tests "tools/empty_background_burst_tests.cpp"
                   "${SRC_DIR}/empty_background_burst_worker.cpp" "${SRC_DIR}/empty_background_median.cu"
                   "${SRC_DIR}/empty_background.cpp" "${SRC_DIR}/image_levels.cpp" "${SRC_DIR}/offthreadmachine.cpp")
    target_include_directories(empty_background_burst_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS}
                               "${ORANGE_CUDA_ROOT}/include")
    target_compile_features(empty_background_burst_tests PRIVATE cxx_std_17)
    target_link_libraries(empty_background_burst_tests PRIVATE Threads::Threads ZLIB::ZLIB ${CUDA_CUDART_LIBRARY}
        ${EVT_CAMERA_LIBRARY} ${EVT_GENICAM_LIBRARY} ${EVT_GIGE_LIBRARY})
    add_test(NAME empty_background_burst_tests COMMAND empty_background_burst_tests)
    set_tests_properties(empty_background_burst_tests PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77 LABELS "gpu")
    add_test(NAME empty_background_schema_tests
             COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/empty_background_schema_tests.py"
                     "${CMAKE_BINARY_DIR}/empty_background_tests")
    add_executable(image_levels_tests "tools/image_levels_tests.cpp" "${SRC_DIR}/image_levels.cpp")
    target_include_directories(image_levels_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(image_levels_tests PRIVATE cxx_std_17)
    add_test(NAME image_levels_tests COMMAND image_levels_tests)
    add_test(
        NAME image_levels_schema_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/image_levels_schema_tests.py"
                "${CMAKE_BINARY_DIR}/image_levels_tests")

    add_executable(rig_config_pin_tests "tools/rig_config_pin_tests.cpp")
    target_link_libraries(rig_config_pin_tests PRIVATE orange_rig_config_pin)
    add_test(NAME rig_config_pin_tests COMMAND rig_config_pin_tests "${CMAKE_SOURCE_DIR}/tools/fixtures/rig_config")
    add_test(
        NAME rig_config_pin_schema_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/writer_samples_schema_tests.py"
                --expect "orange.recording.rig_config v3" --
                $<TARGET_FILE:rig_config_pin_tests> "${CMAKE_SOURCE_DIR}/tools/fixtures/rig_config" --samples)

    add_executable(effective_configuration_tests
        "tools/effective_configuration_tests.cpp"
        "${SRC_DIR}/effective_configuration.cpp"
    )
    target_include_directories(effective_configuration_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(effective_configuration_tests PRIVATE cxx_std_17)
    add_test(NAME effective_configuration_tests COMMAND effective_configuration_tests)
    add_test(
        NAME effective_configuration_schema_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/writer_samples_schema_tests.py"
                --expect "orange.effective_configuration v2" --
                $<TARGET_FILE:effective_configuration_tests>)

    add_executable(launch_configuration_tests
        "tools/launch_configuration_tests.cpp"
        "${SRC_DIR}/launch_configuration.cpp"
    )
    target_include_directories(launch_configuration_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(launch_configuration_tests PRIVATE cxx_std_17)
    add_test(NAME launch_configuration_tests COMMAND launch_configuration_tests)
    add_test(
        NAME launch_configuration_schema_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/writer_samples_schema_tests.py"
                --expect "orange.recording.launch_configuration v1" --
                $<TARGET_FILE:launch_configuration_tests>)
    add_test(
        NAME launch_configuration_digest_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/launch_configuration_digest_tests.py"
                $<TARGET_FILE:launch_configuration_tests>)

    add_executable(lens_write_verify_tests
        "tools/lens_write_verify_tests.cpp"
    )
    target_include_directories(lens_write_verify_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(lens_write_verify_tests PRIVATE cxx_std_17)
    add_test(NAME lens_write_verify_tests COMMAND lens_write_verify_tests)

    add_executable(gui_pose_overlay_tests
        "tools/gui_pose_overlay_tests.cpp"
        "${SRC_DIR}/gui/pose_overlay.cpp"
    )
    target_include_directories(gui_pose_overlay_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(gui_pose_overlay_tests PRIVATE cxx_std_17)
    target_link_libraries(gui_pose_overlay_tests PRIVATE Threads::Threads)
    add_test(NAME gui_pose_overlay_tests COMMAND gui_pose_overlay_tests)

    add_executable(gui_timing_sidecar_writer_tests
        "tools/gui_timing_sidecar_writer_tests.cpp"
        "${SRC_DIR}/gui/gui_timing_sidecar_writer.cpp"
    )
    target_include_directories(gui_timing_sidecar_writer_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(gui_timing_sidecar_writer_tests PRIVATE cxx_std_17)
    target_link_libraries(gui_timing_sidecar_writer_tests PRIVATE Threads::Threads)
    add_test(NAME gui_timing_sidecar_writer_tests COMMAND gui_timing_sidecar_writer_tests)

    add_executable(threadworker_tests
        "tools/threadworker_tests.cpp"
        "${SRC_DIR}/offthreadmachine.cpp"
    )
    target_include_directories(threadworker_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(threadworker_tests PRIVATE cxx_std_17)
    target_link_libraries(threadworker_tests PRIVATE Threads::Threads)
    add_test(NAME threadworker_tests
        COMMAND ${ORANGE_TSAN_TEST_LAUNCHER} $<TARGET_FILE:threadworker_tests>)

    add_executable(threadworker_tsan_stress
        "tools/threadworker_tsan_stress.cpp"
        "${SRC_DIR}/offthreadmachine.cpp"
    )
    target_include_directories(threadworker_tsan_stress PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(threadworker_tsan_stress PRIVATE cxx_std_17)
    target_link_libraries(threadworker_tsan_stress PRIVATE Threads::Threads)
    add_test(NAME threadworker_tsan_stress
        COMMAND ${ORANGE_TSAN_TEST_LAUNCHER} $<TARGET_FILE:threadworker_tsan_stress>)

    add_executable(synthetic_pipeline_tests
        "tools/synthetic_pipeline_tests.cpp"
        "${SRC_DIR}/offthreadmachine.cpp"
    )
    target_include_directories(synthetic_pipeline_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(synthetic_pipeline_tests PRIVATE cxx_std_17)
    target_link_libraries(synthetic_pipeline_tests PRIVATE Threads::Threads)
    add_test(NAME synthetic_pipeline_tests
        COMMAND ${ORANGE_TSAN_TEST_LAUNCHER} $<TARGET_FILE:synthetic_pipeline_tests>)

    add_executable(worker_entry_ownership_core_host_tests
        "tools/worker_entry_ownership_core_host_tests.cpp"
    )
    target_include_directories(worker_entry_ownership_core_host_tests PRIVATE "${SRC_DIR}")
    target_compile_features(worker_entry_ownership_core_host_tests PRIVATE cxx_std_17)
    add_test(NAME worker_entry_ownership_core_host_tests
        COMMAND ${ORANGE_TSAN_TEST_LAUNCHER} $<TARGET_FILE:worker_entry_ownership_core_host_tests>)

    add_executable(worker_entry_ownership_tsan_hammer
        "tools/worker_entry_ownership_tsan_hammer.cpp"
    )
    target_include_directories(worker_entry_ownership_tsan_hammer PRIVATE "${SRC_DIR}")
    target_compile_features(worker_entry_ownership_tsan_hammer PRIVATE cxx_std_17)
    target_link_libraries(worker_entry_ownership_tsan_hammer PRIVATE Threads::Threads)
    add_test(NAME worker_entry_ownership_tsan_hammer
        COMMAND ${ORANGE_TSAN_TEST_LAUNCHER} $<TARGET_FILE:worker_entry_ownership_tsan_hammer>)

    add_executable(worker_entry_handoff_tsan_hammer
        "tools/worker_entry_handoff_tsan_hammer.cpp"
        "${SRC_DIR}/offthreadmachine.cpp"
    )
    target_include_directories(worker_entry_handoff_tsan_hammer PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(worker_entry_handoff_tsan_hammer PRIVATE cxx_std_17)
    target_link_libraries(worker_entry_handoff_tsan_hammer PRIVATE Threads::Threads)
    add_test(NAME worker_entry_handoff_tsan_hammer
        COMMAND ${ORANGE_TSAN_TEST_LAUNCHER} $<TARGET_FILE:worker_entry_handoff_tsan_hammer>)

    # The real recording_ingress.cpp; the test defines the CUDA/SDK/encoder
    # symbols it needs, so no GPU or camera library is linked.
    add_executable(recording_ingress_drain_tests
        "tools/recording_ingress_drain_tests.cpp"
        "${SRC_DIR}/recording_ingress.cpp"
        "${SRC_DIR}/offthreadmachine.cpp"
    )
    target_include_directories(recording_ingress_drain_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_ingress_drain_tests PRIVATE cxx_std_17)
    target_link_libraries(recording_ingress_drain_tests PRIVATE Threads::Threads)
    add_test(NAME recording_ingress_drain_tests
        COMMAND ${ORANGE_TSAN_TEST_LAUNCHER} $<TARGET_FILE:recording_ingress_drain_tests>)

    add_executable(ptp_start_barrier_tests
        "tools/ptp_start_barrier_tests.cpp"
    )
    target_include_directories(ptp_start_barrier_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(ptp_start_barrier_tests PRIVATE cxx_std_17)
    target_link_libraries(ptp_start_barrier_tests PRIVATE Threads::Threads)
    add_test(NAME ptp_start_barrier_tests
        COMMAND ${ORANGE_TSAN_TEST_LAUNCHER} $<TARGET_FILE:ptp_start_barrier_tests>)

    if(ORANGE_ENABLE_TSAN)
        # Host-only targets that exercise cross-thread code paths. CUDA and
        # SDK-linked targets are deliberately excluded: TSan cannot instrument
        # device code and uninstrumented libraries produce noise.
        foreach(_tsan_target
                threadworker_tests
                threadworker_tsan_stress
                synthetic_pipeline_tests
                worker_entry_ownership_core_host_tests
                worker_entry_ownership_tsan_hammer
                worker_entry_handoff_tsan_hammer
                recording_ingress_drain_tests
                ptp_start_barrier_tests)
            target_compile_options(${_tsan_target} PRIVATE -fsanitize=thread -g -O1)
            target_link_options(${_tsan_target} PRIVATE -fsanitize=thread)
        endforeach()
    endif()

    add_executable(worker_entry_release_tests
        "tools/worker_entry_release_tests.cpp"
    )
    target_include_directories(worker_entry_release_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(worker_entry_release_tests PRIVATE cxx_std_17)
    target_link_libraries(worker_entry_release_tests PRIVATE
        ${EVT_CAMERA_LIBRARY}
        ${EVT_GENICAM_LIBRARY}
        ${EVT_GIGE_LIBRARY})
    add_test(NAME worker_entry_release_tests COMMAND worker_entry_release_tests)

    add_executable(external_crop_recorder_config_tests
        "tools/external_crop_recorder_config_tests.cpp"
        "${SRC_DIR}/session/external_crop_recorder_config.cpp"
    )
    target_include_directories(external_crop_recorder_config_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(external_crop_recorder_config_tests PRIVATE cxx_std_17)
    add_test(NAME external_crop_recorder_config_tests COMMAND external_crop_recorder_config_tests)

    add_executable(ffmpeg_writer_failure_tests
        "tools/ffmpeg_writer_failure_tests.cpp"
        "${SRC_DIR}/video_container_finalization.cpp"
        "${SRC_DIR}/FFmpegWriter.cpp"
    )
    target_include_directories(ffmpeg_writer_failure_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(ffmpeg_writer_failure_tests PRIVATE cxx_std_17)
    target_link_libraries(ffmpeg_writer_failure_tests PRIVATE
        ${AVFORMAT_LIBRARY}
        ${SWRESAMPLE_LIBRARY}
        ${AVUTIL_LIBRARY}
        ${AVCODEC_LIBRARY}
        pthread
    )
    set_target_properties(ffmpeg_writer_failure_tests PROPERTIES
        BUILD_RPATH "${FFMPEG_LIBRARY_DIR}")
    add_test(NAME ffmpeg_writer_failure_tests COMMAND ffmpeg_writer_failure_tests)

    add_test(
        NAME validate_gui_crop_preview_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/validate_gui_crop_preview_tests.py")

    add_test(
        NAME imgui_glfw_size_cache_wiring_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/imgui_glfw_size_cache_wiring_tests.py")

    add_test(
        NAME orange_gui_local_control_wiring_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/orange_gui_local_control_wiring_tests.py")

    add_test(
        NAME compare_gui_crop_preview_validation_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/compare_gui_crop_preview_validation_tests.py")

    add_test(
        NAME summarize_gui_validation_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/summarize_gui_validation_tests.py")

    add_test(
        NAME run_gui_aq_off_validation_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/run_gui_aq_off_validation_tests.py")

    add_test(
        NAME run_gui_fourcam_external_ipc_validation_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/run_gui_fourcam_external_ipc_validation_tests.py")

    add_test(
        NAME validate_gui_citrus_completion_recording_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/validate_gui_citrus_completion_recording_tests.py")

    add_test(
        NAME check_gui_citrus_completion_ready_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/check_gui_citrus_completion_ready_tests.py")

    add_test(
        NAME orange_citrus_orchestrator_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/orange_citrus_orchestrator_tests.py")

    add_test(
        NAME orange_citrus_fourcam_orchestrator_profile_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/orange_citrus_fourcam_orchestrator_profile_tests.py")

    add_test(
        NAME validate_recording_observation_bindings_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/validate_recording_observation_bindings_tests.py")

    add_test(
        NAME update_app_config_display_profile_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/update_app_config_display_profile_tests.py")

    add_test(
        NAME verify_external_recorder_session_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/verify_external_recorder_session_tests.py")

    add_test(
        NAME external_recorder_smoke_runner_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/external_recorder_smoke_runner_tests.py")

    add_test(
        NAME analyze_yolo_latency_phases_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/analyze_yolo_latency_phases_tests.py")

    add_test(
        NAME evt_stream_smoke_wrapper_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/evt_stream_smoke_wrapper_tests.py")

    add_test(
        NAME host_monitor_window_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/host_monitor_window_tests.py")

    add_executable(yolo_event_log_validation_tests
        "tools/yolo_event_log_validation_tests.cpp"
        "${SRC_DIR}/yolo_event_log_validation.cpp"
    )
    target_include_directories(yolo_event_log_validation_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(yolo_event_log_validation_tests PRIVATE cxx_std_17)
    add_test(NAME yolo_event_log_validation_tests COMMAND yolo_event_log_validation_tests)

    add_executable(yolo_event_log_drain_tests
        "tools/yolo_event_log_drain_tests.cpp" "${SRC_DIR}/yolo_event_log.cpp"
        "${SRC_DIR}/model_identity.cpp" "${SRC_DIR}/pose_skeleton_sidecar.cpp")
    target_include_directories(yolo_event_log_drain_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(yolo_event_log_drain_tests PRIVATE cxx_std_17)
    target_link_libraries(yolo_event_log_drain_tests PRIVATE Threads::Threads)
    add_test(NAME yolo_event_log_drain_tests COMMAND yolo_event_log_drain_tests)

    add_executable(yolo_event_log_v5_tests
        "tools/yolo_event_log_v5_tests.cpp" "${SRC_DIR}/yolo_event_log.cpp" "${SRC_DIR}/yolo_event_log_validation.cpp"
        "${SRC_DIR}/model_identity.cpp" "${SRC_DIR}/pose_skeleton_sidecar.cpp")
    target_include_directories(yolo_event_log_v5_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(yolo_event_log_v5_tests PRIVATE cxx_std_17)
    target_link_libraries(yolo_event_log_v5_tests PRIVATE Threads::Threads)
    target_compile_definitions(yolo_event_log_v5_tests PRIVATE
        ORANGE_SPATIAL_MASK_V3_CONTRACT="${CMAKE_SOURCE_DIR}/tools/fixtures/spatial_mask_v3_contract/recording_geometry_contract_cameras_20261201.json")
    add_test(NAME yolo_event_log_v5_tests COMMAND yolo_event_log_v5_tests)

    add_executable(yolo_frame_failure_tests
        "tools/yolo_frame_failure_tests.cpp" "${SRC_DIR}/offthreadmachine.cpp"
        "${SRC_DIR}/yolo_event_log.cpp" "${SRC_DIR}/yolo_event_log_validation.cpp"
        "${SRC_DIR}/model_identity.cpp" "${SRC_DIR}/pose_skeleton_sidecar.cpp")
    target_include_directories(yolo_frame_failure_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(yolo_frame_failure_tests PRIVATE cxx_std_17)
    target_link_libraries(yolo_frame_failure_tests PRIVATE Threads::Threads)
    add_test(NAME yolo_frame_failure_tests COMMAND yolo_frame_failure_tests)

    add_executable(headless_worker_failures_tests
        "tools/headless_worker_failures_tests.cpp" "${SRC_DIR}/offthreadmachine.cpp")
    target_include_directories(headless_worker_failures_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(headless_worker_failures_tests PRIVATE cxx_std_17)
    target_link_libraries(headless_worker_failures_tests PRIVATE Threads::Threads)
    add_test(NAME headless_worker_failures_tests COMMAND headless_worker_failures_tests)

    # The real pose worker and crop producer over a fake CUDA runtime and a
    # fake TensorRT (tools/fake_pose_gpu.h): neither library is linked.
    add_executable(pose_worker_latch_tests
        "tools/pose_worker_latch_tests.cpp" "${SRC_DIR}/pose_worker.cpp"
        "${SRC_DIR}/crop_producer.cpp" "${SRC_DIR}/crop_producer_worker.cpp"
        "${SRC_DIR}/offthreadmachine.cpp" "${SRC_DIR}/pose_event_log.cpp"
        "${SRC_DIR}/gui/pose_overlay.cpp"
        "${SRC_DIR}/model_identity.cpp" "${SRC_DIR}/pose_skeleton_sidecar.cpp")
    target_include_directories(pose_worker_latch_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(pose_worker_latch_tests PRIVATE cxx_std_17)
    target_link_libraries(pose_worker_latch_tests PRIVATE Threads::Threads)
    add_test(NAME pose_worker_latch_tests COMMAND pose_worker_latch_tests)

    add_executable(yolo_event_log_golden_tests
        "tools/yolo_event_log_golden_tests.cpp" "${SRC_DIR}/yolo_event_log.cpp"
        "${SRC_DIR}/model_identity.cpp" "${SRC_DIR}/pose_skeleton_sidecar.cpp")
    target_include_directories(yolo_event_log_golden_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(yolo_event_log_golden_tests PRIVATE cxx_std_17)
    target_link_libraries(yolo_event_log_golden_tests PRIVATE Threads::Threads)
    add_test(NAME yolo_event_log_golden_tests COMMAND yolo_event_log_golden_tests
        "${CMAKE_SOURCE_DIR}/tools/fixtures/generated_outputs/golden/Cam2010093_yolo_events.jsonl")

    add_executable(target_filter_tests "tools/target_filter_tests.cpp")
    target_include_directories(target_filter_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(target_filter_tests PRIVATE cxx_std_17)
    add_test(NAME target_filter_tests COMMAND target_filter_tests
        "${CMAKE_SOURCE_DIR}/tools/fixtures/target_filter")

    add_executable(yolo_spatial_mask_tests
        "tools/yolo_spatial_mask_tests.cpp"
    )
    target_include_directories(yolo_spatial_mask_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(yolo_spatial_mask_tests PRIVATE cxx_std_17)
    add_test(NAME yolo_spatial_mask_tests COMMAND yolo_spatial_mask_tests
        "${CMAKE_SOURCE_DIR}/tools/fixtures/generated_outputs")
    add_executable(spatial_mask_policy_golden_tests "tools/spatial_mask_policy_golden_tests.cpp")
    target_include_directories(spatial_mask_policy_golden_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(spatial_mask_policy_golden_tests PRIVATE cxx_std_17)
    add_test(NAME spatial_mask_policy_golden_tests COMMAND spatial_mask_policy_golden_tests
        "${CMAKE_SOURCE_DIR}/tools/fixtures/generated_outputs/golden/spatial_mask_policies.tsv")

    add_executable(calibration_transaction_tests
        "tools/calibration_transaction_tests.cpp"
        "${SRC_DIR}/calibration_transaction.cpp"
        "${SRC_DIR}/gui/spatial_layout/calibration_transaction_bridge.cpp"
    )
    target_include_directories(calibration_transaction_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(calibration_transaction_tests PRIVATE cxx_std_17)
    add_test(NAME calibration_transaction_tests COMMAND calibration_transaction_tests)

    add_executable(camera_config_validation_tests
        "tools/camera_config_validation_tests.cpp"
    )
    target_include_directories(camera_config_validation_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(camera_config_validation_tests PRIVATE cxx_std_17)
    add_test(NAME camera_config_validation_tests COMMAND camera_config_validation_tests)

    add_executable(camera_sensor_pipeline_state_tests
        "tools/camera_sensor_pipeline_state_tests.cpp"
        "${SRC_DIR}/camera_sensor_pipeline_state.cpp"
    )
    target_include_directories(camera_sensor_pipeline_state_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(camera_sensor_pipeline_state_tests PRIVATE cxx_std_17)
    target_link_libraries(camera_sensor_pipeline_state_tests PRIVATE
        ${EVT_CAMERA_LIBRARY}
        ${EVT_GENICAM_LIBRARY}
        ${EVT_GIGE_LIBRARY}
    )
    add_test(NAME camera_sensor_pipeline_state_tests COMMAND camera_sensor_pipeline_state_tests)

    add_test(
        NAME sensor_baseline_characterization_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/sensor_baseline_characterization_tests.py")

    add_test(
        NAME make_guided_calibration_timing_config_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/make_guided_calibration_timing_config_tests.py")

    add_executable(app_storage_config_tests
        "tools/app_storage_config_tests.cpp"
        "${SRC_DIR}/project.cpp"
        "${SRC_DIR}/image_levels.cpp"
        "${SRC_DIR}/camera.cpp"
        "${SRC_DIR}/camera_sensor_pipeline_state.cpp"
        "${SRC_DIR}/spatial_calibration_snapshot.cpp"
        "${SRC_DIR}/spatial_layout_schema.cpp"
    )
    target_include_directories(app_storage_config_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(app_storage_config_tests PRIVATE cxx_std_17)
    target_link_libraries(app_storage_config_tests PRIVATE
        ${ENET_LIBRARY}
        ${EVT_CAMERA_LIBRARY}
        ${EVT_GENICAM_LIBRARY}
        ${EVT_GIGE_LIBRARY}
        ${CUDA_CUDART_LIBRARY}
        ${CUDA_DRIVER_LIBRARY}
    )
    add_test(NAME app_storage_config_tests COMMAND app_storage_config_tests)

    add_executable(recording_snapshots_tests
        "tools/recording_snapshots_tests.cpp"
        "${SRC_DIR}/pose_skeleton_sidecar.cpp"
        "${SRC_DIR}/model_identity.cpp"
        "${SRC_DIR}/citrus_recording_geometry.cpp"
        "${SRC_DIR}/recording_physical_registration.cpp"
        "${SRC_DIR}/gui/spatial_layout/physical_registration_selection.cpp"
        "${SRC_DIR}/gui/recording_snapshots.cpp"
        "${SRC_DIR}/gui/spatial_layout/commissioning_finalize_request.cpp"
        "${SRC_DIR}/gui/spatial_layout/projection_snapshot_client.cpp"
        "${SRC_DIR}/project.cpp"
        "${SRC_DIR}/image_levels.cpp"
        "${SRC_DIR}/camera.cpp"
        "${SRC_DIR}/camera_sensor_pipeline_state.cpp"
        "${SRC_DIR}/spatial_calibration_snapshot.cpp"
        "${SRC_DIR}/spatial_layout_schema.cpp"
    )
    target_include_directories(recording_snapshots_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_snapshots_tests PRIVATE cxx_std_17)
    target_link_libraries(recording_snapshots_tests PRIVATE
        ${ENET_LIBRARY}
        ${EVT_CAMERA_LIBRARY}
        ${EVT_GENICAM_LIBRARY}
        ${EVT_GIGE_LIBRARY}
        ${CUDA_CUDART_LIBRARY}
        ${CUDA_DRIVER_LIBRARY}
    )
    add_test(NAME recording_snapshots_tests COMMAND recording_snapshots_tests)

    add_test(
        NAME validate_recording_geometry_assets_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/validate_recording_geometry_assets_tests.py")

    add_test(
        NAME vbr_cq_quality_matrix_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/vbr_cq_quality_matrix_tests.py")

    add_test(
        NAME encoding_master_recording_profile_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/encoding_master_recording_profile_tests.py")

    add_test(
        NAME calibration_package_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/calibration_package_tests.py")

    add_test(
        NAME release_install_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/release_install_tests.py")
    # The installer refuses while any orange / orange_client / recorder
    # process runs, and other tests start orange_client
    # (--validate-experiment-spec) in parallel: run this one alone
    # (2026-11-18: release .5's ctest saw headless_run_stamp_tests' client).
    set_tests_properties(release_install_tests PROPERTIES RUN_SERIAL TRUE)

    add_executable(camera_frame_id_tests
        "tools/camera_frame_id_tests.cpp"
    )
    target_include_directories(camera_frame_id_tests PRIVATE "${SRC_DIR}")
    target_compile_features(camera_frame_id_tests PRIVATE cxx_std_17)
    add_test(NAME camera_frame_id_tests COMMAND camera_frame_id_tests)

    add_executable(canvas_projection_geometry_identity_tests
        "tools/canvas_projection_geometry_identity_tests.cpp"
    )
    target_include_directories(canvas_projection_geometry_identity_tests PRIVATE
        ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(canvas_projection_geometry_identity_tests PRIVATE cxx_std_17)
    add_test(
        NAME canvas_projection_geometry_identity_tests
        COMMAND canvas_projection_geometry_identity_tests)

    add_executable(citrus_recording_geometry_tests
        "tools/citrus_recording_geometry_tests.cpp"
        "${SRC_DIR}/citrus_recording_geometry.cpp"
    )
    target_include_directories(citrus_recording_geometry_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(citrus_recording_geometry_tests PRIVATE cxx_std_17)
    add_test(NAME citrus_recording_geometry_tests COMMAND citrus_recording_geometry_tests)

    add_executable(gui_autorun_tests
        "tools/gui_autorun_tests.cpp"
        "${SRC_DIR}/gui/autorun.cpp"
        "${SRC_DIR}/gui/env_util.cpp"
    )
    target_include_directories(gui_autorun_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(gui_autorun_tests PRIVATE cxx_std_17)
    target_link_libraries(gui_autorun_tests PRIVATE Threads::Threads)
    add_test(NAME gui_autorun_tests COMMAND gui_autorun_tests)

    add_executable(gui_startup_timing_tests
        "tools/gui_startup_timing_tests.cpp"
        "${SRC_DIR}/gui/startup_timing.cpp"
    )
    target_include_directories(gui_startup_timing_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(gui_startup_timing_tests PRIVATE cxx_std_17)
    target_link_libraries(gui_startup_timing_tests PRIVATE Threads::Threads)
    add_test(NAME gui_startup_timing_tests COMMAND gui_startup_timing_tests)

    add_executable(gui_async_startup_worker_tests
        "tools/gui_async_startup_worker_tests.cpp"
        "${SRC_DIR}/gui/async_startup_worker.cpp"
    )
    target_include_directories(gui_async_startup_worker_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(gui_async_startup_worker_tests PRIVATE cxx_std_17)
    target_link_libraries(gui_async_startup_worker_tests PRIVATE Threads::Threads)
    add_test(NAME gui_async_startup_worker_tests COMMAND gui_async_startup_worker_tests)

    add_executable(gui_bounded_startup_tasks_tests
        "tools/gui_bounded_startup_tasks_tests.cpp"
        "${SRC_DIR}/gui/async_startup_worker.cpp"
        "${SRC_DIR}/gui/bounded_startup_tasks.cpp"
    )
    target_include_directories(gui_bounded_startup_tasks_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(gui_bounded_startup_tasks_tests PRIVATE cxx_std_17)
    target_link_libraries(gui_bounded_startup_tasks_tests PRIVATE Threads::Threads)
    add_test(NAME gui_bounded_startup_tasks_tests COMMAND gui_bounded_startup_tasks_tests)

    add_executable(gui_startup_ownership_transaction_tests
        "tools/gui_startup_ownership_transaction_tests.cpp"
        "${SRC_DIR}/gui/async_startup_worker.cpp"
        "${SRC_DIR}/gui/bounded_startup_tasks.cpp"
    )
    target_include_directories(gui_startup_ownership_transaction_tests PRIVATE
        ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(gui_startup_ownership_transaction_tests PRIVATE cxx_std_17)
    target_link_libraries(gui_startup_ownership_transaction_tests PRIVATE
        Threads::Threads)
    add_test(
        NAME gui_startup_ownership_transaction_tests
        COMMAND gui_startup_ownership_transaction_tests)

    add_executable(per_camera_stream_runtime_contract_tests
        "tools/per_camera_stream_runtime_contract_tests.cpp"
    )
    target_include_directories(per_camera_stream_runtime_contract_tests PRIVATE
        ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(per_camera_stream_runtime_contract_tests PRIVATE cxx_std_17)
    add_test(
        NAME per_camera_stream_runtime_contract_tests
        COMMAND per_camera_stream_runtime_contract_tests)

    add_executable(guided_capture_autorun_config_tests
        "tools/guided_capture_autorun_config_tests.cpp"
        "${SRC_DIR}/gui/guided_capture_autorun_config.cpp"
        "${SRC_DIR}/gui/env_util.cpp"
    )
    target_include_directories(guided_capture_autorun_config_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(guided_capture_autorun_config_tests PRIVATE cxx_std_17)
    add_test(NAME guided_capture_autorun_config_tests COMMAND guided_capture_autorun_config_tests)

    add_executable(runtime_paths_tests "tools/runtime_paths_tests.cpp")
    target_include_directories(runtime_paths_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(runtime_paths_tests PRIVATE cxx_std_17)
    add_test(NAME runtime_paths_tests COMMAND runtime_paths_tests)
    add_test(NAME orange_data_root_tests
             COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/tools/orange_data_root_tests.py"
                     $<TARGET_FILE:runtime_paths_tests>)

    add_executable(arena_centering_analysis_tests
        "tools/arena_centering_analysis_tests.cpp"
        "${SRC_DIR}/gui/arena_centering_analysis.cpp"
    )
    target_include_directories(arena_centering_analysis_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(arena_centering_analysis_tests PRIVATE cxx_std_17)
    target_link_libraries(arena_centering_analysis_tests PRIVATE ${OpenCV_LIBS} Threads::Threads)
    add_test(NAME arena_centering_analysis_tests COMMAND arena_centering_analysis_tests)

    add_executable(projector_intensity_authority_tests
        "tools/projector_intensity_authority_tests.cpp"
        "${SRC_DIR}/gui/spatial_layout/projector_intensity_authority.cpp"
    )
    target_include_directories(projector_intensity_authority_tests PRIVATE
        ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(projector_intensity_authority_tests PRIVATE cxx_std_17)
    add_test(
        NAME projector_intensity_authority_tests
        COMMAND projector_intensity_authority_tests)

    add_executable(daily_registration_citrus_status_tests
        "tools/daily_registration_citrus_status_tests.cpp"
    )
    target_include_directories(daily_registration_citrus_status_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(daily_registration_citrus_status_tests PRIVATE cxx_std_17)
    add_test(NAME daily_registration_citrus_status_tests COMMAND daily_registration_citrus_status_tests)

    add_executable(daily_registration_geometry_tests
        "tools/daily_registration_geometry_tests.cpp"
        "${SRC_DIR}/gui/daily_registration_geometry.cpp"
    )
    target_include_directories(daily_registration_geometry_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(daily_registration_geometry_tests PRIVATE cxx_std_17)
    add_test(NAME daily_registration_geometry_tests COMMAND daily_registration_geometry_tests)

    add_executable(commissioning_finalize_request_tests
        "tools/commissioning_finalize_request_tests.cpp"
        "${SRC_DIR}/gui/spatial_layout/commissioning_finalize_request.cpp"
    )
    target_include_directories(commissioning_finalize_request_tests PRIVATE
        ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(commissioning_finalize_request_tests PRIVATE cxx_std_17)
    add_test(
        NAME commissioning_finalize_request_tests
        COMMAND commissioning_finalize_request_tests)

    add_executable(commissioning_finalization_tests
        "tools/commissioning_finalization_tests.cpp"
        "${SRC_DIR}/gui/spatial_layout/commissioning_finalization.cpp"
    )
    target_include_directories(commissioning_finalization_tests PRIVATE
        ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(commissioning_finalization_tests PRIVATE cxx_std_17)
    target_link_libraries(commissioning_finalization_tests PRIVATE Threads::Threads)
    add_test(
        NAME commissioning_finalization_tests
        COMMAND commissioning_finalization_tests)

    add_executable(daily_registration_preview_tests
        "tools/daily_registration_preview_tests.cpp"
        "${SRC_DIR}/calibration_transaction.cpp"
        "${SRC_DIR}/gui/daily_registration_geometry.cpp"
        "${SRC_DIR}/gui/spatial_layout/daily_registration_preview.cpp"
    )
    target_include_directories(daily_registration_preview_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(daily_registration_preview_tests PRIVATE cxx_std_17)
    add_test(NAME daily_registration_preview_tests COMMAND daily_registration_preview_tests)

    add_executable(daily_registration_runtime_selection_tests
        "tools/daily_registration_runtime_selection_tests.cpp"
        "${SRC_DIR}/gui/spatial_layout/daily_registration_runtime_selection.cpp"
    )
    target_include_directories(daily_registration_runtime_selection_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(daily_registration_runtime_selection_tests PRIVATE cxx_std_17)
    add_test(
        NAME daily_registration_runtime_selection_tests
        COMMAND daily_registration_runtime_selection_tests)

    add_executable(projected_surface_scale_analysis_tests
        "tools/projected_surface_scale_analysis_tests.cpp"
        "${SRC_DIR}/gui/projected_surface_scale_analysis.cpp"
    )
    target_include_directories(projected_surface_scale_analysis_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(projected_surface_scale_analysis_tests PRIVATE cxx_std_17)
    target_link_libraries(projected_surface_scale_analysis_tests PRIVATE ${OpenCV_LIBS})
    add_test(NAME projected_surface_scale_analysis_tests COMMAND projected_surface_scale_analysis_tests)

    add_executable(arena_centering_detect_images
        "tools/arena_centering_detect_images.cpp"
        "${SRC_DIR}/gui/arena_centering_analysis.cpp"
    )
    target_include_directories(arena_centering_detect_images PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(arena_centering_detect_images PRIVATE cxx_std_17)
    target_link_libraries(arena_centering_detect_images PRIVATE ${OpenCV_LIBS} Threads::Threads)

    add_executable(arena_centering_autorun_config_tests
        "tools/arena_centering_autorun_config_tests.cpp"
        "${SRC_DIR}/gui/arena_centering_autorun_config.cpp"
        "${SRC_DIR}/gui/env_util.cpp"
    )
    target_include_directories(arena_centering_autorun_config_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(arena_centering_autorun_config_tests PRIVATE cxx_std_17)
    add_test(NAME arena_centering_autorun_config_tests COMMAND arena_centering_autorun_config_tests)
    add_test(
        NAME validate_gui_arena_centering_result_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/validate_gui_arena_centering_result_tests.py"
    )
    add_test(
        NAME validate_gui_guided_capture_result_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/validate_gui_guided_capture_result_tests.py"
    )

    add_executable(spatial_calibration_snapshot_tests
        "tools/spatial_calibration_snapshot_tests.cpp"
        "${SRC_DIR}/spatial_calibration_snapshot.cpp"
        "${SRC_DIR}/spatial_layout_schema.cpp"
    )
    target_include_directories(spatial_calibration_snapshot_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(spatial_calibration_snapshot_tests PRIVATE cxx_std_17)
    add_test(NAME spatial_calibration_snapshot_tests COMMAND spatial_calibration_snapshot_tests)

    add_executable(dish_top_rim_observation_tests
        "tools/dish_top_rim_observation_tests.cpp"
        "${SRC_DIR}/calibration_image_set.cpp"
        "${SRC_DIR}/dish_top_rim_observation.cpp"
        "${SRC_DIR}/spatial_layout_schema.cpp"
    )
    target_include_directories(dish_top_rim_observation_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(dish_top_rim_observation_tests PRIVATE cxx_std_17)
    target_link_libraries(dish_top_rim_observation_tests PRIVATE ${OpenCV_LIBS})
    add_test(NAME dish_top_rim_observation_tests COMMAND dish_top_rim_observation_tests)

    add_executable(daily_physical_registration_preflight_tests
        "tools/daily_physical_registration_preflight_tests.cpp"
        "${SRC_DIR}/gui/spatial_layout/daily_physical_registration_preflight.cpp"
    )
    target_include_directories(daily_physical_registration_preflight_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(daily_physical_registration_preflight_tests PRIVATE cxx_std_17)
    add_test(
        NAME daily_physical_registration_preflight_tests
        COMMAND daily_physical_registration_preflight_tests
    )

    add_executable(physical_registration_selection_tests
        "tools/physical_registration_selection_tests.cpp"
        "${SRC_DIR}/gui/spatial_layout/physical_registration_selection.cpp"
        "${SRC_DIR}/recording_physical_registration.cpp"
    )
    target_include_directories(physical_registration_selection_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(physical_registration_selection_tests PRIVATE cxx_std_17)
    add_test(
        NAME physical_registration_selection_tests
        COMMAND physical_registration_selection_tests
    )

    add_executable(ruler_alignment_tests
        "tools/ruler_alignment_tests.cpp"
        "${SRC_DIR}/ruler_alignment.cpp"
    )
    target_include_directories(ruler_alignment_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(ruler_alignment_tests PRIVATE cxx_std_17)
    target_link_libraries(ruler_alignment_tests PRIVATE ${OpenCV_LIBS})
    add_test(NAME ruler_alignment_tests COMMAND ruler_alignment_tests)

    add_executable(calibration_image_set_tests
        "tools/calibration_image_set_tests.cpp"
        "${SRC_DIR}/calibration_image_set.cpp"
    )
    target_include_directories(calibration_image_set_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(calibration_image_set_tests PRIVATE cxx_std_17)
    add_test(NAME calibration_image_set_tests COMMAND calibration_image_set_tests)

    add_executable(fnv1a64_fingerprint_tests
        "tools/fnv1a64_fingerprint_tests.cpp"
    )
    target_include_directories(fnv1a64_fingerprint_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(fnv1a64_fingerprint_tests PRIVATE cxx_std_17)
    add_test(NAME fnv1a64_fingerprint_tests COMMAND fnv1a64_fingerprint_tests)

    add_executable(pose_event_log_tests
        "tools/pose_event_log_tests.cpp"
        "${SRC_DIR}/pose_event_log.cpp"
        "${SRC_DIR}/model_identity.cpp"
        "${SRC_DIR}/pose_skeleton_sidecar.cpp"
    )
    target_include_directories(pose_event_log_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(pose_event_log_tests PRIVATE cxx_std_17)
    add_test(NAME pose_event_log_tests COMMAND pose_event_log_tests)

    add_executable(pose_event_log_golden_tests
        "tools/pose_event_log_golden_tests.cpp" "${SRC_DIR}/pose_event_log.cpp"
        "${SRC_DIR}/model_identity.cpp" "${SRC_DIR}/pose_skeleton_sidecar.cpp")
    target_include_directories(pose_event_log_golden_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(pose_event_log_golden_tests PRIVATE cxx_std_17)
    add_test(NAME pose_event_log_golden_tests COMMAND pose_event_log_golden_tests
        "${CMAKE_SOURCE_DIR}/tools/fixtures/generated_outputs/golden/Cam2010093_pose_events.jsonl")

    add_executable(pose_event_log_validation_tests
        "tools/pose_event_log_validation_tests.cpp"
        "${SRC_DIR}/pose_event_log_validation.cpp"
        "${SRC_DIR}/yolo_event_log_validation.cpp"
    )
    target_include_directories(pose_event_log_validation_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(pose_event_log_validation_tests PRIVATE cxx_std_17)
    add_test(NAME pose_event_log_validation_tests COMMAND pose_event_log_validation_tests)

    add_executable(shaman_v2_tests
        "tools/shaman_v2_tests.cpp"
    )
    target_include_directories(shaman_v2_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(shaman_v2_tests PRIVATE cxx_std_17)
    add_test(NAME shaman_v2_tests COMMAND shaman_v2_tests)

    # Reference Shaman v2 reader (drains /shm_cam_<serial>_v2, counts pose slots).
    add_executable(shaman_v2_reader_probe
        "tools/shaman_v2_reader_probe.cpp"
    )
    target_include_directories(shaman_v2_reader_probe PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(shaman_v2_reader_probe PRIVATE cxx_std_17)

    add_executable(encoder_qp_map_tests
        "tools/encoder_qp_map_tests.cpp"
        "${SRC_DIR}/encoder_qp_map.cpp"
    )
    target_include_directories(encoder_qp_map_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(encoder_qp_map_tests PRIVATE cxx_std_17)
    add_test(NAME encoder_qp_map_tests COMMAND encoder_qp_map_tests)

    add_executable(external_recorder_supervisor_tests
        "tools/external_recorder_supervisor_tests.cpp"
        "${SRC_DIR}/encoder_qp_map.cpp"
        "${SRC_DIR}/external_recorder_contract_utils.cpp"
        "${SRC_DIR}/external_recorder_lifecycle.cpp"
        "${SRC_DIR}/external_recorder_supervisor.cpp"
    )
    target_include_directories(external_recorder_supervisor_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(external_recorder_supervisor_tests PRIVATE cxx_std_17)
    add_test(NAME external_recorder_supervisor_tests COMMAND external_recorder_supervisor_tests)

    add_executable(external_recorder_contract_utils_tests
        "tools/external_recorder_contract_utils_tests.cpp"
        "${SRC_DIR}/encoder_qp_map.cpp"
        "${SRC_DIR}/external_recorder_contract_utils.cpp"
        "${SRC_DIR}/external_recorder_supervisor.cpp"
    )
    target_include_directories(external_recorder_contract_utils_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(external_recorder_contract_utils_tests PRIVATE cxx_std_17)
    add_test(NAME external_recorder_contract_utils_tests COMMAND external_recorder_contract_utils_tests)

    add_executable(external_recorder_supervisor_socket_stub
        "tools/external_recorder_supervisor_socket_stub.cpp"
    )
    target_include_directories(external_recorder_supervisor_socket_stub PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(external_recorder_supervisor_socket_stub PRIVATE cxx_std_17)
    add_dependencies(external_recorder_supervisor_tests external_recorder_supervisor_socket_stub)
    if(TARGET recording_session_phased_start_tests)
        add_dependencies(recording_session_phased_start_tests external_recorder_supervisor_socket_stub)
    endif()

    add_executable(orange_local_control_tests
        "tools/orange_local_control_tests.cpp"
        "${SRC_DIR}/orange_local_control.cpp"
        "${SRC_DIR}/projected_center_preflight.cpp"
        "${SRC_DIR}/recording_subject_reference.cpp"
    )
    target_include_directories(orange_local_control_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(orange_local_control_tests PRIVATE cxx_std_17)
    target_link_libraries(orange_local_control_tests PRIVATE Threads::Threads)
    target_compile_definitions(orange_local_control_tests PRIVATE ORANGE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    add_test(NAME orange_local_control_tests COMMAND orange_local_control_tests)

    add_executable(recording_declaration_artifacts_tests
        "tools/recording_declaration_artifacts_tests.cpp"
        "${SRC_DIR}/session/recording_declaration_artifacts.cpp"
        "${SRC_DIR}/recording_subject_reference.cpp"
    )
    target_include_directories(recording_declaration_artifacts_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(recording_declaration_artifacts_tests PRIVATE cxx_std_17)
    target_compile_definitions(recording_declaration_artifacts_tests PRIVATE ORANGE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    add_test(NAME recording_declaration_artifacts_tests COMMAND recording_declaration_artifacts_tests)
    add_test(
        NAME declaration_v2_merge_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/declaration_v2_merge_tests.py" $<TARGET_FILE:orange_client>)

    add_executable(session_control_host_tests
        "tools/session_control_host_tests.cpp"
        "${SRC_DIR}/session/session_control_host.cpp"
        "${SRC_DIR}/orange_local_control.cpp"
        "${SRC_DIR}/projected_center_preflight.cpp"
        "${SRC_DIR}/session/recording_observation_binding.cpp"
        "${SRC_DIR}/recording_context.cpp"
        "${SRC_DIR}/recording_subject_reference.cpp"
        "${SRC_DIR}/effective_configuration.cpp"
        "${SRC_DIR}/launch_configuration.cpp"
        "${SRC_DIR}/session/recording_observation_finalization.cpp"
        "${SRC_DIR}/session/recording_observation_identity.cpp"
        "${SRC_DIR}/session/recording_observation_prearm.cpp"
        "${SRC_DIR}/session/recording_observation_request_artifacts.cpp"
    )
    target_include_directories(session_control_host_tests PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(session_control_host_tests PRIVATE cxx_std_17)
    target_link_libraries(session_control_host_tests PRIVATE Threads::Threads)
    add_test(NAME session_control_host_tests COMMAND session_control_host_tests)
    add_test(
        NAME headless_local_control_spec_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/headless_local_control_spec_tests.py" $<TARGET_FILE:orange_client>)
    add_test(
        NAME headless_declaration_spec_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/headless_declaration_spec_tests.py" $<TARGET_FILE:orange_client>)
    add_test(
        NAME headless_empty_background_spec_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/headless_empty_background_spec_tests.py" $<TARGET_FILE:orange_client>)
    add_test(
        NAME headless_run_stamp_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/headless_run_stamp_tests.py" $<TARGET_FILE:orange_client>)
    add_test(
        NAME headless_media_products_spec_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/test_headless_media_products_spec.py"
                --orange-client $<TARGET_FILE:orange_client>)

    add_test(
        NAME orange_local_control_client_tests
        COMMAND python3 "${CMAKE_SOURCE_DIR}/tools/orange_local_control_client_tests.py")
endif()

function(orange_configure_target target_name)
    target_include_directories(${target_name} PRIVATE ${ORANGE_COMMON_INCLUDE_DIRS})
    target_compile_features(${target_name} PRIVATE cxx_std_17)
    target_compile_options(${target_name} PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-Wno-deprecated-declarations>
        $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<NOT:$<CONFIG:Debug>>,$<BOOL:${ORANGE_USE_FAST_MATH}>>:-Ofast;-ffast-math>
        $<$<AND:$<COMPILE_LANGUAGE:CUDA>,$<CONFIG:Debug>>:-G;-g;-O0>
    )
    target_compile_definitions(${target_name} PRIVATE
        $<$<CONFIG:Debug>:DEBUG>
        $<$<BOOL:${ORANGE_ENABLE_NVTX}>:ENABLE_NVTX_PROFILING>
        $<$<BOOL:${ORANGE_ENABLE_YOLO_PROFILE}>:YOLO_PROFILE=1>
        $<$<BOOL:${ORANGE_ENABLE_CUDA_DEBUG}>:DEBUG_CUDA_CONTEXT>
        $<$<BOOL:${ORANGE_ENABLE_CUDA_DEBUG}>:ENABLE_CUDA_DEBUG_LOGGING>
    )
    set_target_properties(${target_name} PROPERTIES
        BUILD_RPATH "${EVT_LIBRARY_DIR};${CUDA_LIBRARY_DIR};${FFMPEG_LIBRARY_DIR};${TENSORRT_LIBRARY_DIR}"
    )
endfunction()

orange_configure_target(orange)
orange_configure_target(orange_client)
orange_configure_target(yolo_offline)
orange_configure_target(evt_lens_probe)
orange_configure_target(evt_force_reboot)
orange_configure_target(evt_camera_ready)
orange_configure_target(evt_aperture_characterize)
orange_configure_target(evt_stream_smoke)
orange_configure_target(nvenc_stress_load)
orange_configure_target(nv12_prefill_validation)
orange_configure_target(external_recorder_supervisor_plan)
if(TARGET recording_session_manifest_tests)
    orange_configure_target(recording_session_manifest_tests)
endif()
if(TARGET recording_finalizer_tests)
    orange_configure_target(recording_finalizer_tests)
endif()
if(TARGET session_status_tests)
    orange_configure_target(session_status_tests)
endif()

target_link_libraries(orange PRIVATE
    orange_recording_master_journal
    ${ENET_LIBRARY}
    ${GLEW_LIBRARY}
    OpenGL::GL
    ${CUDA_CUDART_LIBRARY}
    ${CUDA_DRIVER_LIBRARY}
    ${CUDA_NPPICC_LIBRARY}
    ${CUDA_NPPIDEI_LIBRARY}
    ${CUDA_NPPC_LIBRARY}
    ${CUDA_NPPIG_LIBRARY}
    ${CUDA_NPPIAL_LIBRARY}
    ${NVIDIA_ENCODE_LIBRARY}
    ${EVT_CAMERA_LIBRARY}
    ${EVT_GENICAM_LIBRARY}
    ${EVT_GIGE_LIBRARY}
    ${AVFORMAT_LIBRARY}
    ${SWSCALE_LIBRARY}
    ${SWRESAMPLE_LIBRARY}
    ${AVUTIL_LIBRARY}
    ${AVCODEC_LIBRARY}
    ${OpenCV_LIBS}
    ${TENSORRT_LIBRARY}
    ${TENSORRT_PLUGIN_LIBRARY}
    ${GLFW3_LIBRARIES}
    m
    pthread
)

target_link_libraries(orange_client PRIVATE
    orange_recording_master_journal
    ${EVT_CAMERA_LIBRARY}
    ${EVT_GENICAM_LIBRARY}
    ${EVT_GIGE_LIBRARY}
    ${ENET_LIBRARY}
    ${CUDA_CUDART_LIBRARY}
    ${CUDA_DRIVER_LIBRARY}
    ${CUDA_NPPICC_LIBRARY}
    ${CUDA_NPPIDEI_LIBRARY}
    ${CUDA_NPPC_LIBRARY}
    ${CUDA_NPPIG_LIBRARY}
    ${CUDA_NPPIAL_LIBRARY}
    ${NVIDIA_ENCODE_LIBRARY}
    ${AVFORMAT_LIBRARY}
    ${SWSCALE_LIBRARY}
    ${SWRESAMPLE_LIBRARY}
    ${AVUTIL_LIBRARY}
    ${AVCODEC_LIBRARY}
    ${OpenCV_LIBS}
    ${TENSORRT_LIBRARY}
    ${TENSORRT_PLUGIN_LIBRARY}
    m
    pthread
)

if(TARGET recording_session_manifest_tests)
    target_link_libraries(recording_session_manifest_tests PRIVATE
        orange_recording_master_journal
        ${EVT_CAMERA_LIBRARY}
        ${EVT_GENICAM_LIBRARY}
        ${EVT_GIGE_LIBRARY}
        ${ENET_LIBRARY}
        ${CUDA_CUDART_LIBRARY}
        ${CUDA_DRIVER_LIBRARY}
        ${CUDA_NPPICC_LIBRARY}
        ${CUDA_NPPIDEI_LIBRARY}
        ${CUDA_NPPC_LIBRARY}
        ${CUDA_NPPIG_LIBRARY}
        ${CUDA_NPPIAL_LIBRARY}
        ${NVIDIA_ENCODE_LIBRARY}
        ${AVFORMAT_LIBRARY}
        ${SWSCALE_LIBRARY}
        ${SWRESAMPLE_LIBRARY}
        ${AVUTIL_LIBRARY}
        ${AVCODEC_LIBRARY}
        ${OpenCV_LIBS}
        ${TENSORRT_LIBRARY}
        ${TENSORRT_PLUGIN_LIBRARY}
        m
        pthread
    )
    target_link_libraries(synthetic_recording_bundle PRIVATE
        orange_recording_master_journal
        ${EVT_CAMERA_LIBRARY}
        ${EVT_GENICAM_LIBRARY}
        ${EVT_GIGE_LIBRARY}
        ${ENET_LIBRARY}
        ${CUDA_CUDART_LIBRARY}
        ${CUDA_DRIVER_LIBRARY}
        ${CUDA_NPPICC_LIBRARY}
        ${CUDA_NPPIDEI_LIBRARY}
        ${CUDA_NPPC_LIBRARY}
        ${CUDA_NPPIG_LIBRARY}
        ${CUDA_NPPIAL_LIBRARY}
        ${NVIDIA_ENCODE_LIBRARY}
        ${AVFORMAT_LIBRARY}
        ${SWSCALE_LIBRARY}
        ${SWRESAMPLE_LIBRARY}
        ${AVUTIL_LIBRARY}
        ${AVCODEC_LIBRARY}
        ${OpenCV_LIBS}
        ${TENSORRT_LIBRARY}
        ${TENSORRT_PLUGIN_LIBRARY}
        m
        pthread
    )
endif()

if(TARGET model_snapshot_golden_tests)
    target_link_libraries(model_snapshot_golden_tests PRIVATE
        orange_recording_master_journal
        ${EVT_CAMERA_LIBRARY}
        ${EVT_GENICAM_LIBRARY}
        ${EVT_GIGE_LIBRARY}
        ${ENET_LIBRARY}
        ${CUDA_CUDART_LIBRARY}
        ${CUDA_DRIVER_LIBRARY}
        ${CUDA_NPPICC_LIBRARY}
        ${CUDA_NPPIDEI_LIBRARY}
        ${CUDA_NPPC_LIBRARY}
        ${CUDA_NPPIG_LIBRARY}
        ${CUDA_NPPIAL_LIBRARY}
        ${NVIDIA_ENCODE_LIBRARY}
        ${AVFORMAT_LIBRARY}
        ${SWSCALE_LIBRARY}
        ${SWRESAMPLE_LIBRARY}
        ${AVUTIL_LIBRARY}
        ${AVCODEC_LIBRARY}
        ${OpenCV_LIBS}
        ${TENSORRT_LIBRARY}
        ${TENSORRT_PLUGIN_LIBRARY}
        m
        pthread
    )
endif()

if(TARGET recording_finalizer_tests)
    target_link_libraries(recording_finalizer_tests PRIVATE
        orange_recording_master_journal
        ${EVT_CAMERA_LIBRARY}
        ${EVT_GENICAM_LIBRARY}
        ${EVT_GIGE_LIBRARY}
        ${ENET_LIBRARY}
        ${CUDA_CUDART_LIBRARY}
        ${CUDA_DRIVER_LIBRARY}
        ${CUDA_NPPICC_LIBRARY}
        ${CUDA_NPPIDEI_LIBRARY}
        ${CUDA_NPPC_LIBRARY}
        ${CUDA_NPPIG_LIBRARY}
        ${CUDA_NPPIAL_LIBRARY}
        ${NVIDIA_ENCODE_LIBRARY}
        ${AVFORMAT_LIBRARY}
        ${SWSCALE_LIBRARY}
        ${SWRESAMPLE_LIBRARY}
        ${AVUTIL_LIBRARY}
        ${AVCODEC_LIBRARY}
        ${OpenCV_LIBS}
        ${TENSORRT_LIBRARY}
        ${TENSORRT_PLUGIN_LIBRARY}
        m
        pthread
    )
endif()

if(TARGET session_status_tests)
    target_link_libraries(session_status_tests PRIVATE
        orange_recording_master_journal
        ${EVT_CAMERA_LIBRARY}
        ${EVT_GENICAM_LIBRARY}
        ${EVT_GIGE_LIBRARY}
        ${ENET_LIBRARY}
        ${CUDA_CUDART_LIBRARY}
        ${CUDA_DRIVER_LIBRARY}
        ${CUDA_NPPICC_LIBRARY}
        ${CUDA_NPPIDEI_LIBRARY}
        ${CUDA_NPPC_LIBRARY}
        ${CUDA_NPPIG_LIBRARY}
        ${CUDA_NPPIAL_LIBRARY}
        ${NVIDIA_ENCODE_LIBRARY}
        ${AVFORMAT_LIBRARY}
        ${SWSCALE_LIBRARY}
        ${SWRESAMPLE_LIBRARY}
        ${AVUTIL_LIBRARY}
        ${AVCODEC_LIBRARY}
        ${OpenCV_LIBS}
        ${TENSORRT_LIBRARY}
        ${TENSORRT_PLUGIN_LIBRARY}
        m
        pthread
    )
endif()

if(TARGET recording_session_drain_tests)
    target_link_libraries(recording_session_drain_tests PRIVATE
        orange_recording_master_journal
        ${EVT_CAMERA_LIBRARY}
        ${EVT_GENICAM_LIBRARY}
        ${EVT_GIGE_LIBRARY}
        ${ENET_LIBRARY}
        ${CUDA_CUDART_LIBRARY}
        ${CUDA_DRIVER_LIBRARY}
        ${CUDA_NPPICC_LIBRARY}
        ${CUDA_NPPIDEI_LIBRARY}
        ${CUDA_NPPC_LIBRARY}
        ${CUDA_NPPIG_LIBRARY}
        ${CUDA_NPPIAL_LIBRARY}
        ${NVIDIA_ENCODE_LIBRARY}
        ${AVFORMAT_LIBRARY}
        ${SWSCALE_LIBRARY}
        ${SWRESAMPLE_LIBRARY}
        ${AVUTIL_LIBRARY}
        ${AVCODEC_LIBRARY}
        ${OpenCV_LIBS}
        ${TENSORRT_LIBRARY}
        ${TENSORRT_PLUGIN_LIBRARY}
        m
        pthread
    )
endif()

if(TARGET recording_session_phased_start_tests)
    target_link_libraries(recording_session_phased_start_tests PRIVATE
        orange_recording_master_journal
        ${EVT_CAMERA_LIBRARY}
        ${EVT_GENICAM_LIBRARY}
        ${EVT_GIGE_LIBRARY}
        ${ENET_LIBRARY}
        ${CUDA_CUDART_LIBRARY}
        ${CUDA_DRIVER_LIBRARY}
        ${CUDA_NPPICC_LIBRARY}
        ${CUDA_NPPIDEI_LIBRARY}
        ${CUDA_NPPC_LIBRARY}
        ${CUDA_NPPIG_LIBRARY}
        ${CUDA_NPPIAL_LIBRARY}
        ${NVIDIA_ENCODE_LIBRARY}
        ${AVFORMAT_LIBRARY}
        ${SWSCALE_LIBRARY}
        ${SWRESAMPLE_LIBRARY}
        ${AVUTIL_LIBRARY}
        ${AVCODEC_LIBRARY}
        ${OpenCV_LIBS}
        ${TENSORRT_LIBRARY}
        ${TENSORRT_PLUGIN_LIBRARY}
        m
        pthread
    )

    target_link_libraries(recording_folder_reuse_regression_tests PRIVATE
        orange_recording_master_journal
        ${EVT_CAMERA_LIBRARY}
        ${EVT_GENICAM_LIBRARY}
        ${EVT_GIGE_LIBRARY}
        ${ENET_LIBRARY}
        ${CUDA_CUDART_LIBRARY}
        ${CUDA_DRIVER_LIBRARY}
        ${CUDA_NPPICC_LIBRARY}
        ${CUDA_NPPIDEI_LIBRARY}
        ${CUDA_NPPC_LIBRARY}
        ${CUDA_NPPIG_LIBRARY}
        ${CUDA_NPPIAL_LIBRARY}
        ${NVIDIA_ENCODE_LIBRARY}
        ${AVFORMAT_LIBRARY}
        ${SWSCALE_LIBRARY}
        ${SWRESAMPLE_LIBRARY}
        ${AVUTIL_LIBRARY}
        ${AVCODEC_LIBRARY}
        ${OpenCV_LIBS}
        ${TENSORRT_LIBRARY}
        ${TENSORRT_PLUGIN_LIBRARY}
        m
        pthread
    )
endif()

target_link_libraries(yolo_offline PRIVATE
    ${CUDA_CUDART_LIBRARY}
    ${CUDA_DRIVER_LIBRARY}
    ${CUDA_NPPICC_LIBRARY}
    ${CUDA_NPPIDEI_LIBRARY}
    ${CUDA_NPPC_LIBRARY}
    ${CUDA_NPPIG_LIBRARY}
    ${CUDA_NPPIAL_LIBRARY}
    ${NVIDIA_ENCODE_LIBRARY}
    ${OpenCV_LIBS}
    ${TENSORRT_LIBRARY}
    ${TENSORRT_PLUGIN_LIBRARY}
)

target_link_libraries(evt_lens_probe PRIVATE
    ${EVT_CAMERA_LIBRARY}
    ${EVT_GENICAM_LIBRARY}
    ${EVT_GIGE_LIBRARY}
    m
    pthread
)

target_link_libraries(evt_force_reboot PRIVATE
    ${EVT_CAMERA_LIBRARY}
    ${EVT_GENICAM_LIBRARY}
    ${EVT_GIGE_LIBRARY}
    m
    pthread
)

target_link_libraries(evt_camera_ready PRIVATE
    ${EVT_CAMERA_LIBRARY}
    ${EVT_GENICAM_LIBRARY}
    ${EVT_GIGE_LIBRARY}
    m
    pthread
)

target_link_libraries(evt_aperture_characterize PRIVATE
    ${EVT_CAMERA_LIBRARY}
    ${EVT_GENICAM_LIBRARY}
    ${EVT_GIGE_LIBRARY}
    ${CUDA_CUDART_LIBRARY}
    ${CUDA_DRIVER_LIBRARY}
    ${ENET_LIBRARY}
    m
    pthread
)

target_link_libraries(evt_stream_smoke PRIVATE
    ${EVT_CAMERA_LIBRARY}
    ${EVT_GENICAM_LIBRARY}
    ${EVT_GIGE_LIBRARY}
    ${CUDA_CUDART_LIBRARY}
    ${CUDA_DRIVER_LIBRARY}
    ${ENET_LIBRARY}
    m
    pthread
)

target_link_libraries(nvenc_stress_load PRIVATE
    ${CUDA_CUDART_LIBRARY}
    ${CUDA_DRIVER_LIBRARY}
    ${NVIDIA_ENCODE_LIBRARY}
    m
    pthread
)

target_link_libraries(nv12_prefill_validation PRIVATE
    ${CUDA_CUDART_LIBRARY}
    ${CUDA_DRIVER_LIBRARY}
    ${NVIDIA_ENCODE_LIBRARY}
    m
    pthread
)

message(STATUS "orange build type: ${CMAKE_BUILD_TYPE}")
message(STATUS "orange CUDA arch: ${CMAKE_CUDA_ARCHITECTURES}")
message(STATUS "orange NVTX: ${ORANGE_ENABLE_NVTX}")
message(STATUS "orange YOLO profile: ${ORANGE_ENABLE_YOLO_PROFILE}")
message(STATUS "orange CUDA debug: ${ORANGE_ENABLE_CUDA_DEBUG}")
message(STATUS "orange fast math: ${ORANGE_USE_FAST_MATH}")
message(STATUS "orange EVT root: ${ORANGE_EVT_ROOT}")
message(STATUS "orange CUDA root: ${ORANGE_CUDA_ROOT}")
message(STATUS "orange FFmpeg root: ${ORANGE_FFMPEG_ROOT}")
message(STATUS "orange TensorRT root: ${ORANGE_TENSORRT_ROOT}")
message(STATUS "orange OpenCV root: ${ORANGE_OPENCV_ROOT}")
