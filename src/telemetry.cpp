#include <winsock2.h>
#include <ws2tcpip.h>

#include "input.hpp"
#include "telemetry.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <thread>
#include <vector>

namespace dcs_eyes {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr unsigned short port = 47865;
constexpr unsigned snapshot_pending = 4;
constexpr unsigned slot_mask = snapshot_pending - 1;
constexpr std::string_view record_prefix = "record ";
constexpr std::string_view cancel_prefix = "cancel ";
constexpr std::size_t max_command_size = record_prefix.size() + 10;

enum class RecordStatus { listening, captured, cancelled, unavailable, timeout };

struct RecordingResult {
    std::uint32_t id{};
    RecordStatus status{};
    std::optional<JoystickPress> press;
};

class Recording {
public:
    const RecordingResult& result() const noexcept { return result_; }
    bool listening() const noexcept { return result_.id && result_.status == RecordStatus::listening; }

    bool command(std::string_view line) noexcept {
        const bool arm = line.starts_with(record_prefix);
        if (!arm && !line.starts_with(cancel_prefix)) {
            return false;
        }
        line.remove_prefix(arm ? record_prefix.size() : cancel_prefix.size());
        std::uint32_t id{};
        const auto end = line.data() + line.size();
        const auto parsed = std::from_chars(line.data(), end, id);
        if (parsed.ec != std::errc{} || parsed.ptr != end || !id) {
            return false;
        }
        if (arm && !listening() && id != result_.id) {
            result_ = {id, RecordStatus::listening, std::nullopt};
            deadline_ = Clock::now() + 12s;
        } else if (!arm && listening() && id == result_.id) {
            finish(RecordStatus::cancelled);
        }
        return true;
    }

    void update() noexcept {
        if (!listening()) {
            return;
        }
        if (Clock::now() >= deadline_) {
            finish(RecordStatus::timeout);
            return;
        }
        try {
            if (!recorder_) {
                if (!recorder_.emplace().start()) {
                    finish(RecordStatus::unavailable);
                }
                return;
            }
            if (auto press = recorder_->poll()) {
                result_.press = std::move(press);
                finish(RecordStatus::captured);
            }
        } catch (...) {
            finish(RecordStatus::unavailable);
        }
    }

    void reset() noexcept {
        finish(RecordStatus::cancelled);
        result_ = {};
    }

private:
    void finish(RecordStatus status) noexcept {
        if (recorder_) {
            recorder_->stop();
            recorder_.reset();
        }
        result_.status = status;
    }

    RecordingResult result_;
    Clock::time_point deadline_;
    std::optional<JoystickRecorder> recorder_;
};

class Socket {
public:
    explicit Socket(SOCKET value = INVALID_SOCKET) noexcept : value_(value) {}
    ~Socket() { reset(); }

    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;

    explicit operator bool() const noexcept { return value_ != INVALID_SOCKET; }
    SOCKET get() const noexcept { return value_; }

    void reset(SOCKET value = INVALID_SOCKET) noexcept {
        if (*this) {
            closesocket(value_);
        }
        value_ = value;
    }

private:
    SOCKET value_;
};

class Winsock {
public:
    Winsock() noexcept {
        WSADATA data{};
        ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }

    ~Winsock() {
        if (ready) {
            WSACleanup();
        }
    }

    Winsock(const Winsock&) = delete;
    Winsock& operator=(const Winsock&) = delete;

