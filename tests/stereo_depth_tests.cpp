#include "stereo_depth.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <vector>

using namespace dcs_eyes;

namespace {

enum class Pattern { textured, flat, repeated, unrelated };

struct Fixture {
    StereoDepthRay ray{{0.013f, -0.009f, 0.006f}, {0.10f, 0.05f, -1.0f}};
    std::array<float, 2> yaw{-0.052f, 0.071f};
    std::array<StereoDepthView, 2> views{{
        {XrPosef{{0, 0, 0, 1}, {-0.032f, 0.001f, 0.004f}}, {-0.85f, 0.73f, 0.58f, -0.65f}, {{18, 22}, {1200, 920}}},
        {XrPosef{{0, 0, 0, 1}, {0.032f, -0.002f, 0.001f}}, {-0.76f, 0.88f, 0.63f, -0.57f}, {{7, 15}, {1180, 960}}},
    }};

    Fixture() {
        for (std::size_t eye = 0; eye < views.size(); ++eye) {
            views[eye].pose.orientation = {0, std::sin(yaw[eye] / 2.0f), 0, std::cos(yaw[eye] / 2.0f)};
        }
    }
};

float noise(int x, int y, unsigned salt) {
    std::uint32_t value = static_cast<std::uint32_t>(x) * 73856093U ^ static_cast<std::uint32_t>(y) * 19349663U ^ salt;
    value = (value ^ (value >> 16U)) * 0x7feb352dU;
    value = (value ^ (value >> 15U)) * 0x846ca68bU;
    return static_cast<float>((value ^ (value >> 16U)) & 255U);
}

float texture(float x, float y, unsigned salt) {
    const auto ix = static_cast<int>(std::floor(x));
    const auto iy = static_cast<int>(std::floor(y));
    const float tx = x - ix;
    const float ty = y - iy;
    return std::lerp(std::lerp(noise(ix, iy, salt), noise(ix + 1, iy, salt), tx),
                     std::lerp(noise(ix, iy + 1, salt), noise(ix + 1, iy + 1, salt), tx), ty);
}

std::vector<std::uint8_t> render(
    const Fixture& fixture, std::size_t eye, XrRect2Di crop, float depth, Pattern pattern) {
    const auto& view = fixture.views[eye];
    const float left = std::tan(view.fov.angleLeft);
    const float right = std::tan(view.fov.angleRight);
    const float down = std::tan(view.fov.angleDown);
    const float up = std::tan(view.fov.angleUp);
    const auto& position = view.pose.position;
    const float c = std::cos(fixture.yaw[eye]);
    const float s = std::sin(fixture.yaw[eye]);
    std::vector<std::uint8_t> pixels;
    for (int row = 0; row < crop.extent.height; ++row) {
        const float v = (crop.offset.y + row - view.rect.offset.y + 0.5f) / view.rect.extent.height;
        const float y_direction = std::lerp(up, down, v);
        for (int column = 0; column < crop.extent.width; ++column) {
            const float u = (crop.offset.x + column - view.rect.offset.x + 0.5f) / view.rect.extent.width;
            const float p = std::lerp(left, right, u);
            const float z_direction = -s * p - c;
            const float t = (-depth - position.z) / z_direction;
            const float x = position.x + t * (c * p - s);
            const float y = position.y + t * y_direction;
            float value = 127.0f;
            if (pattern == Pattern::repeated) {
                value += 100.0f * std::cos(x * 680.0f);
            } else if (pattern != Pattern::flat) {
                const unsigned salt = pattern == Pattern::unrelated && eye == 1 ? 743U : 971U;
                value = texture(x * 450.0f / depth, y * 450.0f / depth, salt);
            }
            // Different exposure between eyes should not look like a depth error.
            const auto corrected = eye == 0 ? value : 0.82f * value + 21.0f;
            pixels.push_back(static_cast<std::uint8_t>(std::lround(corrected)));
        }
    }
    return pixels;
}

std::optional<StereoDepthHit> match(
    const Fixture& fixture, std::array<XrRect2Di, 2> crops, float depth, Pattern pattern) {
    const auto left = render(fixture, 0, crops[0], depth, pattern);
    const auto right = render(fixture, 1, crops[1], depth, pattern);
    return match_stereo_depth(fixture.ray, fixture.views,
                              {StereoDepthImage{crops[0], left}, StereoDepthImage{crops[1], right}});
}

bool accurate_depth(const Fixture& fixture, const std::array<XrRect2Di, 2>& crops, float depth, float tolerance) {
    const auto hit = match(fixture, crops, depth, Pattern::textured);
    const auto& d = fixture.ray.direction;
    const auto& o = fixture.ray.origin;
    const float t = (-depth - o.z) / d.z;
    const float expected_distance = t * std::hypot(d.x, d.y, d.z);
    if (!hit || std::abs(hit->depth_metres - expected_distance) > tolerance ||
        std::abs(hit->point.x - (o.x + t * d.x)) > tolerance ||
        std::abs(hit->point.y - (o.y + t * d.y)) > tolerance || std::abs(hit->point.z + depth) > tolerance) {
        std::cerr << "Expected depth " << expected_distance << ", got " << (hit ? hit->depth_metres : -1.0f) << '\n';
        return false;
    }
    return true;
}

bool rejects_bad_matches(const Fixture& fixture, std::array<XrRect2Di, 2> crops) {
    for (const auto pattern : {Pattern::flat, Pattern::repeated, Pattern::unrelated}) {
        if (match(fixture, crops, 0.52f, pattern)) {
            std::cerr << "Matched an unreliable pattern " << static_cast<int>(pattern) << '\n';
            return false;
        }
    }
    for (auto& crop : crops) {
        crop.offset.x += crop.extent.width / 2 - 6;
        crop.offset.y += crop.extent.height / 2 - 6;
        crop.extent = {12, 12};
    }
    return !match(fixture, crops, 0.52f, Pattern::textured);
}

bool rejects_invalid_geometry(Fixture fixture, const std::array<XrRect2Di, 2>& crops) {
    if (match_stereo_depth(fixture.ray, fixture.views,
                           {StereoDepthImage{crops[0], {}}, StereoDepthImage{crops[1], {}}})) {
        return false;
    }
    fixture.views[1].pose.position = fixture.views[0].pose.position;
    return !stereo_depth_crops(fixture.ray, fixture.views);
}

} // namespace

int main() {
    Fixture fixture;
    const auto crops = stereo_depth_crops(fixture.ray, fixture.views);
    if (!crops) {
        std::cerr << "Could not find valid search crops\n";
        return 1;
    }
    for (const auto crop : *crops) {
        if (crop.extent.width > stereo_depth_max_width || crop.extent.height > stereo_depth_max_height ||
            crop.extent.width * crop.extent.height > stereo_depth_max_pixels) {
            std::cerr << "Search exceeded the crop budget\n";
            return 1;
        }
    }
    if (!accurate_depth(fixture, *crops, 0.34f, 0.012f) || !accurate_depth(fixture, *crops, 2.35f, 0.16f)) {
        return 1;
    }
    fixture.ray.direction.x += 0.010f;
    if (!accurate_depth(fixture, *crops, 0.74f, 0.027f) || !rejects_bad_matches(fixture, *crops) ||
        !rejects_invalid_geometry(fixture, *crops)) {
        return 1;
    }
}
