#pragma once

#include "cockpit_snap.hpp"

#include <cstdint>
#include <optional>

namespace dcs_eyes {

// Match paired cockpit samples to the XR display pose, not callback arrival time.
struct PairedDisplay {
    struct Match {
        CockpitCamera camera;
        XrPosef head;
    };
    std::optional<Match> aligned, candidate;
    unsigned votes{};
    std::uint64_t seq{};
    XrTime last{}, confirmed{};
    std::optional<CockpitCamera> update(const CockpitCamera&, XrPosef, std::uint64_t, XrTime) noexcept;
};

} // namespace dcs_eyes
