#pragma once
#include "gaze.hpp"
#include <cmath>

namespace dcs_eyes {
// Re-express the same metric fixation in the headset at mouse submission.
// Never extrapolate velocity or move the cockpit reference to compensate for latency.
inline std::optional<XrVector3f> cursor_at_output(XrVector3f point, XrPosef frame, XrPosef output,
                                                  XrDuration age) noexcept {
    if (age <= 0 || age > 60000000) {
        return {};
    }
    const auto delta = XrVector3f{frame.position.x - output.position.x, frame.position.y - output.position.y,
                                  frame.position.z - output.position.z};
    const auto [x, y, z, w] = output.orientation;
    const auto& q = frame.orientation;
    if (!(std::hypot(delta.x, delta.y, delta.z) <= .08f &&
          std::abs(q.x * x + q.y * y + q.z * z + q.w * w) >= .9961947f)) {
        return {};
    }
    const auto local = rotate_direction(q, point);
    if (!local) {
        return {};
    }
    const auto p = rotate_direction({-x, -y, -z, w}, {local->x + delta.x, local->y + delta.y, local->z + delta.z});
    if (!p || !(p->z < -.01f) || !std::isfinite(p->x) || !std::isfinite(p->y)) {
        return {};
    }
    return p;
}
} // namespace dcs_eyes
