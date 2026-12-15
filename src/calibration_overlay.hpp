#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <openxr/openxr.h>

struct ID3D11Device;

namespace dcs_eyes {

struct MenuSurfaceDebug;

// Maps a VIEW ray to the guide texture, with U rightward and V downward.
std::array<float, 2> calibration_guide_uv(float yaw, float pitch) noexcept;

enum class CalibrationOverlayPhase { settling, sampling, feedback, complete, failed, cancelled };

struct CalibrationOverlayState {
    std::array<float, 2> extent; // Rightward yaw and upward pitch in radians.
    std::size_t point;            // Row-major from the upper left.
    float progress;
    CalibrationOverlayPhase phase;
};

class CalibrationOverlay {
public:
    CalibrationOverlay() noexcept;
    ~CalibrationOverlay();

    CalibrationOverlay(const CalibrationOverlay&) = delete;
    CalibrationOverlay& operator=(const CalibrationOverlay&) = delete;

    bool initialize(XrInstance instance, XrSession session, XrSpace view,
                    PFN_xrGetInstanceProcAddr next, ID3D11Device* device) noexcept;
    const XrCompositionLayerQuad* draw(const CalibrationOverlayState& frame) noexcept;
    bool failed() const noexcept;

    // Serialize with draw and call before destroying the XR session and VIEW space.
    void reset() noexcept;

private:
    class State;
    std::unique_ptr<State> state_;
};

class DepthDebugOverlay {
public:
    DepthDebugOverlay() noexcept;
    ~DepthDebugOverlay();

    DepthDebugOverlay(const DepthDebugOverlay&) = delete;
    DepthDebugOverlay& operator=(const DepthDebugOverlay&) = delete;

    bool initialize(XrInstance instance, XrSession session, XrSpace view,
                    PFN_xrGetInstanceProcAddr next, ID3D11Device* device) noexcept;
    const XrCompositionLayerQuad* draw(std::optional<float> depth_metres, bool available) noexcept;
    bool failed() const noexcept;

    // Serialize with draw and call before destroying the XR session and VIEW space.
    void reset() noexcept;

private:
    class State;
    std::unique_ptr<State> state_;
};

class MenuSurfaceDebugOverlay {
public:
    MenuSurfaceDebugOverlay() noexcept;
    ~MenuSurfaceDebugOverlay();

    bool initialize(XrInstance instance, XrSession session, XrSpace view,
                    PFN_xrGetInstanceProcAddr next, ID3D11Device* device) noexcept;
    const XrCompositionLayerQuad* draw(const MenuSurfaceDebug& debug) noexcept;
    bool failed() const noexcept;
    void reset() noexcept;

private:
    class State;
    std::unique_ptr<State> state_;
};

class CockpitSnapOverlay {
public:
    CockpitSnapOverlay() noexcept;
    ~CockpitSnapOverlay();

    CockpitSnapOverlay(const CockpitSnapOverlay&) = delete;
    CockpitSnapOverlay& operator=(const CockpitSnapOverlay&) = delete;

    bool initialize(XrInstance instance, XrSession session, XrSpace view,
                    PFN_xrGetInstanceProcAddr next, ID3D11Device* device) noexcept;

    // Returns metric glyph quads in the app's projection space, ordered for composition.
    std::span<const XrCompositionLayerQuad> draw(XrSpace space, XrPosef view_in_space,
                                                 std::span<const XrView> eyes_in_view,
                                                 std::span<const XrVector3f> points_in_view,
                                                 std::optional<XrVector3f> raw_in_view,
                                                 std::optional<XrVector3f> picked_in_view,
                                                 std::size_t layer_budget) noexcept;
    const XrCompositionLayerQuad* draw_gaze_target(XrSpace view, XrVector3f point_in_view) noexcept;
    bool failed() const noexcept;

    // Serialize with draw and call before destroying the XR session and VIEW space.
    void reset() noexcept;

private:
    class State;
    std::unique_ptr<State> state_;
};

} // namespace dcs_eyes
