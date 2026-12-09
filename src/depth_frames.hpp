#pragma once

#include "stereo_capture.hpp"
#include "stereo_depth.hpp"

#include <array>
#include <chrono>
#include <optional>

namespace dcs_eyes {

struct DepthEye {
    StereoDepthView view;
    XrSwapchain swapchain;
    uint32_t array_index;
};

struct DepthScene {
    std::array<DepthEye, 2> eyes;
    StereoDepthRay ray;
    XrVector3f local_gaze_direction;
    XrVector3f local_gaze_origin;
};

class DepthFrames {
public:
    using Time = std::chrono::steady_clock::time_point;

    bool wants(XrSwapchain swapchain) const noexcept;
    void capture(ID3D11Device* device, XrSwapchain swapchain, ID3D11Texture2D* image);
    void discard(XrSwapchain swapchain) noexcept;
    std::optional<StereoDepthHit> update(ID3D11Device* device, const DepthScene& scene, Time now,
                                        Time* stable_capture = nullptr);
    void reset() noexcept;

private:
    struct Job {
        std::array<DepthEye, 2> eyes;
        std::array<XrRect2Di, 2> crops;
        std::optional<DepthScene> submitted;
        std::array<std::optional<StereoCapturedImage>, 2> images;
        Time submitted_at{};
    };

    struct Match {
        float distance;
        std::array<DepthEye, 2> eyes;
        XrVector3f local_gaze_direction;
        XrVector3f local_gaze_origin;
        Time captured_at;
    };

    void abandon_job() noexcept;

    std::array<StereoCapture, 2> captures_;
    std::optional<Job> job_;
    std::optional<Match> match_;
    Time next_capture_{};
};

} // namespace dcs_eyes