    bool ready{};
};

bool nonblocking(SOCKET socket) noexcept {
    u_long enabled = 1;
    return ioctlsocket(socket, FIONBIO, &enabled) == 0;
}

bool read_commands(SOCKET socket, std::array<char, max_command_size>& line,
                   std::size_t& line_size, Recording& recording) noexcept {
    char bytes[256];
    const int received = recv(socket, bytes, sizeof(bytes), 0);
    if (received == SOCKET_ERROR) {
        return WSAGetLastError() == WSAEWOULDBLOCK;
    }
    if (received == 0) {
        return false;
    }
    for (int index = 0; index < received; ++index) {
        if (bytes[index] == '\n') {
            if (!recording.command({line.data(), line_size})) {
                return false;
            }
            line_size = 0;
        } else if (line_size == line.size()) {
            return false;
        } else {
            line[line_size++] = bytes[index];
        }
    }
    return true;
}

void report(void (*log)(std::string_view), std::string_view message) noexcept {
    if (log) {
        try {
            log(message);
        } catch (...) {
        }
    }
}

std::string_view status_name(TelemetryStatus status) noexcept {
    switch (status) {
    case TelemetryStatus::waiting: return "waiting";
    case TelemetryStatus::unsupported: return "unsupported";
    case TelemetryStatus::inactive: return "inactive";
    case TelemetryStatus::no_gaze: return "no_gaze";
    case TelemetryStatus::tracking: return "tracking";
    }
    return "waiting";
}

std::string_view status_name(RecordStatus status) noexcept {
    switch (status) {
    case RecordStatus::listening: return "listening";
    case RecordStatus::captured: return "captured";
    case RecordStatus::cancelled: return "cancelled";
    case RecordStatus::unavailable: return "unavailable";
    case RecordStatus::timeout: return "timeout";
    }
    return "unavailable";
}

void append_string(std::string& json, std::string_view value) {
    constexpr std::string_view hex = "0123456789abcdef";
    json += '"';
    for (unsigned char ch : value) {
        if (ch == '"' || ch == '\\') {
            json += '\\';
            json += static_cast<char>(ch);
        } else if (ch < 0x20) {
            json += "\\u00";
            json += hex[ch >> 4];
            json += hex[ch & 15];
        } else {
            json += static_cast<char>(ch);
        }
    }
    json += '"';
}

template <typename Number>
void append_number(std::string& json, Number value) {
    char buffer[64];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    if (result.ec == std::errc{}) {
        json.append(buffer, result.ptr);
    } else {
        json += "null";
    }
}

void append_point(std::string& json, const std::optional<std::array<float, 2>>& point) {
    if (!point || !std::isfinite((*point)[0]) || !std::isfinite((*point)[1])) {
        json += "null";
        return;
    }
    json += '[';
    append_number(json, (*point)[0]);
    json += ',';
    append_number(json, (*point)[1]);
    json += ']';
}

void append_device(std::string& json, const JoystickInfo& device) {
    json += R"({"index":)";
    append_number(json, device.index);
    json += R"(,"guid":)";
    append_string(json, device.guid);
    json += R"(,"name":)";
    append_string(json, device.name);
    json += R"(,"buttons":)";
    if (device.button_count) {
        append_number(json, device.button_count);
    } else {
        json += "null";
    }
    json += '}';
}

void append_recording(std::string& json, const RecordingResult& recording) {
    if (!recording.id) {
        json += "null";
        return;
    }
    json += R"({"id":)";
    append_number(json, recording.id);
    json += R"(,"status":)";
    append_string(json, status_name(recording.status));
    json += R"(,"device":)";
    if (recording.press) {
        append_device(json, recording.press->device);
        json += R"(,"button":)";
        append_number(json, recording.press->button);
    } else {
        json += R"(null,"button":null)";
    }
    json += '}';
}

void encode(std::string& json, const TelemetrySnapshot& snapshot, const std::vector<JoystickInfo>& devices,
            const RecordingResult& recording, const std::string& config) {
    json = R"({"version":1,"type":"snapshot","status":)";
    append_string(json, status_name(snapshot.status));
    json += R"(,"plugin_version":)";
    append_string(json, DCS_EYES_VERSION);
    json += R"(,"config_path":)";
    append_string(json, config);
    json += R"(,"enabled":)";
    json += snapshot.enabled ? "true" : "false";
    json += R"(,"xr_focused":)";
    json += snapshot.xr_focused ? "true" : "false";
    json += R"(,"foreground":)";
    json += snapshot.foreground ? "true" : "false";
    if (!snapshot.eye_gaze_interaction.empty()) {
        json += R"(,"eye_gaze_interaction":)";
        append_string(json, snapshot.eye_gaze_interaction);
    }
    json += R"(,"view":)";
    if (snapshot.view.empty()) {
        json += "null";
    } else {
        append_string(json, snapshot.view);
    }
    if (!snapshot.menu_mapping.empty()) {
        json += R"(,"menu_mapping":)";
        append_string(json, snapshot.menu_mapping);
    }
    if (!snapshot.depth_state.empty()) {
        json += R"(,"depth_state":)";
        append_string(json, snapshot.depth_state);
    }
    if (snapshot.depth_state == "active" && snapshot.depth_metres &&
        std::isfinite(*snapshot.depth_metres) && *snapshot.depth_metres > 0.0f) {
        json += R"(,"depth_metres":)";
        append_number(json, *snapshot.depth_metres);
    }
    if (!snapshot.snap_state.empty()) {
        json += R"(,"snap_state":)";
        append_string(json, snapshot.snap_state);
        if (!snapshot.snap_control.empty()) {
            json += R"(,"snap_control":)";
            append_string(json, snapshot.snap_control);
        }
        if (!snapshot.snap_issue.empty()) {
            json += R"(,"snap_issue":)";
            append_string(json, snapshot.snap_issue);
        }
        if (snapshot.snap_candidates) {
            json += R"(,"snap_candidates":)";
            json += std::to_string(*snapshot.snap_candidates);
        }
    }
    json += R"(,"calibration":)";
    if (snapshot.calibration_state.empty()) {
        json += "null";
    } else {
        json += R"({"state":)";
        append_string(json, snapshot.calibration_state);
        json += R"(,"point":)";
        if (snapshot.calibration_point) {
            append_number(json, snapshot.calibration_point);
        } else {
            json += "null";
        }
        json += '}';
    }
    json += R"(,"gaze":)";
    append_point(json, snapshot.gaze);
    json += R"(,"target":)";
    append_point(json, snapshot.target);
    json += R"(,"cursor":)";
    append_point(json, snapshot.cursor);
    json += R"(,"devices":[)";
    bool first = true;
    for (const auto& device : devices) {
        if (!first) {
            json += ',';
        }
        first = false;
        append_device(json, device);
    }
    json += R"(],"recording":)";
    append_recording(json, recording);
    json += "}\n";
}

} // namespace

