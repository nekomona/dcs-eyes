#pragma once

#include "input.hpp"

#include <openxr/openxr.h>
#include <optional>
#include <variant>

namespace dcs_eyes {

struct MenuSurfaceHit {
    CursorPosition uv; // Normalized surface coordinates, rightward and downward from the top left.
    float distance_metres; // Distance along the ray from its origin.
};

using MenuSurface = std::variant<XrCompositionLayerQuad, XrCompositionLayerCylinderKHR>;

// Geometry takes a ray in the same reference space as the submitted surface pose.
std::optional<MenuSurfaceHit> intersect_menu_quad(
    XrVector3f origin, XrVector3f direction, const XrCompositionLayerQuad& quad) noexcept;
std::optional<MenuSurfaceHit> intersect_menu_cylinder(
    XrVector3f origin, XrVector3f direction, const XrCompositionLayerCylinderKHR& cylinder) noexcept;
std::optional<MenuSurfaceHit> intersect_menu_surface(
    XrVector3f origin, XrVector3f direction, const MenuSurface& surface) noexcept;

// Provides a surface suitable for a shared cursor. Content selection still belongs to the caller.
bool usable_menu_surface(const XrCompositionLayerQuad& quad) noexcept;
bool usable_menu_surface(const XrCompositionLayerCylinderKHR& cylinder) noexcept;

// Both inputs must already be expressed in the same reference space. The result's
// geometry represents a shared surface, with the left eye's image metadata retained.
std::optional<MenuSurface> merge_menu_stereo_pair(const MenuSurface& first, const MenuSurface& second) noexcept;

} // namespace dcs_eyes
