#include "gaze.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace dcs_eyes {

std::optional<XrVector3f> rotate_direction(XrQuaternionf q, XrVector3f ray) {
    const float length_squared = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (!std::isfinite(length_squared) || length_squared < 0.01f) {
        return std::nullopt;
    }

    // q * ray * conjugate(q), with the normalization folded into the cross products.
    const XrVector3f twice_cross{
        2.0f * (q.y * ray.z - q.z * ray.y) / length_squared,
        2.0f * (q.z * ray.x - q.x * ray.z) / length_squared,
        2.0f * (q.x * ray.y - q.y * ray.x) / length_squared,
    };
    return XrVector3f{
        ray.x + q.w * twice_cross.x + q.y * twice_cross.z - q.z * twice_cross.y,
        ray.y + q.w * twice_cross.y + q.z * twice_cross.x - q.x * twice_cross.z,
        ray.z + q.w * twice_cross.z + q.x * twice_cross.y - q.y * twice_cross.x,
    };
}

namespace {

bool valid_angle(float angle) {
    return std::isfinite(angle) && std::abs(angle) <= std::numbers::pi_v<float> / 2.0f;
}

std::optional<float> horizontal_heading(XrVector3f forward) noexcept {
    if (!std::isfinite(forward.x) || !std::isfinite(forward.z) || std::hypot(forward.x, forward.z) < 0.15f) {
        return std::nullopt;
    }
    return std::atan2(forward.x, -forward.z);
}

} // namespace

std::optional<XrVector3f> forward_direction(XrQuaternionf orientation) {
    return rotate_direction(orientation, {0, 0, -1});
}

std::optional<XrVector3f> direction_for_angles(float yaw, float pitch) {
    constexpr float limit = std::numbers::pi_v<float> / 2;
    if (!std::isfinite(yaw) || !std::isfinite(pitch) ||
        std::abs(yaw) >= limit || std::abs(pitch) >= limit) {
        return std::nullopt;
    }
    return XrVector3f{std::tan(yaw), std::tan(pitch), -1};
}

std::optional<XrVector3f> physical_gaze_direction(XrVector3f aim, XrVector3f eye, bool calibrated) noexcept {
    if (aim.z >= -0.001f) {
        return std::nullopt;
    }
    if (calibrated) {
        // The calibrated angle describes where the ray crosses the guide's plane in VIEW.
        const auto scale = calibration_distance_metres / -aim.z;
        aim = {aim.x * scale - eye.x, aim.y * scale - eye.y, -calibration_distance_metres - eye.z};
    }
    const auto length = std::hypot(aim.x, aim.y, aim.z);
    if (!std::isfinite(length) || length < 0.001f) {
        return std::nullopt;
    }
    return XrVector3f{aim.x / length, aim.y / length, aim.z / length};
}

std::optional<AngularField> angular_field(std::span<const XrView> peripheral_views) {
    float left = 0;
    float right = 0;
    float up = 0;
    float down = 0;
    for (const XrView& view : peripheral_views) {
        const auto& fov = view.fov;
        if (!valid_angle(fov.angleLeft) || !valid_angle(fov.angleRight) ||
            !valid_angle(fov.angleUp) || !valid_angle(fov.angleDown) ||
            fov.angleLeft >= fov.angleRight || fov.angleDown >= fov.angleUp) {
            return std::nullopt;
        }

        const auto horizontal_edge = [&](float angle) {
            return rotate_direction(view.pose.orientation, {std::sin(angle), 0, -std::cos(angle)});
        };
        const auto vertical_edge = [&](float angle) {
            return rotate_direction(view.pose.orientation, {0, std::sin(angle), -std::cos(angle)});
        };
        const auto left_ray = horizontal_edge(fov.angleLeft);
        const auto right_ray = horizontal_edge(fov.angleRight);
        const auto up_ray = vertical_edge(fov.angleUp);
        const auto down_ray = vertical_edge(fov.angleDown);
        if (!left_ray || !right_ray || !up_ray || !down_ray) {
            return std::nullopt;
        }
        left = std::min(left, std::atan2(left_ray->x, -left_ray->z));
        right = std::max(right, std::atan2(right_ray->x, -right_ray->z));
        up = std::max(up, std::atan2(up_ray->y, -up_ray->z));
        down = std::min(down, std::atan2(down_ray->y, -down_ray->z));
    }
    const AngularField field{2.0f * std::max(-left, right), up - down};
    if (field.width < 0.01f || field.height < 0.01f) {
        return std::nullopt;
    }
    return field;
}

