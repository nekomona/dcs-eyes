#include "input.hpp"
#include "dcs_eyes_defaults.hpp"
#include "gaze_toggle.hpp"
#include "settings_ini.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <dinput.h>
#include <objbase.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <iterator>
#include <limits>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

namespace dcs_eyes {
namespace {

using Log = void (*)(std::string_view);
using Clock = std::chrono::steady_clock;

struct ReleaseDirectInput {
    void operator()(IUnknown* input) const noexcept { input->Release(); }
};

template<class T>
using DirectInputPtr = std::unique_ptr<T, ReleaseDirectInput>;

enum Action : std::size_t { toggle, left_click, right_click, menu_recenter, menu_override, action_count };
enum Modifier : unsigned {
    unmodified = 0, ctrl = 1, alt = 2, shift = 4,
    left_win = 8, right_win = 16, any_win = 32, left_alt = 64, right_alt = 128,
};

struct KeyBinding {
    int key{};
    unsigned modifiers{};
};

struct JoystickBinding {
    std::optional<GUID> guid;
    unsigned index;
    unsigned button;
};

struct Binding {
    KeyBinding keyboard;
    std::optional<JoystickBinding> joystick;
};

struct Level {
    bool key{};
    std::optional<bool> joystick;

    bool active() const noexcept { return key || joystick.value_or(false); }
};

struct HeldBinding {
    bool key{};
    bool joystick{};

    void update(const Level& current, const Level& previous) {
        key = current.key && (key || !previous.key);
        joystick = current.joystick.value_or(false) && (joystick || previous.joystick == false);
    }

    bool active() const noexcept { return key || joystick; }
    bool pressed_since(const HeldBinding& previous) const noexcept {
        return (key && !previous.key) || (joystick && !previous.joystick);
    }
};

class CalibrationChord {
public:
    bool reserve_buttons(bool can_start, bool both_held, bool all_released, Clock::time_point now) noexcept {
        if (all_released) {
            held_since_.reset();
            waiting_for_release_ = false;
            return false;
        }
        if (waiting_for_release_) {
            return true;
        }
        if (!can_start || !both_held) {
            if (held_since_) {
                cancel();
                return true;
            }
            return false;
        }
        if (!held_since_) {
            held_since_ = now;
        } else if (now - *held_since_ > std::chrono::seconds(3)) {
            cancel();
            requested_ = true;
        }
        return true;
    }

    void cancel() noexcept {
        waiting_for_release_ = waiting_for_release_ || held_since_.has_value();
        held_since_.reset();
        requested_ = false;
    }

    bool take_request() noexcept { return std::exchange(requested_, false); }

private:
    std::optional<Clock::time_point> held_since_;
    bool waiting_for_release_{};
    bool requested_{};
};

std::wstring setting(const IniDocument& config, const char* name, const char* fallback) {
    const auto value = trim(config.get("Bindings", name).value_or(fallback));
    std::wstring normalized(value.begin(), value.end());
    std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](wchar_t character) {
        return static_cast<wchar_t>(std::towupper(character));
    });
    return normalized;
}

std::optional<unsigned> parse_unsigned(std::wstring_view value, unsigned base, unsigned maximum) {
    if (value.empty()) {
        return std::nullopt;
    }
    unsigned number = 0;
    for (wchar_t character : value) {
        unsigned digit;
        if (character >= L'0' && character <= L'9') {
            digit = character - L'0';
        } else if (character >= L'A' && character <= L'F') {
            digit = 10 + character - L'A';
        } else {
            return std::nullopt;
        }
        if (digit >= base || digit > maximum || number > (maximum - digit) / base) {
            return std::nullopt;
        }
        number = number * base + digit;
    }
    return number;
}

std::optional<int> parse_key(std::wstring_view value) {
    if (value.empty() || value == L"NONE") {
        return 0;
    }
    if (value.size() == 1) {
        wchar_t key = value.front();
        if ((key >= L'A' && key <= L'Z') || (key >= L'0' && key <= L'9')) {
            return key;
        }
    }
    if (value.substr(0, 2) == L"0X") {
        return parse_unsigned(value.substr(2), 16, 0xFE);
    }
    if (value.front() == L'F') {
        if (auto number = parse_unsigned(value.substr(1), 10, 24); number && *number > 0) {
            return VK_F1 + *number - 1;
        }
    }
    if (value.starts_with(L"NUMPAD") && value.size() == 7 && value.back() >= L'0' && value.back() <= L'9') {
        return VK_NUMPAD0 + (value.back() - L'0');
    }
    constexpr std::pair<std::wstring_view, int> named_keys[] = {
        {L"INSERT", VK_INSERT}, {L"DELETE", VK_DELETE}, {L"HOME", VK_HOME}, {L"END", VK_END},
        {L"PAGEUP", VK_PRIOR}, {L"PAGEDOWN", VK_NEXT}, {L"SPACE", VK_SPACE}, {L"TAB", VK_TAB},
        {L"ENTER", VK_RETURN}, {L"BACKSPACE", VK_BACK}, {L"ESCAPE", VK_ESCAPE}, {L"APOSTROPHE", VK_OEM_7},
        {L"LEFT", VK_LEFT}, {L"RIGHT", VK_RIGHT}, {L"UP", VK_UP}, {L"DOWN", VK_DOWN},
        {L"LSHIFT", VK_LSHIFT}, {L"RSHIFT", VK_RSHIFT}, {L"LCTRL", VK_LCONTROL},
        {L"RCTRL", VK_RCONTROL}, {L"LALT", VK_LMENU}, {L"RALT", VK_RMENU},
    };
    for (const auto& [name, key] : named_keys) {
        if (value == name) {
            return key;
        }
    }
    return std::nullopt;
}

