#include "menu_projection.hpp"

#include "gaze.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <numeric>
#include <type_traits>

namespace dcs_eyes {
namespace {

struct LocalRay {
    XrVector3f origin;
    XrVector3f direction;
};

bool finite_vector(XrVector3f value) noexcept {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

bool valid_pose(XrPosef pose) noexcept {
    const auto [x, y, z, w] = pose.orientation;
    const float squared_length = x * x + y * y + z * z + w * w;
    return finite_vector(pose.position) && std::abs(squared_length - 1.0f) <= 0.01f;
}

bool positive_finite(float value) noexcept {
    return std::isfinite(value) && value > 0.0f;
}

bool valid_cylinder(const XrCompositionLayerCylinderKHR& cylinder) noexcept {
    // A zero or infinite radius is permitted by OpenXR but gives no finite intersection depth.
    return positive_finite(cylinder.radius) && positive_finite(cylinder.aspectRatio) &&
           cylinder.centralAngle > 0.0f && cylinder.centralAngle < 2.0f * std::numbers::pi_v<float>;
}

std::optional<LocalRay> local_ray(XrVector3f origin, XrVector3f direction, XrPosef pose) noexcept {
    if (!valid_pose(pose) || !finite_vector(origin) || !finite_vector(direction)) {
        return std::nullopt;
    }
    const auto [x, y, z, w] = pose.orientation;
    const XrQuaternionf inverse{-x, -y, -z, w};
    const XrVector3f relative{origin.x - pose.position.x, origin.y - pose.position.y, origin.z - pose.position.z};
    const auto local_origin = rotate_direction(inverse, relative);
    const auto ray = rotate_direction(inverse, direction);
    if (!local_origin || !ray || !finite_vector(*local_origin) || !finite_vector(*ray)) {
        return std::nullopt;
    }
    const double length = std::hypot(static_cast<double>(ray->x), static_cast<double>(ray->y), static_cast<double>(ray->z));
    if (length <= 0.0 || !std::isfinite(length)) {
        return std::nullopt;
    }
    return LocalRay{*local_origin, {static_cast<float>(ray->x / length), static_cast<float>(ray->y / length),
                                   static_cast<float>(ray->z / length)}};
}

std::optional<MenuSurfaceHit> surface_hit(double u, double v, double distance) noexcept {
    constexpr double tolerance = 8.0 * std::numeric_limits<float>::epsilon();
    if (!std::isfinite(u) || !std::isfinite(v) || !std::isfinite(distance) || distance <= 0.0 ||
        distance > std::numeric_limits<float>::max() || u < -tolerance || u > 1.0 + tolerance ||
        v < -tolerance || v > 1.0 + tolerance) {
        return std::nullopt;
    }
    return MenuSurfaceHit{{static_cast<float>(std::clamp(u, 0.0, 1.0)),
                           static_cast<float>(std::clamp(v, 0.0, 1.0))}, static_cast<float>(distance)};
}

bool valid_source(XrSpace space, XrEyeVisibility eyes, const XrSwapchainSubImage& image) noexcept {
    const auto [offset, extent] = image.imageRect;
    constexpr auto max = std::numeric_limits<std::int32_t>::max();
    const bool visible = eyes == XR_EYE_VISIBILITY_BOTH || eyes == XR_EYE_VISIBILITY_LEFT || eyes == XR_EYE_VISIBILITY_RIGHT;
    return space != XR_NULL_HANDLE && visible && image.swapchain != XR_NULL_HANDLE &&
           offset.x >= 0 && offset.y >= 0 && extent.width > 0 && extent.height > 0 &&
           extent.width <= max - offset.x && extent.height <= max - offset.y;
}

bool similar_extent(double first, double second) noexcept {
    return std::abs(first - second) <= 0.05 * std::max(first, second);
}

XrQuaternionf unit_quaternion(XrQuaternionf orientation) noexcept {
    const auto [x, y, z, w] = orientation;
    const float length = std::sqrt(x * x + y * y + z * z + w * w);
    return {x / length, y / length, z / length, w / length};
}

std::optional<XrPosef> merge_menu_pose(const XrPosef& left, const XrPosef& right) noexcept {
    const auto& a = left.position;
    const auto& b = right.position;
    constexpr double max_separation_metres = 0.08;
    if (std::hypot(static_cast<double>(a.x) - b.x, static_cast<double>(a.y) - b.y,
                   static_cast<double>(a.z) - b.z) > max_separation_metres) {
        return std::nullopt;
    }

    const auto q = unit_quaternion(left.orientation);
    const auto r = unit_quaternion(right.orientation);
    const float alignment = q.x * r.x + q.y * r.y + q.z * r.z + q.w * r.w;
    const float min_alignment = std::cos(2.5f * std::numbers::pi_v<float> / 180.0f); // 5 degrees apart
    if (std::abs(alignment) < min_alignment) {
        return std::nullopt;
    }
    const float sign = std::copysign(1.0f, alignment);
    const auto orientation = unit_quaternion({q.x + sign * r.x, q.y + sign * r.y,
                                              q.z + sign * r.z, q.w + sign * r.w});
    return XrPosef{orientation, {std::midpoint(a.x, b.x), std::midpoint(a.y, b.y), std::midpoint(a.z, b.z)}};
}

bool merge_geometry(XrCompositionLayerQuad& left, const XrCompositionLayerQuad& right) noexcept {
    if (!similar_extent(left.size.width, right.size.width) || !similar_extent(left.size.height, right.size.height)) {
        return false;
    }
    left.size = {std::midpoint(left.size.width, right.size.width), std::midpoint(left.size.height, right.size.height)};
    return true;
}

bool merge_geometry(XrCompositionLayerCylinderKHR& left, const XrCompositionLayerCylinderKHR& right) noexcept {
    if (!similar_extent(left.radius, right.radius) || !similar_extent(left.centralAngle, right.centralAngle) ||
        !similar_extent(left.aspectRatio, right.aspectRatio)) {
        return false;
    }
    left.radius = std::midpoint(left.radius, right.radius);
    left.centralAngle = std::midpoint(left.centralAngle, right.centralAngle);
    left.aspectRatio = std::midpoint(left.aspectRatio, right.aspectRatio);
    return true;
}

} // namespace

std::optional<MenuSurfaceHit> intersect_menu_quad(
    XrVector3f origin, XrVector3f direction, const XrCompositionLayerQuad& quad) noexcept {
    if (!positive_finite(quad.size.width) || !positive_finite(quad.size.height)) {
        return std::nullopt;
    }
    const auto ray = local_ray(origin, direction, quad.pose);
    // OpenXR shows only the quad's +Z face.
    if (!ray || ray->origin.z <= 0.0f || ray->direction.z >= 0.0f) {
        return std::nullopt;
    }
    const double distance = -static_cast<double>(ray->origin.z) / ray->direction.z;
    const double x = std::fma(distance, ray->direction.x, ray->origin.x);
    const double y = std::fma(distance, ray->direction.y, ray->origin.y);
    return surface_hit(0.5 + x / quad.size.width, 0.5 - y / quad.size.height, distance);
}

std::optional<MenuSurfaceHit> intersect_menu_cylinder(
    XrVector3f origin, XrVector3f direction, const XrCompositionLayerCylinderKHR& cylinder) noexcept {
    if (!valid_cylinder(cylinder)) {
        return std::nullopt;
    }
    const auto ray = local_ray(origin, direction, cylinder.pose);
    if (!ray) {
        return std::nullopt;
    }
    const double ox = ray->origin.x, oz = ray->origin.z;
    const double dx = ray->direction.x, dz = ray->direction.z;
    const double radius = cylinder.radius;
    const double a = dx * dx + dz * dz;
    const double b = ox * dx + oz * dz;
    const double c = ox * ox + oz * oz - radius * radius;
    const double discriminant = std::fma(b, b, -a * c);
    if (a <= 0.0 || discriminant <= 0.0) {
        return std::nullopt;
    }
    // The positive radial crossing sees the inward-facing surface. The near root faces away.
    const double distance = (std::sqrt(discriminant) - b) / a;
    const double x = std::fma(distance, dx, ox);
    const double y = std::fma(distance, ray->direction.y, ray->origin.y);
    const double z = std::fma(distance, dz, oz);
    // The arc is centered on local -Z, with locally rightward +X increasing U.
    const double angle = std::atan2(x, -z);
    const double height = radius * cylinder.centralAngle / cylinder.aspectRatio;
    return surface_hit(0.5 + angle / cylinder.centralAngle, 0.5 - y / height, distance);
}

std::optional<MenuSurfaceHit> intersect_menu_surface(
    XrVector3f origin, XrVector3f direction, const MenuSurface& surface) noexcept {
    return std::visit([&](const auto& value) {
        if constexpr (std::is_same_v<std::decay_t<decltype(value)>, XrCompositionLayerQuad>) {
            return intersect_menu_quad(origin, direction, value);
        } else {
            return intersect_menu_cylinder(origin, direction, value);
        }
    }, surface);
}

bool usable_menu_surface(const XrCompositionLayerQuad& quad) noexcept {
    return quad.type == XR_TYPE_COMPOSITION_LAYER_QUAD && valid_source(quad.space, quad.eyeVisibility, quad.subImage) &&
           valid_pose(quad.pose) && positive_finite(quad.size.width) && positive_finite(quad.size.height);
}

bool usable_menu_surface(const XrCompositionLayerCylinderKHR& cylinder) noexcept {
    return cylinder.type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR &&
           valid_source(cylinder.space, cylinder.eyeVisibility, cylinder.subImage) &&
           valid_pose(cylinder.pose) && valid_cylinder(cylinder);
}

MenuSurfaceDebug inspect_menu_layers(const XrFrameEndInfo& frame) noexcept {
    MenuSurfaceDebug debug;
    for (uint32_t i = frame.layers ? frame.layerCount : 0; i > 0; --i) {
        const auto* layer = frame.layers[i - 1];
        XrExtent2Di pixels{};
        if (layer && layer->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            ++debug.quad_count;
            pixels = reinterpret_cast<const XrCompositionLayerQuad*>(layer)->subImage.imageRect.extent;
        } else if (layer && layer->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
            ++debug.cylinder_count;
            pixels = reinterpret_cast<const XrCompositionLayerCylinderKHR*>(layer)->subImage.imageRect.extent;
        } else if (layer && layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            ++debug.projection_count;
            continue;
        } else {
            ++debug.other_count;
            continue;
        }
        if (debug.row_count < debug.rows.size()) {
            debug.rows[debug.row_count++] = {i - 1, layer->type, pixels.width, pixels.height};
        }
    }
    return debug;
}

void MenuSurfaceDebug::set_status(uint32_t index, MenuLayerStatus status) noexcept {
    auto visible = std::span{rows}.first(row_count);
    const auto row = std::ranges::find(visible, index, &MenuLayerDebug::index);
    if (row != visible.end()) {
        row->status = status;
    }
}

std::optional<MenuSurface> merge_menu_stereo_pair(const MenuSurface& first, const MenuSurface& second) noexcept {
    return std::visit([&](const auto& shape) -> std::optional<MenuSurface> {
        using Shape = std::decay_t<decltype(shape)>;
        const auto* other = std::get_if<Shape>(&second);
        if (!other || !usable_menu_surface(shape) || !usable_menu_surface(*other)) {
            return std::nullopt;
        }
        const bool first_is_left = shape.eyeVisibility == XR_EYE_VISIBILITY_LEFT;
        auto left = first_is_left ? shape : *other;
        const auto& right = first_is_left ? *other : shape;
        const auto left_extent = left.subImage.imageRect.extent;
        const auto right_extent = right.subImage.imageRect.extent;
        if (left.eyeVisibility != XR_EYE_VISIBILITY_LEFT || right.eyeVisibility != XR_EYE_VISIBILITY_RIGHT ||
            left.space != right.space || left.layerFlags != right.layerFlags ||
            !similar_extent(left_extent.width, right_extent.width) || !similar_extent(left_extent.height, right_extent.height) ||
            !merge_geometry(left, right)) {
            return std::nullopt;
        }
        const auto pose = merge_menu_pose(left.pose, right.pose);
        if (!pose) {
            return std::nullopt;
        }
        left.pose = *pose;
        left.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        left.next = nullptr;
        return MenuSurface{left};
    }, first);
}

} // namespace dcs_eyes