class Telemetry::State {
public:
    State(const std::string& config, void (*logger)(std::string_view)) noexcept : config(config), log(logger) {}

    void publish(const TelemetrySnapshot& snapshot) noexcept {
        if (publisher_busy.test_and_set(std::memory_order_acquire)) {
            return;
        }
        slots[write_slot] = {snapshot, Clock::now()};
        write_slot = middle_slot.exchange(write_slot | snapshot_pending, std::memory_order_acq_rel) & slot_mask;
        publisher_busy.clear(std::memory_order_release);
    }

    void run() noexcept {
        try {
            serve();
        } catch (...) {
            report(log, "DCS Eyes telemetry stopped unexpectedly.");
        }
        recording_active.store(false);
        connected.store(false);
    }

    void serve() {
        const Winsock winsock;
        if (!winsock.ready) {
            report(log, "DCS Eyes telemetry could not initialize Winsock.");
            return;
        }

        const Socket listener(WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0,
                                        WSA_FLAG_NO_HANDLE_INHERIT));
        const BOOL exclusive = TRUE;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        if (!listener || !nonblocking(listener.get()) ||
            setsockopt(listener.get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                       reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) != 0 ||
            bind(listener.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
            listen(listener.get(), 1) != 0) {
            report(log, "DCS Eyes telemetry could not listen on 127.0.0.1:47865.");
            return;
        }

        Socket client;
        std::string packet;
        std::size_t sent{};
        Clock::time_point last_progress;
        Clock::time_point next_device_refresh;
        auto next_tick = Clock::now();
        unsigned read_slot = 2;
        std::vector<JoystickInfo> devices;
        Recording recording;
        std::array<char, max_command_size> command_line{};
        std::size_t command_size{};
        const auto disconnect = [&] {
            client.reset();
            connected.store(false);
            recording.reset();
            recording_active.store(false);
            command_size = 0;
            packet.clear();
            sent = 0;
        };

        while (!stopping.load()) {
            const auto tick = Clock::now();
            if (client && (tick - last_progress > 2s ||
                           !read_commands(client.get(), command_line, command_size, recording))) {
                disconnect();
            }

            if (const auto peer = accept(listener.get(), nullptr, nullptr); peer != INVALID_SOCKET) {
                // Discard queued data on close so another worker can bind the port immediately.
                const linger reset_on_close{1, 0};
                setsockopt(peer, SOL_SOCKET, SO_LINGER,
                           reinterpret_cast<const char*>(&reset_on_close), sizeof(reset_on_close));
                if (client || !nonblocking(peer)) {
                    closesocket(peer);
                } else {
                    const BOOL no_delay = TRUE;
                    const int buffer_size = 8192;
                    setsockopt(peer, IPPROTO_TCP, TCP_NODELAY,
                               reinterpret_cast<const char*>(&no_delay), sizeof(no_delay));
                    setsockopt(peer, SOL_SOCKET, SO_SNDBUF,
                               reinterpret_cast<const char*>(&buffer_size), sizeof(buffer_size));
                    client.reset(peer);
                    last_progress = tick;
                    next_device_refresh = tick;
                    connected.store(true);
                }
            }

            if (client) {
                recording_active.store(recording.listening());
                recording.update();
                recording_active.store(recording.listening());
                if (!recording.listening() && tick >= next_device_refresh) {
                    try {
                        devices = list_joysticks();
                    } catch (...) {
                        // Keep the previous catalog if enumeration fails.
                    }
                    next_device_refresh = Clock::now() + 2s;
                }
                if (sent == packet.size()) {
                    if (middle_slot.load(std::memory_order_acquire) & snapshot_pending) {
                        read_slot = middle_slot.exchange(read_slot, std::memory_order_acq_rel) & slot_mask;
                    }
                    auto snapshot = slots[read_slot].data;
                    if ((snapshot.status == TelemetryStatus::tracking || snapshot.status == TelemetryStatus::no_gaze) &&
                        Clock::now() - slots[read_slot].time > 1s) {
                        const bool was_enabled = snapshot.enabled;
                        snapshot = {};
                        snapshot.status = TelemetryStatus::inactive;
                        snapshot.enabled = was_enabled;
                    }
                    encode(packet, snapshot, devices, recording.result(), config);
                    sent = 0;
                }

                const auto remaining = std::min<std::size_t>(packet.size() - sent, 65536);
                const int written = send(client.get(), packet.data() + sent, static_cast<int>(remaining), 0);
                if (written > 0) {
                    sent += static_cast<std::size_t>(written);
                    last_progress = Clock::now();
                } else if (written == 0 || WSAGetLastError() != WSAEWOULDBLOCK) {
                    disconnect();
                }
            }
            next_tick = std::max(next_tick + 33ms, Clock::now());
            std::this_thread::sleep_until(next_tick);
        }
    }

