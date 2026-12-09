#include "stereo_capture.hpp"
#include "stereo_depth.hpp"

#include <windows.h>
#include <d3d11_4.h>

#include <cstring>
#include <utility>

namespace dcs_eyes {
namespace {

struct ReleaseCom {
    void operator()(IUnknown* object) const noexcept { object->Release(); }
};

template<class T>
using ComPtr = std::unique_ptr<T, ReleaseCom>;

enum class ColorLayout { rgba, bgra, rgb10 };

std::optional<ColorLayout> color_layout(DXGI_FORMAT format) noexcept {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT:
        return ColorLayout::rgba;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return ColorLayout::bgra;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT:
        return ColorLayout::rgb10;
    default:
        return std::nullopt;
    }
}

std::uint8_t luminance(const std::uint8_t* pixel, ColorLayout layout) noexcept {
    // Approximate Rec.709 coefficients for contrast matching in the submitted color space.
    if (layout == ColorLayout::rgb10) {
        std::uint32_t value{};
        std::memcpy(&value, pixel, sizeof(value));
        const auto r = value & 1023u;
        const auto g = (value >> 10) & 1023u;
        const auto b = (value >> 20) & 1023u;
        return static_cast<std::uint8_t>(((54u * r + 183u * g + 19u * b) * 255u + 128u * 1023u) /
                                         (256u * 1023u));
    }
    const auto r = pixel[layout == ColorLayout::rgba ? 0 : 2];
    const auto b = pixel[layout == ColorLayout::rgba ? 2 : 0];
    return static_cast<std::uint8_t>((54u * r + 183u * pixel[1] + 19u * b + 128u) / 256u);
}

bool valid_crop(XrRect2Di crop) noexcept {
    const auto [width, height] = crop.extent;
    return crop.offset.x >= 0 && crop.offset.y >= 0 && width > 0 && height > 0 &&
           width <= stereo_depth_max_width && height <= stereo_depth_max_height &&
           width * height <= stereo_depth_max_pixels;
}

struct UnmapOnExit {
    ID3D11DeviceContext& context;
    ID3D11Texture2D& texture;

    ~UnmapOnExit() { context.Unmap(&texture, 0); }
};

} // namespace

class StereoCapture::State {
public:
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Multithread> multithread;
    ComPtr<ID3D11Texture2D> staging;
    D3D11_TEXTURE2D_DESC description{};
    XrRect2Di crop{};
    ColorLayout layout{};
    DWORD copy_thread{};
    bool in_flight{};
};

StereoCapture::StereoCapture() noexcept = default;
StereoCapture::~StereoCapture() = default;

bool StereoCapture::copy(ID3D11Device* device, ID3D11Texture2D* texture, std::uint32_t array_index,
                         XrRect2Di crop) {
    if (!device || !texture || pending() || !valid_crop(crop)) {
        return false;
    }
    D3D11_TEXTURE2D_DESC source{};
    texture->GetDesc(&source);
    const auto layout = color_layout(source.Format);
    constexpr UINT protected_flags = D3D11_RESOURCE_MISC_RESTRICTED_CONTENT |
                                     D3D11_RESOURCE_MISC_RESTRICT_SHARED_RESOURCE |
                                     D3D11_RESOURCE_MISC_RESTRICT_SHARED_RESOURCE_DRIVER |
                                     D3D11_RESOURCE_MISC_HW_PROTECTED;
    const auto width = static_cast<UINT>(crop.extent.width);
    const auto height = static_cast<UINT>(crop.extent.height);
    const auto x = static_cast<UINT>(crop.offset.x);
    const auto y = static_cast<UINT>(crop.offset.y);
    if (!layout || source.SampleDesc.Count != 1 || source.SampleDesc.Quality != 0 ||
        (source.MiscFlags & protected_flags) != 0 || array_index >= source.ArraySize || !source.MipLevels ||
        x >= source.Width || y >= source.Height || width > source.Width - x || height > source.Height - y) {
        return false;
    }

    ID3D11Device* owner{};
    texture->GetDevice(&owner);
    ComPtr<ID3D11Device> owner_ref(owner);
    if (owner != device) {
        return false;
    }
    if (!state_ || state_->device.get() != device || state_->description.Width != width ||
        state_->description.Height != height || state_->description.Format != source.Format) {
        auto next = std::make_unique<State>();
        next->device = std::move(owner_ref);
        ID3D11DeviceContext* context{};
        device->GetImmediateContext(&context);
        next->context.reset(context);
        if (!context) {
            return false;
        }
        ID3D11Multithread* multithread{};
        if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&multithread)))) {
            next->multithread.reset(multithread);
        }

        next->description = {width, height, 1, 1, source.Format, {1, 0}, D3D11_USAGE_STAGING, 0,
                             D3D11_CPU_ACCESS_READ, 0};
        ID3D11Texture2D* staging{};
        if (FAILED(device->CreateTexture2D(&next->description, nullptr, &staging))) {
            return false;
        }
        next->staging.reset(staging);
        state_ = std::move(next);
    }

    const D3D11_BOX box{x, y, 0, x + width, y + height, 1};
    const auto source_subresource = D3D11CalcSubresource(0, array_index, source.MipLevels);
    state_->context->CopySubresourceRegion(state_->staging.get(), 0, 0, 0, 0, texture, source_subresource, &box);
    state_->crop = crop;
    state_->layout = *layout;
    state_->copy_thread = GetCurrentThreadId();
    state_->in_flight = true;
    return true;
}

std::optional<StereoCapturedImage> StereoCapture::read(ID3D11Device* device) {
    if (!pending() || state_->device.get() != device) {
        return std::nullopt;
    }
    if (state_->copy_thread != GetCurrentThreadId() &&
        (!state_->multithread || !state_->multithread->GetMultithreadProtected())) {
        return std::nullopt;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    const auto result = state_->context->Map(state_->staging.get(), 0, D3D11_MAP_READ,
                                             D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (result == DXGI_ERROR_WAS_STILL_DRAWING) {
        return std::nullopt;
    }
    state_->in_flight = false;
    if (FAILED(result)) {
        return std::nullopt;
    }
    const UnmapOnExit unmap{*state_->context, *state_->staging};
    const std::size_t width = state_->description.Width;
    const std::size_t height = state_->description.Height;
    if (!mapped.pData || mapped.RowPitch < width * 4) {
        return std::nullopt;
    }

    StereoCapturedImage image{state_->crop, std::vector<std::uint8_t>(width * height)};
    const auto* data = static_cast<const std::uint8_t*>(mapped.pData);
    for (std::size_t y = 0; y < height; ++y) {
        const auto* row = data + y * mapped.RowPitch;
        auto* output = image.data.data() + y * width;
        for (std::size_t x = 0; x < width; ++x) {
            output[x] = luminance(row + x * 4, state_->layout);
        }
    }
    return image;
}

bool StereoCapture::pending() const noexcept {
    return state_ && state_->in_flight;
}

void StereoCapture::reset() noexcept {
    state_.reset();
}

} // namespace dcs_eyes
