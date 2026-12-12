#include "menu_projection.hpp"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <numbers>

using namespace dcs_eyes;

namespace {

constexpr float pi = std::numbers::pi_v<float>;

bool close(float observed, float expected) {
    return std::abs(observed - expected) < 0.00005f;
}

bool expected(std::optional<MenuSurfaceHit> hit, float u, float v, float distance) {
    return hit && close(hit->uv.x, u) && close(hit->uv.y, v) && close(hit->distance_metres, distance);
}

XrCompositionLayerQuad make_quad() {
    XrCompositionLayerQuad quad{};
    quad.type = XR_TYPE_COMPOSITION_LAYER_QUAD;
    quad.space = reinterpret_cast<XrSpace>(std::uintptr_t{1});
    quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad.subImage.swapchain = reinterpret_cast<XrSwapchain>(std::uintptr_t{2});
    quad.subImage.imageRect = {{10, 12}, {640, 480}};
    quad.pose = {{0, 0, 0, 1}, {0.25f, 0.1f, -2.0f}};
    quad.size = {2.0f, 1.5f};
    return quad;
}

XrCompositionLayerCylinderKHR make_cylinder() {
    XrCompositionLayerCylinderKHR cylinder{};
    cylinder.type = XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR;
    cylinder.space = reinterpret_cast<XrSpace>(std::uintptr_t{1});
    cylinder.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    cylinder.subImage.swapchain = reinterpret_cast<XrSwapchain>(std::uintptr_t{2});
    cylinder.subImage.imageRect = {{11, 14}, {1440, 900}};
    cylinder.pose.orientation.w = 1.0f;
    cylinder.radius = 2.0f;
    cylinder.centralAngle = pi / 2.0f;
    cylinder.aspectRatio = 2.0f;
    return cylinder;
}

bool quad_geometry() {
    auto quad = make_quad();
    const XrVector3f origin{0.18f, -0.12f, 0.08f};
    const XrVector3f direction{0.57f, 0.595f, -2.08f};
    if (!expected(intersect_menu_surface(origin, direction, MenuSurface{quad}),
                  0.75f, 0.25f, std::hypot(direction.x, direction.y, direction.z)) ||
        !expected(intersect_menu_quad({0.25f, 0.1f, 0}, {0, 0, -80.0f}, quad), 0.5f, 0.5f, 2.0f) ||
        intersect_menu_quad({0.25f, 0.1f, -3.0f}, {0, 0, 1}, quad) ||
        intersect_menu_quad({0.25f, 0.1f, -2.0f}, {0, 0, -1}, quad) ||
        intersect_menu_quad({0, 0, 0}, {1, 0, 0}, quad) ||
        intersect_menu_quad({0, 0, 0}, {0, 0, 1}, quad) ||
        intersect_menu_quad({0, 0, 0}, {1, 0, -1}, quad)) {
        return false;
    }

    const float half = std::sqrt(0.5f);
    quad.pose = {{0, half, 0, half}, {2, 0.3f, -0.4f}};
    const XrVector3f rotated_origin{3, 0.2f, -0.55f};
    const XrVector3f rotated_direction{-1, 0.25f, -0.11f};
    return expected(intersect_menu_quad(rotated_origin, rotated_direction, quad), 0.63f, 0.4f,
                    std::hypot(rotated_direction.x, rotated_direction.y, rotated_direction.z)) &&
           !intersect_menu_quad({1, 0.3f, -0.4f}, {1, 0, 0}, quad);
}

bool cylinder_geometry() {
    auto cylinder = make_cylinder();
    const float angle = 0.3f;
    const float height = cylinder.radius * cylinder.centralAngle / cylinder.aspectRatio;
    const float elevation = height / (4.0f * cylinder.radius);
    const XrVector3f direction{std::sin(angle), elevation, -std::cos(angle)};
    if (!expected(intersect_menu_surface({}, direction, MenuSurface{cylinder}), 0.5f + angle / cylinder.centralAngle,
                  0.25f, std::hypot(cylinder.radius, height / 4.0f)) ||
        !expected(intersect_menu_cylinder({}, {-direction.x, -direction.y, direction.z}, cylinder),
                  0.5f - angle / cylinder.centralAngle, 0.75f, std::hypot(cylinder.radius, height / 4.0f)) ||
        !expected(intersect_menu_cylinder({0, 0, 3}, {0, 0, -1}, cylinder), 0.5f, 0.5f, 5.0f) ||
        intersect_menu_cylinder({0, 0, -3}, {0, 0, 1}, cylinder) ||
        intersect_menu_cylinder({}, {0, 0, 1}, cylinder) ||
        intersect_menu_cylinder({}, {1, 0, -1}, cylinder) == std::nullopt ||
        intersect_menu_cylinder({}, {1.2f, 0, -1}, cylinder) ||
        intersect_menu_cylinder({}, {0, 1, -1}, cylinder) ||
        intersect_menu_cylinder({}, {0, 1, 0}, cylinder)) {
        return false;
    }

    cylinder.centralAngle = 6.0f;
    constexpr float near_seam = 2.99f;
    const XrVector3f right{std::sin(near_seam), 0, -std::cos(near_seam)};
    if (!expected(intersect_menu_cylinder({}, right, cylinder), 0.5f + near_seam / 6.0f, 0.5f, 2.0f) ||
        !expected(intersect_menu_cylinder({}, {-right.x, 0, right.z}, cylinder), 0.5f - near_seam / 6.0f, 0.5f, 2.0f) ||
        intersect_menu_cylinder({}, {0, 0, 1}, cylinder)) {
        return false;
    }

    cylinder.centralAngle = pi / 2.0f;
    const float half = std::sqrt(0.5f);
    cylinder.pose = {{0, half, 0, half}, {2, 0.3f, -0.4f}};
    return expected(intersect_menu_cylinder(cylinder.pose.position, {-1, 0, 0}, cylinder), 0.5f, 0.5f, 2.0f);
}

bool malformed_layer_metadata() {
    auto quad = make_quad();
    auto cylinder = make_cylinder();
    if (!usable_menu_surface(quad) || !usable_menu_surface(cylinder)) {
        return false;
    }
    quad.eyeVisibility = XR_EYE_VISIBILITY_LEFT;
    cylinder.eyeVisibility = XR_EYE_VISIBILITY_RIGHT;
    if (!usable_menu_surface(quad) || !usable_menu_surface(cylinder)) {
        return false;
    }
    quad.eyeVisibility = XR_EYE_VISIBILITY_MAX_ENUM;
    cylinder.eyeVisibility = XR_EYE_VISIBILITY_MAX_ENUM;
    if (usable_menu_surface(quad) || usable_menu_surface(cylinder)) {
        return false;
    }
    quad = make_quad();
    quad.subImage.imageRect.offset.x = std::numeric_limits<std::int32_t>::max();
    if (usable_menu_surface(quad)) {
        return false;
    }
    quad = make_quad();
    quad.pose.orientation.w = 0.0f;
    if (usable_menu_surface(quad) || intersect_menu_quad({}, {0, 0, -1}, quad)) {
        return false;
    }
    quad = make_quad();
    quad.size.height = std::numeric_limits<float>::quiet_NaN();
    if (usable_menu_surface(quad) || intersect_menu_quad({}, {0, 0, -1}, quad)) {
        return false;
    }
    cylinder = make_cylinder();
    for (const auto radius : {0.0f, -1.0f, std::numeric_limits<float>::infinity()}) {
        cylinder.radius = radius;
        if (usable_menu_surface(cylinder) || intersect_menu_cylinder({}, {0, 0, -1}, cylinder)) {
            return false;
        }
    }
    cylinder = make_cylinder();
    cylinder.centralAngle = 2.0f * pi;
    return !usable_menu_surface(cylinder) && !intersect_menu_cylinder({}, {0, 0, -1}, cylinder) &&
           !intersect_menu_quad({}, {0, 0, 0}, make_quad());
}

bool stereo_quad_geometry() {
    auto left = make_quad();
    auto right = left;
    left.eyeVisibility = XR_EYE_VISIBILITY_LEFT;
    left.next = &left.subImage;
    left.pose.orientation.w = 0.999f;
    right.eyeVisibility = XR_EYE_VISIBILITY_RIGHT;
    right.subImage.imageRect = {{0, 0}, {660, 490}};
    right.subImage.swapchain = reinterpret_cast<XrSwapchain>(std::uintptr_t{3});
    right.pose.position.x += 0.064f;
    constexpr float angle = pi / 90.0f;
    right.pose.orientation = {0, -1.001f * std::sin(angle), 0, -1.001f * std::cos(angle)};
    right.size = {2.08f, 1.55f};

    const auto pair = merge_menu_stereo_pair(right, left);
    const auto* quad = pair ? std::get_if<XrCompositionLayerQuad>(&*pair) : nullptr;
    if (!quad || !usable_menu_surface(*quad) || quad->eyeVisibility != XR_EYE_VISIBILITY_BOTH || quad->next ||
        quad->subImage.swapchain != left.subImage.swapchain || !close(quad->pose.position.x, 0.282f) ||
        !close(quad->pose.orientation.y, std::sin(angle / 2.0f)) ||
        !close(quad->pose.orientation.w, std::cos(angle / 2.0f)) ||
        !close(quad->size.width, 2.04f) || !close(quad->size.height, 1.525f)) {
        return false;
    }
    return expected(intersect_menu_surface({0.282f, 0.1f, 0}, {0, 0, -1}, *pair), 0.5f, 0.5f, 2.0f);
}

bool stereo_cylinder_geometry() {
    auto left = make_cylinder();
    left.eyeVisibility = XR_EYE_VISIBILITY_LEFT;
    left.pose.position.x = -0.032f;
    auto right = left;
    right.eyeVisibility = XR_EYE_VISIBILITY_RIGHT;
    right.subImage.imageArrayIndex = 1;
    right.pose.position.x = 0.032f;
    right.radius = 2.04f;

    const auto pair = merge_menu_stereo_pair(left, right);
    const auto* cylinder = pair ? std::get_if<XrCompositionLayerCylinderKHR>(&*pair) : nullptr;
    return cylinder && usable_menu_surface(*cylinder) && cylinder->eyeVisibility == XR_EYE_VISIBILITY_BOTH &&
           cylinder->subImage.imageArrayIndex == 0 && close(cylinder->pose.position.x, 0.0f) &&
           expected(intersect_menu_surface({}, {0, 0, -1}, *pair), 0.5f, 0.5f, 2.02f);
}

bool unrelated_stereo_layers() {
    auto left = make_quad();
    left.eyeVisibility = XR_EYE_VISIBILITY_LEFT;
    auto right = left;
    right.eyeVisibility = XR_EYE_VISIBILITY_RIGHT;

    auto different_space = right;
    different_space.space = reinterpret_cast<XrSpace>(std::uintptr_t{4});
    auto separated = right;
    separated.pose.position.z += 0.1f;
    auto rotated = right;
    rotated.pose.orientation = {0, 0, std::sin(pi / 60.0f), std::cos(pi / 60.0f)};
    auto different_size = right;
    different_size.size.height *= 1.1f;
    auto different_rect = right;
    different_rect.subImage.imageRect.extent.width += 80;
    auto different_flags = right;
    different_flags.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    auto cylinder = make_cylinder();
    cylinder.eyeVisibility = XR_EYE_VISIBILITY_RIGHT;

    for (const auto& unrelated : {left, make_quad(), different_space, separated, rotated,
                                  different_size, different_rect, different_flags}) {
        if (merge_menu_stereo_pair(left, unrelated)) {
            return false;
        }
    }
    return !merge_menu_stereo_pair(left, cylinder);
}

bool menu_layer_inventory() {
    const auto quad = make_quad();
    const auto cylinder = make_cylinder();
    XrCompositionLayerBaseHeader projection{};
    projection.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION;
    XrCompositionLayerBaseHeader other{};
    other.type = XR_TYPE_COMPOSITION_LAYER_CUBE_KHR;
    const auto* q = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad);
    const auto* c = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&cylinder);
    const XrCompositionLayerBaseHeader* layers[]{&projection, q, q, q, q, q, q, &other, c};
    XrFrameEndInfo frame{};
    frame.layers = layers;
    frame.layerCount = 1;
    const auto projection_only = inspect_menu_layers(frame);
    if (projection_only.projection_count != 1 || projection_only.quad_count || projection_only.cylinder_count ||
        projection_only.row_count) {
        return false;
    }
    frame.layerCount = static_cast<uint32_t>(std::size(layers));
    auto mixed = inspect_menu_layers(frame);
    mixed.set_status(8, MenuLayerStatus::selected);
    mixed.set_status(1, MenuLayerStatus::behind_scene); // The lowest quad is counted even though it is omitted.
    return mixed.projection_count == 1 && mixed.quad_count == 6 && mixed.cylinder_count == 1 && mixed.other_count == 1 &&
           mixed.row_count == mixed.rows.size() && mixed.rows.front().index == 8 && mixed.rows.back().index == 2 &&
           mixed.rows.front().type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR &&
           mixed.rows.front().width == 1440 && mixed.rows.front().height == 900 &&
           mixed.rows.front().status == MenuLayerStatus::selected && mixed.rows.back().status == MenuLayerStatus::waiting;
}

} // namespace

int main() {
    if (!quad_geometry()) {
        std::cerr << "Quad surface UV, facing, or distance was incorrect\n";
        return 1;
    }
    if (!cylinder_geometry()) {
        std::cerr << "Cylinder surface winding, seam, facing, or distance was incorrect\n";
        return 1;
    }
    if (!malformed_layer_metadata()) {
        std::cerr << "Unusable menu surface metadata was accepted\n";
        return 1;
    }
    if (!stereo_quad_geometry() || !stereo_cylinder_geometry()) {
        std::cerr << "The stereo menu surface did not match the center of the input surfaces\n";
        return 1;
    }
    if (!unrelated_stereo_layers()) {
        std::cerr << "Unrelated composition layers were merged into a stereo menu surface\n";
        return 1;
    }
    if (!menu_layer_inventory()) {
        std::cerr << "Menu diagnostics miscounted or mislabeled submitted layers\n";
        return 1;
    }
}
