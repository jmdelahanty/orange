#include "gui/guided_capture_autorun.h"
#include "gui/spatial_layout/strobe_safety.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

void require(bool condition, const std::string& message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

class ScopedEnv {
public:
    explicit ScopedEnv(std::string name) : name_(std::move(name))
    {
        if (const char* value = std::getenv(name_.c_str())) {
            had_original_ = true;
            original_ = value;
        }
        unsetenv(name_.c_str());
    }

    ~ScopedEnv()
    {
        if (had_original_) {
            setenv(name_.c_str(), original_.c_str(), 1);
        } else {
            unsetenv(name_.c_str());
        }
    }

    void Set(const std::string& value)
    {
        setenv(name_.c_str(), value.c_str(), 1);
    }

private:
    std::string name_;
    bool had_original_ = false;
    std::string original_;
};

void test_defaults()
{
    ScopedEnv enabled("ORANGE_GUI_GUIDED_CAPTURE_AUTORUN");
    ScopedEnv profile("ORANGE_GUI_GUIDED_CAPTURE_PROFILE");
    ScopedEnv recipe("ORANGE_GUI_GUIDED_CAPTURE_RECIPE");
    ScopedEnv purpose("ORANGE_GUI_GUIDED_CAPTURE_PURPOSE");
    ScopedEnv cameras("ORANGE_GUI_GUIDED_CAPTURE_CAMERAS");
    ScopedEnv result("ORANGE_GUI_GUIDED_CAPTURE_RESULT_JSON");
    ScopedEnv preflight("ORANGE_GUI_GUIDED_CAPTURE_APPLY_CALIBRATION_PREFLIGHT");
    ScopedEnv frame_rate("ORANGE_GUI_GUIDED_CAPTURE_FRAME_RATE_HZ");
    ScopedEnv exposure("ORANGE_GUI_GUIDED_CAPTURE_EXPOSURE_US");
    ScopedEnv gray("ORANGE_GUI_GUIDED_CAPTURE_FOREGROUND_GRAY_U8");
    ScopedEnv recipe_sequence("ORANGE_GUI_GUIDED_CAPTURE_RECIPE_SEQUENCE");
    ScopedEnv fixture_shape("ORANGE_GUI_FIXTURE_APERTURE_SHAPE");
    ScopedEnv sweep_gray("ORANGE_GUI_GUIDED_CAPTURE_SWEEP_FOREGROUND_GRAYS_U8");
    ScopedEnv sweep_repeats("ORANGE_GUI_GUIDED_CAPTURE_SWEEP_REPEATS");
    ScopedEnv outline_reference(
        "ORANGE_GUI_GUIDED_CAPTURE_INCLUDE_ARENA_OUTLINE_REFERENCE");
    ScopedEnv targets_ready("ORANGE_GUI_PROJECTED_SURFACE_SCALE_TARGETS_READY");
    ScopedEnv accept_scales("ORANGE_GUI_ACCEPT_PROJECTED_SURFACE_SCALES_ARMED");
    ScopedEnv fit_homographies("ORANGE_GUI_GUIDED_CAPTURE_FIT_HOMOGRAPHIES");

    const auto config = orange::gui::resolve_guided_capture_autorun_config();
    require(!config.enabled, "guided capture autorun defaults off");
    require(config.workflow_profile_id.empty(), "workflow profile defaults empty");
    require(config.recipe == "black_reference", "default recipe is safe black");
    require(config.purpose == "diagnostic_black_reference",
            "black recipe gets diagnostic-only purpose");
    require(config.frame_count == 1, "default frame count is one");
    require(config.apply_calibration_preflight,
            "guided capture defaults to transactional calibration preflight");
    require(config.calibration_frame_rate_hz == 5,
            "calibration frame rate defaults to 5 Hz");
    require(config.calibration_exposure_us == 100000,
            "calibration exposure defaults to 100 ms");
    require(config.foreground_gray_u8 == 255,
            "projected foreground defaults to opaque white");
    require(config.recipe_sequence.empty(), "recipe sequence defaults empty");
    require(config.fixture_aperture_shape == "circle",
            "fixture aperture defaults to the current circular holder");
    require(config.sweep_foreground_grays_u8.empty(),
            "projected foreground sweep defaults empty");
    require(config.sweep_repeats == 1, "foreground sweep defaults to one repeat");
    require(!config.include_arena_outline_reference,
            "arena outline reference defaults off for generic guided captures");
    require(!config.projected_surface_targets_ready_confirmed,
            "physical-target placement requires explicit confirmation");
    require(!config.accept_projected_surface_scales_armed,
            "physical-scale promotion is not armed by default");
    require(!config.fit_homographies_after_capture,
            "post-capture homography fitting defaults off");
    require(config.preflight_settle_milliseconds == 1000,
            "preflight allows five frames to settle at the default rate");
    require(config.camera_serials.empty(), "default scope is all open cameras");
    require(config.result_json_path == "/tmp/orange_gui_guided_capture_result.json",
            "default result path is stable");
}

void test_overrides_are_normalized()
{
    ScopedEnv enabled("ORANGE_GUI_GUIDED_CAPTURE_AUTORUN");
    ScopedEnv save("ORANGE_GUI_GUIDED_CAPTURE_SAVE");
    ScopedEnv exit_after("ORANGE_GUI_GUIDED_CAPTURE_EXIT_AFTER_COMPLETION");
    ScopedEnv config_path("ORANGE_GUI_GUIDED_CAPTURE_CITRUS_CONFIG_PATH");
    ScopedEnv profile("ORANGE_GUI_GUIDED_CAPTURE_PROFILE");
    ScopedEnv recipe("ORANGE_GUI_GUIDED_CAPTURE_RECIPE");
    ScopedEnv purpose("ORANGE_GUI_GUIDED_CAPTURE_PURPOSE");
    ScopedEnv cameras("ORANGE_GUI_GUIDED_CAPTURE_CAMERAS");
    ScopedEnv frames("ORANGE_GUI_GUIDED_CAPTURE_FRAME_COUNT");
    ScopedEnv startup("ORANGE_GUI_GUIDED_CAPTURE_STARTUP_TIMEOUT_SECONDS");
    ScopedEnv workflow("ORANGE_GUI_GUIDED_CAPTURE_WORKFLOW_TIMEOUT_SECONDS");
    ScopedEnv result("ORANGE_GUI_GUIDED_CAPTURE_RESULT_JSON");
    ScopedEnv preflight("ORANGE_GUI_GUIDED_CAPTURE_APPLY_CALIBRATION_PREFLIGHT");
    ScopedEnv frame_rate("ORANGE_GUI_GUIDED_CAPTURE_FRAME_RATE_HZ");
    ScopedEnv exposure("ORANGE_GUI_GUIDED_CAPTURE_EXPOSURE_US");
    ScopedEnv gray("ORANGE_GUI_GUIDED_CAPTURE_FOREGROUND_GRAY_U8");
    ScopedEnv recipe_sequence("ORANGE_GUI_GUIDED_CAPTURE_RECIPE_SEQUENCE");
    ScopedEnv fixture_shape("ORANGE_GUI_FIXTURE_APERTURE_SHAPE");
    ScopedEnv sweep_gray("ORANGE_GUI_GUIDED_CAPTURE_SWEEP_FOREGROUND_GRAYS_U8");
    ScopedEnv sweep_repeats("ORANGE_GUI_GUIDED_CAPTURE_SWEEP_REPEATS");
    ScopedEnv outline_reference(
        "ORANGE_GUI_GUIDED_CAPTURE_INCLUDE_ARENA_OUTLINE_REFERENCE");
    ScopedEnv targets_ready("ORANGE_GUI_PROJECTED_SURFACE_SCALE_TARGETS_READY");
    ScopedEnv accept_scales("ORANGE_GUI_ACCEPT_PROJECTED_SURFACE_SCALES_ARMED");
    ScopedEnv fit_homographies("ORANGE_GUI_GUIDED_CAPTURE_FIT_HOMOGRAPHIES");

    enabled.Set("1");
    save.Set("true");
    exit_after.Set("0");
    config_path.Set("/tmp/shadow.json");
    profile.Set("installed_tank_registration");
    recipe.Set("experimental_area_center_and_outline");
    purpose.Set("crosshair_alignment");
    cameras.Set(" 2010093,2010094,2010093 ,, 2010096 ");
    frames.Set("999");
    startup.Set("0");
    workflow.Set("900");
    result.Set("/tmp/result.json");
    preflight.Set("0");
    frame_rate.Set("2000");
    exposure.Set("2000000");
    gray.Set("300");
    recipe_sequence.Set(
        "black_reference, uniform_gray,homography_rings,uniform_gray");
    fixture_shape.Set("rounded_rectangle");
    sweep_gray.Set("64, 96,64,300,bad,112");
    sweep_repeats.Set("200");
    outline_reference.Set("1");
    targets_ready.Set("1");
    accept_scales.Set("true");
    fit_homographies.Set("1");

    const auto config = orange::gui::resolve_guided_capture_autorun_config();
    require(config.enabled, "enabled override applies");
    require(config.save_captures, "save override applies");
    require(!config.exit_after_completion, "exit override applies");
    require(config.citrus_config_path == "/tmp/shadow.json", "config path applies");
    require(
        config.workflow_profile_id == "installed_tank_registration",
        "workflow profile applies");
    require(config.recipe == "experimental_area_center_and_outline", "recipe applies");
    require(config.purpose == "crosshair_alignment", "purpose applies");
    require(config.camera_serials.size() == 3, "camera scope is trimmed and deduplicated");
    require(config.camera_serials[0] == "2010093" &&
                config.camera_serials[1] == "2010094" &&
                config.camera_serials[2] == "2010096",
            "camera order is preserved");
    require(config.frame_count == 600, "frame count clamps to 600");
    require(config.startup_timeout_seconds == 1, "startup timeout clamps to one");
    require(config.workflow_timeout_seconds == 600, "workflow timeout clamps to 600");
    require(config.result_json_path == "/tmp/result.json", "result path applies");
    require(!config.apply_calibration_preflight, "preflight override applies");
    require(config.calibration_frame_rate_hz == 1000,
            "calibration frame rate clamps to 1000 Hz");
    require(config.calibration_exposure_us == 1000000,
            "calibration exposure clamps to one second");
    require(config.foreground_gray_u8 == 255,
            "foreground grayscale clamps to 255");
    require(config.recipe_sequence.size() == 4 &&
                config.recipe_sequence[0] == "black_reference" &&
                config.recipe_sequence[1] == "uniform_gray" &&
                config.recipe_sequence[2] == "homography_rings" &&
                config.recipe_sequence[3] == "uniform_gray",
            "recipe sequence is trimmed and preserves order and repetition");
    require(config.fixture_aperture_shape == "rounded_rectangle",
            "fixture aperture shape override applies");
    require(config.sweep_foreground_grays_u8.size() == 3 &&
                config.sweep_foreground_grays_u8[0] == 64 &&
                config.sweep_foreground_grays_u8[1] == 96 &&
                config.sweep_foreground_grays_u8[2] == 112,
            "foreground sweep filters invalid values and preserves unique order");
    require(config.sweep_repeats == 100, "foreground sweep repeat count clamps to 100");
    require(config.include_arena_outline_reference,
            "arena outline reference override applies");
    require(config.projected_surface_targets_ready_confirmed,
            "physical-target placement confirmation applies");
    require(config.accept_projected_surface_scales_armed,
            "explicit physical-scale promotion arm applies");
    require(config.fit_homographies_after_capture,
            "post-capture homography fit override applies");
}

void test_recipe_derives_schema_purpose()
{
    ScopedEnv profile("ORANGE_GUI_GUIDED_CAPTURE_PROFILE");
    ScopedEnv recipe("ORANGE_GUI_GUIDED_CAPTURE_RECIPE");
    ScopedEnv purpose("ORANGE_GUI_GUIDED_CAPTURE_PURPOSE");

    recipe.Set("homography_rings");
    auto config = orange::gui::resolve_guided_capture_autorun_config();
    require(config.purpose == "homography_grid", "rings derive homography purpose");

    recipe.Set("verification_dots");
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(config.purpose == "verification_dots", "dots derive verification purpose");

    recipe.Set("uniform_gray");
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(config.purpose == "projected_surface_scale_calibration",
            "uniform gray derives physical scale purpose");
}

void test_profile_derives_recipe_and_purpose()
{
    ScopedEnv profile("ORANGE_GUI_GUIDED_CAPTURE_PROFILE");
    ScopedEnv recipe("ORANGE_GUI_GUIDED_CAPTURE_RECIPE");
    ScopedEnv purpose("ORANGE_GUI_GUIDED_CAPTURE_PURPOSE");

    profile.Set("unobstructed_canvas_commissioning");
    auto config = orange::gui::resolve_guided_capture_autorun_config();
    require(config.recipe == "homography_grid", "unobstructed profile derives grid");
    require(config.purpose == "homography_grid", "unobstructed profile derives purpose");

    profile.Set("holder_installed_projected_surface");
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(config.recipe == "homography_rings", "holder profile derives rings");
    require(config.purpose == "homography_grid", "holder profile derives homography purpose");

    profile.Set("wet_tank_projected_surface");
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(config.recipe == "homography_rings", "wet tank profile derives rings");

    profile.Set("installed_tank_registration");
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(
        config.recipe == "experimental_area_center_and_outline",
        "daily registration profile derives experimental-area scene");
    require(
        config.purpose == "crosshair_alignment",
        "daily registration profile derives crosshair purpose");
}

void test_start_state()
{
    orange::gui::GuidedCaptureAutorunConfig config;
    orange::gui::GuidedCaptureAutorunState state;
    orange::gui::guided_capture_autorun_start(&state, config);
    require(state.stage == orange::gui::GuidedCaptureAutorunStage::kDisabled,
            "disabled config stays disabled");

    config.enabled = true;
    orange::gui::guided_capture_autorun_start(&state, config);
    require(state.stage == orange::gui::GuidedCaptureAutorunStage::kWaitForStream,
            "enabled config waits for real stream");
    require(state.run_started_at.time_since_epoch().count() != 0,
            "enabled start records monotonic origin");
    require(std::string(orange::gui::guided_capture_autorun_stage_name(state.stage)) ==
                "wait_for_stream",
            "stage has machine-readable name");
}

void test_physical_target_and_dark_frame()
{
    ScopedEnv stage("ORANGE_GUI_GUIDED_CAPTURE_PHYSICAL_TARGET_STAGE");
    ScopedEnv z("ORANGE_GUI_GUIDED_CAPTURE_PHYSICAL_TARGET_PLANE_Z_MM");
    ScopedEnv z_unc("ORANGE_GUI_GUIDED_CAPTURE_PHYSICAL_TARGET_PLANE_Z_UNCERTAINTY_MM");
    ScopedEnv z_source("ORANGE_GUI_GUIDED_CAPTURE_PHYSICAL_TARGET_PLANE_Z_SOURCE");
    ScopedEnv blocked("ORANGE_GUI_GUIDED_CAPTURE_PROJECTOR_LIGHT_BLOCKED");
    ScopedEnv recipe("ORANGE_GUI_GUIDED_CAPTURE_RECIPE");
    ScopedEnv purpose("ORANGE_GUI_GUIDED_CAPTURE_PURPOSE");
    ScopedEnv sequence("ORANGE_GUI_GUIDED_CAPTURE_RECIPE_SEQUENCE");
    ScopedEnv save("ORANGE_GUI_GUIDED_CAPTURE_SAVE");
    ScopedEnv ready("ORANGE_GUI_PROJECTED_SURFACE_SCALE_TARGETS_READY");
    ScopedEnv profile("ORANGE_GUI_GUIDED_CAPTURE_PROFILE");

    auto config = orange::gui::resolve_guided_capture_autorun_config();
    require(config.physical_target_stage.empty() && !config.projector_light_blocked,
            "physical target and light-blocked default off");
    require(orange::gui::guided_capture_operator_state_error(config).empty(),
            "the default config is consistent");

    stage.Set("camera_physical_dish_base_inner_surface");
    z.Set("8.13");
    z_unc.Set("0.1");
    z_source.Set("phd-projects f6f1089 rigs/evidence/rig-odmz/20261113_omnifin0_imaging_stack.md");
    recipe.Set("uniform_gray");
    purpose.Set("camera_only_physical_target_calibration");
    save.Set("1");
    ready.Set("1");
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(config.has_physical_target_plane_z_mm &&
                config.physical_target_plane_z_mm == 8.13 &&
                config.physical_target_plane_z_uncertainty_mm == 0.1,
            "plane height and uncertainty parse");
    require(orange::gui::guided_capture_operator_state_error(config).empty(),
            "a complete dish-floor physical target capture is accepted: " +
                orange::gui::guided_capture_operator_state_error(config));

    auto refused = [](const orange::gui::GuidedCaptureAutorunConfig& c, const std::string& what) {
        require(!orange::gui::guided_capture_operator_state_error(c).empty(), what);
    };
    auto changed = config;
    changed.physical_target_plane_z_source.clear();
    refused(changed, "the plane height needs its source");
    changed = config;
    changed.physical_target_plane_z_uncertainty_mm = -1.0;
    refused(changed, "the plane height needs an uncertainty");
    changed = config;
    changed.has_physical_target_plane_z_mm = false;
    refused(changed, "the plane height is required");
    changed = config;
    changed.projected_surface_targets_ready_confirmed = false;
    refused(changed, "target placement must be confirmed");
    changed = config;
    changed.save_captures = false;
    refused(changed, "a physical target capture is saved");
    changed = config;
    changed.recipe_sequence = {"black_reference", "uniform_gray"};
    refused(changed, "one uniform-gray sample only");
    changed = config;
    changed.purpose = "validation_pattern";
    refused(changed, "the purpose must be a physical-target purpose");
    changed = config;
    changed.physical_target_stage = "projected_surface_wet_runtime_stack";
    refused(changed, "only camera_physical_* stages");
    changed = config;
    changed.physical_target_stage.clear();
    refused(changed, "a physical-target purpose needs a stage");
    changed = config;
    changed.projector_light_blocked = true;
    refused(changed, "a backlit target is not a dark frame");

    z.Set("not-a-number");
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(!config.has_physical_target_plane_z_mm, "an unparsable height is absent");

    stage.Set("");
    purpose.Set("");
    recipe.Set("");
    blocked.Set("1");
    sequence.Set("black_reference");
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(config.projector_light_blocked, "light-blocked flag parses");
    require(orange::gui::guided_capture_operator_state_error(config).empty(),
            "a black_reference sequence can be a dark frame");
    sequence.Set("black_reference,uniform_gray");
    config = orange::gui::resolve_guided_capture_autorun_config();
    refused(config, "a dark frame shows black_reference only");
    sequence.Set("");
    config = orange::gui::resolve_guided_capture_autorun_config();
    refused(config, "a dark frame needs the saveable sequence form");
}

void test_fixture_state()
{
    ScopedEnv fixture_state("ORANGE_GUI_FIXTURE_STATE");
    ScopedEnv profile("ORANGE_GUI_GUIDED_CAPTURE_PROFILE");
    ScopedEnv recipe("ORANGE_GUI_GUIDED_CAPTURE_RECIPE");
    ScopedEnv purpose("ORANGE_GUI_GUIDED_CAPTURE_PURPOSE");
    ScopedEnv blocked("ORANGE_GUI_GUIDED_CAPTURE_PROJECTOR_LIGHT_BLOCKED");
    ScopedEnv stage("ORANGE_GUI_GUIDED_CAPTURE_PHYSICAL_TARGET_STAGE");

    auto config = orange::gui::resolve_guided_capture_autorun_config();
    require(config.fixture_state == "holder_installed_dish_absent" &&
                config.fixture_state_error.empty(),
            "fixture state defaults to the holder state");
    require(orange::gui::guided_capture_operator_state_error(config).empty(),
            "the default fixture state is consistent without a profile");

    profile.Set("holder_installed_projected_surface");
    fixture_state.Set("dish_screen_on_solid_shelf");
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(config.fixture_state == "dish_screen_on_solid_shelf" &&
                config.fixture_state_error.empty(),
            "dish-screen fixture state parses");
    require(orange::gui::guided_capture_operator_state_error(config).empty(),
            "dish screen with the holder-installed profile is accepted: " +
                orange::gui::guided_capture_operator_state_error(config));

    fixture_state.Set("holder_installed_dish_absent");
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(config.fixture_state == "holder_installed_dish_absent" &&
                orange::gui::guided_capture_operator_state_error(config).empty(),
            "explicit holder state is accepted");

    profile.Set("unobstructed_canvas_commissioning");
    fixture_state.Set("dish_screen_on_solid_shelf");
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(!orange::gui::guided_capture_operator_state_error(config).empty(),
            "dish screen outside the holder-installed profile is refused");

    profile.Set("holder_installed_projected_surface");
    for (const char* bad : {"holder_installed_dish_installed", "holder_removed",
                            "DISH_SCREEN_ON_SOLID_SHELF", "unknown"}) {
        fixture_state.Set(bad);
        config = orange::gui::resolve_guided_capture_autorun_config();
        const std::string error = orange::gui::guided_capture_operator_state_error(config);
        require(!config.fixture_state_error.empty() &&
                    error.find("ORANGE_GUI_FIXTURE_STATE") != std::string::npos,
                std::string("an invalid fixture state is refused: ") + bad);
        require(config.fixture_state == "holder_installed_dish_absent",
                "an invalid fixture state leaves the default in place");
    }
}

}  // namespace