    const std::string& config;
    void (*log)(std::string_view);
    std::atomic_bool connected{};
    std::atomic_bool recording_active{};
    std::atomic_bool stopping{};
    std::thread worker;

private:
    struct StampedSnapshot {
        TelemetrySnapshot data;
        Clock::time_point time;
    };

    // Each side owns one slot. Exchanging with the middle slot transfers the
    // latest snapshot without contending with the reader. The flag serializes publishers.
    static_assert(std::atomic<unsigned>::is_always_lock_free);
    std::array<StampedSnapshot, 3> slots{};
    std::atomic<unsigned> middle_slot{1};
    std::atomic_flag publisher_busy{};
    unsigned write_slot{};
};

Telemetry::Telemetry(std::string config, void (*log)(std::string_view)) noexcept
    : config_(std::move(config)), log_(log) {}
Telemetry::~Telemetry() { stop(); }

void Telemetry::start() noexcept {
    if (state_) {
        return;
    }
    try {
        auto state = std::make_unique<State>(config_, log_);
        state->worker = std::thread(&State::run, state.get());
        state_ = std::move(state);
    } catch (...) {
        report(log_, "DCS Eyes telemetry could not start its background worker.");
    }
}

void Telemetry::stop() noexcept {
    if (state_) {
        state_->stopping.store(true);
        state_->worker.join();
        state_.reset();
    }
}

bool Telemetry::connected() const noexcept {
    return state_ && state_->connected.load();
}

bool Telemetry::recording() const noexcept {
    return state_ && state_->recording_active.load();
}

void Telemetry::publish(const TelemetrySnapshot& snapshot) noexcept {
    if (state_) {
        state_->publish(snapshot);
    }
}

} // namespace dcs_eyes
