#pragma once

#include "calibration.hpp"
#include "gaze.hpp"
#include "menu_projection.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace dcs_eyes {

struct CalibrationProjectionContext {
    GazeView view;
    AngularField field;
    GazeSettings settings;
    std::optional<XrQuaternionf> head_in_local;
    std::optional<MenuSurface> menu_surface;
    std::optional<XrQuaternionf> head_in_menu_reference;
    std::optional<XrVector3f> gaze_origin_in_view;
    MenuPanel panel{MenuPanel::main};
};

struct CalibrationLogPoint {
    CalibrationMeasurement measurement;
    std::optional<CalibrationProjectionContext> projection;
};

std::string format_calibration_round(std::string_view outcome, std::span<const CalibrationLogPoint> points,
                                     const std::optional<GazeCalibration>& previous,
                                     const std::optional<GazeCalibration>& fitted);

} // namespace dcs_eyes