void test_static_dots_scenes()
{
    ScopedEnv path("ORANGE_GUI_GUIDED_CAPTURE_STATIC_DOTS_SCENES_PATH");
    ScopedEnv sequence("ORANGE_GUI_GUIDED_CAPTURE_RECIPE_SEQUENCE");
    ScopedEnv save("ORANGE_GUI_GUIDED_CAPTURE_SAVE");
    ScopedEnv blocked("ORANGE_GUI_GUIDED_CAPTURE_PROJECTOR_LIGHT_BLOCKED");
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "orange_static_dots_config_test";
    std::filesystem::create_directories(dir);
    auto write = [&](const std::string& name, const std::string& text) {
        const std::filesystem::path file = dir / name;
        std::ofstream(file) << text;
        return file.string();
    };
    const std::string good = write("good.json", R"({"scenes": [
        {"label": "background_only", "scene_options": {"background": {"gray_u8": 30}, "dots": []}},
        {"label": "latin_row_1", "scene_options": {"background": {"gray_u8": 30}, "dots": [
            {"dot_id": "a1_tl", "arena_id": "arena_1", "position_preset": "top_left",
             "diameter_mm": 10, "color": {"gray_u8": 0}}]}}]})");

    path.Set(good);
    sequence.Set("black_reference,static_dots,static_dots");
    save.Set("1");
    auto config = orange::gui::resolve_guided_capture_autorun_config();
    require(config.static_dots_scenes.size() == 2 && config.static_dots_scenes_error.empty(),
            "two static_dots scenes load");
    require(orange::gui::guided_capture_operator_state_error(config).empty(),
            "a saved black_reference + two static_dots sequence is accepted: " +
                orange::gui::guided_capture_operator_state_error(config));

    sequence.Set("black_reference,static_dots");
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(!orange::gui::guided_capture_operator_state_error(config).empty(),
            "static_dots entries and scenes must match one to one");
    sequence.Set("black_reference,static_dots,static_dots");
    save.Set("0");
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(!orange::gui::guided_capture_operator_state_error(config).empty(),
            "a static_dots capture is saved");
    save.Set("1");
    blocked.Set("1");
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(!orange::gui::guided_capture_operator_state_error(config).empty(),
            "static_dots is not a dark frame");
    blocked.Set("");

    path.Set(write("dup.json", R"({"scenes": [
        {"label": "x", "scene_options": {"dots": []}},
        {"label": "x", "scene_options": {"dots": []}}]})"));
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(!config.static_dots_scenes_error.empty(), "duplicate labels are refused");
    path.Set(write("nodots.json", R"({"scenes": [{"label": "x", "scene_options": {}}]})"));
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(!config.static_dots_scenes_error.empty(), "scene_options needs a dots array");
    path.Set(write("bad.json", "not json"));
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(!orange::gui::guided_capture_operator_state_error(config).empty(),
            "an unreadable scenes file stops the run");
    path.Set((dir / "missing.json").string());
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(!config.static_dots_scenes_error.empty(), "a missing scenes file is refused");

    path.Set("");
    sequence.Set("black_reference,static_dots");
    config = orange::gui::resolve_guided_capture_autorun_config();
    require(!orange::gui::guided_capture_operator_state_error(config).empty(),
            "static_dots without a scenes file is refused");
    std::filesystem::remove_all(dir);
}

