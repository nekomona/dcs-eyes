#include "cockpit_pose_holdover.hpp"

#include "cockpit_view.hpp"
#include "gaze.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace dcs_eyes {
namespace {

using Vector = std::array<double, 3>;
constexpr auto max_evidence_age = std::chrono::milliseconds(200);
constexpr auto initial_estimate_time = std::chrono::milliseconds(60);
constexpr auto replacement_time = std::chrono::milliseconds(140);
constexpr auto replacement_gap = std::chrono::milliseconds(250);
constexpr auto recenter_settling_time = std::chrono::milliseconds(250);
constexpr double minimum_motion_mps = 0.20;
constexpr double maximum_motion_mps = 850.0;
constexpr double slow_taxi_speed_mps = 8.0;
constexpr double stationary_speed_mps = 0.12;
constexpr auto settling_after_motion = std::chrono::milliseconds(350);
constexpr double quiet_position_metres = 0.028;
constexpr double quiet_attitude_radians = 0.15 * std::numbers::pi / 180.0;
constexpr double maximum_matched_delay = 0.050;

bool finite(const Vector& vector) noexcept {
    return std::isfinite(vector[0]) && std::isfinite(vector[1]) && std::isfinite(vector[2]);
}

double dot(const Vector& a, const Vector& b) noexcept {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

Vector cross(const Vector& a, const Vector& b) noexcept {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

Vector subtract(const Vector& a, const Vector& b) noexcept {
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

Vector scaled(const Vector& vector, double factor) noexcept {
    return {vector[0] * factor, vector[1] * factor, vector[2] * factor};
}

double length(const Vector& vector) noexcept {
    return std::hypot(vector[0], vector[1], vector[2]);
}

Vector blend(const Vector& from, const Vector& to, double weight) noexcept {
    return {std::lerp(from[0], to[0], weight), std::lerp(from[1], to[1], weight), std::lerp(from[2], to[2], weight)};
}

bool valid_camera(const CockpitCamera& camera) noexcept {
    const auto& [eye, forward, up, right] = camera;
    constexpr double tolerance = 0.02;
    const auto unit = [](const Vector& axis) { return finite(axis) && std::abs(dot(axis, axis) - 1.0) <= tolerance; };
    return finite(eye) && unit(forward) && unit(up) && unit(right) && std::abs(dot(forward, up)) <= tolerance &&
           std::abs(dot(forward, right)) <= tolerance && std::abs(dot(up, right)) <= tolerance &&
           dot(cross(forward, up), right) >= 0.97;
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

bool orientation_agrees(const CockpitCamera& predicted, const CockpitCamera& reported, double degrees) noexcept {
    const double min_alignment = std::cos(degrees * std::numbers::pi / 180.0);
    const auto aligned = [min_alignment](const Vector& a, const Vector& b) {
        return dot(a, b) >= min_alignment * std::sqrt(dot(a, a) * dot(b, b));
    };
    return aligned(predicted.forward, reported.forward) && aligned(predicted.up, reported.up) &&
           aligned(predicted.right, reported.right);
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

CockpitCamera blend_camera(const CockpitCamera& predicted, const CockpitCamera& reported, double fraction) noexcept {
    const auto forward_unscaled = blend(predicted.forward, reported.forward, fraction);
    const auto forward = scaled(forward_unscaled, 1.0 / length(forward_unscaled));
    const auto right_unscaled = cross(forward, blend(predicted.up, reported.up, fraction));
    const auto right = scaled(right_unscaled, 1.0 / length(right_unscaled));
    return {blend(predicted.eye, reported.eye, fraction), forward, cross(right, forward), right};
}

double lag_horizon(double speed, double step) noexcept {
    const double frame_horizon = std::clamp(3.0 * step, 0.050, 0.075);
    // At taxi speeds a longer skew between exports can still be a short displacement.
    const double slow_motion_horizon = std::min(0.50, 1.25 / speed);
    return std::max(frame_horizon, slow_motion_horizon);
}

} // namespace

void CockpitPoseHoldover::reset() noexcept {
    anchor_.reset();
    model_.reset();
    seat_ = -1;
    replacement_.reset();
    last_observed_.reset();
    ownship_.reset();
    quiet_origin_.reset();
    attitude_origin_.reset();
    motion_.reset();
    evidence_.reset();
    last_aircraft_rotation_.reset();
    camera_delay_.reset();
    stereo_height_adjustment_.reset();
    height_sample_count_ = 0;
    motion_shift_ = {};
    motion_observation_count_ = motion_observation_next_ = 0;
    head_steady_ = false;
    trajectory_size_ = trajectory_next_ = 0;
    delay_size_ = delay_next_ = 0;
    stereo_sample_count_ = stereo_sample_next_ = 0;
    stereo_captured_ = {};
    stereo_registered_ = false;
    was_moving_ = false;
    stationary_ = false;
}

void CockpitPoseHoldover::forget_reference() noexcept {
    reference_.reset();
    reset();
}

void CockpitPoseHoldover::begin_recenter() noexcept {
    forget_reference();
    recenter_ready_at_ = Clock::time_point::max();
}

void CockpitPoseHoldover::release_recenter(Clock::time_point released) noexcept {
    if (recenter_ready_at_ == Clock::time_point::max()) {
        // DCS processes the binding and publishes its new camera pose on separate frames.
        recenter_ready_at_ = released + recenter_settling_time;
    }
}

void CockpitPoseHoldover::rebase_reference(XrPosef new_origin_in_previous) noexcept {
    reset();
    if (!reference_ || !valid_head(new_origin_in_previous)) {
        reference_.reset();
        return;
    }
    auto& head = reference_->anchor.head_in_local;
    const auto [x, y, z, w] = new_origin_in_previous.orientation;
    const auto origin = new_origin_in_previous.position;
    const auto new_position = rotate_direction({-x, -y, -z, w},
        {head.position.x - origin.x, head.position.y - origin.y, head.position.z - origin.z});
    if (!new_position) {
        reference_.reset();
        return;
    }
    const auto [a, b, c, d] = head.orientation;
    head = {{w * a - x * d - y * c + z * b, w * b + x * c - y * d - z * a,
             w * c - x * b + y * a - z * d, w * d + x * a + y * b + z * c}, *new_position};
}

void CockpitPoseHoldover::set_anchor(Anchor anchor) noexcept {
    anchor_ = anchor;
    replacement_.reset();
    evidence_ = anchor.received;
    stereo_sample_count_ = stereo_sample_next_ = 0;
    stereo_captured_ = {};
    stereo_registered_ = false;
    stereo_height_adjustment_.reset();
    height_sample_count_ = 0;
}

void CockpitPoseHoldover::consider_replacement(Anchor candidate, Clock::duration required) noexcept {
    const auto previous = replacement_ && replacement_->latest.estimated == candidate.estimated &&
        candidate.received - replacement_->latest.received <= replacement_gap
        ? tracked_camera(replacement_->latest.camera, replacement_->latest.head_in_local, candidate.head_in_local)
        : std::nullopt;
    if (!previous || length(subtract(previous->eye, candidate.camera.eye)) > 0.06 ||
        !orientation_agrees(*previous, candidate.camera, 3.0)) {
        replacement_ = Replacement{candidate, candidate.received};
        return;
    }
    candidate.camera = blend_camera(*previous, candidate.camera, 0.25);
    if (candidate.received - replacement_->since >= required) {
        set_anchor(candidate);
    } else {
        replacement_->latest = candidate;
    }
}

void CockpitPoseHoldover::observe_aircraft(const OwnshipSample& sample) noexcept {
    trajectory_[trajectory_next_] = sample;
    trajectory_next_ = (trajectory_next_ + 1) % trajectory_.size();
    trajectory_size_ = std::min(trajectory_size_ + 1, trajectory_.size());
    if (!quiet_origin_) {
        quiet_origin_ = sample;
    }
    if (!attitude_origin_) {
        attitude_origin_ = sample.attitude;
    }
    for (std::size_t axis = 0; axis < sample.attitude.size(); ++axis) {
        const auto change = std::remainder(sample.attitude[axis] - (*attitude_origin_)[axis],
                                           2.0 * std::numbers::pi);
        if (std::abs(change) >= quiet_attitude_radians) {
            attitude_origin_ = sample.attitude;
            quiet_origin_ = sample;
            was_moving_ = true;
            last_aircraft_rotation_ = sample.received;
            break;
        }
    }
    if (length(subtract(sample.position, quiet_origin_->position)) >= quiet_position_metres) {
        quiet_origin_ = sample;
        was_moving_ = true;
    }

    if (!ownship_ || sample.received - ownship_->received > max_evidence_age) {
        ownship_ = sample;
        motion_.reset();
        return;
    }
    const auto travel = subtract(sample.position, ownship_->position);
    const double interval = std::chrono::duration<double>(sample.received - ownship_->received).count();
    // Multiple GUI frames can report the same simulation pose.
    if (interval >= 0.002 && length(travel) >= 0.001) {
        const auto world_velocity = scaled(travel, 1.0 / interval);
        const double weight = -std::expm1(-interval / 0.06);
        motion_ = OwnshipMotion{motion_ ? blend(motion_->world_velocity, world_velocity, weight) : world_velocity,
                                world_velocity,
                                motion_ ? std::lerp(motion_->sample_interval, interval, weight) : interval};
        ownship_ = sample;
    }
}

bool CockpitPoseHoldover::recent_camera_agrees(const CockpitViewSample& raw, Clock::time_point received,
                                             double horizon) const noexcept {
    // A stale camera can confirm that the view is still in the cockpit. Its apparent sideways
    // movement also includes aircraft interpolation, so keep it out of the presented pose.
    for (std::size_t i = 1; i < trajectory_size_; ++i) {
        const auto& older = trajectory_[(trajectory_next_ + trajectory_.size() - 1 - i) % trajectory_.size()];
        const auto age = std::chrono::duration<double>(received - older.received).count();
        if (age > horizon) {
            break;
        }
        if (older.head) {
            const auto predicted = tracked_camera(anchor_->camera, anchor_->head_in_local, *older.head);
            const auto report = register_cockpit_camera(raw, older.position, older.attitude);
            if (predicted && report.pose && report.issue.empty() &&
                length(subtract(report.pose->eye, predicted->eye)) <= 0.14 &&
                orientation_agrees(*predicted, *report.pose, 5.0)) {
                return true;
            }
        }
    }
    return false;
}

std::optional<CockpitPoseHoldover::MatchedCamera> CockpitPoseHoldover::match_camera(const CockpitViewSample& raw,
    const Anchor& anchor, const CockpitCamera& report, const CockpitCamera& prediction,
    Clock::time_point received, double horizon) const noexcept {
    // The measured fore/aft eye position fixes the time along the aircraft path. Evaluate the
    // reported camera in that aircraft frame and compare it with the headset from the same time.
    auto newer = trajectory_[(trajectory_next_ + trajectory_.size() - 1) % trajectory_.size()];
    auto newer_prediction = prediction;
    auto newer_error = report.eye[0] - prediction.eye[0];
    for (std::size_t i = 1; i < trajectory_size_; ++i) {
        const auto& older = trajectory_[(trajectory_next_ + trajectory_.size() - 1 - i) % trajectory_.size()];
        const auto age = std::chrono::duration<double>(received - older.received).count();
        if (!older.head || age > horizon + 0.075) {
            break;
        }
        const auto older_prediction = tracked_camera(anchor.camera, anchor.head_in_local, *older.head);
        const auto older_report = register_cockpit_camera(raw, older.position, older.attitude);
        if (!older_prediction || !older_report.pose) {
            break;
        }
        const auto older_error = older_report.pose->eye[0] - older_prediction->eye[0];
        if (std::signbit(newer_error) != std::signbit(older_error) && newer_error != older_error &&
            orientation_agrees(newer_prediction, *older_prediction, 15.0)) {
            const auto fraction = newer_error / (newer_error - older_error);
            const auto delay = std::lerp(std::chrono::duration<double>(received - newer.received).count(), age, fraction);
            if (delay > horizon) {
                break;
            }
            Vector attitude{};
            for (std::size_t axis = 0; axis < attitude.size(); ++axis) {
                const auto difference = std::remainder(older.attitude[axis] - newer.attitude[axis], 2.0 * std::numbers::pi);
                attitude[axis] = newer.attitude[axis] + difference * fraction;
            }
            const auto aligned = register_cockpit_camera(raw, blend(newer.position, older.position, fraction), attitude);
            const auto expected = blend_camera(newer_prediction, *older_prediction, fraction);
            if (aligned.pose && aligned.issue.empty() && length(subtract(aligned.pose->eye, expected.eye)) <= 0.16 &&
                orientation_agrees(expected, *aligned.pose, 4.0)) {
                return MatchedCamera{*aligned.pose, expected, delay};
            }
        }
        if (age > horizon) {
            break;
        }
        newer = older;
        newer_prediction = *older_prediction;
        newer_error = older_error;
    }
    if (length(subtract(report.eye, prediction.eye)) <= 0.08 && std::abs(report.eye[0] - prediction.eye[0]) <= 0.006 &&
        orientation_agrees(prediction, report, 4.0)) {
        return MatchedCamera{report, prediction, 0.0};
    }
    return std::nullopt;
}

bool CockpitPoseHoldover::headset_motion_is_small(Clock::time_point received) const noexcept {
    const auto& current = trajectory_[(trajectory_next_ + trajectory_.size() - 1) % trajectory_.size()].head;
    if (!current) {
        return false;
    }
    constexpr auto required = std::chrono::milliseconds(55);
    constexpr auto oldest = std::chrono::milliseconds(145);
    constexpr double angle_limit = 0.35 * std::numbers::pi / 180.0;
    const auto min_rotation = std::cos(angle_limit / 2.0);
    const auto [x, y, z, w] = current->orientation;
    for (std::size_t i = 1; i < trajectory_size_; ++i) {
        const auto& earlier = trajectory_[(trajectory_next_ + trajectory_.size() - 1 - i) % trajectory_.size()];
        const auto age = received - earlier.received;
        if (!earlier.head || age > oldest) {
            break;
        }
        const auto [a, b, c, d] = earlier.head->orientation;
        const auto position = earlier.head->position;
        const auto length_product = std::sqrt((x*x + y*y + z*z + w*w) * (a*a + b*b + c*c + d*d));
        if (std::hypot(current->position.x - position.x, current->position.y - position.y,
                       current->position.z - position.z) > 0.0025 ||
            std::abs(x*a + y*b + z*c + w*d) < min_rotation * length_product) {
            return false;
        }
        if (age >= required) {
            return true;
        }
    }
    return false;
}

void CockpitPoseHoldover::refine_stereo_height(const MatchedCamera& aligned, double speed,
                                             Clock::time_point received) noexcept {
    using namespace std::chrono_literals;
    if (!stereo_registered_ || stereo_height_adjustment_ || !head_steady_ || speed < 40.0 ||
        (last_aircraft_rotation_ && received - *last_aircraft_rotation_ < 350ms) ||
        aligned.delay < 0.004 || aligned.delay > 0.040 ||
        !orientation_agrees(aligned.prediction, aligned.report, 0.60)) {
        return;
    }
    if (height_sample_count_ && received - height_samples_[0].received > 4s) {
        height_sample_count_ = 0;
    }
    if (height_sample_count_ && received - height_samples_[height_sample_count_ - 1].received < 32ms) {
        return;
    }
    const auto residual = aligned.report.eye[1] - aligned.prediction.eye[1];
    height_samples_[height_sample_count_++] = {residual, received};
    if (height_sample_count_ < height_samples_.size()) {
        return;
    }
    // Stereo fixes the ambiguous distance along flight. Synchronized camera samples can then
    // measure the remaining eye height without treating aircraft climb or a head lean as a seat offset.
    std::array<double, std::tuple_size_v<decltype(height_samples_)>> heights{};
    std::ranges::transform(height_samples_, heights.begin(), &HeightSample::residual);
    std::ranges::sort(heights);
    const auto median = heights[heights.size() / 2];
    if (std::abs(median) > 0.12 || heights[heights.size() - 3] - heights[2] > 0.012) {
        std::move(height_samples_.begin() + 1, height_samples_.end(), height_samples_.begin());
        --height_sample_count_;
        return;
    }
    const auto adjustment = std::abs(median) >= 0.004 ? median : 0.0;
    stereo_height_adjustment_ = adjustment;
    anchor_->camera.eye[1] += adjustment;
    motion_shift_[1] = 0.0;
    motion_observation_count_ = motion_observation_next_ = 0;
    if (reference_ && reference_->model == model_ && reference_->seat == seat_) {
        reference_->anchor = *anchor_;
        reference_->height_adjustment = stereo_height_adjustment_;
    }
}

void CockpitPoseHoldover::update_motion_correction(const std::optional<MatchedCamera>& aligned, double speed,
                                                  Clock::time_point received, double step) noexcept {
    const bool recent_turn = last_aircraft_rotation_ && received - *last_aircraft_rotation_ <= std::chrono::milliseconds(240);
    camera_delay_ = aligned ? std::optional{aligned->delay} : std::nullopt;
    // The export can use an older airframe and a newer VR pose. Only update the simulator's
    // small in-seat translation while real head motion cannot be mistaken for that residual.
    if (!head_steady_) {
        motion_observation_count_ = motion_observation_next_ = 0;
        return;
    }
    const auto weight = -std::expm1(-std::min(step, 0.10) / 0.09);
    if (!aligned || speed < 1.0 || !recent_turn ||
        !orientation_agrees(aligned->prediction, aligned->report, 0.85)) {
        motion_observation_count_ = motion_observation_next_ = 0;
        motion_shift_ = blend(motion_shift_, {}, weight);
        return;
    }
    const auto difference = subtract(aligned->report.eye, aligned->prediction.eye);
    motion_observations_[motion_observation_next_] = {0.0, difference[1], difference[2]};
    motion_observation_next_ = (motion_observation_next_ + 1) % motion_observations_.size();
    motion_observation_count_ = std::min(motion_observation_count_ + 1, motion_observations_.size());
    if (motion_observation_count_ < motion_observations_.size()) {
        return;
    }
    Vector target{};
    for (std::size_t axis = 1; axis < target.size(); ++axis) {
        std::array<double, 5> votes{};
        std::ranges::transform(motion_observations_, votes.begin(), [axis](const Vector& observation) {
            return observation[axis];
        });
        std::ranges::sort(votes);
        target[axis] = votes[2];
    }
    const auto confidence = std::clamp((length(target) - 0.006) / 0.006, 0.0, 1.0);
    motion_shift_ = blend(motion_shift_, scaled(target, confidence), weight);
}

std::optional<double> CockpitPoseHoldover::estimate_eye_error(double speed, double eye_error) noexcept {
    delay_samples_[delay_next_] = {speed, eye_error};
    delay_next_ = (delay_next_ + 1) % delay_samples_.size();
    delay_size_ = std::min(delay_size_ + 1, delay_samples_.size());
    if (delay_size_ < 24) {
        return std::nullopt;
    }
    const auto samples = std::span(delay_samples_.data(), delay_size_);
    double mean_speed{}, mean_error{};
    for (const auto& sample : samples) {
        mean_speed += sample.speed;
        mean_error += sample.eye_error;
    }
    mean_speed /= samples.size();
    mean_error /= samples.size();
    double speed_variance{}, covariance{};
    for (const auto& sample : samples) {
        const auto deviation = sample.speed - mean_speed;
        speed_variance += deviation * deviation;
        covariance += deviation * (sample.eye_error - mean_error);
    }
    if (speed_variance < 64.0 * samples.size()) {
        return std::nullopt;
    }
    // At a constant speed the seat offset and export delay are indistinguishable.
    // Changing speed can constrain both terms in raw_eye = true_eye - speed * delay.
    const auto delay = -covariance / speed_variance;
    const auto intercept = mean_error + delay * mean_speed;
    if (delay < 0.0 || delay > 0.075 || std::abs(intercept) > 0.20) {
        return std::nullopt;
    }
    double residual{};
    for (const auto& sample : samples) {
        const auto error = sample.eye_error - (intercept - delay * sample.speed);
        residual += error * error;
    }
    return residual <= 0.025 * 0.025 * samples.size() ? std::optional{intercept} : std::nullopt;
}

void CockpitPoseHoldover::observe(const CockpitRegistration& registration, const CockpitViewSample& raw,
                                  std::optional<XrPosef> head_at_receive, Clock::time_point received) noexcept {
    if (waiting_for_recenter(received)) {
        return;
    }
    if (!registration.pose || !valid_camera(*registration.pose) || !finite(raw.aircraft_position)) {
        reset();
        return;
    }
    if (last_observed_ && received <= *last_observed_) {
        return;
    }
    const auto& reported = *registration.pose;
    const bool in_seat = registration.issue.empty();

    const auto elapsed = last_observed_ ? received - *last_observed_ : Clock::duration{};
    const double step = std::chrono::duration<double>(elapsed).count();
    if (elapsed > max_evidence_age) {
        reset();
    }
    last_observed_ = received;
    if (head_at_receive && !valid_head(*head_at_receive)) {
        head_at_receive.reset();
    }
    const OwnshipSample aircraft{raw.aircraft_position, raw.attitude, received, head_at_receive};
    observe_aircraft(aircraft);
    head_steady_ = headset_motion_is_small(received);
    const auto velocity = motion_ ? world_vector_in_aircraft(raw, motion_->world_velocity) : Vector{};
    const auto speed = length(velocity);
    const bool has_travel = speed >= minimum_motion_mps && speed <= maximum_motion_mps;
    was_moving_ = was_moving_ || has_travel;
    const auto quiet_time = was_moving_ ? settling_after_motion : max_evidence_age;
    stationary_ = speed < stationary_speed_mps && received - quiet_origin_->received >= quiet_time;
    if (stationary_ && !motion_) {
        ownship_ = aircraft;
    }

    if (!head_at_receive) {
        evidence_.reset();
        replacement_.reset();
        return;
    }
    const auto head = *head_at_receive;
    const auto predicted = anchor_ ? tracked_camera(anchor_->camera, anchor_->head_in_local, head)
                                   : std::nullopt;
    model_ = registration.model;
    seat_ = registration.model && registration.model->seats.size() == 1
        ? registration.model->seats.front().index : raw.seat;

    if (!stationary_) {
        const auto travel_axis = has_travel ? scaled(velocity, 1.0 / speed) : Vector{};
        const auto horizon = has_travel ? lag_horizon(speed, motion_->sample_interval) : 0.0;
        const auto trailing = [speed, horizon](double along) { return along < 0.0 && -along <= speed * horizon; };
        const auto agrees = [&](const CockpitCamera& candidate) {
            const auto error = subtract(reported.eye, candidate.eye);
            const auto along = dot(error, travel_axis);
            const auto across = length(subtract(error, scaled(travel_axis, along)));
            return orientation_agrees(candidate, reported, 10.0) &&
                   ((in_seat && length(error) <= 0.20) || (trailing(along) && across <= 0.23));
        };
        if (!predicted) {
            evidence_.reset();
            delay_size_ = delay_next_ = 0;
            if (has_travel && reference_ && reference_->model == model_ && reference_->seat == seat_) {
                const auto recalled = tracked_camera(reference_->anchor.camera, reference_->anchor.head_in_local, head);
                if (recalled) {
                    const auto match = match_camera(raw, reference_->anchor, reported, *recalled, received,
                                                    maximum_matched_delay);
                    if (agrees(*recalled) || match) {
                        set_anchor({*recalled, head, received});
                        stereo_sample_count_ = reference_->stereo_controls;
                        stereo_registered_ = stereo_sample_count_ != 0;
                        stereo_height_adjustment_ = reference_->height_adjustment;
                        update_motion_correction(match, speed, received, step);
                        return;
                    }
                }
            }
            // Coherent in-seat camera reports can start tracking while the airframe settles on the runway.
            if (in_seat && speed < 0.25) {
                consider_replacement({reported, head, received}, replacement_time);
                return;
            }
            // A cold moving start has no direct measurement of the offset along travel.
            const auto& offset = registration.eye_offset;
            if (has_travel && offset && std::abs(travel_axis[0]) >= 0.75) {
                const auto along = dot(*offset, travel_axis);
                const auto shift = scaled(travel_axis, along);
                if ((in_seat || trailing(along)) && length(subtract(*offset, shift)) <= 0.23) {
                    auto corrected = reported;
                    corrected.eye = subtract(reported.eye, shift);
                    consider_replacement({corrected, head, received, true}, initial_estimate_time);
                    return;
                }
            }
            replacement_.reset();
            return;
        }

        const auto error = subtract(reported.eye, predicted->eye);
        const bool taxi = was_moving_ && speed <= slow_taxi_speed_mps;
        const auto match = !anchor_->estimated && has_travel && std::abs(travel_axis[0]) >= 0.65
            ? match_camera(raw, *anchor_, reported, *predicted, received, maximum_matched_delay) : std::nullopt;
        update_motion_correction(match, speed, received, step);
        if (match) {
            refine_stereo_height(*match, speed, received);
        }
        if (match || agrees(*predicted) || (taxi && recent_camera_agrees(raw, received, 0.50))) {
            evidence_ = received;
            if (anchor_->estimated && speed >= 40.0 && std::abs(travel_axis[0]) >= 0.985 &&
                orientation_agrees(*predicted, reported, 4.0)) {
                if (ownship_->received == received) {
                    const auto fresh_velocity = world_vector_in_aircraft(raw, motion_->latest_velocity);
                    if (const auto offset = estimate_eye_error(fresh_velocity[0], error[0])) {
                        auto corrected = *predicted;
                        corrected.eye[0] += *offset;
                        set_anchor({corrected, head, received});
                    }
                }
            } else {
                delay_size_ = delay_next_ = 0;
            }
        } else {
            evidence_.reset();
            delay_size_ = delay_next_ = 0;
        }
        replacement_.reset();
        return;
    }

    motion_shift_ = {};
    motion_observation_count_ = motion_observation_next_ = 0;
    camera_delay_.reset();
    delay_size_ = delay_next_ = 0;
    if (!in_seat) {
        evidence_.reset();
        replacement_.reset();
        return;
    }
    if (!predicted) {
        set_anchor({reported, head, received});
    } else if (orientation_agrees(*predicted, reported, 10.0) && length(subtract(reported.eye, predicted->eye)) <= 0.30) {
        evidence_ = received;
    } else {
        evidence_.reset();
    }
    // Ground and taxi use the same cockpit-to-LOCAL registration. A parked export can establish
    // the reference for a provisional airborne start, but it cannot overwrite a measured pose on each head movement.
    if (anchor_->estimated && head_steady_) {
        consider_replacement({reported, head, received}, initial_estimate_time);
    } else {
        replacement_.reset();
    }
    if (model_ && !anchor_->estimated && (!reference_ || reference_->model != model_ || reference_->seat != seat_ ||
                                        anchor_->received > reference_->anchor.received)) {
        reference_ = SeatReference{model_, seat_, *anchor_, stereo_sample_count_, stereo_height_adjustment_};
    }
}

std::optional<CockpitCamera> CockpitPoseHoldover::locate(XrPosef head_in_local, Clock::time_point now) const noexcept {
    if (!anchor_ || !evidence_ || now < *evidence_ || now - *evidence_ > max_evidence_age) {
        return std::nullopt;
    }
    auto camera = tracked_camera(anchor_->camera, anchor_->head_in_local, head_in_local);
    if (camera) {
        for (std::size_t axis = 0; axis < camera->eye.size(); ++axis) {
            camera->eye[axis] += motion_shift_[axis];
        }
    }
    return camera;
}

std::optional<double> CockpitPoseHoldover::ownship_speed() const noexcept {
    return motion_ ? std::optional{length(motion_->world_velocity)} : std::nullopt;
}

bool CockpitPoseHoldover::seeks_stereo_reference() const noexcept {
    return estimated() && ownship_speed().value_or(0.0) >= 40.0;
}

bool CockpitPoseHoldover::observe_stereo(std::span<const CockpitPoint> points, const CockpitCamera& camera,
                                        XrVector3f hit, Clock::time_point captured, std::string_view intended_control) noexcept {
    const Vector surface{hit.x, hit.y, hit.z};
    if (!seeks_stereo_reference() || captured <= stereo_captured_ || !finite(surface) ||
        hit.z > -0.15f || hit.z < -1.8f) {
        return false;
    }
    stereo_captured_ = captured;

    // A fore/aft error moves each connector along this line in VIEW space. Use the two
    // perpendicular dimensions to associate it with a measured surface independently of that error.
    const Vector forward{camera.right[0], camera.up[0], -camera.forward[0]};
    const auto residual = [&](const CockpitPoint& point) {
        const Vector position{point.in_view.x, point.in_view.y, point.in_view.z};
        const auto difference = subtract(position, surface);
        const auto delta = dot(difference, forward);
        return std::pair{delta, length(subtract(difference, scaled(forward, delta)))};
    };
    const CockpitPoint* best{};
    double delta{};
    double distance = 0.020;
    for (const auto& point : points) {
        if (point.in_view.z > -0.1f || (!intended_control.empty() && point.name != intended_control)) {
            continue;
        }
        const auto [candidate_delta, perpendicular] = residual(point);
        if (std::abs(candidate_delta) <= 0.18 && perpendicular < distance) {
            best = &point;
            delta = candidate_delta;
            distance = perpendicular;
        }
    }
    if (!best) {
        return false;
    }
    for (const auto& point : points) {
        const auto [candidate_delta, perpendicular] = residual(point);
        if (perpendicular < distance + 0.008 && std::abs(candidate_delta) <= 0.18 &&
            std::abs(candidate_delta - delta) > 0.025) {
            return false;
        }
    }

    auto control = in_aircraft(camera, best->in_view);
    for (std::size_t axis = 0; axis < control.size(); ++axis) {
        control[axis] += camera.eye[axis];
    }
    auto observations = std::span(stereo_samples_.data(), stereo_sample_count_);
    if (std::ranges::any_of(observations, [&control](const StereoSample& previous) {
            return length(subtract(previous.control, control)) < 0.045;
        })) {
        return false;
    }
    stereo_samples_[stereo_sample_next_] = {control, delta};
    stereo_sample_next_ = (stereo_sample_next_ + 1) % stereo_samples_.size();
    stereo_sample_count_ = std::min(stereo_sample_count_ + 1, stereo_samples_.size());
    if (stereo_sample_count_ < 4) {
        return false;
    }

    observations = std::span(stereo_samples_.data(), stereo_sample_count_);
    std::array<double, 12> offsets{};
    std::ranges::transform(observations, offsets.begin(), &StereoSample::delta);
    const auto votes = std::span(offsets.data(), stereo_sample_count_);
    std::ranges::sort(votes);
    const auto median = votes[votes.size() / 2];
    double sum{};
    std::size_t inliers{};
    for (const auto offset : votes) {
        if (std::abs(offset - median) <= 0.013) {
            sum += offset;
            ++inliers;
        }
    }
    if (inliers < 4 || 4 * inliers < 3 * votes.size()) {
        return false;
    }
    anchor_->camera.eye[0] += sum / inliers;
    anchor_->estimated = false;
    stereo_registered_ = true;
    if (model_) {
        reference_ = SeatReference{model_, seat_, *anchor_, stereo_sample_count_, {}};
    }
    return true;
}

} // namespace dcs_eyes