std::optional<KeyBinding> parse_keyboard(std::wstring_view value) {
    constexpr std::pair<std::wstring_view, unsigned> named_modifiers[] = {
        {L"CTRL", ctrl}, {L"ALT", alt}, {L"SHIFT", shift},
        {L"LALT", left_alt}, {L"RALT", right_alt},
        {L"LWIN", left_win}, {L"RWIN", right_win}, {L"WIN", any_win},
    };
    unsigned modifiers = 0;
    for (auto plus = value.find(L'+'); plus != value.npos; plus = value.find(L'+')) {
        const auto name = value.substr(0, plus);
        const auto found = std::find_if(std::begin(named_modifiers), std::end(named_modifiers),
                                        [&](const auto& modifier) { return modifier.first == name; });
        if (found == std::end(named_modifiers) || (modifiers & found->second)) {
            return std::nullopt;
        }
        modifiers |= found->second;
        value.remove_prefix(plus + 1);
    }
    if (const auto key = parse_key(value); key && (*key != 0 || modifiers == 0)) {
        return KeyBinding{*key, modifiers};
    }
    return std::nullopt;
}

std::optional<JoystickBinding> parse_joystick(std::wstring_view value) {
    const auto colon = value.find(L':');
    if (colon == value.npos) {
        return std::nullopt;
    }
    const auto button = parse_unsigned(value.substr(colon + 1), 10, 128);
    if (!button || *button == 0) {
        return std::nullopt;
    }
    const auto device = value.substr(0, colon);
    if (device.size() == 38 && device.front() == L'{' && device.back() == L'}') {
        GUID guid{};
        if (SUCCEEDED(CLSIDFromString(std::wstring(device).c_str(), &guid))) {
            return JoystickBinding{guid, 0, *button - 1};
        }
    } else if (auto index = parse_unsigned(device, 10, 999)) {
        return JoystickBinding{std::nullopt, *index, *button - 1};
    }
    return std::nullopt;
}

std::array<Binding, action_count> read_bindings(const IniDocument& config, Log log) {
    struct SettingNames {
        const char* keyboard;
        const char* joystick;
        const char* default_keyboard;
        const char* default_joystick;
        std::string_view action;
    };
    constexpr std::array<SettingNames, action_count> names{{
        {"ToggleKey", "ToggleJoystick", factory_defaults::ToggleKey, factory_defaults::ToggleJoystick, "toggle"},
        {"LeftClickKey", "LeftClickJoystick", factory_defaults::LeftClickKey, factory_defaults::LeftClickJoystick, "left click"},
        {"RightClickKey", "RightClickJoystick", factory_defaults::RightClickKey, factory_defaults::RightClickJoystick, "right click"},
        {"MenuRecenterKey", "MenuRecenterJoystick", factory_defaults::MenuRecenterKey, factory_defaults::MenuRecenterJoystick, "recenter menu"},
        {"MenuOverrideKey", "MenuOverrideJoystick", factory_defaults::MenuOverrideKey, factory_defaults::MenuOverrideJoystick, "menu mapping override"},
    }};
    std::array<Binding, action_count> bindings{};
    for (std::size_t i = 0; i < bindings.size(); ++i) {
        const auto& name = names[i];
        const auto keyboard = parse_keyboard(setting(config, name.keyboard, name.default_keyboard));
        const auto joystick_setting = setting(config, name.joystick, name.default_joystick);
        auto joystick = parse_joystick(joystick_setting);
        if (!keyboard && log) {
            log("Invalid keyboard binding for " + std::string(name.action));
        }
        if (!joystick && !joystick_setting.empty() && joystick_setting != L"NONE" && log) {
            log("Invalid joystick binding for " + std::string(name.action));
        }
        bindings[i] = {keyboard.value_or(KeyBinding{}), joystick};
    }
    return bindings;
}

std::string utf8(std::wstring_view wide) {
    int size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                   nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string result(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                        result.data(), size, nullptr, nullptr);
    return result;
}

std::string guid_string(const GUID& guid) {
    wchar_t text[39]{};
    StringFromGUID2(guid, text, ARRAYSIZE(text));
    return utf8(text);
}

struct JoystickCatalog {
    std::vector<DIDEVICEINSTANCEW> entries;
    bool complete{true};
};

BOOL CALLBACK collect_joystick(const DIDEVICEINSTANCEW* device, void* context) noexcept {
    auto& catalog = *static_cast<JoystickCatalog*>(context);
    try {
        catalog.entries.push_back(*device);
    } catch (...) {
        catalog.complete = false;
        return DIENUM_STOP;
    }
    return DIENUM_CONTINUE;
}

DirectInputPtr<IDirectInput8W> create_direct_input() {
    // DirectInput needs the module that creates the object, which is the layer DLL in DCS.
    static constexpr wchar_t module_address = 0;
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            &module_address, &module)) {
        return {};
    }
    void* instance{};
    const auto created = DirectInput8Create(module, DIRECTINPUT_VERSION, IID_IDirectInput8W, &instance, nullptr);
    DirectInputPtr<IDirectInput8W> input(static_cast<IDirectInput8W*>(instance));
    if (FAILED(created)) {
        return {};
    }
    return input;
}

