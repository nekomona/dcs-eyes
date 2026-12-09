#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace dcs_eyes {

struct CockpitSeat {
    int index;
    std::array<double, 3> eye, origin, lower, upper;
};

struct CockpitMotionAxis {
    int argument;
    std::vector<float> samples;
};

struct CockpitMotionPose {
    std::vector<float> values;
    std::array<double, 3> position;
};

struct CockpitVisibility {
    int argument;
    float lower, upper;
};

struct CockpitControl {
    std::string name, hint;
    std::array<double, 3> rest;
    double sweep;
    std::vector<CockpitMotionAxis> axes;
    std::vector<CockpitMotionPose> poses;
    std::vector<CockpitVisibility> visibility;
};

struct CockpitModel {
    std::string module, unit_type;
    std::vector<CockpitSeat> seats;
    std::vector<CockpitControl> controls;
    std::vector<int> arguments;
};

void refresh_cockpit_catalog(const std::filesystem::path& directory, void (*log)(std::string_view) = nullptr);
std::shared_ptr<const CockpitModel> find_cockpit(std::string_view aircraft) noexcept;
std::uint64_t cockpit_catalog_version() noexcept;

} // namespace dcs_eyes
