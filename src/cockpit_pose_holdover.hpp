#pragma once

#include "cockpit_snap.hpp"

#include <chrono>
#include <optional>

namespace dcs_eyes {

class CockpitPoseHoldover {
public:
    using Clock = std::chrono::steady_clock;

    void reset() noexcept;
    void forget_reference() noexcept;
    void rebase_reference(XrPosef new_origin_in_previous) noexcept;
    void begin_recenter() noexcept;
    void release_recenter(Clock::time_point released) noexcept;
    bool waiting_for_recenter(Clock::time_point time) const noexcept { return time < recenter_ready_at_; }
    // Use tracked poses in the same LOCAL space, observing each fresh DCS sample near its receive time.
    void observe(const CockpitRegistration& registration, const CockpitViewSample& raw,
                 std::optional<XrPosef> head_at_receive, Clock::time_point received) noexcept;
    std::optional<CockpitCamera> locate(XrPosef head_in_local, Clock::time_point now) const noexcept;
    bool estimated() const noexcept { return anchor_ && anchor_->estimated; }
    bool stationary() const noexcept { return stationary_; }
    std::optional<double> ownship_speed() const noexcept;
    bool seeks_stereo_reference() const noexcept;
    bool observe_stereo(std::span<const CockpitPoint> points, const CockpitCamera& camera,
                        XrVector3f hit, Clock::time_point captured, std::string_view intended_control = {}) noexcept;
    bool stereo_registered() const noexcept { return stereo_registered_; }
    std::size_t stereo_sample_count() const noexcept { return stereo_sample_count_; }
    std::optional<double> camera_delay() const noexcept { return camera_delay_; }
    std::array<double, 3> motion_shift() const noexcept { return motion_shift_; }
    bool head_steady() const noexcept { return head_steady_; }
    std::optional<double> stereo_height_adjustment() const noexcept { return stereo_height_adjustment_; }

private:
    struct Anchor {
        CockpitCamera camera;
        XrPosef head_in_local;
        Clock::time_point received;
        bool estimated{};
    };
    struct Replacement {
        Anchor latest;
        Clock::time_point since;
    };
    void set_anchor(Anchor anchor) noexcept;
    void consider_replacement(Anchor candidate, Clock::duration required) noexcept;
    struct OwnshipSample {
        std::array<double, 3> position;
        std::array<double, 3> attitude;
        Clock::time_point received;
        std::optional<XrPosef> head;
    };

    struct OwnshipMotion {
        std::array<double, 3> world_velocity;
        std::array<double, 3> latest_velocity;
        double sample_interval;
    };
    struct SeatReference {
        std::shared_ptr<const CockpitModel> model;
        int seat;
        Anchor anchor;
        std::size_t stereo_controls{};
        std::optional<double> height_adjustment;
    };
    struct DelayObservation {
        double speed;
        double eye_error;
    };
    struct StereoSample {
        std::array<double, 3> control;
        double delta;
    };
    struct MatchedCamera {
        CockpitCamera report;
        CockpitCamera prediction;
        double delay;
    };
    struct HeightSample {
        double residual;
        Clock::time_point received;
    };

    void observe_aircraft(const OwnshipSample& sample) noexcept;
    bool recent_camera_agrees(const CockpitViewSample& raw, Clock::time_point received, double horizon) const noexcept;
    std::optional<MatchedCamera> match_camera(const CockpitViewSample& raw, const Anchor& anchor,
        const CockpitCamera& report, const CockpitCamera& prediction, Clock::time_point received, double horizon) const noexcept;
    bool headset_motion_is_small(Clock::time_point received) const noexcept;
    void refine_stereo_height(const MatchedCamera& aligned, double speed, Clock::time_point received) noexcept;
    void update_motion_correction(const std::optional<MatchedCamera>& aligned, double speed,
                                  Clock::time_point received, double step) noexcept;
    std::optional<double> estimate_eye_error(double speed, double eye_error) noexcept;

    std::optional<Anchor> anchor_;
    std::optional<SeatReference> reference_;
    Clock::time_point recenter_ready_at_{};
    std::shared_ptr<const CockpitModel> model_;
    int seat_{-1};
    std::optional<Replacement> replacement_;
    std::optional<Clock::time_point> last_observed_;
    std::optional<OwnshipSample> ownship_;
    std::optional<OwnshipSample> quiet_origin_;
    std::optional<std::array<double, 3>> attitude_origin_;
    std::optional<OwnshipMotion> motion_;
    std::optional<Clock::time_point> evidence_;
    std::optional<Clock::time_point> last_aircraft_rotation_;
    std::optional<double> camera_delay_;
    std::optional<double> stereo_height_adjustment_;
    std::array<HeightSample, 16> height_samples_{};
    std::size_t height_sample_count_{};
    std::array<double, 3> motion_shift_{};
    std::array<std::array<double, 3>, 5> motion_observations_{};
    std::size_t motion_observation_count_{};
    std::size_t motion_observation_next_{};
    std::array<OwnshipSample, 80> trajectory_{};
    std::size_t trajectory_size_{};
    std::size_t trajectory_next_{};
    std::array<DelayObservation, 96> delay_samples_{};
    std::size_t delay_size_{};
    std::size_t delay_next_{};
    std::array<StereoSample, 12> stereo_samples_{};
    std::size_t stereo_sample_count_{};
    std::size_t stereo_sample_next_{};
    Clock::time_point stereo_captured_{};
    bool stereo_registered_{};
    bool head_steady_{};
    bool was_moving_{};
    bool stationary_{};
};

} // namespace dcs_eyes