std::optional<std::vector<DIDEVICEINSTANCEW>> enumerate_joysticks(IDirectInput8W& input) {
    JoystickCatalog catalog;
    const auto result = input.EnumDevices(DI8DEVCLASS_GAMECTRL, collect_joystick, &catalog, DIEDFL_ATTACHEDONLY);
    if (FAILED(result) || !catalog.complete) {
        return std::nullopt;
    }
    return std::move(catalog.entries);
}

DirectInputPtr<IDirectInputDevice8W> create_joystick(IDirectInput8W& direct_input, const GUID& guid) {
    IDirectInputDevice8W* instance{};
    const auto created = direct_input.CreateDevice(guid, &instance, nullptr);
    DirectInputPtr<IDirectInputDevice8W> input(instance);
    if (FAILED(created)) {
        return {};
    }
    return input;
}

JoystickInfo describe_joystick(unsigned index, const DIDEVICEINSTANCEW& entry, IDirectInputDevice8W* input) {
    unsigned button_count = 0;
    // Capability queries do not require a cooperative window or an acquired device.
    if (input) {
        DIDEVCAPS caps{};
        caps.dwSize = sizeof(caps);
        if (SUCCEEDED(input->GetCapabilities(&caps))) {
            button_count = caps.dwButtons;
        }
    }
    return {index, guid_string(entry.guidInstance), utf8(entry.tszInstanceName), button_count};
}

struct JoystickDevice {
    GUID guid;
    DirectInputPtr<IDirectInputDevice8W> input;
    std::optional<DIJOYSTATE2> state;
};

std::optional<DIJOYSTATE2> poll_joystick(IDirectInputDevice8W& input, bool* interrupted = nullptr) {
    HRESULT result = input.Poll();
    if (result == DIERR_INPUTLOST || result == DIERR_NOTACQUIRED) {
        if (interrupted) {
            *interrupted = true;
        }
        result = input.Acquire();
        if (SUCCEEDED(result)) {
            result = input.Poll();
        }
    }
    DIJOYSTATE2 state{};
    if (FAILED(result) || FAILED(input.GetDeviceState(sizeof(state), &state))) {
        return std::nullopt;
    }
    return state;
}

std::optional<unsigned> pressed_button(const std::optional<DIJOYSTATE2>& previous,
                                       const std::optional<DIJOYSTATE2>& current) {
    if (!previous || !current) {
        return std::nullopt;
    }
    for (unsigned i = 0; i < ARRAYSIZE(current->rgbButtons); ++i) {
        if ((current->rgbButtons[i] & 0x80) && !(previous->rgbButtons[i] & 0x80)) {
            return i + 1;
        }
    }
    return std::nullopt;
}

bool process_owns(HWND window) {
    DWORD process{};
    GetWindowThreadProcessId(window, &process);
    return process == GetCurrentProcessId();
}

bool key_down(int key) {
    if ((GetAsyncKeyState(key) & 0x8000) != 0) {
        return true;
    }
    if (key == VK_NUMPAD5 && (GetAsyncKeyState(VK_CLEAR) & 0x8000) != 0) {
        // The keypad center can report VK_CLEAR with Num Lock off.
        const auto keypad_scan_code = MapVirtualKeyW(VK_NUMPAD5, MAPVK_VK_TO_VSC_EX);
        return keypad_scan_code != 0 && keypad_scan_code == MapVirtualKeyW(VK_CLEAR, MAPVK_VK_TO_VSC_EX);
    }
    return false;
}

unsigned keyboard_modifiers() {
    const auto win_keys = (key_down(VK_LWIN) ? left_win : unmodified) |
                          (key_down(VK_RWIN) ? right_win : unmodified);
    return (key_down(VK_CONTROL) ? ctrl : unmodified) |
           (key_down(VK_MENU) ? alt : unmodified) |
           (key_down(VK_LMENU) ? left_alt : unmodified) |
           (key_down(VK_RMENU) ? right_alt : unmodified) |
           (key_down(VK_SHIFT) ? shift : unmodified) |
           win_keys | (win_keys ? any_win : unmodified);
}

class PhysicalPixels {
public:
    PhysicalPixels() : previous_(SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {}
    ~PhysicalPixels() {
        if (previous_) {
            SetThreadDpiAwarenessContext(previous_);
        }
    }
    PhysicalPixels(const PhysicalPixels&) = delete;
    PhysicalPixels& operator=(const PhysicalPixels&) = delete;

private:
    DPI_AWARENESS_CONTEXT previous_;
};

INPUT mouse_event(DWORD flags, LONG x = 0, LONG y = 0) {
    INPUT event{};
    event.type = INPUT_MOUSE;
    event.mi.dwFlags = flags;
    event.mi.dx = x;
    event.mi.dy = y;
    return event;
}

LONG normalized_pixel(LONG pixel, int desktop_origin, int desktop_size) {
    // Aim at the center of the pixel in SendInput's 65536-unit desktop range.
    const auto offset = static_cast<long long>(pixel) - desktop_origin;
    return static_cast<LONG>((offset * 65536 + 32768) / desktop_size);
}

constexpr double head_jump_limit = std::numbers::pi_v<double> / 4;

double yaw_delta(float current, float previous) noexcept {
    return std::remainder(static_cast<double>(current) - previous, 2 * std::numbers::pi_v<double>);
}

bool valid_drag_sample(const HeadMouseSample& sample) {
    return std::isfinite(sample.yaw) && std::isfinite(sample.pitch) &&
           std::isfinite(sample.window_fraction_per_yaw_radian) && sample.window_fraction_per_yaw_radian > 0 &&
           std::isfinite(sample.window_fraction_per_pitch_radian) && sample.window_fraction_per_pitch_radian > 0;
}

} // namespace

