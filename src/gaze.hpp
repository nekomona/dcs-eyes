#pragma once

#include "input.hpp"

#include <openxr/openxr.h>
#include <optional>
#include <span>

namespace dcs_eyes {

struct GazeSettings {
    float smooth_milliseconds{35.0f};
    float offset_x{-0.05f};
    float offset_y{};
    float scale_x{1.2f};
    float scale_y{1.3f};
    bool cockpit_depth_correction{true};
    bool show_cockpit_depth_in_vr{};
    bool cockpit_snap{true};
    float cockpit_snap_degrees{1.5f};
    bool show_cockpit_snap_in_vr{};
    float cockpit_snap_gain_x{1.5f};
    float cockpit_snap_gain_y{8.0f / 7.0f};
    float head_drag_gain{1.0f};
    float head_scroll_gain{12.0f}; // Wheel notches per radian of yaw.
};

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
std::optional<AngularField> angular_field(std::span<const XrView> peripheral_views);
GazeView gaze_view(const XrFrameEndInfo& frame, bool menu_active);
std::optional<CursorPosition> project_gaze(XrVector3f direction, AngularField field,
                                           const GazeSettings& settings, GazeView view,
                                           bool clip_to_window = true);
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
