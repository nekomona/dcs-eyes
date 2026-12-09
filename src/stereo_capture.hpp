#pragma once

#include <openxr/openxr.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

struct ID3D11Device;
struct ID3D11Texture2D;

namespace dcs_eyes {

struct StereoCapturedImage {
    XrRect2Di rect;
    std::vector<std::uint8_t> data;
};

// Serialize calls and queue the copy on the render thread before releasing the source image.
class StereoCapture {
public:
    StereoCapture() noexcept;
    ~StereoCapture();

    StereoCapture(const StereoCapture&) = delete;
    StereoCapture& operator=(const StereoCapture&) = delete;

    bool copy(ID3D11Device* device, ID3D11Texture2D* texture, std::uint32_t array_index, XrRect2Di crop);
    std::optional<StereoCapturedImage> read(ID3D11Device* device);
    bool pending() const noexcept;
    void reset() noexcept;

private:
    class State;
    std::unique_ptr<State> state_;
};

} // namespace dcs_eyes
