#include "cockpit_pose_holdover.hpp"
#include "cockpit_snap.hpp"

#include "cockpit_view.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <numbers>
#include <thread>

using namespace dcs_eyes;

namespace {

CockpitViewSample level_hornet() {
    CockpitViewSample sample;
    sample.aircraft = "FA-18C_hornet";
    sample.seat = 0;
    sample.aircraft_position = {10000000.0, 230.0, -10000000.0};
    sample.camera_position = {10000003.583, 231.256, -10000000.0};
    sample.camera_forward = {1.0, 0.0, 0.0};
    sample.camera_up = {0.0, 1.0, 0.0};
    sample.camera_right = {0.0, 0.0, 1.0};
    return sample;
}

const CockpitPoint* find_point(const std::optional<std::vector<CockpitPoint>>& points, std::string_view name) {
    if (points) {
        const auto found = std::ranges::find(*points, name, &CockpitPoint::name);
        if (found != points->end()) {
            return &*found;
        }
    }
    return nullptr;
}

bool at(const CockpitPoint* point, XrVector3f expected) {
    constexpr float tolerance = 1.0e-6f;
    return point && std::abs(point->in_view.x - expected.x) <= tolerance &&
           std::abs(point->in_view.y - expected.y) <= tolerance &&
           std::abs(point->in_view.z - expected.z) <= tolerance;
}

bool catalog_and_camera_validation() {
    const auto hornet = find_cockpit("FA-18C");
    if (!hornet) {
        return false;
    }
    const auto& arguments = hornet->arguments;
    if (!cockpit_supported("FA-18C_hornet") || !cockpit_supported("FA-18C") || !cockpit_supported("JF-17") ||
        !cockpit_supported("TF-51D") || cockpit_supported("Su-25T") ||
        find_cockpit("FA-18C_hornet") != hornet ||
        !std::ranges::binary_search(arguments, 226) || !std::ranges::binary_search(arguments, 575)) {
        return false;
    }
    auto sample = level_hornet();
    sample.seat = -1;
    const auto points = build_cockpit_points(sample);
    const auto* master_arm = find_point(points, "pnt_49");
    if (!at(master_arm, {-0.2938f, -0.4641f, -0.6116f}) || master_arm->hint.empty()) {
        return false;
    }
    sample.seat = 1;
    if (build_cockpit_points(sample)) {
        return false;
    }
    sample.seat = 0;
    sample.camera_position[2] += 3.0;
    if (build_cockpit_points(sample)) {
        return false;
    }
    sample = level_hornet();
    sample.camera_right[2] = -1.0;
    if (build_cockpit_points(sample)) {
        return false;
    }
    sample = level_hornet();
    sample.attitude[0] = std::numeric_limits<double>::quiet_NaN();
    return !build_cockpit_points(sample);
}

bool banked_aircraft_and_moved_head() {
    auto sample = level_hornet();
    const double pi = std::numbers::pi;
    sample.attitude = {pi / 2, pi / 6, pi / 2};
    const double axis = std::sqrt(3.0) / 2.0;
    // The head moves 10 cm right in the cockpit, then looks toward the right wing.
    sample.camera_forward = {0.0, -axis, 0.5};
    sample.camera_up = {-1.0, 0.0, 0.0};
    sample.camera_right = {0.0, -0.5, -axis};
    sample.camera_position = {sample.aircraft_position[0] - 1.256,
                              sample.aircraft_position[1] + 3.583 * 0.5 - 0.1 * axis,
                              sample.aircraft_position[2] + 3.583 * axis + 0.1 * 0.5};
    const auto points = build_cockpit_points(sample);
    return at(find_point(points, "pnt_49"), {-0.6116f, -0.4641f, 0.3938f});
}

bool bundled_f16_animated_control() {
    const auto model = find_cockpit("F-16C_50");
    if (!model || find_cockpit("F-16C") != model) {
        return false;
    }
    auto sample = level_hornet();
    sample.aircraft = "F-16C_50";
    sample.aircraft_position = {};
    sample.camera_position = {3.309, 0.896, 0.0};
    sample.arguments = {{109, 0.0f}};
    const auto rest = build_cockpit_points(sample);
    sample.arguments.front().second = 1.0f;
    const auto moved = build_cockpit_points(sample);
    constexpr auto pitch_switch = "PTR-CLCP-TMB-PITCH-109";
    return at(find_point(rest, pitch_switch), {-0.278f, -0.4741f, -0.5841f}) &&
           at(find_point(moved, pitch_switch), {-0.278f, -0.4685f, -0.5864f});
}

bool jf17_without_draw_arguments() {
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.seat = -1;
    sample.aircraft_position = {};
    sample.camera_position = {4.68, 0.79, 0.0};
    CockpitRegistration registration;
    const auto points = build_cockpit_points(sample, &registration);
    if (!points || !registration.issue.empty() ||
        !at(find_point(points, "PNT_807"), {0.2767f, -0.3368f, -0.5153f})) {
        return false;
    }
    sample.camera_position[0] += 2.0;
    return !build_cockpit_points(sample, &registration) &&
           registration.issue == "DCS camera is outside the mapped cockpit seat." &&
           registration.eye_offset && std::abs((*registration.eye_offset)[0] - 2.0) < 1.0e-6;
}

bool jf17_camera_displacement() {
    using namespace std::chrono_literals;
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.aircraft_position = {};
    sample.camera_position = {4.68, 0.79, 0.0};
    const auto in_seat = register_cockpit_camera(sample);
    if (!in_seat.pose || !in_seat.issue.empty()) {
        return false;
    }

    CockpitPoseHoldover holdover;
    CockpitPoseHoldover started_airborne;
    const auto received = std::chrono::steady_clock::time_point{1s};
    XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
    holdover.observe(in_seat, sample, head, received - 200ms);
    holdover.observe(in_seat, sample, head, received);
    sample.aircraft_position[0] = 3.0;
    holdover.observe(in_seat, sample, head, received + 20ms);

    head.position = {0.1f, 0.03f, -0.05f};
    constexpr std::array displacements{2.643050, 2.816184, 3.115531};
    for (unsigned frame = 2; frame <= 60; ++frame) {
        // 150 m/s ownship motion with repeated positions between simulation ticks.
        sample.aircraft_position[0] = 3.0 + ((frame - 1) / 2) * 6.0;
        const double back = displacements[frame % displacements.size()];
        sample.camera_position = {sample.aircraft_position[0] + 4.73 - back, 0.89, 0.12};
        const auto displaced = register_cockpit_camera(sample);
        if (!displaced.pose || displaced.issue.empty()) {
            return false;
        }
        const auto time = received + frame * 20ms;
        holdover.observe(displaced, sample, head, time);
        started_airborne.observe(displaced, sample, head, time);
        holdover.observe(displaced, sample, head, time + 1ms);
        const auto recovered = holdover.locate(head, time + 4ms);
        const auto estimated = started_airborne.locate(head, time + 4ms);
        if (!recovered || (frame == 2 && estimated) ||
            (frame >= 12 && (!estimated || !started_airborne.estimated() ||
                             std::abs(estimated->eye[0] - 0.06) > 0.001))) {
            std::cerr << "Displacement frame " << frame << " recovered " << bool(recovered)
                      << " estimated " << bool(estimated) << '\n';
            return false;
        }
        const auto points = project_cockpit_points(sample, *recovered);
        const auto mfcd = std::ranges::find(points, "PNT_807", &CockpitPoint::name);
        if (mfcd == points.end() || !at(&*mfcd, {0.1767f, -0.3668f, -0.4653f})) {
            std::cerr << "Displacement frame " << frame << " shifted the MFCD point\n";
            return false;
        }
    }
    if (holdover.locate(head, received + 1402ms)) {
        return false;
    }
    sample.camera_position[2] += 1.0;
    const auto external = register_cockpit_camera(sample);
    if (!external.pose) {
        return false;
    }
    holdover.observe(external, sample, head, received + 1220ms);
    return !holdover.locate(head, received + 1224ms);
}

bool jf17_reanchors_after_stopping() {
    using namespace std::chrono_literals;
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.aircraft_position = {};
    const XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
    const auto start = std::chrono::steady_clock::time_point{1s};
    CockpitPoseHoldover airborne;
    CockpitPoseHoldover stationary;
    for (unsigned frame = 1; frame <= 21; ++frame) {
        const auto time = start + frame * 20ms;
        const double live_eye = 4.83;
        const double delay_metres = frame <= 8 || frame % 3 == 2 ? 2.75 : frame % 3 == 1 ? 0.15 : 0.0;
        const double aircraft_x = 3.0 * frame;
        sample.aircraft_position[0] = aircraft_x;
        sample.camera_position = {aircraft_x + live_eye - delay_metres, 0.79, 0.0};
        const auto report = register_cockpit_camera(sample);
        airborne.observe(report, sample, head, time);

        if (frame <= 8) {
            // The same displacement with no ownship motion must not create an anchor.
            sample.aircraft_position[0] = 0.0;
            sample.camera_position[0] = live_eye - 2.75;
            stationary.observe(register_cockpit_camera(sample), sample, head, time);
            if (stationary.locate(head, time)) {
                return false;
            }
        }
        if (frame == 8 && (!airborne.locate(head, time) || !airborne.estimated())) {
            return false;
        }
    }
    const auto started = airborne.locate(head, start + 420ms);
    if (!started || !airborne.estimated() || std::abs(started->eye[0] - 0.06) >= 0.001) {
        return false;
    }
    sample.camera_position[0] = sample.aircraft_position[0] + 4.83;
    const auto parked = register_cockpit_camera(sample);
    for (unsigned frame = 22; frame <= 42; ++frame) {
        airborne.observe(parked, sample, head, start + frame * 20ms);
    }
    const auto corrected = airborne.locate(head, start + 840ms);
    return corrected && !airborne.estimated() && std::abs(corrected->eye[0] - 0.21) < 0.001;
}

bool jitter_while_parked() {
    using namespace std::chrono_literals;
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.aircraft_position = {};
    sample.camera_position = {4.68, 0.79, 0.0};
    const auto registered = register_cockpit_camera(sample);
    if (!registered.pose || !registered.issue.empty()) {
        return false;
    }

    CockpitPoseHoldover holdover;
    const auto start = std::chrono::steady_clock::time_point{1s};
    XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
    holdover.observe(registered, sample, head, start - 200ms);
    holdover.observe(registered, sample, head, start);
    for (unsigned frame = 1; frame <= 36; ++frame) {
        constexpr std::array samples{0.03, -0.03, 0.14, -0.14};
        const auto offset = samples[frame % samples.size()];
        sample.camera_position[0] = 4.68 + offset;
        const auto jittered = register_cockpit_camera(sample);
        if (!jittered.pose || !jittered.issue.empty()) {
            return false;
        }
        const auto time = start + frame * 20ms;
        holdover.observe(jittered, sample, head, time);
        const auto camera = holdover.locate(head, time);
        if (!camera || std::abs(camera->eye[0] - registered.pose->eye[0]) > 0.005) {
            return false;
        }
    }

    head.position = {0.08f, 0, -0.10f};
    constexpr float yaw = 12.0f * std::numbers::pi_v<float> / 180.0f;
    head.orientation = {0, std::sin(yaw / 2), 0, std::cos(yaw / 2)};
    const auto followed = holdover.locate(head, start + 725ms);
    return followed && std::abs(followed->eye[0] - registered.pose->eye[0] - 0.10) <= 0.005 &&
           std::abs(followed->eye[2] - registered.pose->eye[2] - 0.08) <= 0.001 &&
           std::abs(followed->forward[0] - std::cos(yaw)) <= 0.001 &&
           std::abs(followed->forward[2] + std::sin(yaw)) <= 0.001;
}

bool jf17_snapping_while_taxiing() {
    using namespace std::chrono_literals;
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.aircraft_position = {};
    sample.camera_position = {4.68, 0.79, 0.0};
    const auto registered = register_cockpit_camera(sample);
    if (!registered.pose || !registered.issue.empty()) {
        return false;
    }

    const auto start = std::chrono::steady_clock::time_point{1s};
    const XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
    CockpitPoseHoldover holdover;
    CockpitPoseHoldover started_while_taxiing;
    holdover.observe(registered, sample, head, start - 200ms);
    holdover.observe(registered, sample, head, start);
    bool saw_outside_seat{};
    for (unsigned frame = 1; frame <= 90; ++frame) {
        // Taxi at 2 m/s with ownship updated every fourth GUI frame.
        const auto time = start + frame * 20ms;
        const double x = 0.16 * ((frame + 3) / 4);
        sample.aircraft_position[0] = x + (frame % 2 ? 0.0002 : 0.0);
        // Include sustained lag, plus occasional in-seat reports that lag by 40 ms.
        const double delay_metres = frame < 8 || frame % 20 == 0 ? 0.0 : frame % 20 == 1 ? 0.08 : 0.80;
        sample.camera_position[0] = x + 4.68 - delay_metres;
        const auto report = register_cockpit_camera(sample);
        saw_outside_seat |= !report.issue.empty();
        holdover.observe(report, sample, head, time);
        if (frame >= 8) {
            started_while_taxiing.observe(report, sample, head, time);
        }
        const auto camera = holdover.locate(head, time + 4ms);
        if (!camera || std::abs(camera->eye[0] - registered.pose->eye[0]) > 0.006 ||
            (frame >= 16 && !started_while_taxiing.locate(head, time + 4ms))) {
            return false;
        }
        const auto points = project_cockpit_points(sample, *camera);
        const auto mfcd = std::ranges::find(points, "PNT_807", &CockpitPoint::name);
        if (mfcd == points.end() ||
            std::hypot(mfcd->in_view.x - 0.2767f, mfcd->in_view.y + 0.3368f, mfcd->in_view.z + 0.5153f) > 0.006f) {
            return false;
        }
    }

    if (!saw_outside_seat || holdover.locate(head, start + 2001ms)) {
        return false;
    }
    sample.camera_position[2] += 1.0;
    const auto external = register_cockpit_camera(sample);
    holdover.observe(external, sample, head, start + 1820ms);
    if (holdover.locate(head, start + 1824ms)) {
        return false;
    }

    // A stopped aircraft cannot keep an old taxi velocity alive with duplicate exports.
    sample.camera_position[2] -= 1.0;
    for (unsigned frame = 92; frame <= 110; ++frame) {
        const auto time = start + frame * 20ms;
        holdover.observe(register_cockpit_camera(sample), sample, head, time);
    }
    return !holdover.ownship_speed() && !holdover.locate(head, start + 2204ms);
}

bool jf17_accelerating_camera_lag() {
    using namespace std::chrono_literals;
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.aircraft_position = {};
    sample.camera_position = {4.68, 0.79, 0.0};
    const auto parked = register_cockpit_camera(sample);
    const auto start = CockpitPoseHoldover::Clock::time_point{1s};
    XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
    CockpitPoseHoldover holdover;
    holdover.observe(parked, sample, head, start - 200ms);
    holdover.observe(parked, sample, head, start);

    double ownship_x{};
    for (unsigned frame = 1; frame <= 850; ++frame) {
        // Slow acceleration keeps each new in-seat report close enough that the old filter crept aft.
        const double speed = frame <= 500 ? 0.5 + frame * 0.04 : 20.5 + (frame - 500) * 0.86;
        ownship_x += speed * 0.016;
        const double delay = speed > 215 && speed < 222 ? 0.044 : speed > 100 ? 0.014 : 0.021;
        const bool leaning = frame > 500;
        head.position = leaning ? XrVector3f{0.025f, -0.02f, -0.06f} : XrVector3f{};
        sample.aircraft_position[0] = ownship_x;
        sample.camera_position = {
            ownship_x + 4.68 - speed * delay - head.position.z, 0.79 + head.position.y, head.position.x};
        const auto time = start + 16ms * frame;
        holdover.observe(register_cockpit_camera(sample), sample, head, time);
        const auto camera = holdover.locate(head, time);
        if (!camera || !parked.pose || std::abs(camera->eye[0] - parked.pose->eye[0] + head.position.z) > 0.001) {
            return false;
        }
        const auto points = project_cockpit_points(sample, *camera);
        const auto control = std::ranges::find(points, "PNT_807", &CockpitPoint::name);
        if (control == points.end() || !at(&*control, {0.2767f - head.position.x, -0.3368f - head.position.y,
                                                      -0.5153f - head.position.z})) {
            return false;
        }
    }
    sample.camera_position[2] += 1.0;
    holdover.observe(register_cockpit_camera(sample), sample, head, start + 851 * 16ms);
    return !holdover.locate(head, start + 851 * 16ms);
}

bool jf17_air_spawn_reuses_measured_seat() {
    using namespace std::chrono_literals;
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.aircraft_position = {};
    const std::array parked_camera{4.619368, 0.79, -0.004655};
    sample.camera_position = parked_camera;
    const auto parked = register_cockpit_camera(sample);
    const auto start = CockpitPoseHoldover::Clock::time_point{1s};
    const XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
    CockpitPoseHoldover holdover;
    holdover.observe(parked, sample, head, start - 200ms);
    holdover.observe(parked, sample, head, start);
    holdover.reset(); // The next cockpit view starts after a mission or menu transition.
    if (holdover.locate(head, start + 1ms)) {
        return false;
    }

    constexpr double speed = 222.452814;
    constexpr double lag_metres = 3.052901;
    for (unsigned frame = 0; frame < 20; ++frame) {
        sample.aircraft_position[0] = 10'000.0 + speed * 0.02 * frame;
        sample.camera_position[0] = sample.aircraft_position[0] + parked_camera[0] - lag_metres;
        const auto time = start + 1s + 20ms * frame;
        holdover.observe(register_cockpit_camera(sample), sample, head, time);
        const auto camera = holdover.locate(head, time);
        if (frame > 0 && (!camera || holdover.estimated() || !parked.pose ||
                          std::abs(camera->eye[0] - parked.pose->eye[0]) > 0.001)) {
            return false;
        }
    }

    holdover.forget_reference(); // A recenter or a new OpenXR LOCAL origin invalidates the measured relationship.
    for (unsigned frame = 20; frame < 32; ++frame) {
        sample.aircraft_position[0] = 10'000.0 + speed * 0.02 * frame;
        sample.camera_position[0] = sample.aircraft_position[0] + parked_camera[0] - lag_metres;
        holdover.observe(register_cockpit_camera(sample), sample, head, start + 1s + 20ms * frame);
    }
    return holdover.locate(head, start + 1620ms).has_value() && holdover.estimated();
}

bool jf17_cold_air_spawn_refines_with_speed_changes() {
    using namespace std::chrono_literals;
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.aircraft_position = {};
    constexpr double eye_x = 4.619368;
    sample.camera_position = {eye_x, 0.79, 0.0};
    const auto expected = register_cockpit_camera(sample);
    CockpitPoseHoldover holdover;
    const auto start = CockpitPoseHoldover::Clock::time_point{1s};
    const XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
    constexpr double camera_delay = 0.014;
    bool initially_estimated{};
    for (unsigned frame = 0; frame < 105; ++frame) {
        const double speed = frame < 24 ? 190.0 : 190.0 + 0.85 * (frame - 24);
        sample.aircraft_position[0] += speed * 0.02;
        sample.camera_position[0] = sample.aircraft_position[0] + eye_x - speed * camera_delay;
        const auto time = start + 20ms * frame;
        holdover.observe(register_cockpit_camera(sample), sample, head, time);
        if (frame == 20) {
            initially_estimated = holdover.locate(head, time).has_value() && holdover.estimated();
        }
    }
    const auto camera = holdover.locate(head, start + 2080ms);
    return initially_estimated && camera && expected.pose && !holdover.estimated() &&
           std::abs(camera->eye[0] - expected.pose->eye[0]) < 0.003;
}

bool jf17_cold_air_spawn_refines_at_constant_speed() {
    using namespace std::chrono_literals;
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.aircraft_position = {};
    sample.camera_position = {4.626233, 0.79, 0.0};
    const auto expected = register_cockpit_camera(sample);
    CockpitPoseHoldover holdover;
    const auto start = CockpitPoseHoldover::Clock::time_point{1s};
    const XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
    for (unsigned frame = 0; frame < 55; ++frame) {
        sample.aircraft_position[0] += 212.135403 * 0.02;
        sample.camera_position[0] = sample.aircraft_position[0] + 4.68 - 2.895336;
        sample.camera_position[1] = 0.825;
        holdover.observe(register_cockpit_camera(sample), sample, head, start + 20ms * frame);
    }
    const auto time = start + 1080ms;
    const auto estimated = holdover.locate(head, time);
    if (!estimated || !expected.pose || !holdover.seeks_stereo_reference()) {
        return false;
    }
    const std::array points{
        CockpitPoint{{-0.12f, -0.14f, -0.55f}, "a", ""},
        CockpitPoint{{0.02f, -0.18f, -0.58f}, "b", ""},
        CockpitPoint{{0.15f, -0.24f, -0.77f}, "c", ""},
        CockpitPoint{{0.23f, 0.02f, -0.42f}, "d", ""},
        CockpitPoint{{-0.28f, -0.04f, -0.38f}, "e", ""},
        CockpitPoint{{-0.285f, -0.04f, -0.46f}, "f", ""},
    };
    const auto hit = [&](std::size_t index, float delta) {
        auto point = points[index].in_view;
        point.z += delta;
        return point;
    };
    constexpr float correction = -0.053767f;
    if (holdover.observe_stereo(points, *estimated, hit(4, correction), time + 1ms) ||
        holdover.stereo_sample_count() != 0) {
        return false; // Two controls lie almost on the same fore/aft line.
    }
    for (std::size_t index = 0; index < 4; ++index) {
        const auto captured = time + 10ms * (index + 1);
        if (holdover.observe_stereo(points, *estimated, hit(index, correction), captured) != (index == 3)) {
            return false;
        }
        if (holdover.observe_stereo(points, *estimated, hit(index, correction), captured) ||
            holdover.stereo_sample_count() != index + 1) {
            return false;
        }
    }
    const auto aligned = holdover.locate(head, time + 40ms);
    if (!aligned || !holdover.stereo_registered() || holdover.estimated() ||
        std::abs(aligned->eye[0] - expected.pose->eye[0]) >= 0.001) {
        return false;
    }

    // Continue in straight flight with an appreciable climb during the export delay. The raw
    // camera height includes that climb, while the matched camera reveals the in-seat height.
    constexpr double climb = 18.0;
    const double delay = (2.895336 - 0.053767) / 212.135403;
    for (unsigned sample_index = 1; sample_index <= 56; ++sample_index) {
        sample.aircraft_position[0] += 212.135403 * 0.02;
        sample.aircraft_position[1] += climb * 0.02;
        sample.camera_position[0] = sample.aircraft_position[0] + 4.68 - 2.895336;
        sample.camera_position[1] = sample.aircraft_position[1] + 0.79 - climb * delay;
        holdover.observe(register_cockpit_camera(sample), sample, head, time + 20ms * sample_index);
    }
    const auto adjusted = holdover.locate(head, time + 1120ms);
    const auto height = holdover.stereo_height_adjustment();
    if (!adjusted || !height || std::abs(*height + .035) > .002 ||
        std::abs(adjusted->eye[1] - expected.pose->eye[1]) > .002) {
        std::cerr << "Airborne height adjustment: " << height.value_or(0.0)
                  << " adjusted pose: " << bool(adjusted) << '\n';
        return false;
    }

    const auto reacquire = [&](XrPosef local_head, auto when) {
        for (unsigned frame = 0; frame < 5; ++frame) {
            sample.aircraft_position[0] += 212.135403 * 0.02;
            sample.camera_position[0] = sample.aircraft_position[0] + 4.68 - 2.895336;
            sample.camera_position[1] = sample.aircraft_position[1] + 0.79;
            holdover.observe(register_cockpit_camera(sample), sample, local_head, when + frame * 20ms);
        }
        const auto restored = holdover.locate(local_head, when + 80ms);
        return restored && holdover.stereo_registered() && holdover.stereo_sample_count() == 4 &&
               std::abs(restored->eye[0] - aligned->eye[0]) < 0.001 &&
               std::abs(restored->eye[1] - adjusted->eye[1]) < 0.001;
    };
    holdover.reset();
    if (holdover.locate(head, time + 1150ms) || !reacquire(head, time + 2s)) {
        return false;
    }
    const XrPosef new_origin{{0, 0, 0, 1}, {0.65f, -0.1f, 0.2f}};
    const XrPosef new_head{{0, 0, 0, 1}, {-0.65f, 0.1f, -0.2f}};
    holdover.rebase_reference(new_origin);
    return reacquire(new_head, time + 3s);
}

bool jf17_ground_registration_with_low_speed_noise() {
    using namespace std::chrono_literals;
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.aircraft_position = {};
    constexpr std::array eye{4.625692, 0.79, -0.033275};
    const auto start = CockpitPoseHoldover::Clock::time_point{1s};
    const XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
    CockpitPoseHoldover holdover;
    for (unsigned frame = 0; frame <= 25; ++frame) {
        // Low-amplitude position oscillation with instantaneous velocities around 0.059 m/s.
        const double movement = 0.00117506 * (frame % 16 <= 8 ? frame % 16 : 16 - frame % 16);
        sample.aircraft_position[0] = movement;
        sample.camera_position = {movement + eye[0], eye[1], eye[2]};
        holdover.observe(register_cockpit_camera(sample), sample, head, start + frame * 20ms);
    }
    const auto parked = register_cockpit_camera(sample);
    const auto actual = holdover.locate(head, start + 500ms);
    return parked.pose && actual && holdover.stationary() && std::abs(actual->eye[0] - parked.pose->eye[0]) < 0.001;
}

bool jf17_recenter_reacquires_the_parked_cockpit() {
    using namespace std::chrono_literals;
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.aircraft_position = {};
    sample.camera_position = {4.68, 0.79, 0.0};
    const auto original = register_cockpit_camera(sample);
    const XrPosef head{{0, 0, 0, 1}, {0.10f, 0.03f, -0.08f}};
    const auto start = CockpitPoseHoldover::Clock::time_point{1s};
    CockpitPoseHoldover holdover;
    holdover.observe(original, sample, head, start - 200ms);
    holdover.observe(original, sample, head, start);
    if (!holdover.locate(head, start)) {
        return false;
    }

    const auto released = start + 1s;
    holdover.begin_recenter();
    holdover.reset(); // Suspending the DCS hook must not clear the recenter wait.
    for (auto time = start + 20ms; time < released; time += 20ms) {
        holdover.observe(original, sample, head, time);
        if (!holdover.waiting_for_recenter(time) || holdover.locate(head, time)) {
            return false;
        }
    }
    holdover.release_recenter(released);
    holdover.release_recenter(released + 20ms); // Repeated unheld input must not move the deadline.
    for (auto time = released; time < released + 250ms; time += 20ms) {
        holdover.observe(original, sample, head, time);
        if (!holdover.waiting_for_recenter(time) || holdover.locate(head, time)) {
            return false;
        }
    }

    // DCS moved the virtual eye without moving the physical headset.
    sample.camera_position = {4.76, 0.84, -0.09};
    const auto recentered = register_cockpit_camera(sample);
    const auto resumed = released + 250ms;
    if (holdover.waiting_for_recenter(resumed) || !recentered.pose || !recentered.issue.empty()) {
        return false;
    }
    for (auto time = resumed; time <= resumed + 200ms; time += 20ms) {
        holdover.observe(recentered, sample, head, time);
    }
    const auto camera = holdover.locate(head, resumed + 200ms);
    if (!camera) {
        return false;
    }
    const std::optional points{project_cockpit_points(sample, *camera)};
    const std::optional expected_points{project_cockpit_points(sample, *recentered.pose)};
    const auto* expected = find_point(expected_points, "PNT_807");
    if (!expected || !at(find_point(points, "PNT_807"), expected->in_view)) {
        return false;
    }
    auto moved_head = head;
    moved_head.position.x += 0.04f;
    const auto moved_camera = holdover.locate(moved_head, resumed + 210ms);
    if (!moved_camera) {
        return false;
    }
    const std::optional moved_points{project_cockpit_points(sample, *moved_camera)};
    auto moved_expected = expected->in_view;
    moved_expected.x -= 0.04f;
    return at(find_point(moved_points, "PNT_807"), moved_expected);
}

bool jf17_keeps_the_registration_through_a_stop() {
    using namespace std::chrono_literals;
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.aircraft_position = {};
    sample.camera_position = {4.62, 0.79, 0.0};
    const auto initial = register_cockpit_camera(sample);
    if (!initial.pose) {
        return false;
    }
    CockpitPoseHoldover holdover;
    const auto start = CockpitPoseHoldover::Clock::time_point{1s};
    XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
    holdover.observe(initial, sample, head, start - 200ms);
    holdover.observe(initial, sample, head, start);
    bool mapped_parked{}, mapped_moving{}, mapped_stopped{};
    constexpr double speed = 6.5;
    for (unsigned frame = 1; frame < 168; ++frame) {
        const double seconds = .02 * frame;
        const auto lean = static_cast<float>(std::sin(5.0 * seconds));
        const float yaw = .08f * lean;
        head = {{0, std::sin(yaw / 2), 0, std::cos(yaw / 2)}, {.11f * lean, .075f * lean, -.055f * lean}};
        const auto travel = [](double time) { return speed * std::clamp(time - 0.85, 0.0, 1.3); };
        sample.aircraft_position[0] = travel(seconds);
        const double world_at_camera = travel(seconds - 0.014);
        const bool rolling = seconds > .85 && seconds < 2.15;
        // An export with a different head translation while parked must not pull the live registration.
        const double camera_head_gain = rolling ? 1.0 : 1.85;
        sample.camera_position = {world_at_camera + 4.62 - camera_head_gain * head.position.z,
                                  0.79 + camera_head_gain * head.position.y, camera_head_gain * head.position.x};
        sample.camera_forward = {std::cos(yaw), 0, -std::sin(yaw)};
        sample.camera_right = {std::sin(yaw), 0, std::cos(yaw)};
        const auto received = start + 20ms * frame;
        holdover.observe(register_cockpit_camera(sample), sample, head, received);
        const auto camera = holdover.locate(head, received);
        if (!camera || std::abs(camera->eye[0] - initial.pose->eye[0] + head.position.z) > .001 ||
            std::abs(camera->eye[1] - initial.pose->eye[1] - head.position.y) > .001 ||
            std::abs(camera->eye[2] - initial.pose->eye[2] - head.position.x) > .001 ||
            std::abs(camera->forward[2] + std::sin(yaw)) > .001) {
            std::cerr << "Seat registration changed while rolling or stopped at frame " << frame << '\n';
            return false;
        }
        mapped_parked |= holdover.stationary() && seconds < .85;
        mapped_moving |= !holdover.stationary() && rolling;
        mapped_stopped |= holdover.stationary() && seconds > 2.15;
    }
    return mapped_parked && mapped_moving && mapped_stopped;
}

bool jf17_taxi_turns_and_bumps_with_delayed_pose() {
    using namespace std::chrono_literals;
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.aircraft_position = {};
    sample.camera_position = {4.62, 0.79, 0.0};
    const auto parked = register_cockpit_camera(sample);
    if (!parked.pose) {
        return false;
    }
    const auto start = CockpitPoseHoldover::Clock::time_point{1s};
    const auto head_at = [](double seconds) {
        const auto lean = static_cast<float>(std::clamp((seconds - 1.05) / 0.24, 0.0, 1.0));
        return XrPosef{{0, 0, 0, 1}, {0.075f * lean, 0.045f * lean, -0.025f * lean}};
    };
    const auto attitude_at = [](double seconds) {
        return std::array{0.19 * std::sin(2.0 * seconds), 0.045 * std::sin(6.0 * seconds), 0.0};
    };
    const auto position_at = [](double seconds) {
        const auto travel = std::max(0.0, seconds - 0.35);
        return std::array{0.95 * travel + 0.12 * std::sin(2.6 * travel),
                          0.014 * (1.0 - std::cos(6.0 * travel)), 0.13 * (1.0 - std::cos(1.3 * travel))};
    };
    CockpitPoseHoldover holdover;
    holdover.observe(parked, sample, head_at(0), start - 200ms);
    holdover.observe(parked, sample, head_at(0), start);
    for (unsigned frame = 1; frame <= 175; ++frame) {
        const double seconds = 0.02 * frame;
        const double camera_time = std::max(0.0, seconds - 0.16);
        sample.aircraft_position = position_at(seconds);
        sample.attitude = attitude_at(seconds);
        const auto [heading, pitch, bank] = attitude_at(camera_time);
        const double ch = std::cos(heading), sh = std::sin(heading);
        const double cp = std::cos(pitch), sp = std::sin(pitch);
        sample.camera_forward = {ch * cp, sp, sh * cp};
        sample.camera_up = {-ch * sp, cp, -sh * sp};
        sample.camera_right = {-sh, 0.0, ch};
        sample.camera_position = position_at(camera_time);
        const auto old_head = head_at(camera_time).position;
        // Unsynchronized camera motion must not be fed back into the aircraft-relative eye position.
        const double vertical_skew = frame > 25 ? 0.032 * std::sin(frame * 0.46) : 0.0;
        const double lateral_skew = frame > 25 ? 0.045 * std::sin(frame * 0.31) : 0.0;
        for (unsigned axis = 0; axis < 3; ++axis) {
            sample.camera_position[axis] += (4.62 - old_head.z) * sample.camera_forward[axis] +
                (0.79 + old_head.y + vertical_skew) * sample.camera_up[axis] +
                (old_head.x + lateral_skew) * sample.camera_right[axis];
        }
        const auto head = head_at(seconds);
        const auto time = start + 20ms * frame;
        holdover.observe(register_cockpit_camera(sample), sample, head, time);
        const auto camera = holdover.locate(head, time);
        if (!camera || std::abs(camera->eye[0] - parked.pose->eye[0] + head.position.z) > 0.001 ||
            std::abs(camera->eye[1] - parked.pose->eye[1] - head.position.y) > 0.001 ||
            std::abs(camera->eye[2] - parked.pose->eye[2] - head.position.x) > 0.001) {
            std::cerr << "Taxi attitude or past head pose shifted the camera at frame " << frame << '\n';
            return false;
        }
    }
    return true;
}

bool jf17_recovers_camera_motion_in_turns(double speed) {
    using namespace std::chrono_literals;
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.aircraft_position = {};
    sample.camera_position = {4.62, 0.79, 0.0};
    const auto parked = register_cockpit_camera(sample);
    if (!parked.pose) {
        return false;
    }
    const auto start = CockpitPoseHoldover::Clock::time_point{1s};
    const XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
    const auto attitude_at = [](double seconds) {
        return std::array{0.24 * seconds, 0.07 * std::sin(4.0 * seconds), 0.0};
    };
    const auto position_at = [speed](double seconds) {
        return std::array{speed * std::sin(.24 * seconds) / .24,
                          speed * .0175 * (1.0 - std::cos(4.0 * seconds)),
                          speed * (1.0 - std::cos(.24 * seconds)) / .24};
    };
    CockpitPoseHoldover holdover;
    holdover.observe(parked, sample, head, start - 200ms);
    holdover.observe(parked, sample, head, start);
    for (unsigned frame = 1; frame <= 110; ++frame) {
        const double now = frame * .016;
        const double then = now - .014;
        sample.aircraft_position = position_at(now);
        sample.attitude = attitude_at(now);
        const auto [yaw, pitch, bank] = attitude_at(then);
        const auto ch = std::cos(yaw), sh = std::sin(yaw);
        const auto cp = std::cos(pitch), sp = std::sin(pitch);
        const std::array forward{ch * cp, sp, sh * cp};
        const std::array up{-ch * sp, cp, -sh * sp};
        const std::array right{-sh, 0.0, ch};
        sample.camera_position = position_at(then);
        const auto sway = [](double seconds) { return 0.04 * std::sin(1.3 * seconds); };
        const auto bounce = [](double seconds) { return 0.035 * std::sin(1.4 * seconds); };
        constexpr double camera_yaw = 0.008;
        for (unsigned axis = 0; axis < 3; ++axis) {
            sample.camera_position[axis] += 4.62 * forward[axis] +
                (0.79 + bounce(then)) * up[axis] + sway(then) * right[axis];
            sample.camera_forward[axis] = std::cos(camera_yaw) * forward[axis] + std::sin(camera_yaw) * right[axis];
            sample.camera_up[axis] = up[axis];
            sample.camera_right[axis] = std::cos(camera_yaw) * right[axis] - std::sin(camera_yaw) * forward[axis];
        }
        const auto time = start + frame * 16ms;
        holdover.observe(register_cockpit_camera(sample), sample, head, time);
        const auto camera = holdover.locate(head, time);
        const auto delay = holdover.camera_delay();
        if (frame > 18 && (!delay || std::abs(*delay - .014) > .002 || !camera ||
            std::abs(camera->eye[0] - parked.pose->eye[0]) > .001 ||
            std::abs(camera->eye[1] - parked.pose->eye[1] - bounce(now)) > .008 ||
            std::abs(camera->eye[2] - parked.pose->eye[2] - sway(now)) > .009 ||
            std::abs(camera->forward[2]) > .001)) {
            std::cerr << "Turn at " << speed << " m/s lost camera motion at frame " << frame << '\n';
            return false;
        }
    }
    return true;
}

bool jf17_head_motion_with_newer_camera_pose() {
    using namespace std::chrono_literals;
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.aircraft_position = {};
    sample.camera_position = {4.62, 0.79, 0.0};
    const auto parked = register_cockpit_camera(sample);
    if (!parked.pose) {
        return false;
    }
    constexpr double speed = 206.9;
    constexpr double turn = .25;
    constexpr double export_delay = .016;
    const auto start = CockpitPoseHoldover::Clock::time_point{1s};
    const XrPosef centered{{0, 0, 0, 1}, {0, 0, 0}};
    const auto position_at = [](double time) {
        return std::array{speed * std::sin(time * turn) / turn, 0.0,
                          speed * (1.0 - std::cos(time * turn)) / turn};
    };
    CockpitPoseHoldover holdover;
    holdover.observe(parked, sample, centered, start - 200ms);
    holdover.observe(parked, sample, centered, start);
    for (unsigned frame = 1; frame <= 110; ++frame) {
        const double now = frame * .016;
        const double then = now - export_delay;
        const float lean = frame > 75 ? 0.0f : static_cast<float>(std::sin(7.0 * now));
        const float yaw = .10f * lean;
        const XrPosef head{{0, std::sin(yaw * .5f), 0, std::cos(yaw * .5f)},
                           {.075f * lean, .065f * lean, -.045f * lean}};
        sample.aircraft_position = position_at(now);
        sample.attitude = {now * turn, 0.0, 0.0};
        const auto older_heading = then * turn;
        const auto ch = std::cos(older_heading), sh = std::sin(older_heading);
        const double camera_heading = older_heading - yaw + (frame > 75 ? (frame % 2 ? .012 : -.012) : 0.0);
        sample.camera_forward = {std::cos(camera_heading), 0.0, std::sin(camera_heading)};
        sample.camera_up = {0, 1, 0};
        sample.camera_right = {-std::sin(camera_heading), 0.0, std::cos(camera_heading)};
        const auto older_position = position_at(then);
        // DCS combines the previous airframe with the current headset translation and rotation.
        const double forward = 4.62 - head.position.z;
        const double right = head.position.x;
        sample.camera_position = {older_position[0] + ch * forward - sh * right,
                                  0.79 + head.position.y + (frame > 75 ? (frame % 2 ? .004 : -.004) : 0.0),
                                  older_position[2] + sh * forward + ch * right};
        const auto time = start + frame * 16ms;
        holdover.observe(register_cockpit_camera(sample), sample, head, time);
        const auto camera = holdover.locate(head, time);
        if (!camera || std::abs(camera->eye[0] - parked.pose->eye[0] + head.position.z) > .001 ||
            std::abs(camera->eye[1] - parked.pose->eye[1] - head.position.y) > .001 ||
            std::abs(camera->eye[2] - parked.pose->eye[2] - head.position.x) > .001 ||
            std::abs(camera->forward[2] + std::sin(yaw)) > .001) {
            std::cerr << "Asynchronous head motion changed the render pose at frame " << frame << '\n';
            return false;
        }
    }
    return true;
}

bool animated_and_hidden_controls() {
    auto sample = level_hornet();
    auto points = build_cockpit_points(sample);
    if (!at(find_point(points, "pnt_07"), {0.0696f, -0.2572f, -0.5149f}) ||
        find_point(points, "pnt_226") || find_point(points, "pnt_475")) {
        return false;
    }
    sample.arguments = {{226, 0.125f}, {228, 0.45f}, {7, 1.0f}, {71, 0.0f}, {74, 0.0f}, {475, 0.0f}};
    points = build_cockpit_points(sample);
    if (!at(find_point(points, "pnt_07"), {0.0696f, -0.2577f, -0.5171f}) ||
        !at(find_point(points, "pnt_226"), {-0.334625f, -0.657075f, -0.556475f}) ||
        find_point(points, "pnt_475")) {
        return false;
    }
    sample.arguments.emplace_back(575, 0.5f);
    points = build_cockpit_points(sample);
    if (!at(find_point(points, "pnt_475"), {-0.0451f, -0.5484f, -0.4512f})) {
        return false;
    }
    sample.arguments.back().second = 0.51f;
    return !find_point(build_cockpit_points(sample), "pnt_475");
}

bool sparse_pose_grid() {
    auto sample = level_hornet();
    sample.aircraft = "TF-51D";
    sample.aircraft_position = {};
    sample.camera_position = {-1.475, 0.718, 0.0};
    sample.arguments = {{180, 0.5f}, {181, 0.0f}, {182, 0.0f}, {189, 0.0f}};
    if (!at(find_point(build_cockpit_points(sample), "pnt_176"), {0.0975f, -0.58415f, -0.7838f})) {
        return false;
    }
    sample.arguments[1].second = 0.5f;
    return !find_point(build_cockpit_points(sample), "pnt_176");
}

bool angular_selection() {
    const std::array points{
        CockpitPoint{{0.0f, 0.0f, 0.1f}, "behind", ""},
        CockpitPoint{{0.1f, 0.0f, -1.0f}, "farther angle", ""},
        CockpitPoint{{0.2f, 0.0f, -5.0f}, "closer angle", ""},
        CockpitPoint{{0.0f, std::numeric_limits<float>::infinity(), -1.0f}, "invalid", ""},
    };
    constexpr XrVector3f forward{0.0f, 0.0f, -2.0f};
    return closest_cockpit_point(forward, points, 3.0f) == 2 &&
           !closest_cockpit_point(forward, points, 2.0f) &&
           !closest_cockpit_point(forward, points, 0.0f) &&
           !closest_cockpit_point({0.0f, 0.0f, 1.0f}, points, 180.0f);
}

bool displaced_eye_origin() {
    const std::array points{
        CockpitPoint{{0.0f, 0.0f, -0.4f}, "straight ahead of viewer", ""},
        CockpitPoint{{0.02f, 0.0f, -0.4f}, "straight ahead of eye", ""},
    };
    constexpr XrVector3f forward{0.0f, 0.0f, -1.0f};
    constexpr XrVector3f eye{0.02f, 0.0f, 0.0f};
    return closest_cockpit_point(forward, points, 1.5f) == 0 &&
           closest_cockpit_point(forward, points, 1.5f, eye) == 1;
}

bool catalog_reloads_custom_files() {
    using namespace std::chrono_literals;
    const auto folder = std::filesystem::temp_directory_path() / ("dcs-eyes-catalog-test-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto custom = folder / "cockpits";
    const auto path = custom / "test.json";
    struct Fixture {
        std::filesystem::path path;
        ~Fixture() {
            std::error_code error;
            std::filesystem::remove(path, error);
            std::filesystem::remove(path.parent_path(), error);
            std::filesystem::remove(path.parent_path().parent_path(), error);
        }
    } fixture{path};
    std::filesystem::create_directories(custom);
    const auto write = [&](std::string_view control) {
        std::ofstream(path) << R"({
            "format":"dcs-cockpit-controls/1", "aircraft":"Test Mod", "unit_type":"Test-Mod",
            "frame":{"units":"metres","axes":{"x":"forward","y":"up","z":"right"}},
            "seats":[{"seat":1,"eye_point":[0,0,0],"cockpit_local_point":[0,0,0],
                      "head_limits":{"x":[-0.2,0.2],"y":[-0.2,0.2],"z":[-0.2,0.2]}}],
            "controls":[{"name":")" << control << R"(","position":[0.6,0,0],"commands":[100]}]
        })";
    };
    write("Old knob");
    refresh_cockpit_catalog(folder);
    const auto before = find_cockpit("Test-Mod");
    if (!before || before->controls[0].name != "Old knob") {
        return false;
    }
    write("Replacement knob");
    std::this_thread::sleep_for(760ms);
    refresh_cockpit_catalog(folder);
    const auto after = find_cockpit("Test Mod");
    if (!after || after == before || after->controls[0].name != "Replacement knob" ||
        before->controls[0].name != "Old knob") {
        return false;
    }
    std::ofstream(path) << "{bad JSON";
    std::this_thread::sleep_for(760ms);
    refresh_cockpit_catalog(folder);
    return find_cockpit("Test-Mod") == after;
}

} // namespace