GazeView gaze_view(const XrFrameEndInfo& frame, bool menu_active) {
    if (!menu_active && frame.layers) {
        for (uint32_t i = 0; i < frame.layerCount; ++i) {
            if (frame.layers[i] && frame.layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                return GazeView::cockpit;
            }
        }
    }
    return GazeView::menu;
}

std::optional<XrVector3f> gaze_target_on_plane(XrVector3f origin, XrVector3f direction, float depth) noexcept {
    if (!std::isfinite(depth) || depth <= 0.0f || !std::isfinite(direction.z) || direction.z >= 0.0f) {
        return std::nullopt;
    }
    const float travel = (-depth - origin.z) / direction.z;
    const float x = origin.x + travel * direction.x;
    const float y = origin.y + travel * direction.y;
    if (travel <= 0.0f || !std::isfinite(x) || !std::isfinite(y)) {
        return std::nullopt;
    }
    return XrVector3f{x, y, -depth};
}

std::array<float, 2> panel_scale(const GazeSettings& settings, GazeView view, MenuPanel panel) noexcept {
    if (view == GazeView::menu && panel == MenuPanel::pause) {
        return settings.pause_menu_scale;
    }
    return {1.0f, 1.0f};
}

std::optional<CursorPosition> project_gaze(XrVector3f ray, AngularField field,
                                           const GazeSettings& settings, GazeView view,
                                           bool clip_to_window, MenuPanel panel) {
    if (ray.z >= 0 || field.width <= 0 || field.height <= 0) {
        return std::nullopt;
    }
    // DCS's 3D cursor responds at twice the measured menu gain.
    const float gain = gaze_view_gain(view);
    const auto [panel_x, panel_y] = panel_scale(settings, view, panel);
    const float x = 0.5f + settings.offset_x +
                    gain * settings.scale_x * panel_x * std::atan2(ray.x, -ray.z) / field.width;
    const float y = 0.5f + settings.offset_y -
                    gain * settings.scale_y * panel_y * std::atan2(ray.y, -ray.z) / field.height;
    if (!std::isfinite(x) || !std::isfinite(y) ||
        (clip_to_window && (x < 0 || x > 1 || y < 0 || y > 1))) {
        return std::nullopt;
    }
    return CursorPosition{x, y};
}

std::optional<CursorPosition> project_view_point(XrVector3f point, const XrView& view) noexcept {
    const auto& [left, right, up, down] = view.fov;
    constexpr auto limit = std::numbers::pi_v<float> / 2.0f;
    if (!(left > -limit && right < limit && right - left >= 0.01f &&
          down > -limit && up < limit && up - down >= 0.01f)) {
        return std::nullopt;
    }
    const auto [qx, qy, qz, qw] = view.pose.orientation;
    const auto [x, y, z] = view.pose.position;
    const auto local = rotate_direction({-qx, -qy, -qz, qw}, {point.x - x, point.y - y, point.z - z});
    if (!local || !(local->z < -0.001f)) {
        return std::nullopt;
    }
    const auto left_slope = std::tan(left);
    const auto right_slope = std::tan(right);
    const auto up_slope = std::tan(up);
    const auto down_slope = std::tan(down);
    const float u = (local->x / -local->z - left_slope) / (right_slope - left_slope);
    const float v = (up_slope - local->y / -local->z) / (up_slope - down_slope);
    return std::isfinite(u) && std::isfinite(v) ? std::optional{CursorPosition{u, v}} : std::nullopt;
}

