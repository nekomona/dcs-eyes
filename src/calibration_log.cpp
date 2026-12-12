#include "calibration_log.hpp"
#include "calibration_overlay.hpp"

#include <chrono>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <numbers>
#include <sstream>

namespace dcs_eyes {
namespace {

constexpr double degrees_per_radian = 180.0 / std::numbers::pi_v<double>;

void write_string(std::ostream& json, std::string_view value) {
    constexpr char hex[] = "0123456789abcdef";
    json << '"';
    for (const unsigned char character : value) {
        if (character == '"' || character == '\\') {
            json << '\\' << static_cast<char>(character);
        } else if (character < 0x20) {
            json << "\\u00" << hex[character >> 4] << hex[character & 0xf];
        } else {
            json << static_cast<char>(character);
        }
    }
    json << '"';
}

void write_number(std::ostream& json, double value) {
    if (std::isfinite(value)) {
        json << value;
    } else {
        json << "null";
    }
}

void write_pair(std::ostream& json, const char* first, double a, const char* second, double b) {
    json << "{\"" << first << "\":";
    write_number(json, a);
    json << ",\"" << second << "\":";
    write_number(json, b);
    json << '}';
}

void write_angles(std::ostream& json, GazeAngles angles) {
    write_pair(json, "yaw", angles.yaw * degrees_per_radian, "pitch", angles.pitch * degrees_per_radian);
}

void write_fit(std::ostream& json, const std::optional<GazeCalibration>& fit) {
    if (!fit) {
        json << "null";
        return;
    }
    json << "{\"horizontal\":";
    write_pair(json, "offset_degrees", fit->yaw_offset * degrees_per_radian, "scale", fit->yaw_gain);
    json << ",\"vertical\":";
    write_pair(json, "offset_degrees", fit->pitch_offset * degrees_per_radian, "scale", fit->pitch_gain);
    json << ",\"pitch_to_yaw_gain\":";
    write_number(json, fit->pitch_to_yaw_gain);
    json << '}';
}

enum class CalibrationRay { guide, raw, corrected };

std::optional<CursorPosition> screen_position(GazeAngles angles, CalibrationRay kind,
                                              const std::optional<CalibrationProjectionContext>& context) {
    if (!context || !std::isfinite(context->field.width) || !std::isfinite(context->field.height)) {
        return std::nullopt;
    }
    auto ray = direction_for_angles(angles.yaw, angles.pitch);
    if (ray && context->view == GazeView::menu) {
        if (context->menu_surface) {
            const auto origin = kind == CalibrationRay::guide ? XrVector3f{} : context->gaze_origin_in_view.value_or(XrVector3f{});
            const auto direction = physical_gaze_direction(*ray, origin, kind == CalibrationRay::corrected);
            const auto hit = direction ? intersect_menu_surface(origin, *direction, *context->menu_surface) : std::nullopt;
            return hit ? std::optional{hit->uv} : std::nullopt;
        }
        const auto& reference = context->head_in_menu_reference ? context->head_in_menu_reference : context->head_in_local;
        ray = reference ? rotate_direction(*reference, *ray) : std::nullopt;
    }
    return ray ? project_gaze(*ray, context->field, context->settings, context->view, false, context->panel) : std::nullopt;
}

void write_screen_position(std::ostream& json, std::optional<CursorPosition> position) {
    if (position) {
        write_pair(json, "x", position->x, "y", position->y);
    } else {
        json << "null";
    }
}

void write_guide_uv(std::ostream& json, GazeAngles target) {
    if (!std::isfinite(target.yaw) || !std::isfinite(target.pitch)) {
        json << "null";
        return;
    }
    const auto [u, v] = calibration_guide_uv(target.yaw, target.pitch);
    write_pair(json, "u", u, "v", v);
}

void write_orientation(std::ostream& json, const std::optional<XrQuaternionf>& pose) {
    if (pose) {
        json << '[';
        write_number(json, pose->x);
        json << ',';
        write_number(json, pose->y);
        json << ',';
        write_number(json, pose->z);
        json << ',';
        write_number(json, pose->w);
        json << ']';
    } else {
        json << "null";
    }
}

void write_projection_context(std::ostream& json, const std::optional<CalibrationProjectionContext>& context) {
    if (!context) {
        json << "null";
        return;
    }
    json << "{\"view\":\"" << (context->view == GazeView::menu ? "menu" : "cockpit") << '"';
    if (context->view == GazeView::menu) {
        json << ",\"menu_mapping\":\"" << (context->menu_surface ? "surface" : "legacy") << '"';
        json << ",\"head_in_menu_reference_xyzw\":";
        write_orientation(json, context->head_in_menu_reference);
    }
    json << ",\"field_of_view_degrees\":";
    write_pair(json, "width", context->field.width * degrees_per_radian,
               "height", context->field.height * degrees_per_radian);
    json << ",\"head_in_local_xyzw\":";
    write_orientation(json, context->head_in_local);
    json << ",\"view_gain\":";
    write_number(json, gaze_view_gain(context->view));
    json << ",\"window_settings\":{\"offset_window_fraction\":";
    write_pair(json, "x", context->settings.offset_x, "y", context->settings.offset_y);
    json << ",\"scale\":";
    write_pair(json, "x", context->settings.scale_x, "y", context->settings.scale_y);
    const auto [panel_x, panel_y] = panel_scale(context->settings, context->view, context->panel);
    json << ",\"panel_scale\":";
    write_pair(json, "x", panel_x, "y", panel_y);
    json << ",\"smooth_milliseconds\":";
    write_number(json, context->settings.smooth_milliseconds);
    json << "}}";
}

void write_point(std::ostream& json, const CalibrationLogPoint& point, std::size_t number,
                 const std::optional<GazeCalibration>& previous, const std::optional<GazeCalibration>& fitted) {
    const auto& measurement = point.measurement;
    const auto& context = point.projection;
    json << "{\"point\":" << number << ",\"sample_count\":" << measurement.sample_count
         << ",\"used_for_fit\":";
    if (measurement.used_for_fit) {
        json << (*measurement.used_for_fit ? "true" : "false");
    } else {
        json << "null";
    }
    json << ",\"target\":{\"guide_uv\":";
    write_guide_uv(json, measurement.target);
    json << ",\"view_angles_degrees\":";
    write_angles(json, measurement.target);
    json << ",\"ideal_screen_uv\":";
    write_screen_position(json, screen_position(measurement.target, CalibrationRay::guide, context));
    json << "},\"mean_view_angles_degrees\":";
    write_angles(json, measurement.average);

    json << ",\"predicted_screen_uv\":{\"uncalibrated\":";
    write_screen_position(json, screen_position(measurement.average, CalibrationRay::raw, context));
    json << ",\"previous_fit\":";
    write_screen_position(json, previous ? screen_position(previous->apply(measurement.average), CalibrationRay::corrected, context) : std::nullopt);
    json << ",\"new_fit\":";
    write_screen_position(json, fitted ? screen_position(fitted->apply(measurement.average), CalibrationRay::corrected, context) : std::nullopt);
    json << "},\"projection\":";
    write_projection_context(json, context);
    json << '}';
}

} // namespace

std::string format_calibration_round(std::string_view outcome, std::span<const CalibrationLogPoint> points,
                                     const std::optional<GazeCalibration>& previous,
                                     const std::optional<GazeCalibration>& fitted) {
    const auto timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::ostringstream json;
    json.imbue(std::locale::classic());
    json << std::setprecision(std::numeric_limits<float>::max_digits10) << "{\"version\":1,\"outcome\":";
    write_string(json, outcome);
    json << ",\"timestamp_unix_ms\":" << timestamp
         << ",\"coordinates\":{"
            "\"screen\":{\"unit\":\"DCS client window fraction\",\"origin\":\"top_left\",\"x_positive\":\"right\",\"y_positive\":\"down\"},"
            "\"guide\":{\"unit\":\"texture fraction\",\"origin\":\"top_left\",\"u_positive\":\"right\",\"v_positive\":\"down\"},"
            "\"view_angles\":{\"unit\":\"degrees\",\"yaw_positive\":\"right\",\"pitch_positive\":\"up\"}}";
    json << ",\"previous_fit\":";
    write_fit(json, previous);
    json << ",\"new_fit\":";
    write_fit(json, fitted);
    json << ",\"points\":[";
    for (std::size_t i = 0; i < points.size(); ++i) {
        if (i != 0) {
            json << ',';
        }
        write_point(json, points[i], i + 1, previous, fitted);
    }
    json << "]}";
    return json.str();
}

} // namespace dcs_eyes