std::vector<JoystickInfo> list_joysticks() {
    const auto direct_input = create_direct_input();
    if (!direct_input) {
        return {};
    }
    const auto catalog = enumerate_joysticks(*direct_input);
    if (!catalog) {
        return {};
    }

    std::vector<JoystickInfo> devices;
    devices.reserve(catalog->size());
    for (unsigned index = 0; index < catalog->size(); ++index) {
        const auto& entry = (*catalog)[index];
        const auto input = create_joystick(*direct_input, entry.guidInstance);
        devices.push_back(describe_joystick(index, entry, input.get()));
    }
    return devices;
}

class JoystickRecorder::State {
public:
    ~State() {
        for (auto& device : devices_) {
            device.input->Unacquire();
        }
        // Release cooperative devices before destroying their window.
        devices_.clear();
        if (window_) {
            DestroyWindow(window_);
        }
    }

    bool start() {
        direct_input_ = create_direct_input();
        if (!direct_input_) {
            return false;
        }
        const auto catalog = enumerate_joysticks(*direct_input_);
        if (!catalog || catalog->empty()) {
            return false;
        }
        window_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP,
                                  0, 0, 0, 0, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!window_) {
            return false;
        }
        for (unsigned index = 0; index < catalog->size(); ++index) {
            const auto& entry = (*catalog)[index];
            auto input = create_joystick(*direct_input_, entry.guidInstance);
            if (!input || FAILED(input->SetDataFormat(&c_dfDIJoystick2)) ||
                FAILED(input->SetCooperativeLevel(window_, DISCL_BACKGROUND | DISCL_NONEXCLUSIVE)) ||
                FAILED(input->Acquire())) {
                continue;
            }
            const auto initial_buttons = poll_joystick(*input);
            auto info = describe_joystick(index, entry, input.get());
            devices_.push_back({std::move(info), std::move(input), initial_buttons});
        }
        return !devices_.empty();
    }

    std::optional<JoystickPress> poll() {
        MSG message{};
        while (PeekMessageW(&message, window_, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) {
                PostQuitMessage(static_cast<int>(message.wParam));
                return std::nullopt;
            }
            DispatchMessageW(&message);
        }
        for (auto& device : devices_) {
            auto current = poll_joystick(*device.input);
            const auto button = pressed_button(device.previous, current);
            device.previous = current;
            if (button) {
                return JoystickPress{std::move(device.info), *button};
            }
        }
        return std::nullopt;
    }

private:
    struct Device {
        JoystickInfo info;
        DirectInputPtr<IDirectInputDevice8W> input;
        std::optional<DIJOYSTATE2> previous;
    };

    DirectInputPtr<IDirectInput8W> direct_input_;
    std::vector<Device> devices_;
    HWND window_{};
};

JoystickRecorder::JoystickRecorder() = default;
JoystickRecorder::~JoystickRecorder() = default;

bool JoystickRecorder::start() {
    stop();
    auto state = std::make_unique<State>();
    if (!state->start()) {
        return false;
    }
    state_ = std::move(state);
    return true;
}

std::optional<JoystickPress> JoystickRecorder::poll() {
    auto result = state_ ? state_->poll() : std::nullopt;
    if (result) {
        stop();
    }
    return result;
}

void JoystickRecorder::stop() noexcept {
    state_.reset();
}

class Input::State {
public:
    State(const IniDocument& config, Log log)
        : log_(log), bindings_(read_bindings(config, log)), menu_override_toggle_(read_menu_override_toggle(config)) {}

    bool enabled() const noexcept { return gaze_toggle_.enabled(); }
    bool gaze_latched() const noexcept { return gaze_toggle_.latched(); }
    bool focused() const noexcept { return window_ && GetForegroundWindow() == window_; }
    bool menu_override_active() const noexcept {
        return focused() && (menu_override_toggle_ ? menu_override_latched_ : held_[menu_override].active());
    }
    void clear_menu_override() noexcept { menu_override_latched_ = false; }
    bool menu_recenter_held() const noexcept { return focused() && held_[menu_recenter].active(); }
    bool head_mouse_active() const noexcept {
        return (head_scrolling_ || head_drag_active()) && focused();
    }
    bool take_calibration_request() noexcept { return calibration_chord_.take_request() && focused(); }
    bool take_menu_recenter_request() noexcept { return std::exchange(recenter_requested_, false) && focused(); }

    void reload(const IniDocument& config) {
        bindings_ = read_bindings(config, log_);
        menu_override_toggle_ = read_menu_override_toggle(config);
        deactivate();
        if (!bindings_[toggle].keyboard.key && !bindings_[toggle].joystick) {
            if (gaze_toggle_.latched() && log_) {
                log_("Gaze cursor disabled");
            }
            gaze_toggle_ = {};
        }
        selected_joysticks_ = {};
    }

