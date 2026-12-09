#include "stereo_depth.hpp"

#include "gaze.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

namespace dcs_eyes {
namespace {

constexpr float nearest_depth = 0.22f;
constexpr float farthest_depth = 3.0f;
constexpr float near_inverse = 1.0f / nearest_depth;
constexpr float far_inverse = 1.0f / farthest_depth;
constexpr int patch_radius = 3;
constexpr int patch_samples = (2 * patch_radius + 1) * (2 * patch_radius + 1);
constexpr int crop_margin = 16;
constexpr int survey_steps = 64;
constexpr int minimum_search_steps = 64;
constexpr int maximum_search_steps = 768;
constexpr float minimum_correlation = 0.85f;
constexpr float peak_margin = 0.075f;
constexpr float different_peak_pixels = 2.75f;

XrVector3f add(XrVector3f a, XrVector3f b) noexcept {
    return {a.x + b.x, a.y + b.y, a.z + b.z};
}

XrVector3f subtract(XrVector3f a, XrVector3f b) noexcept {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}

XrVector3f scaled(XrVector3f a, float scale) noexcept {
    return {a.x * scale, a.y * scale, a.z * scale};
}

float dot(XrVector3f a, XrVector3f b) noexcept {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

XrVector3f cross(XrVector3f a, XrVector3f b) noexcept {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

float length(XrVector3f a) noexcept {
    return std::hypot(a.x, a.y, a.z);
}

int rect_right(XrRect2Di rect) noexcept { return rect.offset.x + rect.extent.width; }
int rect_bottom(XrRect2Di rect) noexcept { return rect.offset.y + rect.extent.height; }

bool valid_rect(XrRect2Di rect) noexcept {
    constexpr int max_dimension = 32768;
    return rect.offset.x >= 0 && rect.offset.y >= 0 && rect.extent.width >= 2 && rect.extent.height >= 2 &&
           rect.offset.x <= max_dimension && rect.offset.y <= max_dimension &&
           rect.extent.width <= max_dimension - rect.offset.x && rect.extent.height <= max_dimension - rect.offset.y;
}

bool bounded_crop(XrRect2Di crop) noexcept {
    return valid_rect(crop) && crop.extent.width <= stereo_depth_max_width &&
           crop.extent.height <= stereo_depth_max_height &&
           crop.extent.width * crop.extent.height <= stereo_depth_max_pixels;
}

struct Pixel {
    float x;
    float y;
};

struct Bounds {
    float left{std::numeric_limits<float>::infinity()};
    float top{std::numeric_limits<float>::infinity()};
    float right{-std::numeric_limits<float>::infinity()};
    float bottom{-std::numeric_limits<float>::infinity()};

    void include(Pixel pixel) noexcept {
        left = std::min(left, pixel.x);
        top = std::min(top, pixel.y);
        right = std::max(right, pixel.x);
        bottom = std::max(bottom, pixel.y);
    }

    bool fits(XrRect2Di rect) const noexcept {
        return left >= rect.offset.x && top >= rect.offset.y &&
               right < rect_right(rect) - 1 && bottom < rect_bottom(rect) - 1;
    }
};

struct Camera {
    XrRect2Di rect;
    XrVector3f position;
    XrVector3f right;
    XrVector3f up;
    XrVector3f forward;
    float fx;
    float fy;
    float cx;
    float cy;

    XrVector3f to_camera(XrVector3f vector) const noexcept {
        return {dot(vector, right), dot(vector, up), dot(vector, forward)};
    }

    Pixel project(XrVector3f camera_point) const noexcept {
        return {cx + fx * camera_point.x / camera_point.z, cy - fy * camera_point.y / camera_point.z};
    }
};

std::optional<Camera> make_camera(const StereoDepthView& view) noexcept {
    const auto& [left, right, up, down] = view.fov;
    const auto valid_angle = [](float angle) {
        return std::isfinite(angle) && std::abs(angle) < std::numbers::pi_v<float> / 2.0f;
    };
    if (!valid_rect(view.rect) || !std::isfinite(length(view.pose.position)) ||
        !valid_angle(left) || !valid_angle(right) || !valid_angle(up) || !valid_angle(down) ||
        right - left < 0.01f || up - down < 0.01f) {
        return std::nullopt;
    }
    const auto x = rotate_direction(view.pose.orientation, {1, 0, 0});
    const auto y = rotate_direction(view.pose.orientation, {0, 1, 0});
    const auto z = rotate_direction(view.pose.orientation, {0, 0, -1});
    if (!x || !y || !z) {
        return std::nullopt;
    }
    const float fx = view.rect.extent.width / (std::tan(right) - std::tan(left));
    const float fy = view.rect.extent.height / (std::tan(up) - std::tan(down));
    return Camera{view.rect, view.pose.position, *x, *y, *z, fx, fy,
                  view.rect.offset.x - 0.5f - fx * std::tan(left),
                  view.rect.offset.y - 0.5f + fy * std::tan(up)};
}

struct Search {
    StereoDepthRay ray;
    std::array<Camera, 2> cameras;
    XrVector3f patch_right;
    XrVector3f patch_up;
    float pixel_angle;
};

std::optional<Search> make_search(StereoDepthRay ray, const std::array<StereoDepthView, 2>& views) noexcept {
    const auto left = make_camera(views[0]);
    const auto right = make_camera(views[1]);
    const float direction_length = length(ray.direction);
    if (!left || !right || !std::isfinite(length(ray.origin)) ||
        !std::isfinite(direction_length) || direction_length < 0.001f) {
        return std::nullopt;
    }
    ray.direction = scaled(ray.direction, 1.0f / direction_length);
    const auto baseline = subtract(right->position, left->position);
    if (ray.direction.z >= -0.05f || length(cross(baseline, ray.direction)) < 0.018f || length(baseline) > 0.20f) {
        return std::nullopt;
    }
    const auto horizontal = cross(ray.direction, {0, 1, 0});
    const auto patch_right = scaled(horizontal, 1.0f / length(horizontal));
    const auto patch_up = cross(patch_right, ray.direction);
    const auto focal = std::max({left->fx, left->fy, right->fx, right->fy});
    return Search{ray, {*left, *right}, patch_right, patch_up, 1.25f / focal};
}

struct Patch {
    XrVector3f center;
    XrVector3f horizontal;
    XrVector3f vertical;
    Pixel pixel;
    Bounds bounds;
};

using Patches = std::array<Patch, 2>;

std::optional<Patches> make_patches(const Search& search, float inverse) noexcept {
    const float depth = 1.0f / inverse;
    const auto point = add(search.ray.origin, scaled(search.ray.direction, depth));
    const float step = depth * search.pixel_angle;
    const auto horizontal = scaled(search.patch_right, step);
    const auto vertical = scaled(search.patch_up, step);
    Patches patches{};
    for (std::size_t eye = 0; eye < patches.size(); ++eye) {
        const auto& camera = search.cameras[eye];
        auto& patch = patches[eye];
        patch.center = camera.to_camera(subtract(point, camera.position));
        patch.horizontal = camera.to_camera(horizontal);
        patch.vertical = camera.to_camera(vertical);
        for (float x : {-patch_radius, patch_radius}) {
            for (float y : {-patch_radius, patch_radius}) {
                const auto corner = add(patch.center, add(scaled(patch.horizontal, x), scaled(patch.vertical, y)));
                if (corner.z <= 0.05f) {
                    return std::nullopt;
                }
                const auto pixel = camera.project(corner);
                if (!std::isfinite(pixel.x) || !std::isfinite(pixel.y)) {
                    return std::nullopt;
                }
                patch.bounds.include(pixel);
            }
        }
        if (!patch.bounds.fits(camera.rect)) {
            return std::nullopt;
        }
        patch.pixel = camera.project(patch.center);
    }
    return patches;
}

float inverse_at(int index, int steps) noexcept {
    return std::lerp(near_inverse, far_inverse, static_cast<float>(index) / static_cast<float>(steps));
}

struct Survey {
    std::array<XrRect2Di, 2> crops;
    int steps;
};

std::optional<Survey> survey(const Search& search) noexcept {
    std::array<Bounds, 2> bounds;
    std::array<Bounds, 2> centers;
    int visible{};
    for (int i = 0; i <= survey_steps; ++i) {
        if (const auto patches = make_patches(search, inverse_at(i, survey_steps))) {
            ++visible;
            for (std::size_t eye = 0; eye < bounds.size(); ++eye) {
                const auto& patch = (*patches)[eye];
                bounds[eye].include({patch.bounds.left, patch.bounds.top});
                bounds[eye].include({patch.bounds.right, patch.bounds.bottom});
                centers[eye].include(patch.pixel);
            }
        }
    }
    if (visible < 3 * survey_steps / 5) {
        return std::nullopt;
    }

    Survey result{};
    float span{};
    for (std::size_t eye = 0; eye < bounds.size(); ++eye) {
        const auto& region = bounds[eye];
        const auto& camera = search.cameras[eye];
        const int x = std::max(camera.rect.offset.x, static_cast<int>(std::floor(region.left)) - crop_margin);
        const int y = std::max(camera.rect.offset.y, static_cast<int>(std::floor(region.top)) - crop_margin);
        const int right = std::min(rect_right(camera.rect), static_cast<int>(std::ceil(region.right)) + crop_margin + 1);
        const int bottom = std::min(rect_bottom(camera.rect), static_cast<int>(std::ceil(region.bottom)) + crop_margin + 1);
        result.crops[eye] = {{x, y}, {right - x, bottom - y}};
        if (!bounded_crop(result.crops[eye])) {
            return std::nullopt;
        }
        span += std::hypot(centers[eye].right - centers[eye].left, centers[eye].bottom - centers[eye].top);
    }
    if (span < 10.0f) {
        return std::nullopt;
    }
    result.steps = std::clamp(static_cast<int>(std::ceil(2.0f * span)), minimum_search_steps, maximum_search_steps);
    return result;
}

bool valid_image(const StereoDepthImage& image, XrRect2Di view) noexcept {
    const auto& rect = image.rect;
    return bounded_crop(rect) && rect.offset.x >= view.offset.x && rect.offset.y >= view.offset.y &&
           rect_right(rect) <= rect_right(view) && rect_bottom(rect) <= rect_bottom(view) &&
           image.data.size() == static_cast<std::size_t>(rect.extent.width * rect.extent.height);
}

float luma(const StereoDepthImage& image, Pixel pixel) noexcept {
    const float x = pixel.x - image.rect.offset.x;
    const float y = pixel.y - image.rect.offset.y;
    const auto column = std::clamp(static_cast<int>(x), 0, image.rect.extent.width - 2);
    const auto row = std::clamp(static_cast<int>(y), 0, image.rect.extent.height - 2);
    const int stride = image.rect.extent.width;
    const auto address = static_cast<std::size_t>(row * stride + column);
    const auto* p = image.data.data() + address;
    const float tx = std::clamp(x - column, 0.0f, 1.0f);
    const float ty = std::clamp(y - row, 0.0f, 1.0f);
    const auto sample = [tx](const std::uint8_t* pair) {
        return std::lerp(static_cast<float>(pair[0]), static_cast<float>(pair[1]), tx);
    };
    return std::lerp(sample(p), sample(p + stride), ty);
}

struct Score {
    float correlation{-1.0f};
    std::array<Pixel, 2> centers{};
    bool visible{};
    bool covered{};
};

Score score(const Search& search, const std::array<StereoDepthImage, 2>& images, float inverse) noexcept {
    const auto patches = make_patches(search, inverse);
    if (!patches) {
        return {};
    }
    const auto& [left, right] = *patches;
    if (!left.bounds.fits(images[0].rect) || !right.bounds.fits(images[1].rect)) {
        return {.visible = true};
    }
    Score result{-1.0f, {left.pixel, right.pixel}, true, true};
    float l{}, r{}, ll{}, rr{}, lr{};
    for (int y = -patch_radius; y <= patch_radius; ++y) {
        const auto left_row = add(left.center, scaled(left.vertical, static_cast<float>(y)));
        const auto right_row = add(right.center, scaled(right.vertical, static_cast<float>(y)));
        for (int x = -patch_radius; x <= patch_radius; ++x) {
            const auto column = static_cast<float>(x);
            const auto left_pixel = search.cameras[0].project(add(left_row, scaled(left.horizontal, column)));
            const auto right_pixel = search.cameras[1].project(add(right_row, scaled(right.horizontal, column)));
            const float a = luma(images[0], left_pixel);
            const float b = luma(images[1], right_pixel);
            l += a;
            r += b;
            ll += a * a;
            rr += b * b;
            lr += a * b;
        }
    }
    const float l_variance = ll - l * l / patch_samples;
    const float r_variance = rr - r * r / patch_samples;
    constexpr float minimum_variance = 8.0f * 8.0f * patch_samples;
    if (l_variance >= minimum_variance && r_variance >= minimum_variance) {
        result.correlation = std::clamp((lr - l * r / patch_samples) / std::sqrt(l_variance * r_variance), -1.0f, 1.0f);
    }
    return result;
}

float displacement(const Score& a, const Score& b) noexcept {
    float distance{};
    for (std::size_t i = 0; i < a.centers.size(); ++i) {
        distance += std::hypot(a.centers[i].x - b.centers[i].x, a.centers[i].y - b.centers[i].y);
    }
    return distance;
}

} // namespace

std::optional<std::array<XrRect2Di, 2>> stereo_depth_crops(
    StereoDepthRay ray, const std::array<StereoDepthView, 2>& views) noexcept {
    const auto search = make_search(ray, views);
    const auto region = search ? survey(*search) : std::nullopt;
    return region ? std::optional{region->crops} : std::nullopt;
}

std::optional<StereoDepthHit> match_stereo_depth(
    StereoDepthRay ray, const std::array<StereoDepthView, 2>& views,
    const std::array<StereoDepthImage, 2>& images) noexcept {
    const auto search = make_search(ray, views);
    if (!search || !valid_image(images[0], views[0].rect) || !valid_image(images[1], views[1].rect)) {
        return std::nullopt;
    }
    const auto region = survey(*search);
    if (!region) {
        return std::nullopt;
    }
    const int steps = region->steps;
    std::array<Score, maximum_search_steps + 1> scores{};
    int visible{}, covered{}, best_index{};
    Score best;
    for (int i = 0; i <= steps; ++i) {
        auto& current = scores[static_cast<std::size_t>(i)];
        current = score(*search, images, inverse_at(i, steps));
        visible += current.visible;
        covered += current.covered;
        if (current.correlation > best.correlation) {
            best = current;
            best_index = i;
        }
    }
    if (covered * 10 < visible * 7 || covered < minimum_search_steps / 2 ||
        best_index == 0 || best_index == steps) {
        return std::nullopt;
    }

    const float coarse_inverse = inverse_at(best_index, steps);
    const float inverse_step = (near_inverse - far_inverse) / static_cast<float>(steps);
    float best_inverse = coarse_inverse;
    for (int i = -3; i <= 3; ++i) {
        const auto inverse = coarse_inverse + static_cast<float>(i) * inverse_step / 4.0f;
        const auto current = score(*search, images, inverse);
        if (current.correlation > best.correlation) {
            best_inverse = inverse;
            best = current;
        }
    }
    if (best.correlation < minimum_correlation) {
        return std::nullopt;
    }
    // A broad peak or a second comparably good disparity gives no reliable depth.
    for (int i = 0; i <= steps; ++i) {
        const auto& other = scores[static_cast<std::size_t>(i)];
        if (other.correlation >= best.correlation - peak_margin && displacement(other, best) >= different_peak_pixels) {
            return std::nullopt;
        }
    }
    const float depth = 1.0f / best_inverse;
    return StereoDepthHit{add(search->ray.origin, scaled(search->ray.direction, depth)), depth};
}

} // namespace dcs_eyes
