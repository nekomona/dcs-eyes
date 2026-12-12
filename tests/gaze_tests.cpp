#include "gaze.hpp"

#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <numbers>

using namespace dcs_eyes;

namespace {

constexpr CursorPosition default_center{0.5f + factory_defaults::OffsetX, 0.5f + factory_defaults::OffsetY};
constexpr GazeSettings neutral_projection{.offset_x = 0, .offset_y = 0, .scale_x = 1, .scale_y = 1};

bool close(float a, float b) {
    return std::abs(a - b) < 0.0001f;
}

bool projection() {
    XrView view{XR_TYPE_VIEW};
    view.pose.orientation.w = 1;
    view.fov = {-0.8f, 0.6f, 0.5f, -0.7f};
    const auto field = angular_field({&view, 1});
    if (!field || !close(field->width, 1.6f) || !close(field->height, 1.2f)) {
        return false;
    }
    const auto forward = forward_direction(view.pose.orientation);
    const auto center = forward ? project_gaze(*forward, *field, {}, GazeView::menu, false) : std::nullopt;
    if (!center || !close(center->x, default_center.x) || !close(center->y, default_center.y)) {
        return false;
    }
    const float yaw = 0.4f;
    const auto right = forward_direction({0, -std::sin(yaw / 2), 0, std::cos(yaw / 2)});
    const auto right_pixel = right ? project_gaze(*right, *field, {}, GazeView::menu, false) : std::nullopt;
    const auto left = forward_direction({0, std::sin(yaw / 2), 0, std::cos(yaw / 2)});
    const auto left_pixel = left ? project_gaze(*left, *field, {}, GazeView::menu, false) : std::nullopt;
    const auto upper_pixel = project_gaze({0, std::tan(0.3f), -1}, *field, {}, GazeView::menu, false);
    const auto adjusted = project_gaze({0, std::tan(0.3f), -1}, *field, {0, 0.1f, 0, 1, 0.5f}, GazeView::menu);
    return right_pixel && close(right_pixel->x, default_center.x + 0.25f * factory_defaults::ScaleX) &&
           left_pixel && close(left_pixel->x, default_center.x - 0.25f * factory_defaults::ScaleX) &&
           upper_pixel && close(upper_pixel->y, default_center.y - 0.25f * factory_defaults::ScaleY) &&
           adjusted && close(adjusted->x, 0.6f) && close(adjusted->y, 0.375f);
}

bool cockpit_projection() {
    const XrCompositionLayerBaseHeader quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const XrCompositionLayerBaseHeader projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    const XrCompositionLayerBaseHeader* layers[]{&quad, &projection};
    XrFrameEndInfo frame{XR_TYPE_FRAME_END_INFO};
    frame.layers = layers;
    frame.layerCount = 1;
    if (gaze_view(frame, false) != GazeView::menu) {
        return false;
    }
    frame.layerCount = 2;
    if (gaze_view(frame, false) != GazeView::cockpit || gaze_view(frame, true) != GazeView::menu) {
        return false;
    }

    constexpr AngularField field{1.6f, 1.2f};
    const auto middle = project_gaze({0, 0, -1}, field, {}, GazeView::cockpit, false);
    const auto target = project_gaze({std::tan(0.4f), std::tan(0.3f), -1}, field, {}, GazeView::cockpit, false);
    return middle && close(middle->x, default_center.x) && close(middle->y, default_center.y) &&
           target && close(target->x, default_center.x + 0.125f * factory_defaults::ScaleX) &&
           close(target->y, default_center.y - 0.125f * factory_defaults::ScaleY);
}

bool independent_panel_scales() {
    auto settings = neutral_projection;
    settings.panel_scales = {{{2.0f, 1.5f}, {0.5f, 0.5f}, {1.0f, 2.0f}}};
    const XrVector3f direction{std::tan(0.1f), std::tan(0.1f), -1.0f};
    const AngularField field{1, 1};
    const auto main = project_gaze(direction, field, settings, GazeView::menu);
    const auto pause = project_gaze(direction, field, settings, GazeView::menu, true, MenuPanel::pause);
    const auto loadout = project_gaze(direction, field, settings, GazeView::menu, true, MenuPanel::loadout);
    const auto map = project_gaze(direction, field, settings, GazeView::menu, true, MenuPanel::map);
    const auto cockpit = project_gaze(direction, field, settings, GazeView::cockpit, true, MenuPanel::pause);
    const auto center = project_gaze({0, 0, -1}, field, settings, GazeView::menu, true, MenuPanel::pause);
    return main && close(main->x, 0.6f) && close(main->y, 0.4f) &&
           pause && close(pause->x, 0.7f) && close(pause->y, 0.35f) &&
           loadout && close(loadout->x, 0.55f) && close(loadout->y, 0.45f) &&
           map && close(map->x, 0.6f) && close(map->y, 0.3f) &&
           cockpit && close(cockpit->x, 0.55f) && close(cockpit->y, 0.45f) &&
           center && close(center->x, 0.5f) && close(center->y, 0.5f);
}

bool metric_cockpit_projection() {
    std::array<XrView, 2> eyes{{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}};
    eyes[0].pose = {{0, 0, 0, 1}, {-0.03f, 0, 0}};
    eyes[1].pose = {{0, 0, 0, 1}, {0.03f, 0, 0}};
    constexpr auto wide = std::numbers::pi_v<float> / 4.0f;
    const auto narrow = std::atan(0.5f);
    eyes[0].fov = {-wide, wide, wide, -wide};
    eyes[1].fov = {-narrow, narrow, wide, -wide};
    const XrVector3f near_point{0.05f, 0, -0.5f};
    const XrVector3f far_point{0.1f, 0, -1.0f};
    const auto near_left = project_view_point(near_point, eyes[0]);
    const auto far_left = project_view_point(far_point, eyes[0]);
    const auto near = project_cockpit_point(near_point, eyes, neutral_projection);
    const auto far = project_cockpit_point(far_point, eyes, neutral_projection);
    return near_left && far_left && close(near_left->x, 0.58f) && close(far_left->x, 0.565f) &&
           near && far && close(near->x, 0.5f + 0.03f * factory_defaults::CockpitSnapGainX) &&
           close(far->x, 0.5f + 0.03375f * factory_defaults::CockpitSnapGainX) && close(near->y, 0.5f) &&
           !project_cockpit_point({0.0f, 0.0f, 1.0f}, eyes, neutral_projection);
}

bool snapped_gain_around_calibrated_center() {
    std::array<XrView, 2> eyes{{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}};
    eyes[0].pose = {{0, 0, 0, 1}, {-0.03f, 0, 0}};
    eyes[1].pose = {{0, 0, 0, 1}, {0.03f, 0, 0}};
    constexpr auto half_fov = std::numbers::pi_v<float> / 4.0f;
    for (auto& eye : eyes) {
        eye.fov = {-half_fov, half_fov, half_fov, -half_fov};
    }
    // Use a nonzero calibration offset even when the factory offsets are zero.
    constexpr GazeSettings settings{.offset_x = -0.05f, .offset_y = 0.08f, .scale_x = 1.2f, .scale_y = 1.3f};
    constexpr float dx = 0.12f;
    constexpr float dy = 0.06f;
    constexpr CursorPosition calibrated_center{0.5f + settings.offset_x, 0.5f + settings.offset_y};
    // Symmetric 90-degree frusta halve the slopes; cockpit mapping halves them again.
    constexpr float cursor_dx = dx * settings.scale_x * factory_defaults::CockpitSnapGainX / 4.0f;
    constexpr float cursor_dy = dy * settings.scale_y * factory_defaults::CockpitSnapGainY / 4.0f;
    const auto center = project_cockpit_point({0, 0, -1}, eyes, settings);
    const auto right = project_cockpit_point({dx, 0, -1}, eyes, settings);
    const auto left = project_cockpit_point({-dx, 0, -1}, eyes, settings);
    const auto down = project_cockpit_point({0, -dy, -1}, eyes, settings);
    const auto up = project_cockpit_point({0, dy, -1}, eyes, settings);
    auto tuned = settings;
    tuned.cockpit_snap_gain_x *= 0.5f;
    tuned.cockpit_snap_gain_y *= 2.0f;
    const auto adjusted = project_cockpit_point({dx, -dy, -1}, eyes, tuned);
    return center && close(center->x, calibrated_center.x) && close(center->y, calibrated_center.y) &&
           right && close(right->x, calibrated_center.x + cursor_dx) && close(right->y, center->y) &&
           left && close(left->x, calibrated_center.x - cursor_dx) && close(left->y, center->y) &&
           down && close(down->x, center->x) && close(down->y, calibrated_center.y + cursor_dy) &&
           up && close(up->x, center->x) && close(up->y, calibrated_center.y - cursor_dy) &&
           adjusted && close(adjusted->x, calibrated_center.x + 0.5f * cursor_dx) &&
           close(adjusted->y, calibrated_center.y + 2.0f * cursor_dy);
}

XrQuaternionf yaw_pose(float yaw) {
    return {0, -std::sin(yaw * 0.5f), 0, std::cos(yaw * 0.5f)};
}

bool menu_heading_follows_recenter() {
    MenuHeading heading;
    constexpr float left = -std::numbers::pi_v<float> / 2;
    constexpr AngularField field{1.6f, 1.2f};
    const auto target = [&](float local_yaw, float expected_yaw) {
        const auto orientation = heading.view_to_menu(yaw_pose(local_yaw));
        const auto gaze = orientation ? forward_direction(*orientation) : std::nullopt;
        const auto cursor = gaze ? project_gaze(*gaze, field, {}, GazeView::menu, false) : std::nullopt;
        const auto x = default_center.x + expected_yaw / field.width * factory_defaults::ScaleX;
        return cursor && close(cursor->x, x) && close(cursor->y, default_center.y);
    };
    if (!heading.observe_head(yaw_pose(left)) || heading.needs_head() ||
        !target(left, 0.0f) ||
        heading.observe_head(yaw_pose(left + 0.16f)) ||
        !target(left + 0.16f, 0.16f) ||
        !target(left - 0.16f, -0.16f)) {
        return false;
    }

    // Turning the head while keeping the gaze on the same point must leave the cursor there.
    const auto orientation = heading.view_to_menu(yaw_pose(left + 0.16f));
    const auto eye = direction_for_angles(-0.16f, 0.0f);
    const auto fixed_gaze = orientation && eye ? rotate_direction(*orientation, *eye) : std::nullopt;
    const auto fixed_target = fixed_gaze ? project_gaze(*fixed_gaze, field, {}, GazeView::menu, false) : std::nullopt;
    if (!fixed_target || !close(fixed_target->x, default_center.x) || !close(fixed_target->y, default_center.y)) {
        return false;
    }

    // A DCS recenter can happen without a corresponding change of runtime LOCAL.
    heading.request_recenter();
    if (!heading.needs_head() || !heading.observe_head(yaw_pose(left + 0.5f)) ||
        !target(left + 0.5f, 0.0f) || !target(left + 0.66f, 0.16f)) {
        return false;
    }

    // Preserve the physical anchor when the runtime expresses it in a new LOCAL basis.
    heading.rebase(yaw_pose(left));
    if (!target(0.5f, 0.0f) || !target(0.34f, -0.16f)) {
        return false;
    }
    heading.rebase(std::nullopt);
    return heading.needs_head() && heading.observe_head(yaw_pose(0.7f)) &&
           target(0.7f, 0.0f);
}

bool invalid_tracking() {
    const AngularField field{1.6f, 1.2f};
    const float nan = std::numeric_limits<float>::quiet_NaN();
    return !project_gaze({0, 0, 1}, field, {}, GazeView::menu) &&
           !project_gaze({2, 0, -1}, field, neutral_projection, GazeView::menu) &&
           !project_gaze({nan, 0, -1}, field, {}, GazeView::menu) &&
           !forward_direction({0, 0, 0, 0}) && !angular_field({});
}

bool unclipped_diagnostic_projection() {
    constexpr AngularField field{1.6f, 1.2f};
    const auto ray = direction_for_angles(1.0f, 0);
    if (!ray || direction_for_angles(1.6f, 0)) {
        return false;
    }
    const auto diagnostic = project_gaze(*ray, field, neutral_projection, GazeView::menu, false);
    return !project_gaze(*ray, field, neutral_projection, GazeView::menu) &&
           diagnostic && close(diagnostic->x, 1.125f) && close(diagnostic->y, 0.5f);
}

bool first_absolute_target() {
    constexpr AngularField field{1.6f, 1.2f};
    const auto target = project_gaze({std::tan(0.4f), std::tan(0.3f), -1}, field, {}, GazeView::menu, false);
    if (!target) {
        return false;
    }

    GazeFilter filter;
    for (const auto preview : {CursorPosition{0.1f, 0.9f}, CursorPosition{0.9f, 0.1f}}) {
        filter.update(preview, 1, factory_defaults::SmoothMilliseconds);
        filter.reset();
        const auto first = filter.update(*target, 16'000'001, factory_defaults::SmoothMilliseconds);
        if (!close(first.x, target->x) || !close(first.y, target->y)) {
            return false;
        }
    }
    return true;
}

bool smoothing() {
    GazeFilter filter;
    const auto first = filter.update({0.5f, 0.5f}, 1, 35);
    const auto smoothed = filter.update({0.9f, 0.5f}, 35'000'001, 35);
    filter.reset();
    const auto reacquired = filter.update({0.9f, 0.3f}, 45'000'001, 35);
    return close(first.x, 0.5f) && close(smoothed.x, 0.752848f) &&
           close(reacquired.x, 0.9f) && close(reacquired.y, 0.3f);
}

} // namespace