    std::optional<CursorPosition> update(bool allow_input, std::optional<CursorPosition> target, bool calibrating,
        std::optional<HeadMouseSample> head_mouse, bool* deferred_move, bool park_on_miss) {
        if (deferred_move) *deferred_move = false;
        const HWND window = allow_input ? GetForegroundWindow() : nullptr;
        if (!window || !process_owns(window)) {
            deactivate();
            return std::nullopt;
        }

        const bool same_window = window == window_;
        if (!same_window) {
            deactivate();
            window_ = window;
        }
        update_joysticks();

        std::array<Level, action_count> levels{};
        const unsigned modifiers = keyboard_modifiers();
        for (std::size_t i = 0; i < levels.size(); ++i) {
            const auto& binding = bindings_[i];
            levels[i].key = binding.keyboard.key != 0 &&
                            (modifiers & binding.keyboard.modifiers) == binding.keyboard.modifiers &&
                            key_down(binding.keyboard.key);
            if (binding.joystick && selected_joysticks_[i]) {
                if (const auto* joystick = find_joystick(*selected_joysticks_[i]); joystick && joystick->state) {
                    levels[i].joystick = (joystick->state->rgbButtons[binding.joystick->button] & 0x80) != 0;
                }
            }
        }
        const bool was_enabled = enabled();
        const bool lost_toggle_joystick = held_[toggle].joystick && !levels[toggle].joystick;
        const auto now = Clock::now();
        if (same_window) {
            const auto prior = held_;
            for (std::size_t i = 0; i < levels.size(); ++i) {
                held_[i].update(levels[i], previous_[i]);
            }
            gaze_toggle_.update(held_[toggle].active(), lost_toggle_joystick, now);
            if (held_[menu_recenter].pressed_since(prior[menu_recenter])) {
                recenter_requested_ = true;
            }
            if (menu_override_toggle_ && held_[menu_override].pressed_since(prior[menu_override])) {
                menu_override_latched_ = !menu_override_latched_;
            }
        }
        previous_ = levels;
        if (was_enabled != enabled() && log_) {
            log_(enabled() ? "Gaze cursor enabled" : "Gaze cursor disabled");
        }
        const bool both_held = held_[left_click].active() && held_[right_click].active();
        const bool both_released = !levels[left_click].active() && !levels[right_click].active();
        const bool reserved = calibration_chord_.reserve_buttons(gaze_latched() && !calibrating,
                                                                  both_held, both_released, now);
        // Exclude our own injected right-down from the physical button state.
        const bool physical_right = !(pressed_buttons_ & MOUSEEVENTF_RIGHTUP) && key_down(VK_RBUTTON);
        head_scrolling_ = !enabled() && !calibrating && !reserved && (held_[right_click].active() || physical_right);
        if (calibrating) {
            // Bindings held at the end of calibration require a new press.
            held_[left_click] = {};
            held_[right_click] = {};
        }
        const bool park = !calibrating && gaze_toggle_.should_park(park_on_miss);
        if (calibrating || !enabled() || park) {
            target.reset();
        }
        if (!target) {
            sent_cursor_move_ = false;
        }
        update_mouse(target, reserved || calibrating, head_mouse, deferred_move, park);
        return target;
    }

    // The frame callback can deliver only a move, never replay a button or poll bindings.
    bool send_frame_move(CursorPosition target) {
        if (!window_ || !enabled() || GetForegroundWindow() != window_ || pressed_buttons_ ||
            pending_button_releases_ || head_scrolling_ || head_drag_active() || key_down(VK_LBUTTON) ||
            key_down(VK_RBUTTON)) {
            return false;
        }
        auto move = cursor_move(target, true);
        if (!move || GetForegroundWindow() != window_ || SendInput(1, &*move, sizeof(INPUT)) != 1) {
            return false;
        }
        sent_cursor_move_ = true;
        return true;
    }

    void reset() noexcept {
        deactivate();
        gaze_toggle_ = {};
    }

private:
    static bool read_menu_override_toggle(const IniDocument& config) noexcept {
        const auto value = config.get("Gaze", "MenuOverrideToggle");
        if (!value) {
            return factory_defaults::MenuOverrideToggle;
        }
        float enabled{};
        const auto [end, error] = std::from_chars(value->data(), value->data() + value->size(), enabled);
        return error == std::errc{} && end == value->data() + value->size() && enabled == 1.0f;
    }

    bool head_drag_active() const noexcept {
        const bool bound_left = held_[left_click].active() &&
            (pressed_buttons_ & ~pending_button_releases_ & MOUSEEVENTF_LEFTUP) != 0;
        return !enabled() && (physical_left_down_ || bound_left);
    }

    void deactivate() noexcept {
        pending_button_releases_ |= pressed_buttons_;
        flush_button_releases();
        held_ = {};
        gaze_toggle_.cancel_press();
        calibration_chord_.cancel();
        recenter_requested_ = false;
        clear_menu_override();
        reset_head_drag();
        reset_head_scroll();
        head_scrolling_ = false;
        physical_left_down_ = false;
        sent_cursor_move_ = false;
        if (!window_) {
            return;
        }
        window_ = nullptr;
        previous_ = {};
        for (auto& joystick : joysticks_) {
            joystick.input->Unacquire();
        }
        joysticks_.clear();
        next_discovery_ = {};
    }

    JoystickDevice* find_joystick(const GUID& guid) {
        const auto found = std::find_if(joysticks_.begin(), joysticks_.end(), [&](const auto& joystick) {
            return IsEqualGUID(guid, joystick.guid);
        });
        return found != joysticks_.end() ? &*found : nullptr;
    }

    void open_joystick(const GUID& guid) {
        auto input = create_joystick(*direct_input_, guid);
        if (!input ||
            FAILED(input->SetDataFormat(&c_dfDIJoystick2)) ||
            FAILED(input->SetCooperativeLevel(window_, DISCL_FOREGROUND | DISCL_NONEXCLUSIVE))) {
            return;
        }
        auto state = poll_joystick(*input);
        if (auto* existing = find_joystick(guid)) {
            existing->input->Unacquire();
            *existing = {guid, std::move(input), state};
        } else {
            joysticks_.push_back({guid, std::move(input), state});
        }
    }

