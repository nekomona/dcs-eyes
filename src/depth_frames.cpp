#include "depth_frames.hpp"

#include <algorithm>
#include <cmath>

namespace dcs_eyes {
namespace {

using namespace std::chrono_literals;
constexpr auto capture_interval = 50ms;
constexpr auto maximum_readback_age = 85ms;
constexpr auto maximum_match_age = 140ms;
constexpr float gaze_similarity = 0.99985f; // About one degree for unit directions.
constexpr float maximum_origin_change = 0.02f;

bool same_image(const DepthEye& old, const DepthEye& current) noexcept {
    const auto& a = old.view.rect;
    const auto& b = current.view.rect;
    return old.swapchain == current.swapchain && old.array_index == current.array_index &&
           a.offset.x == b.offset.x && a.offset.y == b.offset.y &&
           a.extent.width == b.extent.width && a.extent.height == b.extent.height;
}

auto views(const DepthScene& scene) noexcept {
    return std::array{scene.eyes[0].view, scene.eyes[1].view};
}

} // namespace

bool DepthFrames::wants(XrSwapchain swapchain) const noexcept {
    return job_ && !job_->submitted && std::ranges::any_of(job_->eyes, [swapchain](const DepthEye& eye) {
        return eye.swapchain == swapchain;
    });
}

void DepthFrames::capture(ID3D11Device* device, XrSwapchain swapchain, ID3D11Texture2D* image) {
    if (!wants(swapchain)) {
        return;
    }
    for (std::size_t i = 0; i < captures_.size(); ++i) {
        if (job_->eyes[i].swapchain == swapchain) {
            // Only the latest release identifies what xrEndFrame will submit for this swapchain.
            if (captures_[i].pending()) {
                captures_[i].reset();
            }
            if (image) {
                captures_[i].copy(device, image, job_->eyes[i].array_index, job_->crops[i]);
            }
        }
    }
}

void DepthFrames::discard(XrSwapchain swapchain) noexcept {
    if (job_ && std::ranges::any_of(job_->eyes, [swapchain](const DepthEye& eye) {
            return eye.swapchain == swapchain;
        })) {
        abandon_job();
        match_.reset();
    }
}

void DepthFrames::abandon_job() noexcept {
    job_.reset();
    for (auto& capture : captures_) {
        if (capture.pending()) {
            capture.reset();
        }
    }
}

void DepthFrames::reset() noexcept {
    job_.reset();
    for (auto& capture : captures_) {
        capture.reset();
    }
    match_.reset();
    next_capture_ = {};
}

std::optional<StereoDepthHit> DepthFrames::update(ID3D11Device* device, const DepthScene& scene, Time now,
                                                  Time* stable_capture) {
    if (stable_capture) {
        *stable_capture = {};
    }
    if (job_ && !job_->submitted) {
        if (captures_[0].pending() && captures_[1].pending() &&
            same_image(job_->eyes[0], scene.eyes[0]) && same_image(job_->eyes[1], scene.eyes[1])) {
            job_->submitted = scene;
            job_->submitted_at = now;
        } else {
            abandon_job();
        }
    }

    if (job_ && job_->submitted) {
        if (now - job_->submitted_at > maximum_readback_age) {
            abandon_job();
        } else {
            for (std::size_t i = 0; i < captures_.size(); ++i) {
                if (!job_->images[i]) {
                    job_->images[i] = captures_[i].read(device);
                }
            }
            if (job_->images[0] && job_->images[1]) {
                const auto& captured = *job_->submitted;
                const std::array images{
                    StereoDepthImage{job_->images[0]->rect, job_->images[0]->data},
                    StereoDepthImage{job_->images[1]->rect, job_->images[1]->data},
                };
                if (const auto hit = match_stereo_depth(captured.ray, views(captured), images)) {
                    match_ = Match{hit->depth_metres, captured.eyes, captured.local_gaze_direction,
                                   captured.local_gaze_origin, job_->submitted_at};
                } else {
                    match_.reset();
                }
                job_.reset();
            }
        }
    }

    if (!job_ && now >= next_capture_) {
        next_capture_ = now + capture_interval;
        if (const auto crops = stereo_depth_crops(scene.ray, views(scene))) {
            Job plan{};
            plan.eyes = scene.eyes;
            plan.crops = *crops;
            job_ = plan;
        }
    }

    if (!match_ || now - match_->captured_at > maximum_match_age ||
        !same_image(match_->eyes[0], scene.eyes[0]) || !same_image(match_->eyes[1], scene.eyes[1])) {
        return std::nullopt;
    }
    const auto a = match_->local_gaze_direction;
    const auto b = scene.local_gaze_direction;
    const auto old = match_->local_gaze_origin;
    const auto current = scene.local_gaze_origin;
    const auto direction_similarity = a.x * b.x + a.y * b.y + a.z * b.z;
    const auto origin_change = std::hypot(old.x - current.x, old.y - current.y, old.z - current.z);
    if (direction_similarity < gaze_similarity || origin_change > maximum_origin_change) {
        return std::nullopt;
    }
    // Registration compares the hit to millimetre-scale connector coordinates.
    if (stable_capture && direction_similarity >= 0.99999f && origin_change <= 0.004f) {
        *stable_capture = match_->captured_at;
    }
    const auto ray = scene.ray;
    const auto depth = match_->distance;
    return StereoDepthHit{{ray.origin.x + depth * ray.direction.x,
                           ray.origin.y + depth * ray.direction.y,
                           ray.origin.z + depth * ray.direction.z}, depth};
}

} // namespace dcs_eyes
