#include "calibration_overlay.hpp"
#include "gaze.hpp"
#include "menu_projection.hpp"

#include <windows.h>
#include <d3d11.h>
#ifndef XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D11
#endif
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <numbers>
#include <optional>
#include <utility>
#include <vector>

namespace dcs_eyes {
namespace {

constexpr int image_width = 1024;
constexpr int image_height = 768;
constexpr float panel_distance = calibration_distance_metres;
constexpr float panel_width = 1.25f;
constexpr float panel_height = 0.9375f;
constexpr std::size_t point_count = 9;
constexpr int depth_unavailable = -2;
constexpr int depth_waiting = -1;

struct OverlayGeometry {
    XrExtent2Di pixels;
    XrVector3f position;
    XrExtent2Df size;
};

constexpr OverlayGeometry calibration_geometry{
    {image_width, image_height}, {0.0f, 0.0f, -panel_distance}, {panel_width, panel_height},
};
constexpr OverlayGeometry depth_geometry{
    {480, 160}, {0.43f, 0.0f, -1.0f}, {0.27f, 0.09f},
};
constexpr OverlayGeometry menu_debug_geometry{
    {960, 508}, {0.43f, 0.27f, -1.1f}, {0.52f, 0.275f},
};
constexpr int glyph_pixels = 32;
constexpr int glyph_cell = glyph_pixels + 2;
constexpr XrExtent2Di glyph_atlas_pixels{3 * glyph_cell, glyph_cell};
constexpr std::size_t max_snap_layers = 14;
constexpr std::size_t max_snap_points = 512;
constexpr XrCompositionLayerFlags overlay_layer_flags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                                                        XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;

constexpr COLORREF transparent = RGB(0, 0, 0);
constexpr COLORREF backdrop = RGB(10, 17, 27);
constexpr COLORREF muted = RGB(171, 195, 210);
constexpr COLORREF accent = RGB(81, 223, 249);
constexpr COLORREF fixation_back = RGB(145, 181, 186);
constexpr COLORREF success = RGB(102, 227, 163);
constexpr COLORREF warning = RGB(255, 180, 123);
constexpr COLORREF track = RGB(49, 66, 81);

template <typename T>
T xr_structure(XrStructureType type) noexcept {
    T value{};
    value.type = type;
    return value;
}

template <typename T>
bool load_function(PFN_xrGetInstanceProcAddr next, XrInstance instance, const char* name, T& function) noexcept {
    PFN_xrVoidFunction raw{};
    if (XR_FAILED(next(instance, name, &raw)) || !raw) {
        return false;
    }
    function = reinterpret_cast<T>(raw);
    return true;
}

bool is_active(CalibrationOverlayPhase phase) noexcept {
    return phase == CalibrationOverlayPhase::settling || phase == CalibrationOverlayPhase::sampling ||
           phase == CalibrationOverlayPhase::feedback;
}

struct VisualState {
    std::array<float, 2> extent;
    std::size_t point;
    CalibrationOverlayPhase phase;
    int dot_radius;

    bool operator==(const VisualState&) const = default;
};

POINT marker(std::size_t index, const std::array<float, 2>& extent) noexcept {
    const float yaw = static_cast<float>(static_cast<int>(index % 3) - 1) * extent[0];
    const float pitch = static_cast<float>(1 - static_cast<int>(index / 3)) * extent[1];
    const auto [u, v] = calibration_guide_uv(yaw, pitch);
    return {std::lround(u * image_width), std::lround(v * image_height)};
}

bool valid_extent(const std::array<float, 2>& extent) noexcept {
    if (!std::isfinite(extent[0]) || !std::isfinite(extent[1]) || extent[0] <= 0.0f || extent[1] <= 0.0f ||
        extent[0] >= std::atan(0.5f * panel_width / panel_distance) ||
        extent[1] >= std::atan(0.5f * panel_height / panel_distance)) {
        return false;
    }
    return true;
}

enum class SnapGlyph { candidate, raw, picked };

XrRect2Di glyph_rect(SnapGlyph glyph) noexcept {
    return {{1 + static_cast<int>(glyph) * glyph_cell, 1}, {glyph_pixels, glyph_pixels}};
}

bool finite_vector(XrVector3f vector) noexcept {
    return std::isfinite(vector.x) && std::isfinite(vector.y) && std::isfinite(vector.z);
}

bool valid_snap_pose(const XrPosef& pose) noexcept {
    const auto [x, y, z, w] = pose.orientation;
    const float length_squared = x * x + y * y + z * z + w * w;
    return finite_vector(pose.position) && std::abs(length_squared - 1.0f) <= 0.01f;
}

bool visible_snap_point(XrVector3f point, std::span<const XrView> eyes) noexcept {
    const float distance = std::hypot(point.x, point.y, point.z);
    return point.z < -0.02f && distance >= 0.08f && distance <= 4.0f &&
           std::ranges::any_of(eyes, [point](const XrView& eye) {
               const auto uv = project_view_point(point, eye);
               return uv && uv->x >= 0.0f && uv->x <= 1.0f && uv->y >= 0.0f && uv->y <= 1.0f;
           });
}

class GlyphAtlas {
public:
    const void* paint(bool rgba) noexcept {
        // Every texel is either opaque color or transparent black, so the atlas is premultiplied.
        paint_glyph(SnapGlyph::candidate, pack(80, 225, 255, rgba), [](int x, int y) {
            return x * x + y * y <= 18 * 18;
        });
        paint_glyph(SnapGlyph::raw, pack(255, 77, 207, rgba), [](int x, int y) {
            return (std::abs(x) <= 21 && std::abs(y) <= 3) || (std::abs(x) <= 3 && std::abs(y) <= 21);
        });
        paint_glyph(SnapGlyph::picked, pack(82, 251, 124, rgba), [](int x, int y) {
            const int distance_squared = x * x + y * y;
            return distance_squared >= 20 * 20 && distance_squared <= 27 * 27;
        });
        return pixels_.data();
    }

private:
    static std::uint32_t pack(std::uint32_t red, std::uint32_t green, std::uint32_t blue, bool rgba) noexcept {
        if (!rgba) {
            std::swap(red, blue);
        }
        return 0xff000000u | (blue << 16) | (green << 8) | red;
    }