void test_calibration_strobe_safety()
{
    using orange::gui::spatial_layout::calibration_strobe_safety_error;
    require(calibration_strobe_safety_error("suppress_mapped_strobe", 100000, 5).empty(),
            "suppressing the strobe is always allowed");
    require(calibration_strobe_safety_error("leave_current", 100000, 5).empty(),
            "leave_current makes no GPO write");
    require(!calibration_strobe_safety_error("force_manual_active", 100, 1).empty(),
            "a constant-on strobe is always refused");
    require(calibration_strobe_safety_error("keep_or_restore_mapped_pulse", 100, 100).empty(),
            "runtime timing (1 %) may pulse");
    require(calibration_strobe_safety_error("keep_or_restore_mapped_pulse", 16000, 5).empty(),
            "exactly 8 % is allowed");
    require(!calibration_strobe_safety_error("keep_or_restore_mapped_pulse", 16001, 5).empty(),
            "above 8 % is refused");
    require(!calibration_strobe_safety_error("keep_or_restore_mapped_pulse", 100000, 5).empty(),
            "100 ms at 5 fps (50 %) is refused");
}

int main()
{
    try {
        test_defaults();
        test_overrides_are_normalized();
        test_recipe_derives_schema_purpose();
        test_profile_derives_recipe_and_purpose();
        test_start_state();
        test_physical_target_and_dark_frame();
        test_fixture_state();
        test_static_dots_scenes();
        test_calibration_strobe_safety();
    } catch (const std::exception& error) {
        std::cerr << "guided_capture_autorun_config_tests failed: "
                  << error.what() << std::endl;
        return 1;
    }
    std::cout << "guided_capture_autorun_config_tests passed" << std::endl;
    return 0;
}
