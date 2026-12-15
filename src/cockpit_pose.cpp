#include "cockpit_pose.hpp"

#include "gaze.hpp"

#include <cmath>

namespace dcs_eyes {
namespace {

using Vector = std::array<double, 3>;

bool finite(const Vector& vector) noexcept {
    return std::isfinite(vector[0]) && std::isfinite(vector[1]) && std::isfinite(vector[2]);
}

bool valid_head(XrPosef head) noexcept {
    const auto [x, y, z, w] = head.orientation;
    return finite({head.position.x, head.position.y, head.position.z}) &&
           std::abs(x * x + y * y + z * z + w * w - 1.0f) <= 0.01f;
}

Vector in_aircraft(const CockpitCamera& anchor, XrVector3f view_vector) noexcept {
    // OpenXR VIEW is +X right, +Y up and -Z forward.
    const auto [x, y, z] = view_vector;
    return {anchor.right[0] * x + anchor.up[0] * y - anchor.forward[0] * z,
            anchor.right[1] * x + anchor.up[1] * y - anchor.forward[1] * z,
            anchor.right[2] * x + anchor.up[2] * y - anchor.forward[2] * z};
}

std::optional<CockpitCamera> tracked_camera(const CockpitCamera& camera, XrPosef old_head,
                                            XrPosef head_in_local) noexcept {
    if (!valid_head(head_in_local)) {
        return std::nullopt;
    }
    const auto [x, y, z, w] = old_head.orientation;
    const XrQuaternionf local_to_old_view{-x, -y, -z, w};
    const XrVector3f head_delta{head_in_local.position.x - old_head.position.x,
                                head_in_local.position.y - old_head.position.y,
                                head_in_local.position.z - old_head.position.z};
    // Large jumps can follow tracking recovery or a reference-space change.
    if (!(std::hypot(head_delta.x, head_delta.y, head_delta.z) <= 0.8f)) {
        return std::nullopt;
    }

    const auto rotate_into_aircraft = [&](XrVector3f vector_in_local) -> std::optional<Vector> {
        const auto in_view = rotate_direction(local_to_old_view, vector_in_local);
        return in_view ? std::optional{in_aircraft(camera, *in_view)} : std::nullopt;
    };
    const auto current_axis = [&](XrVector3f axis) -> std::optional<Vector> {
        const auto in_local = rotate_direction(head_in_local.orientation, axis);
        return in_local ? rotate_into_aircraft(*in_local) : std::nullopt;
    };
    const auto shift = rotate_into_aircraft(head_delta);
    const auto forward = current_axis({0.0f, 0.0f, -1.0f});
    const auto up = current_axis({0.0f, 1.0f, 0.0f});
    const auto right = current_axis({1.0f, 0.0f, 0.0f});
    if (!shift || !forward || !up || !right) {
        return std::nullopt;
    }
    return CockpitCamera{
        {camera.eye[0] + (*shift)[0], camera.eye[1] + (*shift)[1], camera.eye[2] + (*shift)[2]},
        *forward, *up, *right,
    };
}

} // namespace

std::optional<CockpitCamera> PairedDisplay::update(const CockpitCamera& camera, XrPosef head, std::uint64_t current,
                                                   XrTime t) noexcept {
    if (!valid_head(head) || !current) {
        *this = {};
        return {};
    }
    if (current < seq || t < last || t - last > 150000000) {
        *this = {};
    }
    const bool fresh = current != seq;
    const bool skipped = seq && current > seq + 1;
    seq = current;
    last = t;
    const auto matches = [&](const CockpitCamera& predicted, double metres, double radians) {
        const auto close = [](const auto& a, const auto& b, double tolerance) {
            return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]) <= tolerance;
        };
        return close(predicted.eye, camera.eye, metres) && close(predicted.forward, camera.forward, radians) &&
               close(predicted.up, camera.up, radians);
    };
    // An export can already describe the next display frame. Keep the common
    // transform and apply the full current 6DoF delta, never smoothing head motion.
    auto display = aligned ? tracked_camera(aligned->camera, aligned->head, head) : std::nullopt;
    // Validate the rigid transform without injecting per-export aircraft jitter.
    if (display && matches(*display, 0.012, 0.0035)) {
        confirmed = t;
        candidate.reset();
        votes = 0;
        return display;
    }
    // Three consistent observations acquire the transform. Reused or skipped exports
    // cannot establish it; tolerate up to 250 ms of disagreement once acquired.
    if (fresh && !skipped) {
        const auto check = candidate ? tracked_camera(candidate->camera, candidate->head, head) : std::nullopt;
        if (check && matches(*check, 0.002, 0.001)) {
            ++votes;
        } else {
            candidate = Match{camera, head};
            votes = 1;
        }
        if (votes >= 3) {
            aligned = Match{camera, head};
            confirmed = t;
            candidate.reset();
            votes = 0;
            return camera;
        }
    }
    if (display && t - confirmed <= 250000000) {
        return display;
    }
    aligned.reset();
    return {};
}

} // namespace dcs_eyes
