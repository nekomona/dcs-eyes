#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dcs_eyes {

struct IniDocument;

struct CursorPosition {
    float x;
    float y;
};

struct HeadMouseSample {
    float yaw;   // Radians, positive to the right.
    float pitch; // Radians, positive upward.
    float window_fraction_per_yaw_radian;
    float window_fraction_per_pitch_radian;
    float scroll_notches_per_radian;
};

struct JoystickInfo {
    unsigned index;
    std::string guid;
    std::string name;
    unsigned button_count; // Zero when DirectInput does not provide a count.
};

std::vector<JoystickInfo> list_joysticks();

struct JoystickPress {
    JoystickInfo device;
    unsigned button;
};

// Create, use and destroy on the same worker thread. A captured press ends recording.
class JoystickRecorder {
public:
    JoystickRecorder();
    ~JoystickRecorder();

    JoystickRecorder(const JoystickRecorder&) = delete;
    JoystickRecorder& operator=(const JoystickRecorder&) = delete;

    bool start();
    std::optional<JoystickPress> poll();
    void stop() noexcept;

private:
    class State;
    std::unique_ptr<State> state_;
};

class Input {
public:
    explicit Input(const IniDocument& config,
                   void (*log)(std::string_view) = nullptr);
    ~Input();

    Input(const Input&) = delete;
    Input& operator=(const Input&) = delete;

    bool enabled() const noexcept;
    bool gaze_latched() const noexcept;
    bool focused() const noexcept;
    bool head_mouse_active() const noexcept;
    bool menu_override_active() const noexcept;
    void clear_menu_override() noexcept;
    bool menu_recenter_held() const noexcept;
    bool take_calibration_request() noexcept;
    bool take_menu_recenter_request() noexcept;
    void reload(const IniDocument& config);
    std::optional<CursorPosition> update(bool allow_input, std::optional<CursorPosition> target, bool calibrating = false,
        std::optional<HeadMouseSample> head_mouse = std::nullopt, bool* deferred_move = nullptr, bool park_on_miss = false);
    bool send_frame_move(CursorPosition target);
    void reset() noexcept;

private:
    class State;
    std::unique_ptr<State> state_;
};

} // namespace dcs_eyes