int main() {
    if (!projection()) {
        std::cerr << "Gaze projection failed\n";
        return 1;
    }
    if (!cockpit_projection()) {
        std::cerr << "Cockpit projection lost its calibrated center or angular gain\n";
        return 1;
    }
    if (!metric_cockpit_projection()) {
        std::cerr << "Metric stereo cockpit projection lost eye offset or depth\n";
        return 1;
    }
    if (!snapped_gain_around_calibrated_center()) {
        std::cerr << "Snapped cockpit cursor gain or calibrated center is incorrect\n";
        return 1;
    }
    if (!menu_heading_follows_recenter()) {
        std::cerr << "Menu heading drifted across head movement or recentering\n";
        return 1;
    }
    if (!independent_panel_scales()) {
        std::cerr << "In-mission panel tuning affected the main menu or cockpit mapping\n";
        return 1;
    }
    if (!invalid_tracking()) {
        std::cerr << "Invalid tracking was accepted\n";
        return 1;
    }
    if (!unclipped_diagnostic_projection()) {
        std::cerr << "Diagnostic projection lost the unclipped cursor position\n";
        return 1;
    }
    if (!first_absolute_target()) {
        std::cerr << "First target depends on the previous preview position\n";
        return 1;
    }
    if (!smoothing()) {
        std::cerr << "Gaze smoothing failed\n";
        return 1;
    }
}
