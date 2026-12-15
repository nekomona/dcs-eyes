#pragma once

#include <chrono>
#include <optional>

namespace dcs_eyes {

class GazeToggle {
public:
    using Clock = std::chrono::steady_clock;

    bool enabled() const noexcept { return latched_ || pressed_at_.has_value(); }
    bool latched() const noexcept { return latched_; }

    void update(bool held, bool disconnected, Clock::time_point now) noexcept {
        if (held) {
            if (!pressed_at_) {
                pressed_at_ = now;
            }
        } else if (pressed_at_) {
            if (!disconnected) {
                latched_ = now - *pressed_at_ < std::chrono::milliseconds(500) && !latched_;
            }
            cancel_press();
        }
    }

    void cancel_press() noexcept { pressed_at_.reset(); }

    bool should_park(bool snap_missed) const noexcept { return snap_missed && latched_ && !pressed_at_; }

private:
    bool latched_{};
    std::optional<Clock::time_point> pressed_at_;
};

} // namespace dcs_eyes