    void refresh_joysticks() {
        if (!direct_input_) {
            direct_input_ = create_direct_input();
        }
        const auto catalog = direct_input_ ? enumerate_joysticks(*direct_input_) : std::nullopt;
        if (!catalog) {
            if (!reported_joysticks_ && log_) {
                log_(direct_input_ ? "Could not enumerate DirectInput joysticks" :
                                     "Could not initialize DirectInput joystick support");
            }
            reported_joysticks_ = true;
            return;
        }
        if (!reported_joysticks_ && log_) {
            if (catalog->empty()) {
                log_("No DirectInput joysticks found");
            }
            for (std::size_t i = 0; i < catalog->size(); ++i) {
                const auto& device = (*catalog)[i];
                log_("DirectInput joystick " + std::to_string(i) + " " + guid_string(device.guidInstance) + " " +
                     utf8(device.tszInstanceName));
            }
        }
        reported_joysticks_ = true;

        for (std::size_t i = 0; i < bindings_.size(); ++i) {
            const auto& binding = bindings_[i].joystick;
            if (!binding) {
                continue;
            }
            auto& selected = selected_joysticks_[i];
            if (!selected) {
                selected = binding->guid;
            }
            if (!selected && binding->index < catalog->size()) {
                selected = (*catalog)[binding->index].guidInstance;
            }
            if (selected) {
                if (const auto* device = find_joystick(*selected); !device || !device->state) {
                    open_joystick(*selected);
                }
            }
        }
    }

    void update_joysticks() {
        bool missing = !reported_joysticks_;
        for (std::size_t i = 0; !missing && i < bindings_.size(); ++i) {
            if (bindings_[i].joystick) {
                const auto selected = selected_joysticks_[i];
                const auto* device = selected ? find_joystick(*selected) : nullptr;
                missing = !device || !device->state;
            }
        }
        const auto now = Clock::now();
        if (missing && now >= next_discovery_) {
            next_discovery_ = now + std::chrono::seconds(2);
            refresh_joysticks();
        }
        for (auto& joystick : joysticks_) {
            bool interrupted = false;
            auto state = poll_joystick(*joystick.input, &interrupted);
            // Expose an unavailable sample before accepting levels after reacquisition.
            joystick.state = interrupted && joystick.state ? std::nullopt : state;
        }
    }

    bool cursor_over_game() const {
        const PhysicalPixels pixels;
        POINT cursor{};
        return GetCursorPos(&cursor) && process_owns(WindowFromPoint(cursor));
    }

    std::optional<INPUT> cursor_move(CursorPosition target, bool with_button) {
        if (!std::isfinite(target.x) || !std::isfinite(target.y)) {
            sent_cursor_move_ = false;
            return std::nullopt;
        }

        const PhysicalPixels pixels;
        RECT client{};
        if (!GetClientRect(window_, &client) || client.right <= 0 || client.bottom <= 0) {
            return std::nullopt;
        }
        POINT point{
            std::lround(std::clamp(static_cast<double>(target.x), 0.0, 1.0) * (client.right - 1)),
            std::lround(std::clamp(static_cast<double>(target.y), 0.0, 1.0) * (client.bottom - 1)),
        };
        if (!ClientToScreen(window_, &point)) {
            return std::nullopt;
        }
        // DCS updates its VR cursor independently of the desktop pointer.
        return screen_cursor_move(point, !sent_cursor_move_ || with_button);
    }

    std::optional<INPUT> screen_cursor_move(POINT point, bool uncoalesced) const {
        if (!process_owns(WindowFromPoint(point))) {
            return std::nullopt;
        }
        RECT clip{};
        if (GetClipCursor(&clip) && !PtInRect(&clip, point)) {
            return std::nullopt;
        }

        const int x = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        const int height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (point.x < x || point.x >= x + width || point.y < y || point.y >= y + height) {
            return std::nullopt;
        }

        DWORD move_flags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
        if (uncoalesced) {
            move_flags |= MOUSEEVENTF_MOVE_NOCOALESCE;
        }
        return mouse_event(move_flags, normalized_pixel(point.x, x, width), normalized_pixel(point.y, y, height));
    }

    std::optional<std::pair<INPUT, CursorPosition>> park_cursor_move() const {
        const PhysicalPixels pixels;
        RECT client{};
        POINT origin{};
        if (!GetClientRect(window_, &client) || client.right < 2 || client.bottom < 2 ||
            !ClientToScreen(window_, &origin)) {
            return std::nullopt;
        }
        RECT bounds{origin.x, origin.y, origin.x + client.right, origin.y + client.bottom};
        RECT clip{};
        if (GetClipCursor(&clip) && !IntersectRect(&bounds, &bounds, &clip)) {
            return std::nullopt;
        }
        const auto width = bounds.right - bounds.left - 1;
        const auto height = bounds.bottom - bounds.top - 1;
        // Prefer an upper corner so both axes carry the VR cursor away from the controls.
        // Inset from the exact border and try nearby points if an overlay covers a corner.
        const auto inset_x = std::min(2L, width / 2);
        const auto inset_y = std::min(2L, height / 2);
        for (const LONG y : {bounds.top + inset_y, bounds.top + std::max(inset_y, height / 25),
                             bounds.top + std::max(inset_y, height / 10)}) {
            for (const LONG x : {bounds.right - 1 - inset_x, bounds.left + inset_x, bounds.left + width / 2}) {
                const POINT point{x, y};
                if (MonitorFromPoint(point, MONITOR_DEFAULTTONULL)) {
                    if (const auto event = screen_cursor_move(point, true)) {
                        return std::pair{*event, CursorPosition{
                            static_cast<float>(x - origin.x) / (client.right - 1),
                            static_cast<float>(y - origin.y) / (client.bottom - 1)}};
                    }
                }
            }
        }
        return std::nullopt;
    }

