#pragma once

#include "input.hpp"

#include <array>
#include <openxr/openxr.h>
#include <optional>
#include <variant>

namespace dcs_eyes {

struct MenuSurfaceHit {
    CursorPosition uv; // Normalized surface coordinates, rightward and downward from the top left.
    float distance_metres; // Distance along the ray from its origin.
};

using MenuSurface = std::variant<XrCompositionLayerQuad, XrCompositionLayerCylinderKHR>;

enum class MenuLayerStatus {
    waiting, behind_scene, invalid_metadata, swapchain, aspect, pose, unpaired, missed, candidate, lower_priority, selected,
};

struct MenuLayerDebug {
    uint32_t index{};
    XrStructureType type{};
    int32_t width{}, height{};
    MenuLayerStatus status{MenuLayerStatus::waiting};

    bool operator==(const MenuLayerDebug&) const = default;
};

struct MenuSurfaceDebug {
    // Highest composition layers first, capped to fit the headset panel. Counts include every layer.
    std::array<MenuLayerDebug, 6> rows{};
    std::size_t row_count{};
    uint32_t projection_count{}, quad_count{}, cylinder_count{}, other_count{};
    bool menu_hook{}, loadout_hook{}, override_held{}, map_shortcut_active{}, ambiguous{};
    enum class Mapping {
        waiting, cockpit, menu_angular, loadout_angular, surface, surface_missed, waiting_for_head, pause_angular, map_angular,
    };
    Mapping mapping{Mapping::waiting};

    void set_status(uint32_t index, MenuLayerStatus status) noexcept;
    bool operator==(const MenuSurfaceDebug&) const = default;
};

MenuSurfaceDebug inspect_menu_layers(const XrFrameEndInfo& frame) noexcept;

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
