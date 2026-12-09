#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

#include <openxr/openxr.h>

namespace dcs_eyes {

inline constexpr int stereo_depth_max_width = 640;
inline constexpr int stereo_depth_max_height = 256;
inline constexpr int stereo_depth_max_pixels = 65536;

struct StereoDepthRay {
    XrVector3f origin;
    XrVector3f direction;
};

struct StereoDepthView {
    XrPosef pose;
    XrFovf fov;
    XrRect2Di rect;
};

struct StereoDepthImage {
    XrRect2Di rect; // Top-left coordinates in the original projection image.
    std::span<const std::uint8_t> data; // Tightly packed luma, top row first.
};

struct StereoDepthHit {
    XrVector3f point;
    float depth_metres; // Distance from the ray origin, not camera-axis depth.
};

std::optional<std::array<XrRect2Di, 2>> stereo_depth_crops(
    StereoDepthRay ray, const std::array<StereoDepthView, 2>& views) noexcept;

std::optional<StereoDepthHit> match_stereo_depth(
    StereoDepthRay ray, const std::array<StereoDepthView, 2>& views,
    const std::array<StereoDepthImage, 2>& images) noexcept;

} // namespace dcs_eyes