    void reset_head_drag() noexcept {
        drag_head_.reset();
        drag_fractional_pixels_ = {};
    }

    void reset_head_scroll() noexcept {
        scroll_yaw_.reset();
        scroll_fractional_notches_ = 0;
    }

    std::optional<INPUT> head_cursor_move(std::optional<HeadMouseSample> sample, bool with_button) {
        if (!sample || !valid_drag_sample(*sample)) {
            reset_head_drag();
            return std::nullopt;
        }
        const auto previous = std::exchange(drag_head_, sample);
        if (!previous) {
            return std::nullopt;
        }
        const auto yaw = yaw_delta(sample->yaw, previous->yaw);
        const auto pitch = static_cast<double>(sample->pitch) - previous->pitch;
        if (std::abs(yaw) > head_jump_limit || std::abs(pitch) > head_jump_limit) {
            drag_fractional_pixels_ = {};
            return std::nullopt;
        }

        const PhysicalPixels pixels;
        RECT client{};
        POINT origin{};
        POINT cursor{};
        if (!GetClientRect(window_, &client) || client.right <= 1 || client.bottom <= 1 ||
            !ClientToScreen(window_, &origin) || !GetCursorPos(&cursor) || !process_owns(WindowFromPoint(cursor))) {
            drag_fractional_pixels_ = {};
            return std::nullopt;
        }
        RECT bounds{origin.x, origin.y, origin.x + client.right, origin.y + client.bottom};
        RECT clip{};
        if (GetClipCursor(&clip)) {
            IntersectRect(&bounds, &bounds, &clip);
        }
        if (!PtInRect(&bounds, cursor)) {
            drag_fractional_pixels_ = {};
            return std::nullopt;
        }
        const auto dx = yaw * sample->window_fraction_per_yaw_radian * (client.right - 1);
        // Positive headset pitch looks up; the desktop Y coordinate increases downward.
        const auto dy = -pitch * sample->window_fraction_per_pitch_radian * (client.bottom - 1);
        const auto x = std::clamp(cursor.x + dx + drag_fractional_pixels_[0],
                                  static_cast<double>(bounds.left), static_cast<double>(bounds.right - 1));
        const auto y = std::clamp(cursor.y + dy + drag_fractional_pixels_[1],
                                  static_cast<double>(bounds.top), static_cast<double>(bounds.bottom - 1));
        const POINT destination{std::lround(x), std::lround(y)};
        drag_fractional_pixels_ = {x - destination.x, y - destination.y};
        if (destination.x == cursor.x && destination.y == cursor.y) {
            return std::nullopt;
        }
        return screen_cursor_move(destination, with_button);
    }

    std::optional<INPUT> head_wheel(std::optional<HeadMouseSample> sample) {
        if (!sample || !std::isfinite(sample->yaw) || !std::isfinite(sample->scroll_notches_per_radian) ||
            sample->scroll_notches_per_radian <= 0) {
            reset_head_scroll();
            return std::nullopt;
        }
        const auto previous = std::exchange(scroll_yaw_, sample->yaw);
        if (!previous) {
            return std::nullopt;
        }
        const auto delta = yaw_delta(sample->yaw, *previous);
        if (std::abs(delta) > head_jump_limit || !cursor_over_game()) {
            scroll_fractional_notches_ = 0;
            return std::nullopt;
        }
        const double notches = scroll_fractional_notches_ + delta * sample->scroll_notches_per_radian;
        const double whole = std::trunc(notches);
        scroll_fractional_notches_ = notches - whole;
        if (whole == 0) {
            return std::nullopt;
        }
        constexpr double max_notches = std::numeric_limits<LONG>::max() / WHEEL_DELTA;
        auto wheel = mouse_event(MOUSEEVENTF_WHEEL);
        wheel.mi.mouseData = static_cast<DWORD>(static_cast<LONG>(std::clamp(whole, -max_notches, max_notches) * WHEEL_DELTA));
        return wheel;
    }

