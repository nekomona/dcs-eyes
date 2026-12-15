#pragma once
#include <cstdint>
#include <optional>
#include <utility>

namespace dcs_eyes {
// Dispatch on a fresh wait, but prefer the view already requested by the
// renderer at selection time. A 1 ns step is valid for repeated XR poses.
constexpr std::int64_t cursor_pose_time(std::int64_t source, std::int64_t view, std::int64_t wait) noexcept {
    if (source <= 0 || wait <= source || wait - source > 60000000) {
        return 0;
    }
    return view > source && view <= wait && wait - view <= 45000000 ? view : wait;
}
// One slot under the session mutex. An earlier XR wait is never a credit
// for a later target, and a second wait cannot repeat a consumed move.
template <class Target> class FrameDispatch {
    std::optional<Target> pending;

  public:
    explicit operator bool() const noexcept { return pending.has_value(); }
    void reset() noexcept { pending.reset(); }
    void queue(Target target) { pending = std::move(target); }
    std::optional<Target> on_wait() { return std::exchange(pending, std::nullopt); }
};
} // namespace dcs_eyes