    template <typename Shape>
    void paint_glyph(SnapGlyph glyph, std::uint32_t color, Shape covered) noexcept {
        const auto offset = glyph_rect(glyph).offset;
        for (int y = 0; y < glyph_pixels; ++y) {
            for (int x = 0; x < glyph_pixels; ++x) {
                if (covered(2 * x - (glyph_pixels - 1), 2 * y - (glyph_pixels - 1))) {
                    pixels_[static_cast<std::size_t>((offset.y + y) * glyph_atlas_pixels.width + offset.x + x)] = color;
                }
            }
        }
    }

    std::array<std::uint32_t, glyph_atlas_pixels.width * glyph_atlas_pixels.height> pixels_{};
};

class PanelImage {
public:
    ~PanelImage() {
        if (dc_) {
            DeleteDC(dc_);
        }
        if (bitmap_) {
            DeleteObject(bitmap_);
        }
        if (body_) {
            DeleteObject(body_);
        }
        if (heading_) {
            DeleteObject(heading_);
        }
    }

    bool initialize(XrExtent2Di size, int font_height, int heading_height = 0) noexcept {
        width_ = size.width;
        height_ = size.height;
        dc_ = CreateCompatibleDC(nullptr);
        if (!dc_) {
            return false;
        }
        BITMAPINFO bitmap{};
        bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bitmap.bmiHeader.biWidth = width_;
        bitmap.bmiHeader.biHeight = -height_;
        bitmap.bmiHeader.biPlanes = 1;
        bitmap.bmiHeader.biBitCount = 32;
        bitmap.bmiHeader.biCompression = BI_RGB;
        void* bits{};
        bitmap_ = CreateDIBSection(dc_, &bitmap, DIB_RGB_COLORS, &bits, nullptr, 0);
        pixels_ = static_cast<std::uint8_t*>(bits);
        body_ = create_font(font_height);
        if (heading_height) {
            heading_ = create_font(heading_height);
        }
        if (!bitmap_ || !pixels_ || !body_ || (heading_height && !heading_) || !SelectObject(dc_, bitmap_)) {
            return false;
        }
        SelectObject(dc_, GetStockObject(DC_BRUSH));
        SelectObject(dc_, GetStockObject(NULL_PEN));
        SelectObject(dc_, body_);
        SetBkMode(dc_, TRANSPARENT);
        return true;
    }

    const void* paint(const VisualState& visual, bool rgba) noexcept {
        fill(0, 0, width_, height_, transparent);
        if (is_active(visual.phase)) {
            const POINT position = marker(visual.point, visual.extent);
            if (visual.phase == CalibrationOverlayPhase::feedback) {
                circle(position, 8, success);
            } else {
                circle(position, 8, fixation_back);
                circle(position, visual.dot_radius, accent);
            }
        } else {
            draw_outcome(visual.phase);
        }

        return finish(rgba);
    }

