#pragma once
#include "gaze.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace dcs_eyes {
// Filter the fixation in tracking space, never the moving headset or the screen pixel.
struct Fixation {
    struct Sample {
        XrVector3f origin, ray;
        XrTime time, stamp;
    };
    std::array<Sample, 5> history{};
    unsigned count{};
    XrTime suspect{}, suspect_stamp{};
    static XrVector3f add(XrVector3f a, XrVector3f b, float k = 1) {
        return {a.x + k * b.x, a.y + k * b.y, a.z + k * b.z};
    }
    static float length(XrVector3f a) { return std::hypot(a.x, a.y, a.z); }
    XrVector3f update(XrPosef h, XrVector3f eye, XrVector3f ray, float range, XrTime t, XrTime stamp) {
        const auto q = h.orientation;
        const auto rotated = rotate_direction(q, ray);
        const auto offset = rotate_direction(q, eye);
        if (!rotated || !(range > 0.1f && range < 3.f)) {
            count = 0;
            return ray;
        }
        const auto origin = offset ? add(h.position, *offset) : h.position;
        if (count && t < history[0].time) {
            count = 0;
        }
        while (count && t - history[count - 1].time > 65000000) {
            --count;
        }
        if (!count) {
            suspect = 0;
        }
        if (!count || !stamp || history[0].stamp != stamp || t - history[0].time > 30000000) {
            // Compare at the estimated fixation depth. An alternating outlier can
            // be a majority in every other median window. Require one further
            // distinct eye sample for a moderate step; pass large saccades now.
            bool accept = true;
            if (count) {
                const auto& prev = history[0];
                const auto delta = add(prev.origin, origin, -1);
                const auto expected = add(delta, prev.ray, range);
                const float change = length(add(expected, *rotated, -length(expected))) / range;
                if (change > 0.013f) {
                    if (change > 0.087f || (suspect && (!stamp || stamp != suspect_stamp || t - suspect > 25000000))) {
                        count = 0;
                    } else {
                        if (!suspect) {
                            suspect = t;
                            suspect_stamp = stamp;
                        }
                        accept = false;
                    }
                }
            }
            if (accept) {
                suspect = 0;
                count = std::min(5u, count + 1);
                for (unsigned i = count - 1; i > 0; --i) {
                    history[i] = history[i - 1];
                }
                history[0] = {origin, *rotated, t, stamp};
            }
        }
        std::array<float, 5> x{}, y{}, z{};
        const auto sample_count = std::min<std::size_t>(count, x.size());
        if (!sample_count) {
            return ray;
        }
        for (std::size_t i = 0; i < sample_count; ++i) {
            const auto& a = history[i];
            const auto delta = add(a.origin, origin, -1);
            const float along = delta.x * a.ray.x + delta.y * a.ray.y + delta.z * a.ray.z;
            auto v = add(delta, a.ray, range - along);
            x[i] = v.x;
            y[i] = v.y;
            z[i] = v.z;
        }
        const auto median = [&](auto& v) {
            std::fill(v.begin() + sample_count, v.end(), std::numeric_limits<float>::infinity());
            std::sort(v.begin(), v.end());
            return (v[sample_count / 2] + v[(sample_count - 1) / 2]) * 0.5f;
        };
        const auto local = XrVector3f{median(x), median(y), median(z)};
        const auto result = rotate_direction({-q.x, -q.y, -q.z, q.w}, local);
        if (!result || !(length(*result) > 0.01f)) {
            return ray;
        }
        return add({}, *result, 1.f / length(*result));
    }
};
} // namespace dcs_eyes
