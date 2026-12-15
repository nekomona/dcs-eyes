#include "cockpit_pose.hpp"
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
    sample.pair_sequence = 2;
    sample.pair_interval = 0.02;
    sample.previous_position = {10000000.0, 230.0, -10000000.0};
    sample.camera_position = {10000003.583, 231.256, -10000000.0};
    sample.camera_forward = {1.0, 0.0, 0.0};
    sample.camera_up = {0.0, 1.0, 0.0};
    sample.camera_right = {0.0, 0.0, 1.0};
    return sample;
}

std::optional<std::vector<CockpitPoint>> build_cockpit_points(const CockpitViewSample& sample,
                                                            CockpitRegistration* registration = nullptr) {
    const auto result = register_cockpit_camera(sample);
    if (registration) {
        *registration = result;
    }
    return result.pose ? std::optional{project_cockpit_points(sample, *result.pose, result.model)} : std::nullopt;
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
    if (!find_cockpit("FA-18C_hornet") || !find_cockpit("FA-18C") || !find_cockpit("JF-17") ||
        !find_cockpit("TF-51D") || find_cockpit("Su-25T") ||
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
    sample.previous_attitude[0] = std::numeric_limits<double>::quiet_NaN();
    return !build_cockpit_points(sample);
}

bool banked_aircraft_and_moved_head() {
    auto sample = level_hornet();
    const double pi = std::numbers::pi;
    sample.previous_attitude = {pi / 2, pi / 6, pi / 2};
    const double axis = std::sqrt(3.0) / 2.0;
    // The head moves 10 cm right in the cockpit, then looks toward the right wing.
    sample.camera_forward = {0.0, -axis, 0.5};
    sample.camera_up = {-1.0, 0.0, 0.0};
    sample.camera_right = {0.0, -0.5, -axis};
    sample.camera_position = {sample.previous_position[0] - 1.256,
                              sample.previous_position[1] + 3.583 * 0.5 - 0.1 * axis,
                              sample.previous_position[2] + 3.583 * axis + 0.1 * 0.5};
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
    sample.previous_position = {};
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
    sample.previous_position = {};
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

bool paired_camera_uses_previous_transform() {
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.previous_position = {};
    sample.camera_position = {4.68, 0.79, 0.0};
    const auto parked = register_cockpit_camera(sample);
    if (!parked.pose) {
        return false;
    }
    // At 200 m/s the current ownship position has advanced 4 m.
    sample.aircraft_position[0] = 4.0;
    const auto moving = register_cockpit_camera(sample);
    if (!moving.pose || moving.pose->eye != parked.pose->eye || moving.pose->forward != parked.pose->forward) {
        return false;
    }
    sample.previous_position[0] = 0.02;
    sample.previous_attitude[0] = 0.01;
    const auto next = register_cockpit_camera(sample);
    if (!next.pose || next.pose->eye == moving.pose->eye || next.pose->forward == moving.pose->forward) {
        return false;
    }
    sample.previous_position[0] = 30.0;
    if (register_cockpit_camera(sample).pose) {
        return false;
    }
    sample.previous_position = {};
    sample.pair_interval = 0.1;
    if (register_cockpit_camera(sample).pose) {
        return false;
    }
    sample.pair_interval = 0.02;
    sample.pair_sequence = 0;
    return !register_cockpit_camera(sample).pose;
}

bool paired_cockpit_follows_head() {
    auto sample = level_hornet();
    sample.aircraft = "JF-17";
    sample.previous_position = {};
    sample.camera_position = {4.68, 0.79, 0.0};
    const auto registration = register_cockpit_camera(sample);
    if (!registration.pose) {
        return false;
    }
    PairedDisplay display;
    const auto& camera = *registration.pose;
    XrPosef head{{0, 0, 0, 1}, {0, 0, 0}};
    if (display.update(camera, head, 1, 10'000'000) || display.update(camera, head, 1, 20'000'000) ||
        display.update(camera, head, 3, 30'000'000) || display.update(camera, head, 4, 40'000'000) ||
        !display.update(camera, head, 5, 50'000'000)) {
        return false;
    }

    head.position = {0.1f, 0.03f, -0.05f};
    const auto moved = display.update(camera, head, 5, 60'000'000);
    if (!moved) {
        return false;
    }
    const auto points = project_cockpit_points(sample, *moved, registration.model);
    const auto mfcd = std::ranges::find(points, "PNT_807", &CockpitPoint::name);
    if (mfcd == points.end() || !at(&*mfcd, {0.1767f, -0.3668f, -0.4653f})) {
        return false;
    }

    // A reused camera sample can remain at the old pose while the head rotates.
    const float half = std::sqrt(0.5f);
    head.orientation = {0, half, 0, half};
    const auto turned = display.update(camera, head, 5, 70'000'000);
    if (!turned || std::abs(turned->forward[2] + 1.0) > 1e-6) {
        return false;
    }

    // After a discontinuity, require a fresh registration.
    head = {{0, 0, 0, 1}, {0, 0, 0}};
    return !display.update(camera, head, 6, 300'000'000) &&
           !display.update(camera, head, 7, 310'000'000) &&
            display.update(camera, head, 8, 320'000'000).has_value();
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
    sample.previous_position = {};
    // The default eye position relative to the explicit main panel origin.
    sample.camera_position = {-1.574, 0.775, 0.0};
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
    if (!paired_camera_uses_previous_transform() || !paired_cockpit_follows_head()) {
        std::cerr << "Paired cockpit registration or tracked head motion failed\n";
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