int main() {
    refresh_cockpit_catalog(DCS_EYES_CATALOG_DIRECTORY);
    if (!catalog_and_camera_validation()) {
        std::cerr << "Cockpit catalog, camera validation or level projection failed\n";
        return 1;
    }
    if (!banked_aircraft_and_moved_head()) {
        std::cerr << "Cockpit projection with an inclined aircraft and translated, rotated head failed\n";
        return 1;
    }
    if (!bundled_f16_animated_control()) {
        std::cerr << "Bundled F-16C map failed to resolve an animated cockpit control\n";
        return 1;
    }
    if (!jf17_without_draw_arguments()) {
        std::cerr << "JF-17 cockpit mapping without draw arguments failed\n";
        return 1;
    }
    if (!jf17_camera_displacement()) {
        std::cerr << "JF-17 head pose recovery during DCS camera displacement failed\n";
        return 1;
    }
    if (!jf17_reanchors_after_stopping()) {
        std::cerr << "JF-17 moving registration and post-stop correction failed\n";
        return 1;
    }
    if (!jitter_while_parked()) {
        std::cerr << "Parked cockpit pose smoothing or live tracked head motion failed\n";
        return 1;
    }
    if (!jf17_snapping_while_taxiing()) {
        std::cerr << "JF-17 pose holdover failed with delayed or repeated taxi exports\n";
        return 1;
    }
    if (!jf17_accelerating_camera_lag()) {
        std::cerr << "JF-17 pose holdover failed while accelerating into flight\n";
        return 1;
    }
    if (!jf17_air_spawn_reuses_measured_seat() || !jf17_cold_air_spawn_refines_with_speed_changes()) {
        std::cerr << "JF-17 airborne spawn failed to reuse or refine the eye position\n";
        return 1;
    }
    if (!jf17_cold_air_spawn_refines_at_constant_speed()) {
        std::cerr << "JF-17 constant-speed stereo registration failed\n";
        return 1;
    }
    if (!jf17_ground_registration_with_low_speed_noise()) {
        std::cerr << "JF-17 ground registration with low-speed noise failed\n";
        return 1;
    }
    if (!jf17_recenter_reacquires_the_parked_cockpit()) {
        std::cerr << "JF-17 parked cockpit snap points did not follow VR recentering\n";
        return 1;
    }
    if (!jf17_keeps_the_registration_through_a_stop()) {
        std::cerr << "JF-17 changed cockpit registration at the taxi stop\n";
        return 1;
    }
    if (!jf17_taxi_turns_and_bumps_with_delayed_pose()) {
        std::cerr << "JF-17 taxi failed to keep the eye position stable while following real head movement\n";
        return 1;
    }
    if (!jf17_recovers_camera_motion_in_turns(6.5) || !jf17_recovers_camera_motion_in_turns(186.6)) {
        std::cerr << "JF-17 turn alignment failed to preserve local camera movement\n";
        return 1;
    }
    if (!jf17_head_motion_with_newer_camera_pose()) {
        std::cerr << "JF-17 head movement was reapplied as a turn correction\n";
        return 1;
    }
    if (!animated_and_hidden_controls() || !sparse_pose_grid()) {
        std::cerr << "Cockpit draw argument interpolation or visibility failed\n";
        return 1;
    }
    if (!angular_selection() || !displaced_eye_origin()) {
        std::cerr << "Closest visible cockpit-point selection failed\n";
        return 1;
    }
    if (!catalog_reloads_custom_files()) {
        std::cerr << "Cockpit file reload or retention of the last valid model failed\n";
        return 1;
    }
}
