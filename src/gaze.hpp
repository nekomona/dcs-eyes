#pragma once

#include "dcs_eyes_defaults.hpp"
#include "input.hpp"

#include <array>
#include <openxr/openxr.h>
#include <optional>
#include <span>

namespace dcs_eyes {

enum class MenuPanel { main, pause, manual };

struct GazeSettings {
    float smooth_milliseconds{factory_defaults::SmoothMilliseconds};
    float offset_x{factory_defaults::OffsetX};
    float offset_y{factory_defaults::OffsetY};
    float scale_x{factory_defaults::ScaleX};
    float scale_y{factory_defaults::ScaleY};
    bool cockpit_depth_correction{factory_defaults::CockpitDepthCorrection};
    bool show_cockpit_depth_in_vr{factory_defaults::ShowCockpitDepthInVr};
    bool cockpit_snap{factory_defaults::CockpitSnap};
    float cockpit_snap_degrees{factory_defaults::CockpitSnapDegrees};
    bool show_cockpit_snap_in_vr{factory_defaults::ShowCockpitSnapInVr};
    float cockpit_snap_gain_x{factory_defaults::CockpitSnapGainX};
    float cockpit_snap_gain_y{factory_defaults::CockpitSnapGainY};
    float head_drag_gain{factory_defaults::HeadDragGain};
    float head_scroll_gain{factory_defaults::HeadScrollGain}; // Wheel notches per radian of yaw.
    bool show_menu_surfaces_in_vr{factory_defaults::ShowMenuSurfacesInVr};
    std::array<float, 2> pause_menu_scale{factory_defaults::PauseMenuScaleX, factory_defaults::PauseMenuScaleY};
    bool show_gaze_target_in_vr{factory_defaults::ShowGazeTargetInVr};
    float cursor_wait_weight{0.5f};
    bool only_cockpit_controls{factory_defaults::OnlyCockpitControls};
};

// Both coordinates refer to the same selected point. No prior target or
// smoothing state is carried across reversals or changes of fixation.
constexpr CursorPosition blend_cursor(CursorPosition view, CursorPosition wait, float weight) noexcept {
    if (!(weight > 0)) {
        return view;
    }
    if (weight >= 1) {
        return wait;
    }
    return {view.x + weight * (wait.x - view.x), view.y + weight * (wait.y - view.y)};
}

enum class GazeView { menu, cockpit };

inline constexpr float calibration_distance_metres = 1.0f;

constexpr float gaze_view_gain(GazeView view) noexcept {
    return view == GazeView::cockpit ? 0.5f : 1.0f;
}

struct AngularField {
    float width;
    float height;
};

std::optional<XrVector3f> forward_direction(XrQuaternionf orientation);
std::optional<XrVector3f> rotate_direction(XrQuaternionf orientation, XrVector3f direction);
std::optional<XrVector3f> direction_for_angles(float yaw, float pitch);
std::optional<XrVector3f> physical_gaze_direction(XrVector3f angular_direction, XrVector3f eye_origin,
                                                  bool calibrated) noexcept;
std::optional<XrVector3f> gaze_target_on_plane(XrVector3f origin, XrVector3f direction, float depth) noexcept;
std::optional<AngularField> angular_field(std::span<const XrView> peripheral_views);
GazeView gaze_view(const XrFrameEndInfo& frame, bool menu_active);
std::array<float, 2> panel_scale(const GazeSettings& settings, GazeView view, MenuPanel panel) noexcept;
std::optional<CursorPosition> project_gaze(XrVector3f direction, AngularField field,
                                           const GazeSettings& settings, GazeView view,
                                           bool clip_to_window = true, MenuPanel panel = MenuPanel::main);
// Project a metric point to an eye's image, with texture Y pointing down.
std::optional<CursorPosition> project_view_point(XrVector3f point, const XrView& view) noexcept;
std::optional<CursorPosition> project_cockpit_point(XrVector3f point, std::span<const XrView> peripheral_views,
                                                    const GazeSettings& settings) noexcept;

class MenuHeading {
public:
    // Set the initial heading once and latch a fresh heading on an explicit recenter.
    bool needs_head() const noexcept { return !heading_ || recenter_requested_; }
    bool observe_head(XrQuaternionf head_in_local) noexcept;
    void request_recenter() noexcept;
    void rebase(std::optional<XrQuaternionf> new_local_in_previous) noexcept;
    std::optional<XrQuaternionf> view_to_menu(XrQuaternionf head_in_local) const noexcept;

private:
    std::optional<float> heading_;
    bool recenter_requested_{};
};

class GazeFilter {
public:
    CursorPosition update(CursorPosition target, XrTime time, float smooth_milliseconds);
    void reset();

private:
    std::optional<CursorPosition> position_;
    XrTime time_{};
};

} // namespace dcs_eyes