std::optional<CursorPosition> project_cockpit_point(XrVector3f point, std::span<const XrView> peripheral_views,
                                                    const GazeSettings& settings) noexcept {
    if (peripheral_views.size() != 2) {
        return std::nullopt;
    }
    float x{}, y{};
    bool visible{};
    for (const auto& view : peripheral_views) {
        const auto [eye_x, eye_y, eye_z] = view.pose.position;
        const auto forward = project_view_point({eye_x, eye_y, eye_z - 1.0f}, view);
        const auto target = project_view_point(point, view);
        if (!target || !forward) {
            return std::nullopt;
        }
        visible |= target->x >= 0.0f && target->x <= 1.0f && target->y >= 0.0f && target->y <= 1.0f;
        x += target->x - forward->x;
        y += target->y - forward->y;
    }
    // Average the two eye projections and apply each snap gain about the calibrated center.
    constexpr float stereo_gain = gaze_view_gain(GazeView::cockpit) / 2.0f;
    x = 0.5f + settings.offset_x + stereo_gain * settings.cockpit_snap_gain_x * settings.scale_x * x;
    y = 0.5f + settings.offset_y + stereo_gain * settings.cockpit_snap_gain_y * settings.scale_y * y;
    if (!visible || !(x >= 0.0f && x <= 1.0f && y >= 0.0f && y <= 1.0f)) {
        return std::nullopt;
    }
    return CursorPosition{x, y};
}

bool MenuHeading::observe_head(XrQuaternionf head_in_local) noexcept {
    if (heading_ && !recenter_requested_) {
        return false;
    }
    const auto forward = forward_direction(head_in_local);
    const auto heading = forward ? horizontal_heading(*forward) : std::nullopt;
    if (!heading) {
        return false;
    }
    heading_ = heading;
    recenter_requested_ = false;
    return true;
}

void MenuHeading::request_recenter() noexcept {
    recenter_requested_ = true;
}

void MenuHeading::rebase(std::optional<XrQuaternionf> new_local_in_previous) noexcept {
    if (!heading_) {
        return;
    }
    if (!new_local_in_previous) {
        heading_.reset();
        return;
    }
    const auto [x, y, z, w] = *new_local_in_previous;
    const auto forward = rotate_direction({-x, -y, -z, w}, {std::sin(*heading_), 0.0f, -std::cos(*heading_)});
    heading_ = forward ? horizontal_heading(*forward) : std::nullopt;
}

std::optional<XrQuaternionf> MenuHeading::view_to_menu(XrQuaternionf head_in_local) const noexcept {
    if (!heading_) {
        return std::nullopt;
    }
    const auto [x, y, z, w] = head_in_local;
    // Express VIEW in the latched horizontal heading. Leave gravity as the vertical axis.
    const auto s = std::sin(*heading_ * 0.5f);
    const auto c = std::cos(*heading_ * 0.5f);
    return XrQuaternionf{c * x + s * z, c * y + s * w, c * z - s * x, c * w - s * y};
}

CursorPosition GazeFilter::update(CursorPosition target, XrTime time, float smooth_milliseconds) {
    // OpenXR time units are nanoseconds. A long gap is a fresh acquisition.
    const double elapsed_ms = (static_cast<double>(time) - static_cast<double>(time_)) / 1'000'000.0;
    if (position_ && elapsed_ms > 0 && elapsed_ms <= 250 && smooth_milliseconds > 0) {
        const auto alpha = static_cast<float>(-std::expm1(-elapsed_ms / smooth_milliseconds));
        target.x = std::lerp(position_->x, target.x, alpha);
        target.y = std::lerp(position_->y, target.y, alpha);
    }
    position_ = target;
    time_ = time;
    return target;
}

void GazeFilter::reset() {
    position_.reset();
}

} // namespace dcs_eyes