    const void* paint_depth(int centimetres, bool rgba) noexcept {
        fill(0, 0, width_, height_, transparent);
        shade(0, 0, width_, height_);
        SelectObject(dc_, heading_);
        label(L"Scene depth", {24, 14, width_ - 24, 49}, muted, DT_LEFT);
        SelectObject(dc_, body_);

        const RECT value_rect{24, 46, width_ - 24, 112};
        if (centimetres >= 0) {
            wchar_t value[24]{};
            std::swprintf(value, std::size(value), L"%d.%02d m", centimetres / 100, centimetres % 100);
            label(value, value_rect, success, DT_LEFT);
            const int rail_right = width_ - 24;
            fill(24, 129, rail_right, 136, track);
            const auto portion = std::clamp((centimetres - 22) / 278.0f, 0.0f, 1.0f);
            const auto marker_x = 24 + static_cast<int>(std::lround(portion * (rail_right - 24)));
            circle({marker_x, 132}, 9, accent);
        } else {
            const bool unavailable = centimetres == depth_unavailable;
            label(unavailable ? L"Unavailable" : L"Waiting", value_rect, unavailable ? warning : muted, DT_LEFT);
        }
        return finish(rgba);
    }

    const void* paint_menu_debug(const MenuSurfaceDebug& debug, bool rgba) noexcept {
        using Mapping = MenuSurfaceDebug::Mapping;
        constexpr const wchar_t* mappings[]{L"Waiting for gaze", L"Cockpit (headset-relative)",
            L"Menu angular fallback", L"Menu surface", L"Menu surface (gaze outside)",
            L"Menu fallback waiting for headset pose", L"Pause menu angular fallback",
            L"In-mission panel angular fallback"};
        constexpr const wchar_t* statuses[]{L"Waiting for gaze", L"Behind scene projection", L"Invalid layer metadata",
            L"Swapchain or image rejected", L"Aspect ratio rejected", L"Pose unavailable", L"No matching eye layer",
            L"Gaze misses surface", L"Candidate", L"Lower priority", L"Selected"};
        fill(0, 0, width_, height_, transparent);
        shade(0, 0, width_, height_);
        const auto line = [&](const wchar_t* text, int y, COLORREF color) {
            label(text, {24, y, width_ - 24, y + 42}, color, DT_LEFT);
        };
        SelectObject(dc_, heading_);
        line(L"OpenXR menu surfaces", 12, accent);
        SelectObject(dc_, body_);
        wchar_t text[120]{};
        std::swprintf(text, std::size(text), L"DCS layers   Projection %u   Quad %u   Cylinder %u   Other %u",
                      debug.projection_count, debug.quad_count, debug.cylinder_count, debug.other_count);
        line(text, 58, muted);
        const auto on_off = [](bool value) { return value ? L"on" : L"off"; };
        std::swprintf(text, std::size(text), L"Menu hook %ls   Override %ls",
                      on_off(debug.menu_hook), on_off(debug.override_active));
        line(text, 98, muted);
        line(mappings[static_cast<std::size_t>(debug.mapping)], 140,
             debug.mapping == Mapping::surface ? success : warning);
        for (std::size_t i = 0; i < debug.row_count; ++i) {
            const auto& row = debug.rows[i];
            const auto* shape = row.type == XR_TYPE_COMPOSITION_LAYER_QUAD ? L"Quad" : L"Cylinder";
            std::swprintf(text, std::size(text), L"#%u  %ls  %d x %d   %ls", row.index + 1, shape, row.width, row.height,
                          statuses[static_cast<std::size_t>(row.status)]);
            line(text, 188 + static_cast<int>(i) * 42, row.status == MenuLayerStatus::selected ? success : muted);
        }
        const auto surface_count = debug.quad_count + debug.cylinder_count;
        if (!surface_count) {
            line(L"No quad or cylinder submitted by DCS", 188, muted);
        } else if (debug.ambiguous) {
            line(L"Cannot choose between similarly sized surfaces", 448, warning);
        } else if (surface_count > debug.row_count) {
            line(L"Showing the topmost surfaces", 448, muted);
        }
        return finish(rgba);
    }

private:
    static HFONT create_font(int height) noexcept {
        return CreateFontW(-height, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                           DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }

    const void* finish(bool rgba) noexcept {
        // GDI draws in BGRX. Convert its background keys to straight alpha after drawing.
        if (!GdiFlush()) {
            return nullptr;
        }
        for (std::size_t i = 0; i < static_cast<std::size_t>(width_ * height_) * 4; i += 4) {
            const auto color = RGB(pixels_[i + 2], pixels_[i + 1], pixels_[i]);
            if (color == transparent) {
                pixels_[i + 3] = 0;
            } else if (color == backdrop) {
                pixels_[i + 3] = 184;
            } else {
                pixels_[i + 3] = 255;
            }
            if (rgba) {
                std::swap(pixels_[i], pixels_[i + 2]);
            }
        }
        return pixels_;
    }

    void fill(int left, int top, int right, int bottom, COLORREF color) noexcept {
        const RECT rect{left, top, right, bottom};
        SetDCBrushColor(dc_, color);
        FillRect(dc_, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    }

    void circle(POINT middle, int radius, COLORREF color) noexcept {
        SetDCBrushColor(dc_, color);
        // GDI excludes the right and bottom edges. Keep the raster centered as the dot shrinks.
        Ellipse(dc_, middle.x - radius, middle.y - radius, middle.x + radius + 1, middle.y + radius + 1);
    }

    void shade(int left, int top, int right, int bottom) noexcept {
        SetDCBrushColor(dc_, backdrop);
        RoundRect(dc_, left, top, right, bottom, 22, 22);
    }

    void label(const wchar_t* value, int top, int bottom, COLORREF color) noexcept {
        label(value, {32, top, width_ - 32, bottom}, color, DT_CENTER);
    }

    void label(const wchar_t* value, RECT rect, COLORREF color, UINT alignment) noexcept {
        SetTextColor(dc_, color);
        DrawTextW(dc_, value, -1, &rect, alignment | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }

    void draw_outcome(CalibrationOverlayPhase phase) noexcept {
        shade(237, 44, 787, 101);
        switch (phase) {
        case CalibrationOverlayPhase::complete:
            label(L"Calibration complete", 44, 101, success);
            break;
        case CalibrationOverlayPhase::failed:
            label(L"Calibration could not finish", 44, 101, warning);
            shade(277, 650, 747, 710);
            label(L"Check eye tracking and try again", 650, 710, muted);
            break;
        case CalibrationOverlayPhase::cancelled:
            label(L"Calibration cancelled", 44, 101, muted);
            break;
        default:
            break;
        }
    }

    HDC dc_{};
    HBITMAP bitmap_{};
    HFONT body_{};
    HFONT heading_{};
    std::uint8_t* pixels_{};
    int width_{};
    int height_{};
};

} // namespace

std::array<float, 2> calibration_guide_uv(float yaw, float pitch) noexcept {
    // Intersect the VIEW ray with the quad at z = -panel_distance.
    return {0.5f + panel_distance * std::tan(yaw) / panel_width,
            0.5f - panel_distance * std::tan(pitch) / panel_height};
}

namespace {

class OverlaySwapchain {
public:
    ~OverlaySwapchain() {
        // OpenXR requires our graphics commands to finish before destroying the swapchain.
        if (uploaded_) {
            context_->Flush();
            while (context_->GetData(upload_finished_, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_FALSE) {
                Sleep(1);
            }
        }
        if (handle_ != XR_NULL_HANDLE) {
            destroy_swapchain_(handle_);
        }
        if (upload_finished_) {
            upload_finished_->Release();
        }
        if (context_) {
            context_->Release();
        }
    }

    bool initialize(XrInstance instance, XrSession session, PFN_xrGetInstanceProcAddr next,
                    ID3D11Device* device, XrExtent2Di pixels, XrSwapchainCreateFlags flags = 0) {
        PFN_xrEnumerateSwapchainFormats enumerate_formats{};
        PFN_xrCreateSwapchain create_swapchain{};
        PFN_xrEnumerateSwapchainImages enumerate_images{};
        if (!load_function(next, instance, "xrEnumerateSwapchainFormats", enumerate_formats) ||
            !load_function(next, instance, "xrCreateSwapchain", create_swapchain) ||
            !load_function(next, instance, "xrDestroySwapchain", destroy_swapchain_) ||
            !load_function(next, instance, "xrEnumerateSwapchainImages", enumerate_images) ||
            !load_function(next, instance, "xrAcquireSwapchainImage", acquire_image_) ||
            !load_function(next, instance, "xrWaitSwapchainImage", wait_image_) ||
            !load_function(next, instance, "xrReleaseSwapchainImage", release_image_)) {
            return false;
        }

        const D3D11_QUERY_DESC completion_query{D3D11_QUERY_EVENT, 0};
        device->GetImmediateContext(&context_);
        if (!context_ || FAILED(device->CreateQuery(&completion_query, &upload_finished_))) {
            return false;
        }

        std::uint32_t format_count{};
        if (XR_FAILED(enumerate_formats(session, 0, &format_count, nullptr)) || !format_count) {
            return false;
        }
        std::vector<std::int64_t> formats(format_count);
        if (XR_FAILED(enumerate_formats(session, format_count, &format_count, formats.data()))) {
            return false;
        }
        const auto format = std::ranges::find_if(formats, [](std::int64_t candidate) {
            return candidate == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || candidate == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                   candidate == DXGI_FORMAT_B8G8R8A8_UNORM || candidate == DXGI_FORMAT_R8G8B8A8_UNORM;
        });
        if (format == formats.end()) {
            return false;
        }
        rgba_ = *format == DXGI_FORMAT_R8G8B8A8_UNORM || *format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;

        auto info = xr_structure<XrSwapchainCreateInfo>(XR_TYPE_SWAPCHAIN_CREATE_INFO);
        info.createFlags = flags;
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        info.format = *format;
        info.sampleCount = 1;
        info.width = static_cast<std::uint32_t>(pixels.width);
        info.height = static_cast<std::uint32_t>(pixels.height);
        info.faceCount = 1;
        info.arraySize = 1;
        info.mipCount = 1;
        XrSwapchain swapchain{XR_NULL_HANDLE};
        if (XR_FAILED(create_swapchain(session, &info, &swapchain)) || swapchain == XR_NULL_HANDLE) {
            return false;
        }
        handle_ = swapchain;
        width_ = info.width;
        std::uint32_t image_count{};
        if (XR_FAILED(enumerate_images(swapchain, 0, &image_count, nullptr)) || !image_count) {
            return false;
        }
        images_.resize(image_count, xr_structure<XrSwapchainImageD3D11KHR>(XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR));
        if (XR_FAILED(enumerate_images(swapchain, image_count, &image_count,
                                      reinterpret_cast<XrSwapchainImageBaseHeader*>(images_.data()))) ||
            !image_count || image_count > images_.size()) {
            return false;
        }
        images_.resize(image_count);
        return true;
    }

    template <typename Paint>
    bool update(bool cached, Paint paint) noexcept {
        if (failed) {
            return false;
        }
        if (!acquired_ && cached) {
            return true;
        }

        if (!acquired_) {
            const auto acquire = xr_structure<XrSwapchainImageAcquireInfo>(XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO);
            std::uint32_t index{};
            if (XR_FAILED(acquire_image_(handle_, &acquire, &index))) {
                failed = true;
                return false;
            }
            acquired_ = index;
        }

        auto wait = xr_structure<XrSwapchainImageWaitInfo>(XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO);
        wait.timeout = 0;
        const auto waited = wait_image_(handle_, &wait);
        if (waited == XR_TIMEOUT_EXPIRED) {
            // Retrying this same acquired image is required after timeout.
            return false;
        }
        if (XR_FAILED(waited)) {
            failed = true;
            return false;
        }

        const auto index = *acquired_;
        auto* image = index < images_.size() ? images_[index].texture : nullptr;
        const void* pixels = image ? paint(rgba_) : nullptr;
        if (pixels) {
            context_->UpdateSubresource(image, 0, nullptr, pixels, width_ * 4, 0);
            context_->End(upload_finished_);
            uploaded_ = true;
        }
        const auto release = xr_structure<XrSwapchainImageReleaseInfo>(XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO);
        const auto released = release_image_(handle_, &release);
        acquired_.reset();
        if (!pixels || XR_FAILED(released)) {
            failed = true;
            return false;
        }
        return true;
    }

    XrSwapchain handle() const noexcept { return handle_; }
    bool failed{};

private:
    XrSwapchain handle_{};
    std::uint32_t width_{};
    std::vector<XrSwapchainImageD3D11KHR> images_;
    std::optional<std::uint32_t> acquired_;
    PFN_xrDestroySwapchain destroy_swapchain_{};
    PFN_xrAcquireSwapchainImage acquire_image_{};
    PFN_xrWaitSwapchainImage wait_image_{};
    PFN_xrReleaseSwapchainImage release_image_{};
    ID3D11DeviceContext* context_{};
    ID3D11Query* upload_finished_{};
    bool uploaded_{};
    bool rgba_{};
};

class QuadOverlay {
public:
    bool initialize(XrInstance instance, XrSession session, XrSpace view, PFN_xrGetInstanceProcAddr next,
                    ID3D11Device* device, const OverlayGeometry& geometry) {
        if (!texture_.initialize(instance, session, next, device, geometry.pixels)) {
            return false;
        }
        quad_.space = view;
        quad_.layerFlags = overlay_layer_flags;
        quad_.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        quad_.subImage = {texture_.handle(), {{}, geometry.pixels}, 0};
        quad_.pose = {{0, 0, 0, 1}, geometry.position};
        quad_.size = geometry.size;
        return true;
    }

    template <typename Paint>
    const XrCompositionLayerQuad* draw(bool cached, Paint paint) noexcept {
        return texture_.update(cached, paint) ? &quad_ : nullptr;
    }

    bool failed() const noexcept { return texture_.failed; }

private:
    OverlaySwapchain texture_;
    XrCompositionLayerQuad quad_ = xr_structure<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);
};

} // namespace

class CalibrationOverlay::State {
public:
    bool initialize(XrInstance instance, XrSession session, XrSpace view, PFN_xrGetInstanceProcAddr next,
                    ID3D11Device* device) {
        return panel_.initialize(calibration_geometry.pixels, 27) &&
               swapchain_.initialize(instance, session, view, next, device, calibration_geometry);
    }

    const XrCompositionLayerQuad* draw(const CalibrationOverlayState& requested) noexcept {
        if (!valid_extent(requested.extent) || (is_active(requested.phase) && requested.point >= point_count)) {
            return nullptr;
        }
        const auto phase = requested.phase == CalibrationOverlayPhase::settling
                               ? CalibrationOverlayPhase::sampling : requested.phase;
        // The first second is excluded from the measurement. Reveal the smaller point during that interval.
        const float progress = std::clamp((requested.progress - 0.15f) / 0.85f, 0.0f, 1.0f);
        const int radius = requested.phase == CalibrationOverlayPhase::settling
            ? static_cast<int>(std::lround(std::lerp(8.0f, 2.0f, progress))) : 2;
        const VisualState visual{requested.extent, requested.point, phase, radius};
        const auto* quad = swapchain_.draw(displayed_ == visual, [&](bool rgba) { return panel_.paint(visual, rgba); });
        if (quad) {
            displayed_ = visual;
        }
        return quad;
    }

    bool failed() const noexcept { return swapchain_.failed(); }

private:
    PanelImage panel_;
    QuadOverlay swapchain_;
    std::optional<VisualState> displayed_;
};

class DepthDebugOverlay::State {
public:
    bool initialize(XrInstance instance, XrSession session, XrSpace view, PFN_xrGetInstanceProcAddr next,
                    ID3D11Device* device) {
        return panel_.initialize(depth_geometry.pixels, 49, 27) &&
               swapchain_.initialize(instance, session, view, next, device, depth_geometry);
    }

    const XrCompositionLayerQuad* draw(std::optional<float> depth, bool available) noexcept {
        int visual = available ? depth_waiting : depth_unavailable;
        if (available && depth && std::isfinite(*depth) && *depth > 0.0f && *depth <= 99.99f) {
            visual = static_cast<int>(std::lround(*depth * 100.0f));
        }
        const auto* quad = swapchain_.draw(displayed_ == visual, [&](bool rgba) {
            return panel_.paint_depth(visual, rgba);
        });
        if (quad) {
            displayed_ = visual;
        }
        return quad;
    }

    bool failed() const noexcept { return swapchain_.failed(); }

private:
    PanelImage panel_;
    QuadOverlay swapchain_;
    std::optional<int> displayed_;
};

class MenuSurfaceDebugOverlay::State {
public:
    bool initialize(XrInstance instance, XrSession session, XrSpace view, PFN_xrGetInstanceProcAddr next,
                    ID3D11Device* device) {
        return panel_.initialize(menu_debug_geometry.pixels, 29, 37) &&
               swapchain_.initialize(instance, session, view, next, device, menu_debug_geometry);
    }

    const XrCompositionLayerQuad* draw(const MenuSurfaceDebug& debug) noexcept {
        const auto* quad = swapchain_.draw(displayed_ == debug, [&](bool rgba) {
            return panel_.paint_menu_debug(debug, rgba);
        });
        if (quad) {
            displayed_ = debug;
        }
        return quad;
    }

    bool failed() const noexcept { return swapchain_.failed(); }

private:
    PanelImage panel_;
    QuadOverlay swapchain_;
    std::optional<MenuSurfaceDebug> displayed_;
};

class CockpitSnapOverlay::State {
public:
    bool initialize(XrInstance instance, XrSession session, PFN_xrGetInstanceProcAddr next, ID3D11Device* device) {
        return swapchain_.initialize(instance, session, next, device, glyph_atlas_pixels,
                                     XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT);
    }

    std::span<const XrCompositionLayerQuad> draw(XrSpace space, XrPosef view_in_space,
                                                 std::span<const XrView> eyes, std::span<const XrVector3f> points,
                                                 std::optional<XrVector3f> raw, std::optional<XrVector3f> picked,
                                                 std::size_t layer_budget) noexcept {
        if (!space || eyes.empty() || !layer_budget || !valid_snap_pose(view_in_space) || swapchain_.failed) {
            return {};
        }
        const auto [x, y, z, w] = view_in_space.orientation;
        const float length = std::sqrt(x * x + y * y + z * z + w * w);
        view_in_space.orientation = {x / length, y / length, z / length, w / length};

        const auto limit = std::min(layer_budget, quads_.size());
        const bool show_raw = raw && visible_snap_point(*raw, eyes);
        const bool show_picked = limit > static_cast<std::size_t>(show_raw) && picked && visible_snap_point(*picked, eyes);
        const auto cyan_budget = limit - static_cast<std::size_t>(show_raw) - static_cast<std::size_t>(show_picked);
        std::size_t count{};
        if (cyan_budget) {
            const XrVector3f aim = show_raw ? *raw : XrVector3f{0, 0, -1};
            const auto selected = show_picked ? picked : std::nullopt;
            count = draw_candidates(points, eyes, aim, selected, space, view_in_space, cyan_budget);
        }
        if (show_raw) {
            append_quad(count, space, view_in_space, *raw, SnapGlyph::raw);
        }
        if (show_picked) {
            append_quad(count, space, view_in_space, *picked, SnapGlyph::picked);
        }
        return count && ensure_atlas() ? std::span<const XrCompositionLayerQuad>{quads_}.first(count)
                               : std::span<const XrCompositionLayerQuad>{};
    }

    const XrCompositionLayerQuad* draw_gaze_target(XrSpace view, XrVector3f point) noexcept {
        constexpr XrPosef identity{{0, 0, 0, 1}, {0, 0, 0}};
        if (view && point.z < 0.0f && set_quad(gaze_quad_, view, identity, point, SnapGlyph::raw) && ensure_atlas()) {
            return &gaze_quad_;
        }
        return nullptr;
    }

    bool failed() const noexcept { return swapchain_.failed; }

private:
    bool ensure_atlas() noexcept {
        if (!atlas_uploaded_) {
            GlyphAtlas atlas;
            atlas_uploaded_ = swapchain_.update(false, [&](bool rgba) { return atlas.paint(rgba); });
        }
        return atlas_uploaded_ && !swapchain_.failed;
    }

    struct ScoredPoint {
        XrVector3f point;
        float alignment;
    };

    std::size_t draw_candidates(std::span<const XrVector3f> points, std::span<const XrView> eyes, XrVector3f aim,
                                std::optional<XrVector3f> picked, XrSpace space, const XrPosef& view_in_space,
                                std::size_t budget) noexcept {
        std::array<ScoredPoint, max_snap_points> scores;
        std::size_t count{};
        for (const auto point : points.first(std::min(points.size(), scores.size()))) {
            if ((picked && std::hypot(point.x - picked->x, point.y - picked->y, point.z - picked->z) <= 0.004f) ||
                !visible_snap_point(point, eyes)) {
                continue;
            }
            const float alignment = (aim.x * point.x + aim.y * point.y + aim.z * point.z) /
                                    std::hypot(point.x, point.y, point.z);
            scores[count++] = {point, alignment};
        }
        const auto selected = std::min(count, budget);
        std::partial_sort(scores.begin(), scores.begin() + selected, scores.begin() + count,
                          [](const ScoredPoint& a, const ScoredPoint& b) { return a.alignment > b.alignment; });
        std::size_t emitted{};
        for (std::size_t index = 0; index < selected; ++index) {
            append_quad(emitted, space, view_in_space, scores[index].point, SnapGlyph::candidate);
        }
        return emitted;
    }

    void append_quad(std::size_t& count, XrSpace space, const XrPosef& view_in_space, XrVector3f point,
                     SnapGlyph glyph) noexcept {
        if (set_quad(quads_[count], space, view_in_space, point, glyph)) {
            ++count;
        }
    }

    bool set_quad(XrCompositionLayerQuad& quad, XrSpace space, const XrPosef& view_in_space, XrVector3f point,
                  SnapGlyph glyph) noexcept {
        const auto offset = rotate_direction(view_in_space.orientation, point);
        if (!offset) {
            return false;
        }
        const auto& origin = view_in_space.position;
        const XrVector3f position{origin.x + offset->x, origin.y + offset->y, origin.z + offset->z};
        if (!finite_vector(position)) {
            return false;
        }
        const bool candidate = glyph == SnapGlyph::candidate;
        const float angle = candidate ? 0.75f : 1.2f;
        const float max_size = candidate ? 0.015f : 0.025f;
        const float size = std::min(max_size, -2.0f * point.z * std::tan(angle * std::numbers::pi_v<float> / 360.0f));
        quad = xr_structure<XrCompositionLayerQuad>(XR_TYPE_COMPOSITION_LAYER_QUAD);
        quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        quad.space = space;
        quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        quad.subImage = {swapchain_.handle(), glyph_rect(glyph), 0};
        quad.pose = {view_in_space.orientation, position};
        quad.size = {size, size};
        return true;
    }

    OverlaySwapchain swapchain_;
    std::array<XrCompositionLayerQuad, max_snap_layers> quads_{};
    XrCompositionLayerQuad gaze_quad_{};
    bool atlas_uploaded_{};
};

CalibrationOverlay::CalibrationOverlay() noexcept = default;
CalibrationOverlay::~CalibrationOverlay() = default;

bool CalibrationOverlay::initialize(XrInstance instance, XrSession session, XrSpace view,
                                    PFN_xrGetInstanceProcAddr next, ID3D11Device* device) noexcept {
    if (state_ || !instance || !session || !view || !next || !device) {
        return false;
    }
    try {
        auto state = std::make_unique<State>();
        if (!state->initialize(instance, session, view, next, device)) {
            return false;
        }
        state_ = std::move(state);
        return true;
    } catch (...) {
        return false;
    }
}

const XrCompositionLayerQuad* CalibrationOverlay::draw(const CalibrationOverlayState& frame) noexcept {
    return state_ ? state_->draw(frame) : nullptr;
}

bool CalibrationOverlay::failed() const noexcept {
    return state_ && state_->failed();
}

void CalibrationOverlay::reset() noexcept {
    state_.reset();
}

DepthDebugOverlay::DepthDebugOverlay() noexcept = default;
DepthDebugOverlay::~DepthDebugOverlay() = default;

bool DepthDebugOverlay::initialize(XrInstance instance, XrSession session, XrSpace view,
                                  PFN_xrGetInstanceProcAddr next, ID3D11Device* device) noexcept {
    if (state_ || !instance || !session || !view || !next || !device) {
        return false;
    }
    try {
        auto state = std::make_unique<State>();
        if (!state->initialize(instance, session, view, next, device)) {
            return false;
        }
        state_ = std::move(state);
        return true;
    } catch (...) {
        return false;
    }
}

const XrCompositionLayerQuad* DepthDebugOverlay::draw(std::optional<float> depth_metres, bool available) noexcept {
    return state_ ? state_->draw(depth_metres, available) : nullptr;
}

bool DepthDebugOverlay::failed() const noexcept {
    return state_ && state_->failed();
}

void DepthDebugOverlay::reset() noexcept {
    state_.reset();
}

MenuSurfaceDebugOverlay::MenuSurfaceDebugOverlay() noexcept = default;
MenuSurfaceDebugOverlay::~MenuSurfaceDebugOverlay() = default;

bool MenuSurfaceDebugOverlay::initialize(XrInstance instance, XrSession session, XrSpace view,
                                         PFN_xrGetInstanceProcAddr next, ID3D11Device* device) noexcept {
    try {
        auto state = std::make_unique<State>();
        if (!state->initialize(instance, session, view, next, device)) {
            return false;
        }
        state_ = std::move(state);
        return true;
    } catch (...) {
        return false;
    }
}

const XrCompositionLayerQuad* MenuSurfaceDebugOverlay::draw(const MenuSurfaceDebug& debug) noexcept {
    return state_ ? state_->draw(debug) : nullptr;
}

bool MenuSurfaceDebugOverlay::failed() const noexcept {
    return state_ && state_->failed();
}

void MenuSurfaceDebugOverlay::reset() noexcept {
    state_.reset();
}

CockpitSnapOverlay::CockpitSnapOverlay() noexcept = default;
CockpitSnapOverlay::~CockpitSnapOverlay() = default;

bool CockpitSnapOverlay::initialize(XrInstance instance, XrSession session, XrSpace view,
                                    PFN_xrGetInstanceProcAddr next, ID3D11Device* device) noexcept {
    if (state_ || !instance || !session || !view || !next || !device) {
        return false;
    }
    try {
        auto state = std::make_unique<State>();
        if (!state->initialize(instance, session, next, device)) {
            return false;
        }
        state_ = std::move(state);
        return true;
    } catch (...) {
        return false;
    }
}

std::span<const XrCompositionLayerQuad> CockpitSnapOverlay::draw(XrSpace space, XrPosef view_in_space,
                                                               std::span<const XrView> eyes_in_view,
                                                               std::span<const XrVector3f> points_in_view,
                                                               std::optional<XrVector3f> raw_in_view,
                                                               std::optional<XrVector3f> picked_in_view,
                                                               std::size_t layer_budget) noexcept {
    return state_ ? state_->draw(space, view_in_space, eyes_in_view, points_in_view, raw_in_view, picked_in_view, layer_budget)
                  : std::span<const XrCompositionLayerQuad>{};
}

bool CockpitSnapOverlay::failed() const noexcept {
    return state_ && state_->failed();
}

const XrCompositionLayerQuad* CockpitSnapOverlay::draw_gaze_target(XrSpace view, XrVector3f point_in_view) noexcept {
    return state_ ? state_->draw_gaze_target(view, point_in_view) : nullptr;
}

void CockpitSnapOverlay::reset() noexcept {
    state_.reset();
}

} // namespace dcs_eyes
