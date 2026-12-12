#include "calibration.hpp"
#include "calibration_log.hpp"
#include "calibration_overlay.hpp"
#include "cockpit_pose_holdover.hpp"
#include "cockpit_snap.hpp"
#include "cockpit_view.hpp"
#include "depth_frames.hpp"
#include "gaze.hpp"
#include "input.hpp"
#include "menu_projection.hpp"
#include "settings_ini.hpp"
#include "telemetry.hpp"

#include <openxr/openxr_loader_negotiation.h>
#include <windows.h>
#include <d3d11.h>
#include <mmsystem.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <numbers>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dcs_eyes {
namespace {

constexpr char layer_name[] = "XR_APILAYER_DCS_EYES_gaze_mouse";
constexpr char gaze_profile[] = "/interaction_profiles/ext/eye_gaze_interaction";
constexpr char gaze_pose[] = "/user/eyes_ext/input/gaze_ext/pose";
constexpr XrPosef identity_pose{{0, 0, 0, 1}, {0, 0, 0}};
using Clock = std::chrono::steady_clock;
struct ConfigFileVersion {
    DWORD volume;
    DWORD index_high;
    DWORD index_low;
    DWORD write_high;
    DWORD write_low;
    bool operator==(const ConfigFileVersion&) const = default;
};
using ConfigVersion = std::optional<ConfigFileVersion>;

template <typename T>
T xr_struct(XrStructureType type) {
    T value{};
    value.type = type;
    return value;
}

int module_address;
enum class DcsScreen { unknown, main, cockpit, pause };
std::atomic<DcsScreen> dcs_screen{DcsScreen::unknown};
std::atomic_bool dcs_loadout_visible{};
std::atomic<unsigned> dcs_mission_changes{};

std::string utf8_path(const std::filesystem::path& path) {
    const auto utf8 = path.u8string();
    return {utf8.begin(), utf8.end()};
}

std::filesystem::path module_path(HMODULE module) {
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) {
        return {};
    }
    path.resize(length);
    return path;
}

const std::filesystem::path& layer_directory() {
    static const auto path = [] {
        HMODULE module{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(&module_address), &module)) {
            return std::filesystem::path{};
        }
        return module_path(module).parent_path();
    }();
    return path;
}

void log(std::string_view message) noexcept {
    try {
        static std::mutex mutex;
        const auto& directory = layer_directory();
        if (!directory.empty()) {
            std::lock_guard lock(mutex);
            static const auto started = Clock::now();
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
            SYSTEMTIME utc{};
            GetSystemTime(&utc);
            char prefix[160];
            std::snprintf(prefix, sizeof(prefix),
                "[%04u-%02u-%02uT%02u:%02u:%02u.%03uZ] [DCS Eyes %s pid=%lu +%lldms] ",
                unsigned(utc.wYear), unsigned(utc.wMonth), unsigned(utc.wDay), unsigned(utc.wHour),
                unsigned(utc.wMinute), unsigned(utc.wSecond), unsigned(utc.wMilliseconds),
                DCS_EYES_VERSION, static_cast<unsigned long>(GetCurrentProcessId()),
                static_cast<long long>(elapsed.count()));
            std::ofstream file(directory / L"dcs-eyes.log", std::ios::app);
            file << prefix << message << '\n';
        }
    } catch (...) {
        // Logging must not interfere with the application.
    }
}

GazeSettings read_gaze_settings(const IniDocument& config) {
    constexpr GazeSettings defaults;
    const auto read = [&](const char* name, float fallback, float minimum, float maximum) {
        auto value = config.get("Gaze", name).value_or("");
        if (value.empty()) {
            return fallback;
        }
        if (value.starts_with('+') && !value.starts_with("+-")) {
            value.remove_prefix(1);
        }
        float parsed{};
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
        if (error != std::errc{} || end != value.data() + value.size() || !std::isfinite(parsed) ||
            parsed < minimum || parsed > maximum) {
            log("Invalid [Gaze] value in dcs-eyes.ini; using its default.");
            return fallback;
        }
        return parsed;
    };
    return {
        read("SmoothMilliseconds", defaults.smooth_milliseconds, 0.0f, 1000.0f),
        read("OffsetX", defaults.offset_x, -1.0f, 1.0f),
        read("OffsetY", defaults.offset_y, -1.0f, 1.0f),
        read("ScaleX", defaults.scale_x, 0.01f, 10.0f),
        read("ScaleY", defaults.scale_y, 0.01f, 10.0f),
        read("CockpitDepthCorrection", defaults.cockpit_depth_correction, 0.0f, 1.0f) == 1.0f,
        read("ShowCockpitDepthInVr", defaults.show_cockpit_depth_in_vr, 0.0f, 1.0f) == 1.0f,
        read("CockpitSnap", defaults.cockpit_snap, 0.0f, 1.0f) == 1.0f,
        read("CockpitSnapDegrees", defaults.cockpit_snap_degrees, 0.0f, 10.0f),
        read("ShowCockpitSnapInVr", defaults.show_cockpit_snap_in_vr, 0.0f, 1.0f) == 1.0f,
        read("CockpitSnapGainX", defaults.cockpit_snap_gain_x, 0.01f, 10.0f),
        read("CockpitSnapGainY", defaults.cockpit_snap_gain_y, 0.01f, 10.0f),
        read("HeadDragGain", defaults.head_drag_gain, 0.01f, 10.0f),
        read("HeadScrollGain", defaults.head_scroll_gain, 0.01f, 120.0f),
        read("ShowMenuSurfacesInVr", defaults.show_menu_surfaces_in_vr, 0.0f, 1.0f) == 1.0f,
        {{
            {read("PauseMenuScaleX", defaults.panel_scales[0][0], 0.1f, 10.0f),
             read("PauseMenuScaleY", defaults.panel_scales[0][1], 0.1f, 10.0f)},
            {read("LoadoutMenuScaleX", defaults.panel_scales[1][0], 0.1f, 10.0f),
             read("LoadoutMenuScaleY", defaults.panel_scales[1][1], 0.1f, 10.0f)},
            {read("MapMenuScaleX", defaults.panel_scales[2][0], 0.1f, 10.0f),
             read("MapMenuScaleY", defaults.panel_scales[2][1], 0.1f, 10.0f)},
        }},
    };
}

bool read_config_version(const std::filesystem::path& path, ConfigVersion& version) {
    const auto file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION info{};
        const bool read = GetFileInformationByHandle(file, &info);
        CloseHandle(file);
        if (!read) {
            return false;
        }
        version = ConfigFileVersion{info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow,
                                    info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime};
        return true;
    }
    const auto error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
        version.reset();
        return true;
    }
    return false;
}

bool dcs_is_foreground() {
    DWORD owner{};
    GetWindowThreadProcessId(GetForegroundWindow(), &owner);
    return owner == GetCurrentProcessId();
}

ID3D11Device* d3d11_device(const XrSessionCreateInfo& info) {
    for (auto next = static_cast<const XrBaseInStructure*>(info.next); next; next = next->next) {
        if (next->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) {
            return reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(next)->device;
        }
    }
    return nullptr;
}

GazeAngles gaze_angles(XrVector3f ray) {
    return {std::atan2(ray.x, -ray.z), std::atan2(ray.y, -ray.z)};
}