    void update_mouse(std::optional<CursorPosition>& target, bool suppress_buttons,
                      std::optional<HeadMouseSample> head_mouse, bool* deferred_move, bool park) {
        // Use each button's release flag to represent it in both masks.
        const DWORD desired = suppress_buttons ? 0 :
            (held_[left_click].active() ? MOUSEEVENTF_LEFTUP : 0) |
            (held_[right_click].active() ? MOUSEEVENTF_RIGHTUP : 0);
        pending_button_releases_ |= pressed_buttons_ & ~desired;
        DWORD presses = desired & ~pressed_buttons_;
        // A synthetic left down can appear in the same state query as the physical button.
        physical_left_down_ = !suppress_buttons && !enabled() && !(pressed_buttons_ & MOUSEEVENTF_LEFTUP) &&
                              key_down(VK_LBUTTON);
        const bool steering = !suppress_buttons && !head_scrolling_ && head_drag_active();
        const bool with_button = (presses | pending_button_releases_) != 0;
        std::optional<INPUT> move;
        std::optional<INPUT> wheel;
        if (head_scrolling_) {
            reset_head_drag();
            wheel = head_wheel(head_mouse);
        } else if (steering) {
            reset_head_scroll();
            move = head_cursor_move(head_mouse, with_button);
        } else {
            reset_head_drag();
            reset_head_scroll();
            if (park) {
                if (const auto parking = park_cursor_move()) {
                    move = parking->first;
                    target = parking->second;
                }
            } else if (target) {
                if (deferred_move && !with_button && !suppress_buttons && !pressed_buttons_ && !key_down(VK_LBUTTON) &&
                    !key_down(VK_RBUTTON)) {
                    *deferred_move = true;
                    return;
                }
                move = cursor_move(*target, with_button);
            }
        }
        if (presses != 0 && !move && (park || !cursor_over_game())) {
            // Require a fresh press when the cursor returns to DCS.
            if (presses & MOUSEEVENTF_LEFTUP) {
                held_[left_click] = {};
            }
            if (presses & MOUSEEVENTF_RIGHTUP) {
                held_[right_click] = {};
            }
            presses = 0;
        }

        std::array<INPUT, 4> events{};
        UINT count = 0;
        if (move) {
            events[count++] = *move;
        }
        if (pending_button_releases_ != 0) {
            events[count++] = mouse_event(pending_button_releases_);
        }
        if (presses & MOUSEEVENTF_LEFTUP) {
            events[count++] = mouse_event(MOUSEEVENTF_LEFTDOWN);
        }
        if (presses & MOUSEEVENTF_RIGHTUP) {
            events[count++] = mouse_event(MOUSEEVENTF_RIGHTDOWN);
        }
        if (wheel) {
            events[count++] = *wheel;
        }
        if (count == 0) {
            return;
        }
        if (GetForegroundWindow() != window_) {
            deactivate();
            return;
        }

        const UINT sent = SendInput(count, events.data(), sizeof(INPUT));
        for (UINT i = 0; i < sent; ++i) {
            const auto flags = events[i].mi.dwFlags;
            if (target && (flags & MOUSEEVENTF_MOVE)) {
                sent_cursor_move_ = true;
            }
            if (flags & MOUSEEVENTF_LEFTDOWN) {
                pressed_buttons_ |= MOUSEEVENTF_LEFTUP;
            }
            if (flags & MOUSEEVENTF_RIGHTDOWN) {
                pressed_buttons_ |= MOUSEEVENTF_RIGHTUP;
            }
            const auto releases = flags & (MOUSEEVENTF_LEFTUP | MOUSEEVENTF_RIGHTUP);
            pressed_buttons_ &= ~releases;
            pending_button_releases_ &= ~releases;
        }
        if (!steering && !head_scrolling_ && head_mouse && valid_drag_sample(*head_mouse) && head_drag_active()) {
            drag_head_ = head_mouse;
        }
        if (sent != count) {
            flush_button_releases();
            if (!reported_send_failure_ && log_) {
                log_("Windows did not accept all DCS Eyes mouse input");
                reported_send_failure_ = true;
            }
        }
    }

    void flush_button_releases() noexcept {
        if (pending_button_releases_ != 0) {
            auto release = mouse_event(pending_button_releases_);
            if (SendInput(1, &release, sizeof(INPUT)) == 1) {
                pressed_buttons_ &= ~pending_button_releases_;
                pending_button_releases_ = 0;
            }
        }
    }

    Log log_;
    std::array<Binding, action_count> bindings_;
    std::array<Level, action_count> previous_{};
    std::array<HeldBinding, action_count> held_{};
    std::array<std::optional<GUID>, action_count> selected_joysticks_{};
    std::vector<JoystickDevice> joysticks_;
    DirectInputPtr<IDirectInput8W> direct_input_;
    Clock::time_point next_discovery_{};
    HWND window_{};
    DWORD pressed_buttons_{};
    DWORD pending_button_releases_{};
    GazeToggle gaze_toggle_;
    CalibrationChord calibration_chord_;
    std::optional<HeadMouseSample> drag_head_;
    std::array<double, 2> drag_fractional_pixels_{};
    std::optional<float> scroll_yaw_;
    double scroll_fractional_notches_{};
    bool head_scrolling_{};
    bool recenter_requested_{};
    bool menu_override_toggle_{};
    bool menu_override_latched_{};
    bool physical_left_down_{};
    bool sent_cursor_move_{};
    bool reported_joysticks_{};
    bool reported_send_failure_{};
};

Input::Input(const IniDocument& config, Log log)
    : state_(std::make_unique<State>(config, log)) {}

Input::~Input() {
    reset();
}

bool Input::enabled() const noexcept {
    return state_->enabled();
}

bool Input::gaze_latched() const noexcept {
    return state_->gaze_latched();
}

bool Input::focused() const noexcept {
    return state_->focused();
}

bool Input::head_mouse_active() const noexcept {
    return state_->head_mouse_active();
}

bool Input::take_calibration_request() noexcept {
    return state_->take_calibration_request();
}

bool Input::take_menu_recenter_request() noexcept {
    return state_->take_menu_recenter_request();
}

bool Input::menu_override_active() const noexcept {
    return state_->menu_override_active();
}

void Input::clear_menu_override() noexcept {
    state_->clear_menu_override();
}

bool Input::menu_recenter_held() const noexcept {
    return state_->menu_recenter_held();
}

void Input::reload(const IniDocument& config) {
    state_->reload(config);
}

std::optional<CursorPosition> Input::update(bool allow_input, std::optional<CursorPosition> target, bool calibrating,
    std::optional<HeadMouseSample> head_mouse, bool* deferred_move, bool park_on_miss) {
    return state_->update(allow_input, target, calibrating, head_mouse, deferred_move, park_on_miss);
}

bool Input::send_frame_move(CursorPosition target) { return state_->send_frame_move(target); }

void Input::reset() noexcept {
    state_->reset();
}

} // namespace dcs_eyes
