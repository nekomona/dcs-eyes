#pragma once

#include "cockpit_catalog.hpp"

#include <openxr/openxr.h>

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace dcs_eyes {

struct CockpitViewSample;

struct CockpitPoint {
    XrVector3f in_view;
    std::string_view name;
    std::string_view hint;
};

struct CockpitCamera {
    std::array<double, 3> eye;
    std::array<double, 3> forward;
    std::array<double, 3> up;
    std::array<double, 3> right;
};

struct CockpitRegistration {
    std::string_view issue;
    std::optional<std::array<double, 3>> eye_offset;
    std::optional<CockpitCamera> pose;
    std::shared_ptr<const CockpitModel> model;
};

CockpitRegistration register_cockpit_camera(const CockpitViewSample& sample) noexcept;
std::vector<CockpitPoint> project_cockpit_points(const CockpitViewSample& sample, const CockpitCamera& camera,
                                                std::shared_ptr<const CockpitModel> model = {});

std::optional<std::size_t> closest_cockpit_point(XrVector3f raw, std::span<const CockpitPoint> points,
                                                 float max_degrees, XrVector3f origin = {}) noexcept;

} // namespace dcs_eyes