bool finite(XrVector3f v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

std::optional<XrPosef> transform_pose(XrPosef parent, XrPosef child) {
    const auto position = rotate_direction(parent.orientation, child.position);
    if (!position || !finite(*position) || !finite(parent.position)) {
        return std::nullopt;
    }
    const auto [x, y, z, w] = parent.orientation;
    const auto [a, b, c, d] = child.orientation;
    return XrPosef{{w * a + x * d + y * c - z * b,
                    w * b - x * c + y * d + z * a,
                    w * c + x * b - y * a + z * d,
                    w * d - x * a - y * b - z * c},
                   {position->x + parent.position.x, position->y + parent.position.y,
                    position->z + parent.position.z}};
}

struct TrackedGaze {
    XrVector3f direction;
    std::optional<XrVector3f> origin;
};

struct StereoRegistrationHit {
    StereoDepthHit hit;
    Clock::time_point captured;
    std::string_view control;
};

struct MenuAim {
    XrVector3f origin;
    XrVector3f direction;
};

struct LocalOriginChange {
    XrTime time;
    std::optional<XrPosef> new_in_previous;
};

bool valid_gaze_origin(XrVector3f origin) noexcept {
    return std::hypot(origin.x, origin.y, origin.z) <= 0.25f;
}

const XrCompositionLayerProjection* projection_layer(const XrFrameEndInfo& frame) noexcept {
    if (frame.layers) {
        for (uint32_t i = 0; i < frame.layerCount; ++i) {
            const auto* layer = frame.layers[i];
            if (layer && layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                const auto* projection = reinterpret_cast<const XrCompositionLayerProjection*>(layer);
                if (projection->space && projection->views && projection->viewCount) {
                    return projection;
                }
            }
        }
    }
    return nullptr;
}

bool menu_canvas(XrSession session, const XrSwapchainSubImage& image, bool loadout);

enum class CalibrationSound { enter, finish, complete, error };

auto calibration_wave(float first_frequency, float last_frequency) {
    constexpr unsigned rate = 16000;
    constexpr unsigned samples = 2240;
    std::array<std::uint8_t, 44 + samples * 2> wave{};
    const auto write = [&](unsigned offset, std::uint32_t value, unsigned bytes) {
        for (unsigned i = 0; i < bytes; ++i) {
            wave[offset + i] = static_cast<std::uint8_t>(value >> (8 * i));
        }
    };
    std::memcpy(wave.data(), "RIFF", 4);
    write(4, static_cast<std::uint32_t>(wave.size() - 8), 4);
    std::memcpy(wave.data() + 8, "WAVEfmt ", 8);
    write(16, 16, 4);
    write(20, 1, 2);
    write(22, 1, 2);
    write(24, rate, 4);
    write(28, rate * 2, 4);
    write(32, 2, 2);
    write(34, 16, 2);
    std::memcpy(wave.data() + 36, "data", 4);
    write(40, samples * 2, 4);
    float phase = 0;
    for (unsigned i = 0; i < samples; ++i) {
        const float t = static_cast<float>(i) / samples;
        phase += 2 * std::numbers::pi_v<float> * std::lerp(first_frequency, last_frequency, t) / rate;
        const float envelope = std::min({t * 16.0f, (1.0f - t) * 8.0f, 1.0f});
        const auto sample = static_cast<std::int16_t>(6500 * envelope * std::sin(phase));
        write(44 + i * 2, static_cast<std::uint16_t>(sample), 2);
    }
    return wave;
}

void play_calibration_sound(CalibrationSound sound) noexcept {
    alignas(4) static const auto entry = calibration_wave(600, 700);
    alignas(4) static const auto finish = calibration_wave(920, 1040);
    alignas(4) static const auto complete = calibration_wave(760, 1350);
    alignas(4) static const auto error = calibration_wave(520, 290);
    const auto& wave = sound == CalibrationSound::enter ? entry :
                       sound == CalibrationSound::finish ? finish :
                       sound == CalibrationSound::complete ? complete : error;
    PlaySoundW(reinterpret_cast<LPCWSTR>(wave.data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

struct FrameGaze {
    std::optional<GazeView> view;
    std::optional<std::array<float, 2>> angles;
    std::optional<CursorPosition> target;
    std::string_view depth_state;
    std::string_view menu_mapping;
    std::optional<float> depth_metres;
    std::string_view snap_state;
    std::string_view snap_control;
    std::shared_ptr<const CockpitModel> snap_model;
    std::string_view snap_issue;
    std::optional<unsigned> snap_candidates;
    std::optional<XrVector3f> snap_raw;
    std::optional<XrVector3f> snap_picked;
    std::array<XrView, 4> snap_views{};
    const XrCompositionLayerProjection* snap_projection{};
    XrPosef snap_view_in_space{};
};

template <typename Function>
Function resolve(PFN_xrGetInstanceProcAddr next, XrInstance instance, const char* name) {
    PFN_xrVoidFunction function{};
    if (XR_FAILED(next(instance, name, &function))) {
        return nullptr;
    }
    return reinterpret_cast<Function>(function);
}

struct Instance {
    XrInstance handle{XR_NULL_HANDLE};
    PFN_xrGetInstanceProcAddr next{};
    bool ext_enabled{};
    bool fb_enabled{};
    bool counter_time_enabled{};
    std::filesystem::path config;
    std::once_flag telemetry_started;
    std::unique_ptr<Telemetry> telemetry;

    std::mutex action_mutex;
    XrPath profile{XR_NULL_PATH};
    XrPath pose_path{XR_NULL_PATH};
    XrActionSet action_set{XR_NULL_HANDLE};
    XrAction gaze_action{XR_NULL_HANDLE};
    std::vector<XrActionSuggestedBinding> app_bindings;

    PFN_xrDestroyInstance destroy{};
    PFN_xrCreateSession create_session{};
    PFN_xrDestroySession destroy_session{};
    PFN_xrBeginSession begin_session{};
    PFN_xrEndSession end_session{};
    PFN_xrPollEvent poll_event{};
    PFN_xrEndFrame end_frame{};
    PFN_xrGetSystemProperties get_system_properties{};
    PFN_xrCreateReferenceSpace create_reference_space{};
    PFN_xrDestroySpace destroy_space{};
    PFN_xrLocateSpace locate_space{};
    PFN_xrLocateViews locate_views{};
    PFN_xrConvertWin32PerformanceCounterToTimeKHR counter_to_xr_time{};
    PFN_xrCreateSwapchain create_swapchain{};
    PFN_xrDestroySwapchain destroy_swapchain{};
    PFN_xrEnumerateSwapchainImages enumerate_swapchain_images{};
    PFN_xrAcquireSwapchainImage acquire_swapchain_image{};
    PFN_xrWaitSwapchainImage wait_swapchain_image{};
    PFN_xrReleaseSwapchainImage release_swapchain_image{};
    PFN_xrCreateActionSet create_action_set{};
    PFN_xrDestroyActionSet destroy_action_set{};
    PFN_xrCreateAction create_action{};
    PFN_xrSuggestInteractionProfileBindings suggest{};
    PFN_xrAttachSessionActionSets attach{};
    PFN_xrSyncActions sync{};
    PFN_xrCreateActionSpace create_action_space{};
    PFN_xrGetActionStatePose get_action_state{};
    PFN_xrCreateEyeTrackerFB create_tracker_fb{};
    PFN_xrDestroyEyeTrackerFB destroy_tracker_fb{};
    PFN_xrGetEyeGazesFB get_gazes_fb{};

    void load_dispatch() {
#define LOAD(member, command) member = resolve<PFN_##command>(next, handle, #command)
        LOAD(destroy, xrDestroyInstance);
        if (config.empty()) {
            return;
        }
        LOAD(create_session, xrCreateSession);
        LOAD(destroy_session, xrDestroySession);
        LOAD(begin_session, xrBeginSession);
        LOAD(end_session, xrEndSession);
        LOAD(poll_event, xrPollEvent);
        LOAD(end_frame, xrEndFrame);
        LOAD(get_system_properties, xrGetSystemProperties);
        LOAD(create_reference_space, xrCreateReferenceSpace);
        LOAD(destroy_space, xrDestroySpace);
        LOAD(locate_space, xrLocateSpace);
        LOAD(locate_views, xrLocateViews);
        if (counter_time_enabled) {
            LOAD(counter_to_xr_time, xrConvertWin32PerformanceCounterToTimeKHR);
        }
        LOAD(create_swapchain, xrCreateSwapchain);
        LOAD(destroy_swapchain, xrDestroySwapchain);
        LOAD(enumerate_swapchain_images, xrEnumerateSwapchainImages);
        LOAD(acquire_swapchain_image, xrAcquireSwapchainImage);
        LOAD(wait_swapchain_image, xrWaitSwapchainImage);
        LOAD(release_swapchain_image, xrReleaseSwapchainImage);
        if (ext_enabled) {
            LOAD(create_action_set, xrCreateActionSet);
            LOAD(destroy_action_set, xrDestroyActionSet);
            LOAD(create_action, xrCreateAction);
            LOAD(suggest, xrSuggestInteractionProfileBindings);
            LOAD(attach, xrAttachSessionActionSets);
            LOAD(sync, xrSyncActions);
            LOAD(create_action_space, xrCreateActionSpace);
            LOAD(get_action_state, xrGetActionStatePose);
            PFN_xrStringToPath string_to_path{};
            LOAD(string_to_path, xrStringToPath);
            if (!string_to_path || XR_FAILED(string_to_path(handle, gaze_profile, &profile)) ||
                XR_FAILED(string_to_path(handle, gaze_pose, &pose_path))) {
                profile = XR_NULL_PATH;
            }
        }
        if (fb_enabled) {
            LOAD(create_tracker_fb, xrCreateEyeTrackerFB);
            LOAD(destroy_tracker_fb, xrDestroyEyeTrackerFB);
            LOAD(get_gazes_fb, xrGetEyeGazesFB);
        }
#undef LOAD
    }

    bool stereo_capture_supported() const noexcept {
        return create_swapchain && destroy_swapchain && enumerate_swapchain_images && acquire_swapchain_image &&
               wait_swapchain_image && release_swapchain_image;
    }

    void start_telemetry() {
        std::call_once(telemetry_started, [&] {
            try {
                telemetry = std::make_unique<Telemetry>(utf8_path(config), log);
                telemetry->start();
            } catch (...) {
                log("Could not start the DCS Eyes telemetry server.");
            }
        });
    }

    bool prepare_action() {
        std::lock_guard guard(action_mutex);
        if (gaze_action != XR_NULL_HANDLE) {
            return true;
        }
        if (profile == XR_NULL_PATH || !create_action_set || !destroy_action_set ||
            !create_action || !suggest || !attach || !sync || !create_action_space ||
            !get_action_state || !locate_space) {
            return false;
        }

        auto bindings = app_bindings;
        bindings.push_back({XR_NULL_HANDLE, pose_path});
        auto set_info = xr_struct<XrActionSetCreateInfo>(XR_TYPE_ACTION_SET_CREATE_INFO);
        std::strcpy(set_info.actionSetName, "dcs_eyes");
        std::strcpy(set_info.localizedActionSetName, "DCS Eyes");
        if (XR_FAILED(create_action_set(handle, &set_info, &action_set))) {
            return false;
        }
        auto action_info = xr_struct<XrActionCreateInfo>(XR_TYPE_ACTION_CREATE_INFO);
        action_info.actionType = XR_ACTION_TYPE_POSE_INPUT;
        std::strcpy(action_info.actionName, "dcs_eyes_gaze");
        std::strcpy(action_info.localizedActionName, "DCS Eyes Gaze");
        if (XR_SUCCEEDED(create_action(action_set, &action_info, &gaze_action))) {
            bindings.back().action = gaze_action;
            auto info = xr_struct<XrInteractionProfileSuggestedBinding>(XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING);
            info.interactionProfile = profile;
            info.countSuggestedBindings = static_cast<uint32_t>(bindings.size());
            info.suggestedBindings = bindings.data();
            if (XR_SUCCEEDED(suggest(handle, &info))) {
                return true;
            }
        }
        destroy_action_set(action_set);
        action_set = XR_NULL_HANDLE;
        gaze_action = XR_NULL_HANDLE;
        return false;
    }
};

struct Session {
    std::shared_ptr<Instance> instance;
    XrSession handle;
    std::mutex mutex;
    XrSpace view_space{XR_NULL_HANDLE};
    XrSpace tracking_space{XR_NULL_HANDLE};
    XrSpace gaze_space{XR_NULL_HANDLE};
    XrEyeTrackerFB tracker_fb{XR_NULL_HANDLE};
    XrViewConfigurationType view_type{XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO};
    bool running{};
    bool focused{};
    bool attached{};
    bool gaze_attached{};
    bool tried_fallback_attach{};
    bool application_sync{};
    bool logged_merge_failure{};
    bool logged_tracking{};
    GazeSettings settings;
    GazeFilter filter;
    std::optional<GazeView> filtered_view;
    std::string_view filtered_menu_mapping;
    std::string_view logged_menu_mapping;
    std::unique_ptr<Input> input;
    ID3D11Device* graphics_device{};
    DepthFrames depth_frames;
    DepthFrames snap_registration_frames;
    std::string snap_probe_control;
    std::size_t snap_probe_index{};
    std::size_t snap_probe_count{};
    Clock::time_point snap_probe_until{};
    XrVector3f snap_forward_in_view{};
    DepthDebugOverlay depth_debug_overlay;
    bool depth_debug_overlay_ready{};
    bool depth_debug_overlay_disabled{};
    MenuSurfaceDebugOverlay menu_debug_overlay;
    bool menu_debug_overlay_ready{};
    bool menu_debug_overlay_disabled{};
    CockpitSnapOverlay snap_overlay;
    bool snap_overlay_ready{};
    bool snap_overlay_disabled{};
    unsigned snap_projection_frames{};
    std::optional<bool> app_layers_present;
    std::optional<XrResult> last_end_frame_result;
    bool cockpit_view_requested{};
    std::shared_ptr<const CockpitViewSample> snap_camera;
    CockpitPoseHoldover snap_holdover;
    Clock::time_point snap_observed_at{};
    bool snap_observation_used_counter{};
    Clock::time_point snap_requested_at{};
    std::optional<std::vector<CockpitPoint>> snap_points;
    CockpitRegistration snap_registration;
    std::string_view logged_snap_status;
    Clock::time_point next_snap_log{};
    Clock::time_point repeat_snap_log{};
    std::vector<XrVector3f> snap_markers;
    uint32_t max_layers{};
    std::optional<GazeCalibration> eye_correction;
    GazeCalibrationSequence calibration;
    CalibrationOverlay calibration_overlay;
    bool calibration_overlay_ready{};
    GazeAngles calibration_extent{};
    std::optional<std::size_t> calibration_visible_point;
    std::optional<XrSpaceLocation> calibration_fixation_pose;
    Clock::time_point calibration_last_visible{};
    Clock::time_point calibration_feedback_until{};
    std::optional<CalibrationOverlayPhase> calibration_feedback;
    std::string_view calibration_result;
    bool calibration_log_pending{};
    std::size_t calibration_measurement_count{};
    std::optional<GazeCalibration> calibration_prior;
    std::array<std::optional<CalibrationProjectionContext>, calibration_point_count> calibration_projections;
    MenuHeading menu_heading;
    bool map_shortcut_active{};
    unsigned mission_changes{};
    std::optional<LocalOriginChange> head_origin_change;
    ConfigVersion config_version;
    Clock::time_point next_config_check{};

    Session(const std::shared_ptr<Instance>& owner, XrSession session)
        : instance(owner), handle(session) {}

    bool tracking_available() const {
        return gaze_space != XR_NULL_HANDLE || tracker_fb != XR_NULL_HANDLE;
    }

    bool stereo_depth_requested() const noexcept {
        return settings.cockpit_depth_correction || settings.show_cockpit_depth_in_vr;
    }

    bool cockpit_snap_enabled() const noexcept {
        return settings.cockpit_snap && settings.cockpit_snap_degrees > 0.0f;
    }

    void request_cockpit_view(bool requested) noexcept {
        if (cockpit_view_requested == requested) {
            return;
        }
        cockpit_view_requested = requested;
        set_cockpit_view_requested(requested);
        if (!requested) {
            snap_projection_frames = 0;
            snap_registration_frames.reset();
            snap_probe_control.clear();
            snap_probe_until = {};
            snap_probe_index = snap_probe_count = 0;
            snap_camera.reset();
            snap_holdover.reset();
            snap_observed_at = {};
            snap_observation_used_counter = false;
            snap_points.reset();
            snap_registration = {};
            logged_snap_status = {};
        } else {
            snap_requested_at = Clock::now();
            next_snap_log = std::max(next_snap_log, snap_requested_at + std::chrono::milliseconds(500));
        }
    }

    void reload_config() {
        const auto now = Clock::now();
        if (now < next_config_check) {
            return;
        }
        next_config_check = now + std::chrono::milliseconds(500);
        ConfigVersion current;
        if (read_config_version(instance->config, current) && current != config_version) {
            try {
                const auto document = read_ini(instance->config);
                if (!document) {
                    return;
                }
                const auto updated_settings = read_gaze_settings(*document);
                const auto updated_correction = load_saved_gaze_calibration(instance->config, false, &*document);
                input->reload(*document);
                settings = updated_settings;
                eye_correction = updated_correction;
                config_version = current;
                filter.reset();
                log("Reloaded dcs-eyes.ini.");
            } catch (...) {
                log("Could not reload dcs-eyes.ini.");
            }
        }
    }

    void publish(TelemetryStatus status, const FrameGaze& gaze = {},
                 std::optional<CursorPosition> cursor = std::nullopt) const noexcept {
        if (!instance->telemetry) {
            return;
        }
        TelemetrySnapshot snapshot;
        snapshot.status = tracking_available() ? status : TelemetryStatus::unsupported;
        snapshot.enabled = input && input->enabled();
        snapshot.xr_focused = running && focused;
        snapshot.foreground = dcs_is_foreground();
        if (calibration.active()) {
            snapshot.calibration_state = "collecting";
            snapshot.calibration_point = static_cast<unsigned>(calibration.status(Clock::now()).point + 1);
        } else {
            snapshot.calibration_state = calibration_result;
        }
        snapshot.gaze = gaze.angles;
        if (gaze.view) {
            snapshot.view = *gaze.view == GazeView::cockpit ? "cockpit" : "menu";
        }
        snapshot.menu_mapping = gaze.menu_mapping;
        snapshot.depth_state = !gaze.depth_state.empty() ? gaze.depth_state : !stereo_depth_requested() ? "off" :
                               gaze.view == GazeView::menu ? "menu" : "waiting";
        snapshot.depth_metres = gaze.depth_metres;
        snapshot.snap_state = gaze.snap_state;
        snapshot.snap_control = gaze.snap_control;
        snapshot.snap_model = gaze.snap_model;
        snapshot.snap_issue = gaze.snap_issue;
        snapshot.snap_candidates = gaze.snap_candidates;
        if (gaze.target) {
            snapshot.target = std::array{gaze.target->x, gaze.target->y};
        }
        if (cursor) {
            snapshot.cursor = std::array{cursor->x, cursor->y};
        }
        instance->telemetry->publish(snapshot);
    }

    void prepare(XrSystemId system_id, ID3D11Device* device) {
        refresh_cockpit_catalog(instance->config.parent_path(), log);
        ConfigVersion version;
        const bool stamped = read_config_version(instance->config, version);
        const auto document = read_ini(instance->config);
        if (stamped && document) {
            config_version = version;
        }
        const IniDocument empty;
        const auto& config = document ? *document : empty;
        settings = read_gaze_settings(config);
        input = std::make_unique<Input>(config, log);
        graphics_device = device;
        eye_correction = load_saved_gaze_calibration(instance->config, true, document ? &*document : nullptr);
        if (!instance->create_reference_space || !instance->destroy_space ||
            !instance->locate_space || !instance->locate_views) {
            return;
        }
        auto space_info = xr_struct<XrReferenceSpaceCreateInfo>(XR_TYPE_REFERENCE_SPACE_CREATE_INFO);
        space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        space_info.poseInReferenceSpace = identity_pose;
        if (XR_FAILED(instance->create_reference_space(handle, &space_info, &view_space))) {
            log("Could not create the OpenXR VIEW reference space.");
            return;
        }
        space_info.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        if (XR_FAILED(instance->create_reference_space(handle, &space_info, &tracking_space))) {
            log("Could not create the OpenXR LOCAL tracking reference space.");
            return;
        }
        if (!instance->get_system_properties || (!instance->ext_enabled && !instance->fb_enabled)) {
            return;
        }
        auto properties = xr_struct<XrSystemProperties>(XR_TYPE_SYSTEM_PROPERTIES);
        auto ext = xr_struct<XrSystemEyeGazeInteractionPropertiesEXT>(XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT);
        auto fb = xr_struct<XrSystemEyeTrackingPropertiesFB>(XR_TYPE_SYSTEM_EYE_TRACKING_PROPERTIES_FB);
        if (instance->ext_enabled) {
            ext.next = properties.next;
            properties.next = &ext;
        }
        if (instance->fb_enabled) {
            fb.next = properties.next;
            properties.next = &fb;
        }
        if (XR_FAILED(instance->get_system_properties(instance->handle, system_id, &properties)) ||
            (!ext.supportsEyeGazeInteraction && !fb.supportsEyeTracking)) {
            log("OpenXR system does not report support for eye tracking.");
            return;
        }
        max_layers = properties.graphicsProperties.maxLayerCount;
        if (ext.supportsEyeGazeInteraction && instance->prepare_action()) {
            auto info = xr_struct<XrActionSpaceCreateInfo>(XR_TYPE_ACTION_SPACE_CREATE_INFO);
            info.action = instance->gaze_action;
            info.poseInActionSpace = identity_pose;
            if (XR_SUCCEEDED(instance->create_action_space(handle, &info, &gaze_space))) {
                log("Using XR_EXT_eye_gaze_interaction.");
            }
        }
        if (gaze_space == XR_NULL_HANDLE && fb.supportsEyeTracking && instance->create_tracker_fb &&
            instance->destroy_tracker_fb && instance->get_gazes_fb) {
            const auto info = xr_struct<XrEyeTrackerCreateInfoFB>(XR_TYPE_EYE_TRACKER_CREATE_INFO_FB);
            if (XR_SUCCEEDED(instance->create_tracker_fb(handle, &info, &tracker_fb))) {
                log("Using XR_FB_eye_tracking_social.");
            }
        }
        if (!tracking_available()) {
            log("Could not initialize an OpenXR eye tracker. Check runtime permissions and settings.");
        }
    }

    void release_tracker() {
        if (calibration.active()) {
            finish_calibration(CalibrationOverlayPhase::cancelled, "cancelled", Clock::now(), false);
        }
        input.reset();
        map_shortcut_active = false;
        request_cockpit_view(false);
        snap_overlay.reset();
        snap_overlay_ready = false;
        depth_frames.reset();
        depth_debug_overlay.reset();
        depth_debug_overlay_ready = false;
        menu_debug_overlay.reset();
        menu_debug_overlay_ready = false;
        calibration_overlay.reset();
        calibration_overlay_ready = false;
        if (tracker_fb != XR_NULL_HANDLE) {
            instance->destroy_tracker_fb(tracker_fb);
            tracker_fb = XR_NULL_HANDLE;
        }
        if (gaze_space != XR_NULL_HANDLE) {
            instance->destroy_space(gaze_space);
            gaze_space = XR_NULL_HANDLE;
        }
        if (view_space != XR_NULL_HANDLE) {
            instance->destroy_space(view_space);
            view_space = XR_NULL_HANDLE;
        }
        if (tracking_space != XR_NULL_HANDLE) {
            instance->destroy_space(tracking_space);
            tracking_space = XR_NULL_HANDLE;
        }
    }

    std::optional<TrackedGaze> locate_gaze(XrTime time, XrSpace base_space) {
        if (tracker_fb != XR_NULL_HANDLE) {
            auto info = xr_struct<XrEyeGazesInfoFB>(XR_TYPE_EYE_GAZES_INFO_FB);
            info.baseSpace = base_space;
            info.time = time;
            auto result = xr_struct<XrEyeGazesFB>(XR_TYPE_EYE_GAZES_FB);
            if (instance->get_gazes_fb(tracker_fb, &info, &result) != XR_SUCCESS) {
                return std::nullopt;
            }
            XrVector3f combined{};
            XrVector3f origins{};
            unsigned eyes{};
            unsigned positions{};
            for (const XrEyeGazeFB& eye : result.gaze) {
                if (eye.isValid && eye.gazeConfidence >= 0.5f) {
                    if (const auto ray = forward_direction(eye.gazePose.orientation)) {
                        combined.x += ray->x;
                        combined.y += ray->y;
                        combined.z += ray->z;
                        ++eyes;
                        const auto position = eye.gazePose.position;
                        if (finite(position)) {
                            origins.x += position.x;
                            origins.y += position.y;
                            origins.z += position.z;
                            ++positions;
                        }
                    }
                }
            }
            if (!eyes) {
                return std::nullopt;
            }
            const auto origin = positions == 2
                ? std::optional{XrVector3f{origins.x * 0.5f, origins.y * 0.5f, origins.z * 0.5f}} : std::nullopt;
            return TrackedGaze{combined, origin};
        }

        if (!attached && !tried_fallback_attach) {
            tried_fallback_attach = true;
            auto info = xr_struct<XrSessionActionSetsAttachInfo>(XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO);
            info.countActionSets = 1;
            info.actionSets = &instance->action_set;
            const auto result = instance->attach(handle, &info);
            attached = result == XR_SUCCESS || result == XR_ERROR_ACTIONSETS_ALREADY_ATTACHED;
            gaze_attached = result == XR_SUCCESS;
            if (!gaze_attached) {
                log("Could not attach the OpenXR gaze action set.");
            }
        }
        if (!gaze_attached) {
            return std::nullopt;
        }
        // DCS may omit both attachment and synchronization when it uses no VR controllers.
        if (!application_sync) {
            const XrActiveActionSet set{instance->action_set, XR_NULL_PATH};
            auto info = xr_struct<XrActionsSyncInfo>(XR_TYPE_ACTIONS_SYNC_INFO);
            info.countActiveActionSets = 1;
            info.activeActionSets = &set;
            if (instance->sync(handle, &info) != XR_SUCCESS) {
                return std::nullopt;
            }
        }
        auto state_info = xr_struct<XrActionStateGetInfo>(XR_TYPE_ACTION_STATE_GET_INFO);
        state_info.action = instance->gaze_action;
        auto state = xr_struct<XrActionStatePose>(XR_TYPE_ACTION_STATE_POSE);
        if (instance->get_action_state(handle, &state_info, &state) != XR_SUCCESS || !state.isActive) {
            return std::nullopt;
        }
        auto location = xr_struct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
        constexpr auto flags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
                               XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
        if (instance->locate_space(gaze_space, base_space, time, &location) != XR_SUCCESS ||
            (location.locationFlags & flags) != flags) {
            return std::nullopt;
        }
        const auto direction = forward_direction(location.pose.orientation);
        if (!direction) {
            return std::nullopt;
        }
        const auto origin = (location.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) && finite(location.pose.position)
            ? std::optional{location.pose.position} : std::nullopt;
        return TrackedGaze{*direction, origin};
    }

    std::optional<AngularField> locate_field(XrTime time) const {
        auto info = xr_struct<XrViewLocateInfo>(XR_TYPE_VIEW_LOCATE_INFO);
        info.viewConfigurationType = view_type;
        info.displayTime = time;
        info.space = view_space;
        auto state = xr_struct<XrViewState>(XR_TYPE_VIEW_STATE);
        std::array<XrView, 4> views{};
        for (auto& view : views) {
            view.type = XR_TYPE_VIEW;
        }
        uint32_t count{};
        if (instance->locate_views(handle, &info, &state, static_cast<uint32_t>(views.size()),
                                   &count, views.data()) != XR_SUCCESS ||
            !(state.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) ||
            count == 0 || count > views.size()) {
            return std::nullopt;
        }
        // Quad-view configurations put their peripheral stereo views first.
        return angular_field({views.data(), std::min(count, 2u)});
    }

    std::optional<XrSpaceLocation> locate_head(XrTime time) const {
        auto head = xr_struct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
        constexpr auto flags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT |
                               XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
        if (!view_space || !tracking_space ||
            instance->locate_space(view_space, tracking_space, time, &head) != XR_SUCCESS ||
            (head.locationFlags & flags) != flags) {
            return std::nullopt;
        }
        return head;
    }

    std::optional<HeadMouseSample> sample_head_mouse(XrTime time, GazeView view) {
        const auto head = locate_head(time);
        const auto ray = head ? forward_direction(head->pose.orientation) : std::nullopt;
        if (!ray) {
            return std::nullopt;
        }
        const float horizontal = std::hypot(ray->x, ray->z);
        if (horizontal < 0.15f) {
            return std::nullopt;
        }
        const auto field = locate_field(time);
        const float gain = gaze_view_gain(view) * settings.head_drag_gain;
        return HeadMouseSample{std::atan2(ray->x, -ray->z), std::atan2(ray->y, horizontal),
                               field ? gain * settings.scale_x / field->width : 0.0f,
                               field ? gain * settings.scale_y / field->height : 0.0f, settings.head_scroll_gain};
    }

    std::optional<TrackedGaze> corrected_view_gaze(XrTime time) {
        const auto raw = locate_gaze(time, view_space);
        if (!eye_correction) {
            return raw;
        }
        if (!raw || raw->direction.z >= 0) {
            return std::nullopt;
        }
        const auto [yaw, pitch] = eye_correction->apply(gaze_angles(raw->direction));
        const auto corrected = direction_for_angles(yaw, pitch);
        if (!corrected) {
            return std::nullopt;
        }
        return TrackedGaze{*corrected, raw->origin};
    }

    std::optional<XrPosef> space_in_view(XrSpace space, XrTime time) const {
        if (space == view_space) {
            return identity_pose;
        }
        auto location = xr_struct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
        constexpr auto flags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
        if (space && instance->locate_space(space, view_space, time, &location) == XR_SUCCESS &&
            (location.locationFlags & flags) == flags) {
            return location.pose;
        }
        return std::nullopt;
    }

    void locate_snap_views(const XrFrameEndInfo& frame, FrameGaze& sample) const {
        const auto* projection = projection_layer(frame);
        if (!projection || !projection->views || (projection->viewCount != 2 && projection->viewCount != 4)) {
            return;
        }
        const auto in_view = space_in_view(projection->space, frame.displayTime);
        if (!in_view) {
            return;
        }
        const auto [qx, qy, qz, qw] = in_view->orientation;
        const XrQuaternionf view_orientation_in_space{-qx, -qy, -qz, qw};
        const auto [x, y, z] = in_view->position;
        const auto view_origin_in_space = rotate_direction(view_orientation_in_space, {-x, -y, -z});
        if (!view_origin_in_space || !finite(*view_origin_in_space)) {
            return;
        }
        for (uint32_t i = 0; i < projection->viewCount; ++i) {
            const auto& eye = projection->views[i];
            const auto pose = transform_pose(*in_view, eye.pose);
            if (!pose) {
                return;
            }
            sample.snap_views[i] = xr_struct<XrView>(XR_TYPE_VIEW);
            sample.snap_views[i].pose = *pose;
            sample.snap_views[i].fov = eye.fov;
        }
        sample.snap_projection = projection;
        sample.snap_view_in_space = {view_orientation_in_space, *view_origin_in_space};
    }

    std::optional<XrQuaternionf> menu_orientation(XrTime time) const {
        // The projection's space specifies the eye images, which can follow the headset.
        // When no canvas geometry is available, use the menu heading anchored in LOCAL.
        const auto head = locate_head(time);
        return head ? menu_heading.view_to_menu(head->pose.orientation) : std::nullopt;
    }

    bool observe_menu_heading(XrTime time) {
        if (time > 0 && menu_heading.needs_head()) {
            if (const auto head = locate_head(time)) {
                return menu_heading.observe_head(head->pose.orientation);
            }
        }
        return false;
    }

    std::optional<MenuSurface> menu_surface(const XrFrameEndInfo& frame,
                                            std::optional<MenuAim> cockpit_aim = std::nullopt,
                                            bool loadout = false, MenuSurfaceDebug* debug = nullptr) const {
        if (!frame.layers || !view_space) {
            return std::nullopt;
        }
        struct Candidate {
            MenuSurface surface;
            XrEyeVisibility eye;
            float area;
            uint32_t layer_index;
        };
        std::optional<MenuSurface> best;
        uint32_t best_layer_index{};
        std::optional<uint32_t> best_other_eye;
        float best_area{}, second_area{};
        std::vector<Candidate> single_eye;
        const auto mark = [&](uint32_t index, MenuLayerStatus status, std::optional<uint32_t> other = std::nullopt) {
            if (debug) {
                debug->set_status(index, status);
                if (other) {
                    debug->set_status(*other, status);
                }
            }
        };
        const auto rank = [&](MenuSurface surface, float area, uint32_t layer_index,
                              std::optional<uint32_t> other = std::nullopt) {
            if (cockpit_aim) {
                // In a mixed frame, later layers are composited above earlier layers.
                if (best && layer_index <= best_layer_index) {
                    mark(layer_index, MenuLayerStatus::lower_priority, other);
                    return;
                }
                if (!intersect_menu_surface(cockpit_aim->origin, cockpit_aim->direction, surface)) {
                    mark(layer_index, MenuLayerStatus::missed, other);
                    return;
                }
            } else if (area <= best_area) {
                second_area = std::max(second_area, area);
                mark(layer_index, MenuLayerStatus::candidate, other);
                return;
            } else {
                second_area = best_area;
                best_area = area;
            }
            mark(layer_index, MenuLayerStatus::candidate, other);
            best = std::move(surface);
            best_layer_index = layer_index;
            best_other_eye = other;
        };
        const auto consider = [&](auto layer, float physical_aspect, uint32_t layer_index) {
            const auto rect = layer.subImage.imageRect.extent;
            const float minimum_aspect = loadout ? 0.65f : 1.15f;
            if (!usable_menu_surface(layer)) {
                mark(layer_index, MenuLayerStatus::invalid_metadata);
                return;
            }
            if (!menu_canvas(handle, layer.subImage, loadout)) {
                mark(layer_index, MenuLayerStatus::swapchain);
                return;
            }
            const auto pixel_aspect = static_cast<float>(rect.width) / rect.height;
            const bool both = layer.eyeVisibility == XR_EYE_VISIBILITY_BOTH;
            if (physical_aspect < minimum_aspect || physical_aspect > 4.0f || !std::isfinite(physical_aspect) ||
                (both && pixel_aspect < minimum_aspect) || pixel_aspect > 4.0f ||
                std::abs(std::log(pixel_aspect / physical_aspect)) > std::log(both ? 1.5f : 2.0f)) {
                mark(layer_index, MenuLayerStatus::aspect);
                return;
            }
            const auto transform = space_in_view(layer.space, frame.displayTime);
            const auto pose = transform ? transform_pose(*transform, layer.pose) : std::nullopt;
            if (!pose) {
                mark(layer_index, MenuLayerStatus::pose);
                return;
            }
            layer.pose = *pose;
            layer.space = view_space;
            layer.next = nullptr;
            if (!usable_menu_surface(layer)) {
                mark(layer_index, MenuLayerStatus::pose);
                return;
            }
            const auto area = static_cast<float>(rect.width) * rect.height;
            if (both) {
                rank(layer, area, layer_index);
            } else {
                mark(layer_index, MenuLayerStatus::unpaired);
                single_eye.push_back({layer, layer.eyeVisibility, area, layer_index});
            }
        };
        uint32_t first_layer{};
        if (cockpit_aim) {
            for (uint32_t i = frame.layerCount; i > 0; --i) {
                const auto* layer = frame.layers[i - 1];
                if (layer && layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                    first_layer = i;
                    break;
                }
            }
        }
        if (debug) {
            for (auto& row : std::span{debug->rows}.first(debug->row_count)) {
                if (row.index < first_layer) {
                    row.status = MenuLayerStatus::behind_scene;
                }
            }
        }
        for (uint32_t i = first_layer; i < frame.layerCount; ++i) {
            const auto* layer = frame.layers[i];
            if (layer && layer->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
                const auto& quad = *reinterpret_cast<const XrCompositionLayerQuad*>(layer);
                consider(quad, quad.size.height > 0 ? quad.size.width / quad.size.height : 0, i);
            } else if (layer && layer->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
                const auto& cylinder = *reinterpret_cast<const XrCompositionLayerCylinderKHR*>(layer);
                consider(cylinder, cylinder.aspectRatio, i);
            }
        }
        for (const auto& left : single_eye) {
            if (left.eye != XR_EYE_VISIBILITY_LEFT) {
                continue;
            }
            std::optional<MenuSurface> paired;
            float pair_area{};
            uint32_t right_layer_index{};
            for (const auto& right : single_eye) {
                if (right.eye == XR_EYE_VISIBILITY_RIGHT) {
                    if (auto merged = merge_menu_stereo_pair(left.surface, right.surface)) {
                        if (paired) {
                            paired.reset();
                            break;
                        }
                        paired = std::move(merged);
                        pair_area = std::min(left.area, right.area);
                        right_layer_index = right.layer_index;
                    }
                }
            }
            if (paired) {
                rank(*paired, pair_area, std::max(left.layer_index, right_layer_index),
                     std::min(left.layer_index, right_layer_index));
            }
        }
        // Two similarly large canvases are ambiguous. Avoid steering into an unrelated overlay.
        if (best && (cockpit_aim || best_area > 1.25f * second_area)) {
            mark(best_layer_index, MenuLayerStatus::selected, best_other_eye);
            return best;
        }
        if (debug) {
            debug->ambiguous = best.has_value();
        }
        return std::nullopt;
    }

    void note_menu_mapping(std::string_view mode) {
        if (logged_menu_mapping == mode) {
            return;
        }
        logged_menu_mapping = mode;
        if (mode == "surface") {
            log("DCS Eyes menu mapping: submitted 2D surface.");
        } else if (mode == "pause") {
            log("DCS Eyes menu mapping: pause angular fallback.");
        } else if (mode == "map") {
            log("DCS Eyes menu mapping: F10 map angular fallback.");
        } else if (mode == "loadout") {
            log("DCS Eyes menu mapping: loadout angular fallback.");
        } else if (mode == "legacy") {
            log("DCS Eyes menu mapping: recentered angular fallback; UI surface unavailable.");
        }
    }

    std::optional<DepthScene> depth_scene(const XrFrameEndInfo& frame, const TrackedGaze& gaze) const {
        if (!gaze.origin || !valid_gaze_origin(*gaze.origin) || !frame.layers) {
            return std::nullopt;
        }
        const auto origin = *gaze.origin;
        const auto ray = physical_gaze_direction(gaze.direction, origin, eye_correction.has_value());
        const auto head = locate_head(frame.displayTime);
        if (!ray || !head || !(head->locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
            return std::nullopt;
        }
        const auto local_ray = rotate_direction(head->pose.orientation, *ray);
        const auto local_origin = rotate_direction(head->pose.orientation, origin);
        if (!local_ray || !local_origin || !finite(head->pose.position)) {
            return std::nullopt;
        }

        for (uint32_t i = 0; i < frame.layerCount; ++i) {
            const auto* base = frame.layers[i];
            if (!base || base->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                continue;
            }
            const auto& projection = *reinterpret_cast<const XrCompositionLayerProjection*>(base);
            if (!projection.views || (projection.viewCount != 2 && projection.viewCount != 4)) {
                continue;
            }
            const auto in_view = space_in_view(projection.space, frame.displayTime);
            if (!in_view) {
                continue;
            }
            // Varjo's quad views list the left and right peripheral views before the focus pair.
            const auto& left = projection.views[0];
            const auto& right = projection.views[1];
            const auto left_pose = transform_pose(*in_view, left.pose);
            const auto right_pose = transform_pose(*in_view, right.pose);
            if (left_pose && right_pose && left.subImage.swapchain && right.subImage.swapchain) {
                return DepthScene{{DepthEye{{*left_pose, left.fov, left.subImage.imageRect}, left.subImage.swapchain,
                                            left.subImage.imageArrayIndex},
                                   DepthEye{{*right_pose, right.fov, right.subImage.imageRect}, right.subImage.swapchain,
                                            right.subImage.imageArrayIndex}},
                                  {origin, *ray}, *local_ray,
                                  {local_origin->x + head->pose.position.x, local_origin->y + head->pose.position.y,
                                   local_origin->z + head->pose.position.z}};
            }
        }
        return std::nullopt;
    }

    std::optional<StereoRegistrationHit> probe_cockpit_depth(const XrFrameEndInfo& frame, Clock::time_point now) {
        if (!snap_holdover.seeks_stereo_reference() || !snap_points || snap_points->empty() ||
            snap_projection_frames < 3 || !graphics_device || !instance->stereo_capture_supported()) {
            snap_registration_frames.reset();
            return std::nullopt;
        }
        constexpr std::array eye_offsets{0.0f, -0.06f, 0.06f};
        if (now >= snap_probe_until) {
            snap_registration_frames.reset();
            snap_probe_control.clear();
            for (std::size_t i = 0; i < snap_points->size(); ++i) {
                const auto& point = (*snap_points)[snap_probe_index++ % snap_points->size()];
                const auto& [x, y, z] = point.in_view;
                if (z <= -0.27f && z >= -1.35f && std::abs(x) <= -.58f * z && std::abs(y) <= -.66f * z) {
                    snap_probe_control = point.name;
                    break;
                }
            }
            ++snap_probe_count;
            snap_probe_until = now + std::chrono::milliseconds(150);
        }
        if (snap_probe_control.empty()) {
            return std::nullopt;
        }
        const auto probe = std::ranges::find(*snap_points, snap_probe_control, &CockpitPoint::name);
        if (probe == snap_points->end()) {
            return std::nullopt;
        }
        const auto offset = eye_offsets[(snap_probe_count - 1) % eye_offsets.size()];
        const auto [x, y, z] = probe->in_view;
        const TrackedGaze aim{{x - offset * snap_forward_in_view.x, y - offset * snap_forward_in_view.y,
                               z - offset * snap_forward_in_view.z}, XrVector3f{}};
        if (const auto scene = depth_scene(frame, aim)) {
            Clock::time_point captured{};
            const auto hit = snap_registration_frames.update(graphics_device, *scene, now, &captured);
            if (hit && captured != Clock::time_point{}) {
                snap_probe_until = now;
                return StereoRegistrationHit{*hit, captured, snap_probe_control};
            }
        }
        return std::nullopt;
    }

    void log_cockpit_snap(const FrameGaze& sample, const CockpitCamera* camera_used = nullptr,
                          bool using_head_pose = false, bool estimated = false) {
        const auto status = !sample.snap_issue.empty() ? sample.snap_issue :
            snap_holdover.stereo_registered() ? "mapped_from_stereo" :
            estimated ? "mapped_estimated" : using_head_pose ? "mapped_from_head" : "mapped";
        const auto now = Clock::now();
        if (now < next_snap_log || (status == logged_snap_status && now < repeat_snap_log)) {
            return;
        }
        logged_snap_status = status;
        next_snap_log = now + std::chrono::seconds(2);
        repeat_snap_log = now + std::chrono::seconds(10);
        std::string line = "DCS_EYES_SNAP ";
        line += status;
        if (snap_camera) {
            line += " aircraft=" + snap_camera->aircraft + " seat=" + std::to_string(snap_camera->seat);
            const auto& camera = snap_camera->camera_position;
            const auto& ownship = snap_camera->aircraft_position;
            line += " camera_to_ownship_metres=" +
                std::to_string(std::hypot(camera[0] - ownship[0], camera[1] - ownship[1], camera[2] - ownship[2]));
        }
        if (snap_registration.eye_offset) {
            const auto [x, y, z] = *snap_registration.eye_offset;
            line += " eye_offset_metres=(" + std::to_string(x) + "," + std::to_string(y) + "," + std::to_string(z) + ")";
            if (camera_used && snap_registration.pose) {
                const auto& raw_eye = snap_registration.pose->eye;
                const auto& used_eye = camera_used->eye;
                line += " used_eye_offset_metres=(" + std::to_string(x + used_eye[0] - raw_eye[0]) + "," +
                    std::to_string(y + used_eye[1] - raw_eye[1]) + "," + std::to_string(z + used_eye[2] - raw_eye[2]) + ")";
                const auto& raw_forward = snap_registration.pose->forward;
                const auto& used_forward = camera_used->forward;
                const auto alignment = raw_forward[0] * used_forward[0] + raw_forward[1] * used_forward[1] +
                    raw_forward[2] * used_forward[2];
                line += " camera_heading_difference_deg=" + std::to_string(
                    std::acos(std::clamp(alignment, -1.0, 1.0)) * 180.0 / std::numbers::pi);
            }
        }
        if (const auto speed = snap_holdover.ownship_speed()) {
            line += " ownship_speed_mps=" + std::to_string(*speed);
        }
        if (const auto delay = snap_holdover.camera_delay()) {
            const auto shift = snap_holdover.motion_shift();
            line += " camera_delay_ms=" + std::to_string(*delay * 1000.0) +
                " motion_shift_yz_metres=(" + std::to_string(shift[1]) + "," + std::to_string(shift[2]) + ")";
        }
        if (camera_used) {
            line += snap_observation_used_counter ? " head_sample_clock=qpc" : " head_sample_clock=frame";
            line += snap_holdover.head_steady() ? " headset_steady=1" : " headset_steady=0";
        }
        line += " since_request_ms=" + std::to_string(
            std::chrono::duration_cast<std::chrono::milliseconds>(now - snap_requested_at).count());
        if (sample.snap_candidates) {
            line += " candidates=" + std::to_string(*sample.snap_candidates);
        }
        if (snap_holdover.seeks_stereo_reference() || snap_holdover.stereo_registered()) {
            line += " stereo_controls=" + std::to_string(snap_holdover.stereo_sample_count());
        }
        if (const auto height = snap_holdover.stereo_height_adjustment()) {
            line += " stereo_height_adjustment_metres=" + std::to_string(*height);
        }
        log(line);
    }

    std::optional<XrPosef> tracked_snap_head(XrTime time) const {
        const auto head = locate_head(time);
        constexpr auto position_flags = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
        if (!head || (head->locationFlags & position_flags) != position_flags) {
            return std::nullopt;
        }
        return head->pose;
    }

    void apply_cockpit_snap(const XrFrameEndInfo& frame, FrameGaze& sample, const std::optional<TrackedGaze>& gaze,
                            const std::optional<StereoRegistrationHit>& depth = {}) {
        if (!cockpit_view_requested) {
            return;
        }
        locate_snap_views(frame, sample);
        const auto view = current_cockpit_view();
        const auto& camera = view.sample;
        if (!camera || (snap_camera && (camera->aircraft != snap_camera->aircraft || camera->seat != snap_camera->seat ||
                                        camera->model != snap_camera->model))) {
            snap_holdover.reset();
            snap_observed_at = {};
        }
        if (camera != snap_camera) {
            snap_registration = camera ? register_cockpit_camera(*camera) : CockpitRegistration{};
            snap_camera = camera;
        }
        snap_points.reset();
        if (!camera) {
            sample.snap_state = "waiting";
            sample.snap_issue = view.issue;
            log_cockpit_snap(sample);
            return;
        }
        const auto head = tracked_snap_head(frame.displayTime);
        const auto observed_now = Clock::now();
        const auto observe = [&](const CockpitViewSample& raw, const CockpitRegistration& registration,
                                 Clock::time_point received) {
            if (!registration.pose || received <= snap_observed_at) {
                return;
            }
            std::optional<XrPosef> head_for_sample;
            if (instance->counter_to_xr_time && raw.received_counter != 0) {
                LARGE_INTEGER counter{};
                counter.QuadPart = raw.received_counter;
                XrTime sample_time{};
                if (instance->counter_to_xr_time(instance->handle, &counter, &sample_time) == XR_SUCCESS && sample_time > 0) {
                    head_for_sample = tracked_snap_head(sample_time);
                }
            }
            snap_observation_used_counter = head_for_sample.has_value();
            if (!head_for_sample) {
                const auto age = std::chrono::duration_cast<std::chrono::nanoseconds>(observed_now - received).count();
                head_for_sample = age > 0 && age < frame.displayTime ? tracked_snap_head(frame.displayTime - age) : head;
            }
            snap_holdover.observe(registration, raw, head_for_sample, received);
            snap_observed_at = received;
        };
        std::optional<CockpitCamera> tracked_camera;
        if (snap_registration.pose) {
            // DCS can provide a good sample and then a rejected one between headset frames.
            if (view.last_in_seat && view.last_in_seat != camera && view.last_in_seat_received > snap_observed_at) {
                observe(*view.last_in_seat, register_cockpit_camera(*view.last_in_seat), view.last_in_seat_received);
            }
            observe(*camera, snap_registration, view.received);
            if (head) {
                tracked_camera = snap_holdover.locate(*head, Clock::now());
            }
        } else {
            snap_holdover.reset();
            snap_observed_at = {};
        }
        const bool using_head_pose = tracked_camera && !snap_holdover.stationary();
        if (!head && snap_holdover.stationary() && snap_registration.issue.empty()) {
            tracked_camera = snap_registration.pose;
        }
        if (tracked_camera) {
            snap_points = project_cockpit_points(*camera, *tracked_camera, snap_registration.model);
            snap_forward_in_view = {float(tracked_camera->right[0]), float(tracked_camera->up[0]),
                                    -float(tracked_camera->forward[0])};
            if (head && depth && snap_holdover.observe_stereo(*snap_points, *tracked_camera, depth->hit.point,
                                                             depth->captured, depth->control)) {
                tracked_camera = snap_holdover.locate(*head, Clock::now());
                if (tracked_camera) {
                    snap_points = project_cockpit_points(*camera, *tracked_camera, snap_registration.model);
                } else {
                    snap_points.reset();
                }
            }
        }
        if (!snap_points) {
            sample.snap_state = snap_registration.model ? "unavailable" : "unsupported";
            sample.snap_issue = snap_registration.issue.empty()
                ? "Waiting for a reliable cockpit registration." : snap_registration.issue;
            log_cockpit_snap(sample);
            return;
        }
        sample.snap_candidates = static_cast<unsigned>(snap_points->size());
        log_cockpit_snap(sample, &*tracked_camera, using_head_pose, snap_holdover.estimated());
        if (snap_holdover.seeks_stereo_reference()) {
            sample.snap_state = "registering";
            sample.snap_candidates.reset();
            return;
        }
        const bool snapping = cockpit_snap_enabled();
        sample.snap_state = snapping ? "ready" : "debug";
        if (!gaze) {
            return;
        }
        const auto eye_origin = gaze->origin && valid_gaze_origin(*gaze->origin) ? *gaze->origin : XrVector3f{};
        const auto ray = physical_gaze_direction(gaze->direction, eye_origin, eye_correction.has_value());
        if (!ray) {
            return;
        }
        if (settings.show_cockpit_snap_in_vr && !sample.snap_raw) {
            // With no stereo match, show the gaze ray at the range of a nearby mapped control.
            const auto nearby = closest_cockpit_point(*ray, *snap_points, std::max(2.5f, settings.cockpit_snap_degrees),
                                                      eye_origin);
            if (nearby) {
                const auto point = (*snap_points)[*nearby].in_view;
                const auto range = (point.x - eye_origin.x) * ray->x + (point.y - eye_origin.y) * ray->y +
                                   (point.z - eye_origin.z) * ray->z;
                if (range > 0.0f) {
                    sample.snap_raw = XrVector3f{eye_origin.x + range * ray->x, eye_origin.y + range * ray->y,
                                                eye_origin.z + range * ray->z};
                }
            }
        }
        if (!snapping || !sample.snap_projection) {
            return;
        }
        if (const auto picked = closest_cockpit_point(*ray, *snap_points, settings.cockpit_snap_degrees, eye_origin)) {
            const auto& control = (*snap_points)[*picked];
            if (const auto target = project_cockpit_point(control.in_view, {sample.snap_views.data(), 2}, settings)) {
                sample.target = target;
                sample.snap_picked = control.in_view;
                sample.snap_model = snap_registration.model;
                sample.snap_control = control.hint.empty() ? control.name : control.hint;
                sample.snap_state = "active";
            }
        }
    }

    FrameGaze sample_gaze(const XrFrameEndInfo& frame, GazeView view, Clock::time_point now, MenuPanel panel,
                          MenuSurfaceDebug* debug) {
        FrameGaze sample;
        sample.view = view;
        const auto gaze = corrected_view_gaze(frame.displayTime);
        if (!gaze) {
            depth_frames.reset();
            snap_registration_frames.reset();
            apply_cockpit_snap(frame, sample, std::nullopt);
            return sample;
        }
        constexpr float degrees = 180.0f / std::numbers::pi_v<float>;
        const auto record_angles = [&](XrVector3f ray) {
            const auto [yaw, pitch] = gaze_angles(ray);
            sample.angles = std::array{degrees * yaw, degrees * pitch};
        };
        if (!logged_tracking) {
            log("Received tracked eye gaze from OpenXR.");
            logged_tracking = true;
        }

        std::optional<XrQuaternionf> view_to_menu;
        auto direction = gaze->direction;
        const auto origin = gaze->origin && valid_gaze_origin(*gaze->origin) ? *gaze->origin : XrVector3f{};
        const auto menu_ray = physical_gaze_direction(direction, origin, eye_correction.has_value());
        const bool mixed_panel = panel == MenuPanel::loadout || panel == MenuPanel::map;
        const auto surface = view == GazeView::menu && !mixed_panel ? menu_surface(frame, std::nullopt, false, debug) :
            menu_ray ? menu_surface(frame, MenuAim{origin, *menu_ray}, mixed_panel, debug) : std::nullopt;
        if (surface) {
            sample.view = GazeView::menu;
            sample.menu_mapping = "surface";
            note_menu_mapping(sample.menu_mapping);
            record_angles(direction);
            sample.depth_state = "waiting";
            if (const auto hit = menu_ray ? intersect_menu_surface(origin, *menu_ray, *surface) : std::nullopt) {
                // The layer's UV already represents the canvas.
                sample.target = hit->uv;
                sample.depth_state = "active";
                sample.depth_metres = hit->distance_metres;
            }
            depth_frames.reset();
            snap_registration_frames.reset();
            return sample;
        }

        if (view == GazeView::menu) {
            view_to_menu = menu_orientation(frame.displayTime);
            switch (panel) {
            case MenuPanel::pause: sample.menu_mapping = "pause"; break;
            case MenuPanel::loadout: sample.menu_mapping = "loadout"; break;
            case MenuPanel::map: sample.menu_mapping = "map"; break;
            case MenuPanel::main: sample.menu_mapping = "legacy"; break;
            }
            const auto menu_direction = view_to_menu ? rotate_direction(*view_to_menu, direction) : std::nullopt;
            if (!menu_direction) {
                depth_frames.reset();
                return sample;
            }
            direction = *menu_direction;
        }
        note_menu_mapping(sample.menu_mapping);
        record_angles(direction);

        const auto field = locate_field(frame.displayTime);
        if (field) {
            sample.target = project_gaze(direction, *field, settings, view, true, panel);
        }
        // Mixed projection pixels can match scenery or the cockpit behind the in-mission UI.
        const bool depth_requested = stereo_depth_requested() &&
            (view == GazeView::cockpit || (panel == MenuPanel::main && view_to_menu && projection_layer(frame)));
        const bool snap_depth = view == GazeView::cockpit && cockpit_view_requested && settings.show_cockpit_snap_in_vr;
        const bool register_depth = view == GazeView::cockpit && cockpit_view_requested &&
            snap_holdover.seeks_stereo_reference();
        bool depth_scene_available{};
        auto registration_hit = register_depth ? probe_cockpit_depth(frame, now) : std::nullopt;
        if (!register_depth) {
            snap_registration_frames.reset();
        }
        Clock::time_point registration_capture{};
        if (depth_requested || snap_depth || (register_depth && snap_probe_control.empty())) {
            if (depth_requested) {
                sample.depth_state = "unavailable";
            }
            if (graphics_device && instance->stereo_capture_supported()) {
                if (const auto scene = depth_scene(frame, *gaze)) {
                    depth_scene_available = true;
                    if (depth_requested) {
                        sample.depth_state = "waiting";
                    }
                    if (const auto hit = depth_frames.update(graphics_device, *scene, now,
                            register_depth && !registration_hit ? &registration_capture : nullptr)) {
                        if (!registration_hit && registration_capture != Clock::time_point{}) {
                            registration_hit = StereoRegistrationHit{*hit, registration_capture, {}};
                        }
                        if (depth_requested) {
                            sample.depth_state = "active";
                            sample.depth_metres = hit->depth_metres;
                        }
                        if (snap_depth) {
                            sample.snap_raw = hit->point;
                        }
                        if (settings.cockpit_depth_correction && field) {
                            const auto corrected = view_to_menu ? rotate_direction(*view_to_menu, hit->point)
                                                                : std::optional{hit->point};
                            if (const auto target = corrected ? project_gaze(*corrected, *field, settings, view) : std::nullopt) {
                                sample.target = target;
                            }
                        }
                    }
                }
            }
        }
        if (!depth_scene_available) {
            depth_frames.reset();
        }
        apply_cockpit_snap(frame, sample, gaze, registration_hit);
        return sample;
    }

    std::span<const XrCompositionLayerQuad> draw_snap_debug(const XrFrameEndInfo& frame, const FrameGaze& gaze) {
        const auto layer_limit = max_layers ? max_layers : XR_MIN_COMPOSITION_LAYERS_SUPPORTED;
        if (!settings.show_cockpit_snap_in_vr || snap_overlay_disabled || !graphics_device || !view_space ||
            gaze.view != GazeView::cockpit || !gaze.snap_projection || snap_projection_frames < 3 || !frame.layers ||
            frame.layerCount >= layer_limit) {
            return {};
        }
        snap_markers.clear();
        if (snap_points && gaze.snap_state != "registering") {
            snap_markers.reserve(snap_points->size());
            for (const auto& point : *snap_points) {
                snap_markers.push_back(point.in_view);
            }
        }
        if (snap_markers.empty() && !gaze.snap_raw) {
            return {};
        }
        if (!snap_overlay_ready) {
            snap_overlay_ready = snap_overlay.initialize(instance->handle, handle, view_space, instance->next, graphics_device);
            if (!snap_overlay_ready) {
                snap_overlay_disabled = true;
                log("Could not initialize the VR cockpit snapping overlay.");
                return {};
            }
        }
        const auto markers = snap_overlay.draw(gaze.snap_projection->space, gaze.snap_view_in_space,
            {gaze.snap_views.data(), gaze.snap_projection->viewCount}, snap_markers, gaze.snap_raw, gaze.snap_picked,
            layer_limit - frame.layerCount);
        if (snap_overlay.failed()) {
            snap_overlay_disabled = true;
            log("Could not draw the VR cockpit snapping overlay.");
        }
        return markers;
    }

    const XrCompositionLayerQuad* draw_depth_debug(const XrFrameEndInfo& frame, const FrameGaze& gaze) {
        if (!settings.show_cockpit_depth_in_vr || depth_debug_overlay_disabled || !graphics_device || !view_space ||
            gaze.view != GazeView::cockpit || !frame.layers || (max_layers && frame.layerCount >= max_layers)) {
            return nullptr;
        }
        if (!depth_debug_overlay_ready) {
            depth_debug_overlay_ready = depth_debug_overlay.initialize(
                instance->handle, handle, view_space, instance->next, graphics_device);
            if (!depth_debug_overlay_ready) {
                depth_debug_overlay_disabled = true;
                log("Could not initialize the VR depth readout.");
                return nullptr;
            }
        }
        const auto* panel = depth_debug_overlay.draw(gaze.depth_metres,
                                                      gaze.depth_state == "waiting" || gaze.depth_state == "active");
        if (depth_debug_overlay.failed()) {
            depth_debug_overlay_disabled = true;
            log("Could not draw the VR depth readout.");
        }
        return panel;
    }

    const XrCompositionLayerQuad* draw_menu_debug(const XrFrameEndInfo& frame, MenuSurfaceDebug& debug,
                                                 const FrameGaze& gaze) {
        const auto layer_limit = max_layers ? max_layers : XR_MIN_COMPOSITION_LAYERS_SUPPORTED;
        if (menu_debug_overlay_disabled || !graphics_device || !view_space || frame.layerCount >= layer_limit) {
            return nullptr;
        }
        using Mapping = MenuSurfaceDebug::Mapping;
        if (gaze.menu_mapping == "surface") {
            debug.mapping = gaze.target ? Mapping::surface : Mapping::surface_missed;
        } else if (!gaze.menu_mapping.empty() && !gaze.angles) {
            debug.mapping = Mapping::waiting_for_head;
        } else if (gaze.menu_mapping == "loadout") {
            debug.mapping = Mapping::loadout_angular;
        } else if (gaze.menu_mapping == "pause") {
            debug.mapping = Mapping::pause_angular;
        } else if (gaze.menu_mapping == "map") {
            debug.mapping = Mapping::map_angular;
        } else if (gaze.menu_mapping == "legacy") {
            debug.mapping = Mapping::menu_angular;
        } else if (gaze.angles) {
            debug.mapping = Mapping::cockpit;
        }
        if (!menu_debug_overlay_ready) {
            menu_debug_overlay_ready = menu_debug_overlay.initialize(
                instance->handle, handle, view_space, instance->next, graphics_device);
            if (!menu_debug_overlay_ready) {
                menu_debug_overlay_disabled = true;
                log("Could not initialize the VR menu surface diagnostics.");
                return nullptr;
            }
        }
        const auto* panel = menu_debug_overlay.draw(debug);
        if (menu_debug_overlay.failed()) {
            menu_debug_overlay_disabled = true;
            log("Could not draw the VR menu surface diagnostics.");
        }
        return panel;
    }

    void apply_panel_shortcut(PanelShortcut shortcut, DcsScreen screen) {
        if (shortcut == PanelShortcut::cockpit) {
            map_shortcut_active = false;
        } else if (screen == DcsScreen::cockpit || screen == DcsScreen::unknown) {
            map_shortcut_active = true;
        }
    }

    bool calibrating(Clock::time_point now) const {
        return calibration.active() || (calibration_feedback && now < calibration_feedback_until);
    }

    void log_calibration(std::string_view outcome, const std::optional<GazeCalibration>& fitted) noexcept {
        if (!calibration_log_pending) {
            return;
        }
        calibration_log_pending = false;
        try {
            const auto measurements = calibration.measurements();
            const auto count = std::min(calibration_measurement_count, measurements.size());
            std::array<CalibrationLogPoint, calibration_point_count> points{};
            for (std::size_t i = 0; i < count; ++i) {
                points[i] = {measurements[i], calibration_projections[i]};
            }
            log("DCS_EYES_CALIBRATION " + format_calibration_round(
                outcome, {points.data(), count}, calibration_prior, fitted));
        } catch (...) {
            log("Could not format the headset calibration diagnostics.");
        }
    }

    void finish_calibration(CalibrationOverlayPhase phase, std::string_view result,
                            Clock::time_point now, bool show_feedback,
                            const std::optional<GazeCalibration>& fitted = std::nullopt,
                            std::string_view log_outcome = {}) {
        log_calibration(log_outcome.empty() ? result : log_outcome, fitted);
        calibration.cancel();
        calibration_result = result;
        calibration_feedback = show_feedback ? std::optional{phase} : std::nullopt;
        calibration_feedback_until = now + std::chrono::milliseconds(1450);
        calibration_visible_point.reset();
        calibration_fixation_pose.reset();
        filter.reset();
    }

    bool steady_calibration_pose(XrTime time) {
        const auto head = locate_head(time);
        if (!head) {
            return false;
        }
        if (!calibration_fixation_pose) {
            calibration_fixation_pose = head;
            return true;
        }
        const auto& start = *calibration_fixation_pose;
        const auto [x, y, z, w] = head->pose.orientation;
        const auto [sx, sy, sz, sw] = start.pose.orientation;
        // OpenXR supplies unit quaternions. The absolute dot product allows both signs.
        if (std::abs(x * sx + y * sy + z * sz + w * sw) < 0.9996573f) { // 3 degrees
            return false;
        }
        constexpr auto position_flags = XR_SPACE_LOCATION_POSITION_VALID_BIT |
                                        XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
        if ((head->locationFlags & start.locationFlags & position_flags) == position_flags) {
            const auto& a = head->pose.position;
            const auto& b = start.pose.position;
            return std::hypot(a.x - b.x, a.y - b.y, a.z - b.z) <= 0.04f;
        }
        return true;
    }

    void start_calibration(XrTime time, Clock::time_point now) {
        if (calibrating(now)) {
            return;
        }
        calibration_prior = eye_correction;
        calibration_measurement_count = 0;
        calibration_projections = {};
        calibration_log_pending = true;
        if (tracking_available() && graphics_device && time > 0) {
            if (const auto field = locate_field(time)) {
                calibration_extent = {std::min(0.30f, field->width * 0.20f),
                                      std::min(0.24f, field->height * 0.20f)};
                if (calibration_overlay.failed()) {
                    calibration_overlay.reset();
                    calibration_overlay_ready = false;
                }
                if (!calibration_overlay_ready) {
                    calibration_overlay_ready = calibration_overlay.initialize(
                        instance->handle, handle, view_space, instance->next, graphics_device);
                }
                if (calibration_overlay_ready && !calibration_overlay.failed() &&
                    calibration.start(now, calibration_extent)) {
                    calibration_result = {};
                    calibration_feedback.reset();
                    calibration_visible_point.reset();
                    calibration_fixation_pose.reset();
                    calibration_last_visible = now;
                    filter.reset();
                    log("Headset gaze calibration started.");
                    return;
                }
            }
        }
        finish_calibration(CalibrationOverlayPhase::failed, "unavailable", now, false);
        play_calibration_sound(CalibrationSound::error);
        log("Headset calibration could not start. It requires a Direct3D 11 OpenXR session and a valid view.");
    }

    const XrCompositionLayerQuad* draw_calibration(const XrFrameEndInfo& frame, GazeView view, MenuPanel panel,
                                                 Clock::time_point now) {
        if (calibration.active()) {
            if (calibration_overlay.failed() || now - calibration_last_visible > std::chrono::seconds(2) ||
                (max_layers && frame.layerCount >= max_layers)) {
                finish_calibration(CalibrationOverlayPhase::failed, "unavailable", now, false);
                play_calibration_sound(CalibrationSound::error);
                log("Headset calibration could not present its OpenXR guide.");
                return nullptr;
            }
            const auto status = calibration.status(now);
            if (calibration_visible_point == status.point || status.phase == CalibrationPhase::feedback) {
                std::optional<GazeAngles> measurement;
                std::optional<XrVector3f> gaze_origin;
                if (status.phase == CalibrationPhase::sampling &&
                    now - calibration_last_visible <= std::chrono::milliseconds(200) &&
                    steady_calibration_pose(frame.displayTime)) {
                    if (const auto gaze = locate_gaze(frame.displayTime, view_space); gaze && gaze->direction.z < 0) {
                        measurement = gaze_angles(gaze->direction);
                        if (gaze->origin && valid_gaze_origin(*gaze->origin)) {
                            gaze_origin = gaze->origin;
                        }
                    }
                }
                const auto update = calibration.advance(now, measurement);
                const auto accepted = calibration.measurements().size();
                if (accepted > calibration_measurement_count) {
                    calibration_measurement_count = accepted;
                    if (const auto field = locate_field(frame.displayTime)) {
                        const auto head = calibration_fixation_pose
                            ? std::optional{calibration_fixation_pose->pose.orientation} : std::nullopt;
                        auto surface = view == GazeView::menu ? menu_surface(frame) : std::nullopt;
                        const auto orientation = view == GazeView::menu && !surface
                            ? menu_orientation(frame.displayTime) : std::nullopt;
                        calibration_projections[accepted - 1] = CalibrationProjectionContext{
                            view, *field, settings, head, std::move(surface), orientation, gaze_origin, panel};
                    }
                }
                if (update.cue == CalibrationCue::point_completed) {
                    play_calibration_sound(CalibrationSound::finish);
                } else if (update.cue == CalibrationCue::point_retried) {
                    calibration_fixation_pose.reset();
                    play_calibration_sound(CalibrationSound::error);
                } else if (update.correction && save_gaze_calibration(instance->config, *update.correction)) {
                    eye_correction = update.correction;
                    finish_calibration(CalibrationOverlayPhase::complete, "saved", now, true, update.correction);
                    play_calibration_sound(CalibrationSound::complete);
                    log("Headset gaze calibration saved.");
                } else if (update.cue == CalibrationCue::failed || update.correction) {
                    const auto failure = calibration.status(now).failure;
                    const auto outcome = update.correction ? "save_failed" :
                        failure == CalibrationFailure::poor_fit ? "poor_fit" : "insufficient_stable_samples";
                    finish_calibration(CalibrationOverlayPhase::failed, "failed", now, true,
                                        update.correction, outcome);
                    play_calibration_sound(CalibrationSound::error);
                    log(update.correction ? "Could not save headset gaze calibration." :
                                            "Headset gaze calibration failed its sample or fit checks.");
                }
            }
        }

        if (!calibrating(now) || (max_layers && frame.layerCount >= max_layers)) {
            return nullptr;
        }
        const auto status = calibration.status(now);
        auto phase = CalibrationOverlayPhase::settling;
        if (calibration_feedback) {
            phase = *calibration_feedback;
        } else if (status.phase == CalibrationPhase::sampling) {
            phase = CalibrationOverlayPhase::sampling;
        } else if (status.phase == CalibrationPhase::feedback) {
            phase = CalibrationOverlayPhase::feedback;
        }
        return calibration_overlay.draw({{calibration_extent.yaw, calibration_extent.pitch},
                                         status.point, status.progress, phase});
    }

    void calibration_frame_shown(Clock::time_point now) {
        if (calibration.active()) {
            const auto status = calibration.status(now);
            if (status.phase != CalibrationPhase::feedback) {
                if (calibration_visible_point != status.point) {
                    calibration_visible_point = status.point;
                    calibration_fixation_pose.reset();
                    calibration.restart_point(now);
                    play_calibration_sound(CalibrationSound::enter);
                } else if (now - calibration_last_visible > std::chrono::milliseconds(200)) {
                    calibration_fixation_pose.reset();
                    calibration.restart_point(now);
                }
            }
        }
        calibration_last_visible = now;
    }
};

struct Swapchain {
    std::shared_ptr<Session> session;
    std::mutex mutex;
    bool copyable{};
    bool menu_canvas{};
    uint32_t width{};
    uint32_t height{};
    uint32_t array_size{};
    bool waited{};
    bool enumerated{};
    std::deque<uint32_t> acquired;
    std::vector<XrSwapchainImageD3D11KHR> images;

    ID3D11Texture2D* image(XrSwapchain handle) {
        if (!enumerated) {
            enumerated = true;
            const auto enumerate = session->instance->enumerate_swapchain_images;
            uint32_t count{};
            if (XR_SUCCEEDED(enumerate(handle, 0, &count, nullptr)) && count && count <= 64) {
                images.resize(count, xr_struct<XrSwapchainImageD3D11KHR>(XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR));
                if (XR_FAILED(enumerate(handle, count, &count,
                                        reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()))) ||
                    count != images.size()) {
                    images.clear();
                }
            }
        }
        const auto index = acquired.front();
        return index < images.size() ? images[index].texture : nullptr;
    }
};

std::mutex registry_mutex;
std::unordered_map<XrInstance, std::shared_ptr<Instance>> instances;
std::unordered_map<XrSession, std::shared_ptr<Session>> sessions;
std::unordered_map<XrSwapchain, std::shared_ptr<Swapchain>> swapchains;
std::atomic<PFN_xrGetInstanceProcAddr> global_next{};

template <typename Key, typename Value>
std::shared_ptr<Value> lookup(const std::unordered_map<Key, std::shared_ptr<Value>>& map, Key key) {
    std::lock_guard lock(registry_mutex);
    const auto found = map.find(key);
    return found != map.end() ? found->second : nullptr;
}

bool menu_canvas(XrSession session, const XrSwapchainSubImage& image, bool loadout) {
    const auto chain = lookup(swapchains, image.swapchain);
    if (!chain || chain->session->handle != session || !chain->menu_canvas || image.imageArrayIndex >= chain->array_size) {
        return false;
    }
    const auto& [offset, extent] = image.imageRect;
    return offset.x >= 0 && offset.y >= 0 && extent.width >= (loadout ? 256 : 512) &&
           extent.height >= (loadout ? 160 : 256) &&
           static_cast<uint64_t>(offset.x) + extent.width <= chain->width &&
           static_cast<uint64_t>(offset.y) + extent.height <= chain->height;
}

XRAPI_ATTR XrResult XRAPI_CALL destroy_instance(XrInstance handle) {
    const auto instance = lookup(instances, handle);
    if (!instance) {
        return XR_ERROR_HANDLE_INVALID;
    }
    // Instance destruction implicitly destroys any sessions the application still owns.
    {
        std::lock_guard lock(registry_mutex);
        for (const auto& [session_handle, session] : sessions) {
            if (session->instance == instance) {
                if (session->calibration.active()) {
                    session->finish_calibration(CalibrationOverlayPhase::cancelled, "cancelled", Clock::now(), false);
                }
                session->calibration_overlay.reset();
                session->calibration_overlay_ready = false;
                session->request_cockpit_view(false);
                session->snap_overlay.reset();
                session->snap_overlay_ready = false;
                session->depth_frames.reset();
                session->depth_debug_overlay.reset();
                session->depth_debug_overlay_ready = false;
                session->menu_debug_overlay.reset();
                session->menu_debug_overlay_ready = false;
            }
        }
    }
    const auto result = instance->destroy(handle);
    if (XR_SUCCEEDED(result)) {
        if (instance->telemetry) {
            instance->telemetry->stop();
        }
        std::lock_guard lock(registry_mutex);
        std::erase_if(swapchains, [&](const auto& entry) { return entry.second->session->instance == instance; });
        std::erase_if(sessions, [&](const auto& entry) { return entry.second->instance == instance; });
        instances.erase(handle);
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL create_session(XrInstance handle, const XrSessionCreateInfo* info,
                                             XrSession* output) {
    const auto instance = lookup(instances, handle);
    if (!instance) {
        return XR_ERROR_HANDLE_INVALID;
    }
    const auto result = instance->create_session(handle, info, output);
    if (XR_SUCCEEDED(result)) {
        try {
            // Some layers create a probe instance and leave it alive. Start only for a real session.
            instance->start_telemetry();
            auto session = std::make_shared<Session>(instance, *output);
            {
                std::lock_guard lock(registry_mutex);
                sessions.emplace(*output, session);
            }
            std::lock_guard lock(session->mutex);
            try {
                session->prepare(info->systemId, d3d11_device(*info));
            } catch (...) {
                session->release_tracker();
                log("Eye tracking initialization failed.");
            }
            session->publish(TelemetryStatus::inactive);
        } catch (...) {
            instance->destroy_session(*output);
            *output = XR_NULL_HANDLE;
            return XR_ERROR_OUT_OF_MEMORY;
        }
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL destroy_session(XrSession handle) {
    const auto session = lookup(sessions, handle);
    if (!session) {
        return XR_ERROR_HANDLE_INVALID;
    }
    std::lock_guard lock(session->mutex);
    session->release_tracker();
    const auto result = session->instance->destroy_session(handle);
    if (XR_SUCCEEDED(result)) {
        if (session->instance->telemetry) {
            TelemetrySnapshot snapshot;
            if (!session->instance->ext_enabled && !session->instance->fb_enabled) {
                snapshot.status = TelemetryStatus::unsupported;
            }
            session->instance->telemetry->publish(snapshot);
        }
        std::lock_guard registry_lock(registry_mutex);
        std::erase_if(swapchains, [&](const auto& entry) { return entry.second->session == session; });
        sessions.erase(handle);
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL create_swapchain(XrSession handle, const XrSwapchainCreateInfo* info,
                                               XrSwapchain* output) {
    const auto session = lookup(sessions, handle);
    if (!session) {
        return XR_ERROR_HANDLE_INVALID;
    }
    const auto result = session->instance->create_swapchain(handle, info, output);
    if (XR_SUCCEEDED(result) && output && *output) {
        try {
            auto swapchain = std::make_shared<Swapchain>();
            swapchain->session = session;
            if (info) {
                swapchain->width = info->width;
                swapchain->height = info->height;
                swapchain->array_size = info->arraySize;
                swapchain->menu_canvas = info->faceCount == 1 &&
                                         !(info->usageFlags & XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) &&
                                         !(info->createFlags & (XR_SWAPCHAIN_CREATE_PROTECTED_CONTENT_BIT |
                                                                XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT));
            }
            swapchain->copyable = session->graphics_device && info && info->faceCount == 1 && info->sampleCount == 1 &&
                                  (info->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) &&
                                  !(info->createFlags & (XR_SWAPCHAIN_CREATE_PROTECTED_CONTENT_BIT |
                                                         XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT));
            std::lock_guard lock(registry_mutex);
            swapchains.emplace(*output, std::move(swapchain));
        } catch (...) {
            session->instance->destroy_swapchain(*output);
            *output = XR_NULL_HANDLE;
            return XR_ERROR_OUT_OF_MEMORY;
        }
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL destroy_swapchain(XrSwapchain handle) {
    const auto swapchain = lookup(swapchains, handle);
    if (!swapchain) {
        return XR_ERROR_HANDLE_INVALID;
    }
    auto& session = *swapchain->session;
    const auto result = session.instance->destroy_swapchain(handle);
    if (XR_SUCCEEDED(result)) {
        {
            std::lock_guard lock(session.mutex);
            session.depth_frames.discard(handle);
            session.snap_registration_frames.discard(handle);
        }
        std::lock_guard lock(registry_mutex);
        swapchains.erase(handle);
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL acquire_swapchain_image(XrSwapchain handle, const XrSwapchainImageAcquireInfo* info,
                                                      uint32_t* index) {
    const auto swapchain = lookup(swapchains, handle);
    if (!swapchain) {
        return XR_ERROR_HANDLE_INVALID;
    }
    std::lock_guard lock(swapchain->mutex);
    const auto result = swapchain->session->instance->acquire_swapchain_image(handle, info, index);
    if (swapchain->copyable && XR_SUCCEEDED(result) && index) {
        try {
            swapchain->acquired.push_back(*index);
        } catch (...) {
            // Leave game rendering alone if we cannot track image ownership.
            swapchain->copyable = false;
        }
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL wait_swapchain_image(XrSwapchain handle, const XrSwapchainImageWaitInfo* info) {
    const auto swapchain = lookup(swapchains, handle);
    if (!swapchain) {
        return XR_ERROR_HANDLE_INVALID;
    }
    std::lock_guard lock(swapchain->mutex);
    const auto result = swapchain->session->instance->wait_swapchain_image(handle, info);
    if (result == XR_SUCCESS) {
        swapchain->waited = swapchain->copyable;
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL release_swapchain_image(XrSwapchain handle, const XrSwapchainImageReleaseInfo* info) {
    const auto swapchain = lookup(swapchains, handle);
    if (!swapchain) {
        return XR_ERROR_HANDLE_INVALID;
    }
    std::lock_guard lock(swapchain->mutex);
    auto& session = *swapchain->session;
    bool copied{};
    if (swapchain->copyable && swapchain->waited && !swapchain->acquired.empty()) {
        try {
            std::lock_guard session_lock(session.mutex);
            if (session.depth_frames.wants(handle) || session.snap_registration_frames.wants(handle)) {
                // Copy while the application still owns the image. The runtime may use it after release.
                const auto image = swapchain->image(handle);
                session.depth_frames.capture(session.graphics_device, handle, image);
                session.snap_registration_frames.capture(session.graphics_device, handle, image);
                copied = true;
            }
        } catch (...) {
            std::lock_guard session_lock(session.mutex);
            session.depth_frames.discard(handle);
            session.snap_registration_frames.discard(handle);
        }
    }
    const auto result = session.instance->release_swapchain_image(handle, info);
    if (XR_SUCCEEDED(result)) {
        if (!swapchain->acquired.empty()) {
            swapchain->acquired.pop_front();
        }
        swapchain->waited = false;
    } else if (copied) {
        std::lock_guard session_lock(session.mutex);
        session.depth_frames.discard(handle);
        session.snap_registration_frames.discard(handle);
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL begin_session(XrSession handle, const XrSessionBeginInfo* info) {
    const auto session = lookup(sessions, handle);
    if (!session) {
        return XR_ERROR_HANDLE_INVALID;
    }
    const auto result = session->instance->begin_session(handle, info);
    if (XR_SUCCEEDED(result)) {
        std::lock_guard lock(session->mutex);
        session->view_type = info->primaryViewConfigurationType;
        session->running = true;
        session->tried_fallback_attach = false;
        session->filter.reset();
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL end_session(XrSession handle) {
    const auto session = lookup(sessions, handle);
    if (!session) {
        return XR_ERROR_HANDLE_INVALID;
    }
    const auto result = session->instance->end_session(handle);
    if (XR_SUCCEEDED(result)) {
        std::lock_guard lock(session->mutex);
        session->running = false;
        session->focused = false;
        session->request_cockpit_view(false);
        session->app_layers_present.reset();
        session->last_end_frame_result.reset();
        log("DCS_EYES_XR session ended");
        session->filter.reset();
        session->menu_heading = {};
        session->head_origin_change.reset();
        if (session->calibration.active()) {
            session->finish_calibration(CalibrationOverlayPhase::cancelled, "cancelled", Clock::now(), false);
        }
        session->calibration_feedback.reset();
        if (session->input) {
            session->input->reset();
        }
        session->publish(TelemetryStatus::inactive);
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL poll_event(XrInstance handle, XrEventDataBuffer* event) {
    const auto instance = lookup(instances, handle);
    if (!instance) {
        return XR_ERROR_HANDLE_INVALID;
    }
    const auto result = instance->poll_event(handle, event);
    if (result == XR_SUCCESS && event->type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
        const auto& change = *reinterpret_cast<const XrEventDataSessionStateChanged*>(event);
        if (const auto session = lookup(sessions, change.session)) {
            std::lock_guard lock(session->mutex);
            session->focused = change.state == XR_SESSION_STATE_FOCUSED;
            log("DCS_EYES_XR session_state=" + std::to_string(change.state));
            if (!session->focused && session->input) {
                session->request_cockpit_view(false);
                session->filter.reset();
                session->input->update(false, std::nullopt);
                if (session->calibration.active()) {
                    session->finish_calibration(CalibrationOverlayPhase::cancelled, "cancelled", Clock::now(), false);
                }
            }
            if (!session->focused) {
                session->publish(TelemetryStatus::inactive);
            }
        }
    } else if (result == XR_SUCCESS && event->type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
        const auto& change = *reinterpret_cast<const XrEventDataReferenceSpaceChangePending*>(event);
        if (change.referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL) {
            if (const auto session = lookup(sessions, change.session)) {
                std::lock_guard lock(session->mutex);
                session->head_origin_change = LocalOriginChange{change.changeTime,
                    change.poseValid ? std::optional{change.poseInPreviousSpace} : std::nullopt};
            }
        }
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL suggest_bindings(XrInstance handle,
                                             const XrInteractionProfileSuggestedBinding* info) {
    const auto instance = lookup(instances, handle);
    if (!instance) {
        return XR_ERROR_HANDLE_INVALID;
    }
    if (!info || info->type != XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING ||
        instance->profile == XR_NULL_PATH || info->interactionProfile != instance->profile ||
        !info->countSuggestedBindings || !info->suggestedBindings) {
        return instance->suggest(handle, info);
    }
    try {
        std::lock_guard lock(instance->action_mutex);
        std::vector bindings(info->suggestedBindings,
                             info->suggestedBindings + info->countSuggestedBindings);
        auto result = XR_ERROR_RUNTIME_FAILURE;
        if (instance->gaze_action != XR_NULL_HANDLE) {
            bindings.push_back({instance->gaze_action, instance->pose_path});
            auto combined = *info;
            combined.countSuggestedBindings = static_cast<uint32_t>(bindings.size());
            combined.suggestedBindings = bindings.data();
            result = instance->suggest(handle, &combined);
            bindings.pop_back();
        }
        if (XR_FAILED(result)) {
            result = instance->suggest(handle, info);
        }
        if (XR_SUCCEEDED(result)) {
            instance->app_bindings = std::move(bindings);
        }
        return result;
    } catch (...) {
        return instance->suggest(handle, info);
    }
}

XRAPI_ATTR XrResult XRAPI_CALL attach_sets(XrSession handle,
                                         const XrSessionActionSetsAttachInfo* info) {
    const auto session = lookup(sessions, handle);
    if (!session) {
        return XR_ERROR_HANDLE_INVALID;
    }
    const auto& instance = *session->instance;
    std::lock_guard lock(session->mutex);
    if (session->gaze_space != XR_NULL_HANDLE && !session->attached && info &&
        info->type == XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO &&
        (!info->countActionSets || info->actionSets)) {
        try {
            std::vector<XrActionSet> sets;
            if (info->countActionSets) {
                sets.assign(info->actionSets, info->actionSets + info->countActionSets);
            }
            sets.push_back(instance.action_set);
            auto combined = *info;
            combined.countActionSets = static_cast<uint32_t>(sets.size());
            combined.actionSets = sets.data();
            const auto result = instance.attach(handle, &combined);
            if (XR_SUCCEEDED(result)) {
                session->attached = true;
                session->gaze_attached = true;
                return result;
            }
        } catch (...) {
            log("Could not append the DCS Eyes action set.");
        }
    }
    const auto result = instance.attach(handle, info);
    if (XR_SUCCEEDED(result)) {
        session->attached = true;
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL sync_actions(XrSession handle, const XrActionsSyncInfo* info) {
    const auto session = lookup(sessions, handle);
    if (!session) {
        return XR_ERROR_HANDLE_INVALID;
    }
    const auto& instance = *session->instance;
    std::lock_guard lock(session->mutex);
    if (session->gaze_attached && info && info->type == XR_TYPE_ACTIONS_SYNC_INFO &&
        (!info->countActiveActionSets || info->activeActionSets)) {
        try {
            std::vector<XrActiveActionSet> sets;
            if (info->countActiveActionSets) {
                sets.assign(info->activeActionSets, info->activeActionSets + info->countActiveActionSets);
            }
            sets.push_back({instance.action_set, XR_NULL_PATH});
            auto combined = *info;
            combined.countActiveActionSets = static_cast<uint32_t>(sets.size());
            combined.activeActionSets = sets.data();
            const auto result = instance.sync(handle, &combined);
            if (result == XR_SUCCESS) {
                session->application_sync = true;
            }
            if (XR_SUCCEEDED(result)) {
                return result;
            }
            if (!session->logged_merge_failure) {
                log("Could not synchronize gaze with DCS's action sets. Retrying with DCS's sets.");
                session->logged_merge_failure = true;
            }
        } catch (...) {
            log("Could not append the DCS Eyes active action set.");
        }
    }
    const auto result = instance.sync(handle, info);
    if (result == XR_SUCCESS) {
        session->application_sync = true;
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL end_frame(XrSession handle, const XrFrameEndInfo* info) {
    const auto session = lookup(sessions, handle);
    if (!session) {
        return XR_ERROR_HANDLE_INVALID;
    }
    const auto& telemetry = session->instance->telemetry;
    const bool preview = telemetry && telemetry->connected();
    const bool recording = telemetry && telemetry->recording();
    FrameGaze gaze;
    std::optional<HeadMouseSample> head_mouse;
    XrFrameEndInfo augmented_frame{};
    std::vector<const XrCompositionLayerBaseHeader*> layers;
    const auto* submission = info;
    bool calibration_submitted{}, depth_submitted{}, snap_submitted{}, menu_debug_submitted{};
    const auto append_overlay = [&](const XrCompositionLayerQuad* layer, bool& submitted) {
        if (layer) {
            if (layers.empty() && info->layerCount) {
                layers.assign(info->layers, info->layers + info->layerCount);
            }
            layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(layer));
            augmented_frame = *info;
            augmented_frame.layerCount = static_cast<uint32_t>(layers.size());
            augmented_frame.layers = layers.data();
            submission = &augmented_frame;
            submitted = true;
        }
    };
    try {
        std::lock_guard lock(session->mutex);
        if (session->input) {
            refresh_cockpit_catalog(session->instance->config.parent_path(), log);
            session->reload_config();
            const auto now = Clock::now();
            bool sampled_gaze{};
            bool sampling_cockpit_view{};
            bool depth_debug{}, snap_debug{};
            if (session->running && info && info->type == XR_TYPE_FRAME_END_INFO) {
                const bool has_layers = info->layers && info->layerCount > 0;
                if (session->app_layers_present != has_layers) {
                    session->app_layers_present = has_layers;
                    log(has_layers ? "DCS_EYES_XR application layers present" : "DCS_EYES_XR application submitted no layers");
                }
            }
            if (session->calibration.active() &&
                (recording || !session->running || !session->focused || !session->input->focused())) {
                session->finish_calibration(CalibrationOverlayPhase::cancelled, "cancelled", now, false);
            }
            const bool frame_ready = session->running && session->focused && info &&
                                     info->type == XR_TYPE_FRAME_END_INFO && (!info->layerCount || info->layers);
            const auto screen = dcs_screen.load(std::memory_order_relaxed);
            const bool menu_hook = screen == DcsScreen::main || screen == DcsScreen::pause;
            const bool loadout_hook = dcs_loadout_visible.load(std::memory_order_relaxed);
            const bool override_held = session->input->menu_override_active();
            const auto mission_changes = dcs_mission_changes.load(std::memory_order_relaxed);
            if (screen == DcsScreen::main || mission_changes != session->mission_changes) {
                session->map_shortcut_active = false;
            }
            session->mission_changes = mission_changes;
            auto panel = MenuPanel::main;
            if (loadout_hook) {
                panel = MenuPanel::loadout;
            } else if (screen == DcsScreen::pause) {
                panel = MenuPanel::pause;
            } else if (screen != DcsScreen::main) {
                if (session->map_shortcut_active) {
                    panel = MenuPanel::map;
                } else if (override_held) {
                    panel = MenuPanel::loadout;
                }
            }
            std::optional<MenuSurfaceDebug> menu_debug;
            if (frame_ready && info->displayTime > 0 && session->settings.show_menu_surfaces_in_vr &&
                !session->calibrating(now) && !session->menu_debug_overlay_disabled) {
                // Inspect DCS's frame before adding any of our own overlays.
                menu_debug = inspect_menu_layers(*info);
                menu_debug->menu_hook = menu_hook;
                menu_debug->loadout_hook = loadout_hook;
                menu_debug->override_held = override_held;
                menu_debug->map_shortcut_active = session->map_shortcut_active;
            }
            if (frame_ready && info->layerCount) {
                gaze.view = gaze_view(*info, panel != MenuPanel::main || menu_hook);
                const bool recentered = session->head_origin_change &&
                                        info->displayTime >= session->head_origin_change->time;
                if (recentered) {
                    const auto new_origin = session->head_origin_change->new_in_previous;
                    session->menu_heading.rebase(new_origin ? std::optional{new_origin->orientation} : std::nullopt);
                    session->head_origin_change.reset();
                    session->depth_frames.reset();
                    if (new_origin) {
                        session->snap_holdover.rebase_reference(*new_origin);
                    } else {
                        session->snap_holdover.forget_reference();
                    }
                    session->request_cockpit_view(false);
                    log(new_origin ? "DCS_EYES_XR LOCAL origin rebased" : "DCS_EYES_XR LOCAL origin continuity unavailable");
                    session->filter.reset();
                    session->calibration_fixation_pose.reset();
                    session->calibration.restart_point(now);
                }
                session->observe_menu_heading(info->displayTime);
                if (session->calibrating(now)) {
                    if (info->layers && info->displayTime > 0 && session->input->focused()) {
                        append_overlay(session->draw_calibration(*info, *gaze.view, panel, now), calibration_submitted);
                    }
                } else if (info->displayTime > 0) {
                    const bool in_cockpit = gaze.view == GazeView::cockpit;
                    depth_debug = session->settings.show_cockpit_depth_in_vr && in_cockpit;
                    snap_debug = session->settings.show_cockpit_snap_in_vr && in_cockpit && !recording;
                    const bool cockpit_view_needed = in_cockpit && !recording &&
                        (session->cockpit_snap_enabled() || snap_debug);
                    const bool waiting_for_recenter = cockpit_view_needed && session->snap_holdover.waiting_for_recenter(now);
                    sampling_cockpit_view = cockpit_view_needed && !waiting_for_recenter;
                    session->request_cockpit_view(sampling_cockpit_view);
                    // Wait for DCS to attach its controls unless a gaze or VR debug feature needs tracking now.
                    const bool reading_gaze = session->gaze_attached || session->tracker_fb != XR_NULL_HANDLE ||
                        session->input->enabled() || depth_debug || snap_debug || menu_debug.has_value();
                    if (reading_gaze && session->tracking_available()) {
                        gaze = session->sample_gaze(*info, *gaze.view, now, panel, menu_debug ? &*menu_debug : nullptr);
                        sampled_gaze = true;
                    } else if (sampling_cockpit_view) {
                        session->apply_cockpit_snap(*info, gaze, std::nullopt);
                    }
                    if (waiting_for_recenter && gaze.view == GazeView::cockpit) {
                        gaze.snap_state = "waiting";
                        gaze.snap_issue = "Waiting for the cockpit camera after VR recentering.";
                    }
                    session->snap_projection_frames = gaze.snap_projection
                        ? std::min(session->snap_projection_frames + 1, 3u) : 0;
                    if (!recording && !recentered && session->input->head_mouse_active()) {
                        head_mouse = session->sample_head_mouse(info->displayTime, *gaze.view);
                    }
                }
            }
            if (menu_debug) {
                append_overlay(session->draw_menu_debug(*submission, *menu_debug, gaze), menu_debug_submitted);
            }
            if (depth_debug) {
                append_overlay(session->draw_depth_debug(*submission, gaze), depth_submitted);
            }
            if (snap_debug) {
                for (const auto& marker : session->draw_snap_debug(*submission, gaze)) {
                    append_overlay(&marker, snap_submitted);
                }
            }
            if (!sampled_gaze) {
                session->depth_frames.reset();
                session->snap_registration_frames.reset();
            }
            if (!sampling_cockpit_view) {
                session->request_cockpit_view(false);
            }
        }
    } catch (...) {
        log("Could not read the gaze pose.");
    }
    const auto result = session->instance->end_frame(handle, submission);
    try {
        std::lock_guard lock(session->mutex);
        if (session->input) {
            if (session->last_end_frame_result != result && (result != XR_SUCCESS || session->last_end_frame_result)) {
                log("DCS_EYES_XR end_frame_result=" + std::to_string(result) +
                    " snap_overlay=" + std::to_string(snap_submitted) + " depth_overlay=" + std::to_string(depth_submitted) +
                    " menu_debug_overlay=" + std::to_string(menu_debug_submitted));
            }
            session->last_end_frame_result = result;
            const auto now = Clock::now();
            const bool interactive = result == XR_SUCCESS && session->running && session->focused;
            if (!interactive) {
                session->depth_frames.reset();
                session->request_cockpit_view(false);
            }
            if (calibration_submitted) {
                if (interactive) {
                    session->calibration_frame_shown(now);
                } else if (session->calibration.active()) {
                    session->finish_calibration(CalibrationOverlayPhase::failed, "unavailable", now, false);
                    log("OpenXR rejected the headset calibration guide.");
                }
            } else if ((depth_submitted || snap_submitted || menu_debug_submitted) &&
                       (result == XR_ERROR_LAYER_INVALID || result == XR_ERROR_LAYER_LIMIT_EXCEEDED ||
                        result == XR_ERROR_SWAPCHAIN_RECT_INVALID || result == XR_ERROR_POSE_INVALID)) {
                if (depth_submitted) {
                    session->depth_debug_overlay_disabled = true;
                    log("OpenXR rejected the VR depth readout.");
                }
                if (snap_submitted) {
                    session->snap_overlay_disabled = true;
                    log("OpenXR rejected the VR cockpit snapping overlay.");
                }
                if (menu_debug_submitted) {
                    session->menu_debug_overlay_disabled = true;
                    log("OpenXR rejected the VR menu surface diagnostics.");
                }
            }
            std::optional<CursorPosition> cursor;
            const float smoothing = gaze.snap_picked ? 0.0f : session->settings.smooth_milliseconds;
            if (interactive && gaze.target) {
                if (session->filtered_view != gaze.view || session->filtered_menu_mapping != gaze.menu_mapping) {
                    session->filter.reset();
                    session->filtered_view = gaze.view;
                    session->filtered_menu_mapping = gaze.menu_mapping;
                }
                cursor = session->filter.update(*gaze.target, info->displayTime, smoothing);
            } else {
                session->filter.reset();
            }
            const bool was_enabled = session->input->enabled();
            const bool recording_now = telemetry && telemetry->recording();
            session->input->update(interactive && !recording_now, was_enabled ? cursor : gaze.target,
                                   session->calibrating(now), head_mouse);
            if (const auto shortcut = session->input->take_panel_shortcut(); shortcut && !session->calibrating(now)) {
                session->apply_panel_shortcut(*shortcut, dcs_screen.load(std::memory_order_relaxed));
            }
            if (session->input->take_menu_recenter_request()) {
                session->menu_heading.request_recenter();
                session->snap_holdover.begin_recenter();
                session->request_cockpit_view(false);
                if (info && info->type == XR_TYPE_FRAME_END_INFO) {
                    session->observe_menu_heading(info->displayTime);
                }
                session->filter.reset();
                session->depth_frames.reset();
                log("DCS Eyes menu heading recenter requested.");
                if (gaze.view == GazeView::cockpit && (session->cockpit_snap_enabled() || session->settings.show_cockpit_snap_in_vr)) {
                    log("DCS_EYES_SNAP Refreshing the cockpit registration after VR recentering.");
                }
            }
            if (!session->input->menu_recenter_held()) {
                session->snap_holdover.release_recenter(now);
            }
            if (session->calibration.active() &&
                (!session->input->focused() || !session->input->gaze_latched())) {
                session->finish_calibration(CalibrationOverlayPhase::cancelled, "cancelled", now,
                                            interactive && session->input->focused());
            }
            if (session->input->take_calibration_request()) {
                const auto time = info && info->type == XR_TYPE_FRAME_END_INFO ? info->displayTime : 0;
                session->start_calibration(time, now);
            }
            if (!was_enabled && session->input->enabled()) {
                // Start from the current gaze target even if the preview was already smoothing.
                session->filter.reset();
                if (gaze.target) {
                    cursor = session->filter.update(*gaze.target, info->displayTime, smoothing);
                }
            }
            if (preview) {
                if (interactive) {
                    session->publish(gaze.angles ? TelemetryStatus::tracking : TelemetryStatus::no_gaze,
                                    gaze, cursor);
                } else {
                    session->publish(TelemetryStatus::inactive);
                }
            }
        }
    } catch (...) {
        log("Could not update mouse input.");
    }
    return result;
}

XRAPI_ATTR XrResult XRAPI_CALL get_instance_proc_addr(XrInstance handle, const char* name,
                                                     PFN_xrVoidFunction* function) {
    if (!name || !function) {
        return XR_ERROR_VALIDATION_FAILURE;
    }
    *function = nullptr;
    const std::string_view command(name);
    if (command == "xrGetInstanceProcAddr") {
        *function = reinterpret_cast<PFN_xrVoidFunction>(get_instance_proc_addr);
        return XR_SUCCESS;
    }
    if (handle == XR_NULL_HANDLE) {
        const auto next = global_next.load();
        return next ? next(handle, name, function) : XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    const auto instance = lookup(instances, handle);
    if (!instance) {
        return XR_ERROR_HANDLE_INVALID;
    }
#define INTERCEPT(command_name, next_member, hook) \
    if (command == #command_name && instance->next_member) { \
        *function = reinterpret_cast<PFN_xrVoidFunction>(hook); \
        return XR_SUCCESS; \
    }
    INTERCEPT(xrDestroyInstance, destroy, destroy_instance)
    INTERCEPT(xrCreateSession, create_session, create_session)
    INTERCEPT(xrDestroySession, destroy_session, destroy_session)
    INTERCEPT(xrBeginSession, begin_session, begin_session)
    INTERCEPT(xrEndSession, end_session, end_session)
    INTERCEPT(xrPollEvent, poll_event, poll_event)
    INTERCEPT(xrEndFrame, end_frame, end_frame)
    INTERCEPT(xrSuggestInteractionProfileBindings, suggest, suggest_bindings)
    INTERCEPT(xrAttachSessionActionSets, attach, attach_sets)
    INTERCEPT(xrSyncActions, sync, sync_actions)
    if (instance->stereo_capture_supported()) {
        INTERCEPT(xrCreateSwapchain, create_swapchain, create_swapchain)
        INTERCEPT(xrDestroySwapchain, destroy_swapchain, destroy_swapchain)
        INTERCEPT(xrAcquireSwapchainImage, acquire_swapchain_image, acquire_swapchain_image)
        INTERCEPT(xrWaitSwapchainImage, wait_swapchain_image, wait_swapchain_image)
        INTERCEPT(xrReleaseSwapchainImage, release_swapchain_image, release_swapchain_image)
    }
#undef INTERCEPT
    return instance->next(handle, name, function);
}

std::vector<XrExtensionProperties> enumerate_extensions(PFN_xrGetInstanceProcAddr next) {
    if (!next) {
        return {};
    }
    const auto enumerate = resolve<PFN_xrEnumerateInstanceExtensionProperties>(
        next, XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties");
    uint32_t count{};
    if (!enumerate || XR_FAILED(enumerate(nullptr, 0, &count, nullptr)) || !count) {
        return {};
    }
    std::vector extensions(count, xr_struct<XrExtensionProperties>(XR_TYPE_EXTENSION_PROPERTIES));
    if (XR_FAILED(enumerate(nullptr, count, &count, extensions.data()))) {
        return {};
    }
    extensions.resize(count);
    return extensions;
}

std::vector<XrExtensionProperties> available_extensions(const XrApiLayerNextInfo& next) {
    // Some lower layers cannot forward this global query before instance creation.
    // Query the loader's terminal dispatch as well to discover native runtime extensions.
    auto extensions = enumerate_extensions(next.nextGetInstanceProcAddr);
    if (next.next) {
        const auto* terminal = next.next;
        while (terminal->next) {
            terminal = terminal->next;
        }
        auto native = enumerate_extensions(terminal->nextGetInstanceProcAddr);
        extensions.insert(extensions.end(), native.begin(), native.end());
    }
    return extensions;
}

XRAPI_ATTR XrResult XRAPI_CALL create_api_layer_instance(const XrInstanceCreateInfo* info,
                                                        const XrApiLayerCreateInfo* layer_info,
                                                        XrInstance* output) {
    if (!info || !layer_info || !output || !layer_info->nextInfo ||
        !layer_info->nextInfo->nextGetInstanceProcAddr || !layer_info->nextInfo->nextCreateApiLayerInstance) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }
    const auto& next = *layer_info->nextInfo;
    auto chain = *layer_info;
    chain.nextInfo = next.next;
    global_next.store(next.nextGetInstanceProcAddr);
    try {
        auto instance = std::make_shared<Instance>();
        instance->next = next.nextGetInstanceProcAddr;
        auto create_info = *info;
        std::vector<const char*> extension_names;
        std::size_t original_count{};
        if (_wcsicmp(module_path(nullptr).filename().c_str(), L"DCS.exe") == 0) {
            const auto& directory = layer_directory();
            if (!directory.empty()) {
                instance->config = directory / L"dcs-eyes.ini";
                log("DCS Eyes loaded in DCS.exe.");
                log("DCS Eyes settings file: " + utf8_path(instance->config));
                if (info->enabledExtensionNames && info->enabledExtensionCount) {
                    extension_names.assign(info->enabledExtensionNames,
                                           info->enabledExtensionNames + info->enabledExtensionCount);
                }
                original_count = extension_names.size();
                const auto available = available_extensions(next);
                const auto enable = [&](const char* name) {
                    if (std::ranges::any_of(extension_names, [&](const char* current) {
                            return current && std::strcmp(current, name) == 0;
                        })) {
                        return true;
                    }
                    if (std::ranges::any_of(available, [&](const XrExtensionProperties& property) {
                            return std::strcmp(property.extensionName, name) == 0;
                        })) {
                        extension_names.push_back(name);
                        return true;
                    }
                    return false;
                };
                instance->ext_enabled = enable(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
                instance->fb_enabled = enable(XR_FB_EYE_TRACKING_SOCIAL_EXTENSION_NAME);
                instance->counter_time_enabled = enable(XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME);
                if (!instance->ext_enabled && !instance->fb_enabled) {
                    log("OpenXR does not expose XR_EXT_eye_gaze_interaction or XR_FB_eye_tracking_social.");
                }
            }
        }
        const bool added_extensions = extension_names.size() > original_count;
        if (added_extensions) {
            create_info.enabledExtensionCount = static_cast<uint32_t>(extension_names.size());
            create_info.enabledExtensionNames = extension_names.data();
        }
        auto result = next.nextCreateApiLayerInstance(&create_info, &chain, output);
        if (result == XR_ERROR_EXTENSION_NOT_PRESENT && extension_names.size() > original_count &&
            std::strcmp(extension_names.back(), XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME) == 0) {
            extension_names.pop_back();
            instance->counter_time_enabled = false;
            create_info.enabledExtensionCount = static_cast<uint32_t>(extension_names.size());
            result = next.nextCreateApiLayerInstance(&create_info, &chain, output);
        }
        if (result == XR_ERROR_EXTENSION_NOT_PRESENT && extension_names.size() > original_count) {
            log("OpenXR rejected the added eye tracking extensions. Retrying with DCS's extensions.");
            extension_names.resize(original_count);
            instance->ext_enabled = std::ranges::any_of(extension_names, [](const char* name) {
                return name && std::strcmp(name, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME) == 0;
            });
            instance->fb_enabled = std::ranges::any_of(extension_names, [](const char* name) {
                return name && std::strcmp(name, XR_FB_EYE_TRACKING_SOCIAL_EXTENSION_NAME) == 0;
            });
            instance->counter_time_enabled = std::ranges::any_of(extension_names, [](const char* name) {
                return name && std::strcmp(name, XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME) == 0;
            });
            result = next.nextCreateApiLayerInstance(info, &chain, output);
        }
        if (XR_SUCCEEDED(result)) {
            instance->handle = *output;
            instance->load_dispatch();
            try {
                std::lock_guard lock(registry_mutex);
                instances.emplace(*output, instance);
            } catch (...) {
                if (instance->destroy) {
                    instance->destroy(*output);
                }
                *output = XR_NULL_HANDLE;
                return XR_ERROR_OUT_OF_MEMORY;
            }
        }
        return result;
    } catch (...) {
        return XR_ERROR_OUT_OF_MEMORY;
    }
}

} // namespace

void start_cockpit_scan(std::string_view profile) {
    const auto game = module_path(nullptr);
    if (_wcsicmp(game.filename().c_str(), L"DCS.exe") != 0) {
        return;
    }
    static std::atomic_flag launched;
    if (launched.test_and_set(std::memory_order_relaxed)) {
        return;
    }
    const auto& directory = layer_directory();
    if (directory.empty()) {
        return;
    }

    const auto quote = [](std::wstring_view value) {
        std::wstring argument{L"\""};
        std::size_t backslashes{};
        for (const auto ch : value) {
            if (ch == L'\\') {
                ++backslashes;
                continue;
            }
            argument.append(ch == L'"' ? 2 * backslashes + 1 : backslashes, L'\\');
            argument += ch;
            backslashes = 0;
        }
        argument.append(2 * backslashes, L'\\');
        argument += L'"';
        return argument;
    };
    const auto helper = directory / L"dcs-eyes-exporter.exe";
    const auto dcs = game.parent_path().parent_path();
    const auto lua_path = [](std::string_view value) {
        const auto size = static_cast<int>(value.size());
        UINT page = CP_UTF8;
        auto length = MultiByteToWideChar(page, MB_ERR_INVALID_CHARS, value.data(), size, nullptr, 0);
        if (!length) {
            page = CP_ACP;
            length = MultiByteToWideChar(page, 0, value.data(), size, nullptr, 0);
        }
        std::wstring wide(static_cast<std::size_t>(length), L'\0');
        MultiByteToWideChar(page, 0, value.data(), size, wide.data(), length);
        return wide;
    };
    auto command = quote(helper.native()) + L" --scan-cockpits" +
        L" --catalog-directory " + quote(directory.native()) + L" --dcs " + quote(dcs.native());
    if (!profile.empty() && profile.find('\0') == profile.npos) {
        const std::filesystem::path saved_games = lua_path(profile);
        if (saved_games.is_absolute()) {
            command += L" --profile " + quote(saved_games.native());
        }
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (CreateProcessW(helper.c_str(), command.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                       nullptr, directory.c_str(), &startup, &process)) {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        log("DCS Eyes startup cockpit scan started.");
    } else {
        const auto error = GetLastError();
        log("DCS Eyes startup cockpit scan could not start. Windows error " + std::to_string(error) + ".");
    }
}

} // namespace dcs_eyes

// The Saved Games GameGUI hook loads these as zero-result Lua C functions.
extern "C" __declspec(dllexport) int __cdecl dcs_eyes_show_menu(void*) noexcept {
    using namespace dcs_eyes;
    if (dcs_screen.exchange(DcsScreen::main, std::memory_order_relaxed) != DcsScreen::main) {
        log("DCS_EYES_VIEW hook selected main menu");
    }
    dcs_loadout_visible.store(false, std::memory_order_relaxed);
    return 0;
}

extern "C" __declspec(dllexport) int __cdecl dcs_eyes_show_pause(void*) noexcept {
    using namespace dcs_eyes;
    if (dcs_screen.exchange(DcsScreen::pause, std::memory_order_relaxed) != DcsScreen::pause) {
        log("DCS_EYES_VIEW hook selected pause menu");
    }
    return 0;
}

extern "C" __declspec(dllexport) int __cdecl dcs_eyes_show_cockpit(void*) noexcept {
    using namespace dcs_eyes;
    if (dcs_screen.exchange(DcsScreen::cockpit, std::memory_order_relaxed) != DcsScreen::cockpit) {
        log("DCS_EYES_VIEW hook selected cockpit");
    }
    return 0;
}

extern "C" __declspec(dllexport) int __cdecl dcs_eyes_mission_start(void*) noexcept {
    dcs_eyes::dcs_mission_changes.fetch_add(1, std::memory_order_relaxed);
    dcs_eyes::log("DCS_EYES_MISSION start");
    return 0;
}

extern "C" __declspec(dllexport) int __cdecl dcs_eyes_mission_stop(void*) noexcept {
    dcs_eyes::dcs_mission_changes.fetch_add(1, std::memory_order_relaxed);
    dcs_eyes::log("DCS_EYES_MISSION stop");
    return 0;
}

extern "C" __declspec(dllexport) int __cdecl dcs_eyes_reset_panel_shortcut(void*) noexcept {
    dcs_eyes::dcs_mission_changes.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

extern "C" __declspec(dllexport) int __cdecl dcs_eyes_show_loadout(void*) noexcept {
    if (!dcs_eyes::dcs_loadout_visible.exchange(true, std::memory_order_relaxed)) {
        dcs_eyes::log("DCS_EYES_VIEW hook detected loadout open");
    }
    return 0;
}

extern "C" __declspec(dllexport) int __cdecl dcs_eyes_hide_loadout(void*) noexcept {
    if (dcs_eyes::dcs_loadout_visible.exchange(false, std::memory_order_relaxed)) {
        dcs_eyes::log("DCS_EYES_VIEW hook detected loadout closed");
    }
    return 0;
}

extern "C" __declspec(dllexport) XRAPI_ATTR XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(
    const XrNegotiateLoaderInfo* loader, const char* name, XrNegotiateApiLayerRequest* request) {
    using namespace dcs_eyes;
    constexpr auto interface_version = XR_CURRENT_LOADER_API_LAYER_VERSION;
    if (!loader || !name || !request || std::strcmp(name, layer_name) != 0 ||
        loader->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        loader->structVersion != XR_LOADER_INFO_STRUCT_VERSION || loader->structSize < sizeof(*loader) ||
        request->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST ||
        request->structVersion != XR_API_LAYER_INFO_STRUCT_VERSION || request->structSize < sizeof(*request) ||
        loader->minInterfaceVersion > interface_version || loader->maxInterfaceVersion < interface_version ||
        loader->minApiVersion > XR_CURRENT_API_VERSION || loader->maxApiVersion < XR_MAKE_VERSION(1, 0, 0)) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }
    request->layerInterfaceVersion = interface_version;
    request->layerApiVersion = std::min(loader->maxApiVersion, XR_CURRENT_API_VERSION);
    request->getInstanceProcAddr = get_instance_proc_addr;
    request->createApiLayerInstance = create_api_layer_instance;
    return XR_SUCCESS;
}
