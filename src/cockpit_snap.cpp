#include "cockpit_snap.hpp"

#include "cockpit_view.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>

namespace dcs_eyes {
namespace {

using Vector = std::array<double, 3>;

Vector subtract(const Vector& a, const Vector& b) noexcept {
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

double dot(const Vector& a, const Vector& b) noexcept {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

Vector cross(const Vector& a, const Vector& b) noexcept {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

Vector scaled(const Vector& vector, double factor) noexcept {
    return {vector[0] * factor, vector[1] * factor, vector[2] * factor};
}

bool finite(const Vector& vector) noexcept {
    return std::ranges::all_of(vector, [](double value) { return std::isfinite(value); });
}

struct Basis {
    Vector forward;
    Vector up;
    Vector right;

    Vector in_local(const Vector& world) const noexcept {
        return {dot(world, forward), dot(world, up), dot(world, right)};
    }
};

Basis aircraft_basis(const Vector& attitude) noexcept {
    const auto [heading, pitch, bank] = attitude;
    const double ch = std::cos(heading), sh = std::sin(heading);
    const double cp = std::cos(pitch), sp = std::sin(pitch);
    const double cb = std::cos(bank), sb = std::sin(bank);
    // Heading increases towards world +Z. Positive pitch raises the nose and positive bank lowers the right wing.
    return {{ch * cp, sp, sh * cp},
            {-ch * sp * cb - sh * sb, cp * cb, -sh * sp * cb + ch * sb},
            {ch * sp * sb - sh * cb, -cp * sb, sh * sp * sb + ch * cb}};
}

std::optional<Basis> camera_basis(const CockpitViewSample& sample, const Basis& aircraft) noexcept {
    const auto& forward = sample.camera_forward;
    const auto& up = sample.camera_up;
    const auto& right = sample.camera_right;
    constexpr double tolerance = 0.02;
    const auto unit = [](const Vector& axis) { return finite(axis) && std::abs(dot(axis, axis) - 1.0) <= tolerance; };
    if (!unit(forward) || !unit(up) || !unit(right) || std::abs(dot(forward, up)) > tolerance ||
        std::abs(dot(forward, right)) > tolerance || std::abs(dot(up, right)) > tolerance ||
        dot(cross(forward, up), right) < 0.97) {
        return std::nullopt;
    }
    const auto f = scaled(forward, 1.0 / std::sqrt(dot(forward, forward)));
    const auto transverse = cross(f, up);
    const auto r = scaled(transverse, 1.0 / std::sqrt(dot(transverse, transverse)));
    return Basis{aircraft.in_local(f), aircraft.in_local(cross(r, f)), aircraft.in_local(r)};
}

const CockpitSeat* find_seat(const CockpitModel& aircraft, int index) noexcept {
    if (index == -1 && aircraft.seats.size() == 1) {
        return &aircraft.seats.front();
    }
    for (const auto& seat : aircraft.seats) {
        if (seat.index == index) {
            return &seat;
        }
    }
    return nullptr;
}

bool near_seat(const Vector& offset, const CockpitSeat& seat) noexcept {
    constexpr double allowance_metres = 0.20;
    for (std::size_t axis = 0; axis < offset.size(); ++axis) {
        if (offset[axis] < seat.lower[axis] - allowance_metres || offset[axis] > seat.upper[axis] + allowance_metres) {
            return false;
        }
    }
    return finite(offset);
}

class ArgumentValues {
public:
    ArgumentValues(std::span<const int> arguments, const CockpitViewSample& sample)
        : arguments_{arguments}, values_(arguments.size(), std::numeric_limits<float>::quiet_NaN()) {
        for (const auto& [argument, value] : sample.arguments) {
            const auto found = index(argument);
            if (found && std::isfinite(value)) {
                values_[*found] = value;
            }
        }
    }

    std::optional<float> get(int argument) const noexcept {
        const auto found = index(argument);
        if (found && std::isfinite(values_[*found])) {
            return values_[*found];
        }
        return std::nullopt;
    }

private:
    std::optional<std::size_t> index(int argument) const noexcept {
        const auto found = std::ranges::lower_bound(arguments_, argument);
        if (found != arguments_.end() && *found == argument) {
            return static_cast<std::size_t>(found - arguments_.begin());
        }
        return std::nullopt;
    }

    std::span<const int> arguments_;
    std::vector<float> values_;
};

bool visible(const CockpitControl& control, const ArgumentValues& arguments) noexcept {
    for (const auto& condition : control.visibility) {
        const auto value = arguments.get(condition.argument);
        if (!value || *value < condition.lower || *value > condition.upper) {
            return false;
        }
    }
    return true;
}

struct Bracket {
    float lower;
    float upper;
    double fraction;
};

Bracket bracket(std::span<const float> samples, float value) noexcept {
    const auto high = std::ranges::lower_bound(samples, value);
    if (high == samples.begin()) {
        return {*high, *high, 0.0};
    }
    if (high == samples.end()) {
        return {samples.back(), samples.back(), 0.0};
    }
    const auto low = *(high - 1);
    return {low, *high, (static_cast<double>(value) - low) / (static_cast<double>(*high) - low)};
}

double pose_weight(const CockpitMotionPose& pose, std::span<const Bracket> brackets) noexcept {
    double weight = 1.0;
    for (std::size_t axis = 0; axis < brackets.size(); ++axis) {
        const auto [lower, upper, fraction] = brackets[axis];
        const float value = pose.values[axis];
        if (value == lower) {
            weight *= 1.0 - fraction;
        } else if (value == upper) {
            weight *= fraction;
        } else {
            return 0.0;
        }
    }
    return weight;
}

std::optional<Vector> position(const CockpitControl& control, const ArgumentValues& arguments,
                               std::vector<Bracket>& brackets) {
    if (control.axes.empty()) {
        return control.rest;
    }
    const auto rest = control.sweep <= 0.01 ? std::optional{control.rest} : std::nullopt;
    brackets.clear();
    for (const auto& axis : control.axes) {
        const auto value = arguments.get(axis.argument);
        if (!value) {
            return rest;
        }
        brackets.push_back(bracket(axis.samples, *value));
    }
    Vector result{};
    double total_weight = 0.0;
    for (const auto& pose : control.poses) {
        const double weight = pose_weight(pose, brackets);
        for (std::size_t i = 0; i < result.size(); ++i) {
            result[i] += weight * pose.position[i];
        }
        total_weight += weight;
    }
    // Sparse pose grids are usable only where the captured states bracket all the live arguments.
    if (std::abs(total_weight - 1.0) > 1.0e-8) {
        return rest;
    }
    return scaled(result, 1.0 / total_weight);
}

std::optional<Vector> gaze_unit(XrVector3f ray) noexcept {
    if (ray.z >= 0.0f) {
        return std::nullopt;
    }
    const Vector direction{ray.x, ray.y, ray.z};
    const double length = std::hypot(direction[0], direction[1], direction[2]);
    if (!std::isfinite(length) || length <= 0.0) {
        return std::nullopt;
    }
    return scaled(direction, 1.0 / length);
}

} // namespace

bool cockpit_supported(std::string_view aircraft) noexcept {
    return find_cockpit(aircraft) != nullptr;
}

std::array<double, 3> world_vector_in_aircraft(const CockpitViewSample& sample,
                                              const std::array<double, 3>& world) noexcept {
    return aircraft_basis(sample.attitude).in_local(world);
}

CockpitRegistration register_cockpit_camera(const CockpitViewSample& sample) noexcept {
    return register_cockpit_camera(sample, sample.aircraft_position, sample.attitude);
}

CockpitRegistration register_cockpit_camera(const CockpitViewSample& sample, const Vector& aircraft_position,
                                            const Vector& attitude) noexcept {
    CockpitRegistration result{};
    result.model = sample.model ? sample.model : find_cockpit(sample.aircraft);
    const auto& model = result.model;
    if (!model) {
        result.issue = "Cockpit positions are unavailable for this aircraft.";
        return result;
    }
    if (!finite(aircraft_position) || !finite(attitude) || !finite(sample.camera_position)) {
        result.issue = "DCS reported an invalid cockpit camera or aircraft pose.";
        return result;
    }
    const auto* seat = find_seat(*model, sample.seat);
    if (!seat) {
        result.issue = "DCS reported an unmapped cockpit seat.";
        return result;
    }
    const auto aircraft = aircraft_basis(attitude);
    const auto camera = camera_basis(sample, aircraft);
    const auto eye = subtract(aircraft.in_local(subtract(sample.camera_position, aircraft_position)), seat->origin);
    const auto offset = subtract(eye, seat->eye);
    if (finite(offset)) {
        result.eye_offset = offset;
    }
    if (!camera || !result.eye_offset) {
        result.issue = "DCS reported invalid cockpit camera axes or position.";
        return result;
    }
    result.pose = CockpitCamera{eye, camera->forward, camera->up, camera->right};
    if (!near_seat(offset, *seat)) {
        result.issue = "DCS camera is outside the mapped cockpit seat.";
    }
    return result;
}

std::optional<std::vector<CockpitPoint>> build_cockpit_points(const CockpitViewSample& sample,
                                                            CockpitRegistration* registration) {
    const auto result = register_cockpit_camera(sample);
    if (registration) {
        *registration = result;
    }
    if (!result.issue.empty() || !result.pose) {
        return std::nullopt;
    }
    return project_cockpit_points(sample, *result.pose, result.model);
}

std::vector<CockpitPoint> project_cockpit_points(const CockpitViewSample& sample, const CockpitCamera& camera,
                                                std::shared_ptr<const CockpitModel> model) {
    std::vector<CockpitPoint> points;
    if (!model) {
        model = sample.model ? sample.model : find_cockpit(sample.aircraft);
    }
    if (!model) {
        return points;
    }
    const Basis axes{camera.forward, camera.up, camera.right};
    points.reserve(model->controls.size());
    const ArgumentValues arguments(model->arguments, sample);
    std::vector<Bracket> brackets;
    for (const auto& control : model->controls) {
        if (!visible(control, arguments)) {
            continue;
        }
        if (const auto model_position = position(control, arguments, brackets)) {
            const auto [forward, up, right] = axes.in_local(subtract(*model_position, camera.eye));
            points.push_back({{static_cast<float>(right), static_cast<float>(up), static_cast<float>(-forward)},
                              control.name, control.hint});
        }
    }
    return points;
}

std::optional<std::size_t> closest_cockpit_point(XrVector3f raw, std::span<const CockpitPoint> points,
                                                 float max_degrees, XrVector3f origin) noexcept {
    const auto direction = gaze_unit(raw);
    if (!direction || !std::isfinite(max_degrees) || max_degrees <= 0.0f) {
        return std::nullopt;
    }
    double best = std::cos(std::min(max_degrees, 180.0f) * (std::numbers::pi / 180.0));
    std::optional<std::size_t> closest;
    for (std::size_t index = 0; index < points.size(); ++index) {
        const auto& point = points[index].in_view;
        if (point.z >= 0.0f) {
            continue;
        }
        if (const auto target = gaze_unit({point.x - origin.x, point.y - origin.y, point.z - origin.z})) {
            const double alignment = std::clamp(dot(*direction, *target), -1.0, 1.0);
            if (alignment > best || (!closest && alignment == best)) {
                closest = index;
                best = alignment;
            }
        }
    }
    return closest;
}

} // namespace dcs_eyes
