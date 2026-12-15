#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dcs_eyes {

struct CockpitModel;

struct CockpitViewSample {
    std::string aircraft;
    int seat{-1}; // Zero-based DCS seat, or unknown.
    std::array<double, 3> aircraft_position{};
    std::array<double, 3> camera_position{};
    std::array<double, 3> camera_forward{};
    std::array<double, 3> camera_up{};
    std::array<double, 3> camera_right{};
    std::vector<std::pair<int, float>> arguments;
    std::shared_ptr<const CockpitModel> model;
    std::uint64_t pair_sequence{};
    double pair_interval{};
    std::array<double, 3> previous_position{};
    std::array<double, 3> previous_attitude{}; // Heading, pitch and bank in radians.
};

struct CockpitViewSnapshot {
    std::shared_ptr<const CockpitViewSample> sample;
    std::string_view issue;
    std::chrono::steady_clock::time_point received{};
};

void set_cockpit_view_requested(bool requested) noexcept;
CockpitViewSnapshot current_cockpit_view() noexcept;
void start_cockpit_scan(std::string_view profile);

} // namespace dcs_eyes
