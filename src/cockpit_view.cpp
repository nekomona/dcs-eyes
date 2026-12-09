#include "cockpit_view.hpp"

#include "cockpit_snap.hpp"

#include <windows.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <string_view>

struct lua_State;

namespace dcs_eyes {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto max_sample_age = std::chrono::milliseconds(200);
constexpr auto max_payload_size = 32 * 1024;
constexpr auto max_argument_count = 1024;
constexpr auto max_aircraft_name_size = 128;
constexpr char separator = '\t';

struct ViewState {
    std::mutex mutex;
    bool requested{};
    std::uint64_t generation{};
    CockpitViewSnapshot snapshot;
};

ViewState view;

template <typename Function>
Function lua_export(HMODULE module, const char* name) noexcept {
    return module ? std::bit_cast<Function>(GetProcAddress(module, name)) : nullptr;
}

struct LuaApi {
    int (__cdecl* type)(lua_State*, int);
    const char* (__cdecl* to_string)(lua_State*, int, std::size_t*);
    void (__cdecl* push_string)(lua_State*, const char*, std::size_t);
};

const LuaApi& lua_api() noexcept {
    // GameGUI owns this Lua 5.1 runtime and calls these functions through package.loadlib.
    static const LuaApi api = [] {
        const auto module = GetModuleHandleW(L"lua.dll");
        return LuaApi{
            lua_export<decltype(LuaApi::type)>(module, "lua_type"),
            lua_export<decltype(LuaApi::to_string)>(module, "lua_tolstring"),
            lua_export<decltype(LuaApi::push_string)>(module, "lua_pushlstring"),
        };
    }();
    return api;
}

std::string_view lua_string(lua_State* state) noexcept {
    const auto& api = lua_api();
    constexpr int lua_tstring = 4;
    if (!api.type || !api.to_string || api.type(state, 1) != lua_tstring) {
        return {};
    }
    std::size_t size{};
    const auto* value = api.to_string(state, 1, &size);
    return value ? std::string_view(value, size) : std::string_view{};
}

std::string_view next_field(std::string_view& payload) noexcept {
    const auto end = payload.find(separator);
    const auto field = payload.substr(0, end);
    payload.remove_prefix(end == std::string_view::npos ? payload.size() : end + 1);
    return field;
}

template <typename Number>
bool read_number(std::string_view& payload, Number& value) noexcept {
    const auto field = next_field(payload);
    if (field.empty()) {
        return false;
    }
    const auto end = field.data() + field.size();
    const auto result = std::from_chars(field.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end;
}

bool read_vector(std::string_view& payload, std::array<double, 3>& vector) noexcept {
    return std::all_of(vector.begin(), vector.end(), [&payload](double& coordinate) {
        return read_number(payload, coordinate) && std::isfinite(coordinate);
    });
}

std::shared_ptr<const CockpitViewSample> read_sample(std::string_view payload, std::int64_t received_counter) {
    const auto aircraft = next_field(payload);
    if (aircraft.empty() || aircraft.size() > max_aircraft_name_size ||
        std::any_of(aircraft.begin(), aircraft.end(), [](unsigned char character) {
            return character < 32 || character == 127;
        })) {
        return {};
    }

    CockpitViewSample sample;
    sample.received_counter = received_counter;
    if (!read_number(payload, sample.seat) || sample.seat < -1 ||
        !read_vector(payload, sample.aircraft_position) || !read_vector(payload, sample.attitude) ||
        !read_vector(payload, sample.camera_position) || !read_vector(payload, sample.camera_forward) ||
        !read_vector(payload, sample.camera_up) || !read_vector(payload, sample.camera_right)) {
        return {};
    }
    sample.aircraft = aircraft;
    sample.model = find_cockpit(aircraft);

    // The argument IDs returned to the hook are in ascending order.
    int previous_id = -1;
    while (!payload.empty()) {
        int id{};
        double value{};
        if (sample.arguments.size() == max_argument_count || !read_number(payload, id) || id <= previous_id ||
            !read_number(payload, value) || !std::isfinite(value) ||
            std::abs(value) > std::numeric_limits<float>::max()) {
            return {};
        }
        sample.arguments.emplace_back(id, static_cast<float>(value));
        previous_id = id;
    }
    return std::make_shared<CockpitViewSample>(std::move(sample));
}

std::string_view read_issue(std::string_view payload) noexcept {
    static constexpr std::pair<std::string_view, std::string_view> issues[] = {
        {"!exports_missing", "The DCS hook cannot access the ownship and camera export functions."},
        {"!export_denied", "DCS ownship export is disabled for this session."},
        {"!ownship_unavailable", "DCS has not provided data for the player aircraft."},
        {"!camera_unavailable", "DCS has not provided a camera pose."},
        {"!invalid_pose", "DCS returned incomplete or invalid cockpit pose data."},
        {"!export_error", "A DCS cockpit export call failed."},
    };
    for (const auto& [code, message] : issues) {
        if (payload == code) {
            return message;
        }
    }
    return "The DCS hook sent an invalid cockpit sample.";
}

void receive_sample(std::string_view payload) {
    if (payload.empty()) {
        std::lock_guard lock(view.mutex);
        view.snapshot = {};
        return;
    }
    if (payload.size() > max_payload_size) {
        return;
    }

    std::uint64_t generation{};
    if (!read_number(payload, generation)) {
        return;
    }
    CockpitViewSnapshot snapshot;
    snapshot.received = Clock::now();
    if (!payload.empty() && !payload.starts_with('!') && payload.back() != separator) {
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        snapshot.sample = read_sample(payload, counter.QuadPart);
    }
    bool outside_seat{};
    if (!snapshot.sample) {
        snapshot.issue = read_issue(payload);
    } else {
        const auto registration = register_cockpit_camera(*snapshot.sample);
        if (registration.pose && registration.issue.empty()) {
            snapshot.last_in_seat = snapshot.sample;
            snapshot.last_in_seat_received = snapshot.received;
        } else {
            outside_seat = registration.pose.has_value();
        }
    }

    std::lock_guard lock(view.mutex);
    if (!view.requested || view.generation != generation) {
        return;
    }
    const auto& previous = view.snapshot;
    if (outside_seat && previous.last_in_seat &&
        snapshot.received - previous.received <= max_sample_age &&
        snapshot.sample->aircraft == previous.last_in_seat->aircraft &&
        snapshot.sample->model == previous.last_in_seat->model &&
        snapshot.sample->seat == previous.last_in_seat->seat) {
        snapshot.last_in_seat = previous.last_in_seat;
        snapshot.last_in_seat_received = previous.last_in_seat_received;
    }
    view.snapshot = std::move(snapshot);
}

} // namespace

void set_cockpit_view_requested(bool requested) noexcept {
    std::lock_guard lock(view.mutex);
    if (view.requested != requested) {
        view.requested = requested;
        ++view.generation;
        view.snapshot = {};
    }
}

CockpitViewSnapshot current_cockpit_view() noexcept {
    std::lock_guard lock(view.mutex);
    if (!view.requested) {
        return {};
    }
    if (view.snapshot.received == Clock::time_point{}) {
        return {nullptr, "Waiting for the DCS Saved Games hook."};
    }
    if (Clock::now() - view.snapshot.received > max_sample_age) {
        return {nullptr, "DCS cockpit data stopped updating.", view.snapshot.received};
    }
    return view.snapshot;
}

} // namespace dcs_eyes

extern "C" __declspec(dllexport) int __cdecl dcs_eyes_cockpit_view_enabled(lua_State* state) noexcept {
    using namespace dcs_eyes;
    const auto& api = lua_api();

    std::uint64_t generation{};
    {
        std::lock_guard lock(view.mutex);
        if (!view.requested) {
            return 0;
        }
        if (!api.type || !api.to_string || !api.push_string) {
            view.snapshot = {nullptr, "The DCS Lua 5.1 API could not be resolved.", Clock::now()};
            return 0;
        }
        generation = view.generation;
    }
    char buffer[24];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), generation);
    if (result.ec != std::errc{}) {
        return 0;
    }
    api.push_string(state, buffer, static_cast<std::size_t>(result.ptr - buffer));
    return 1;
}

extern "C" __declspec(dllexport) int __cdecl dcs_eyes_cockpit_arguments(lua_State* state) noexcept {
    using namespace dcs_eyes;
    const auto push_string = lua_api().push_string;
    const auto aircraft = lua_string(state);
    if (!push_string || aircraft.empty() || aircraft.size() > max_aircraft_name_size) {
        return 0;
    }

    // Keep Lua's allocation call outside the lifetime of C++ objects that require cleanup.
    char buffer[max_argument_count * 12];
    auto* position = buffer;
    {
        const auto model = find_cockpit(aircraft);
        if (!model || model->arguments.size() > max_argument_count) {
            return 0;
        }
        for (const auto id : model->arguments) {
            if (position != buffer) {
                *position++ = separator;
            }
            const auto result = std::to_chars(position, buffer + sizeof(buffer), id);
            if (result.ec != std::errc{}) {
                return 0;
            }
            position = result.ptr;
        }
    }
    push_string(state, buffer, static_cast<std::size_t>(position - buffer));
    return 1;
}

extern "C" __declspec(dllexport) int __cdecl dcs_eyes_cockpit_catalog_version(lua_State* state) noexcept {
    using namespace dcs_eyes;
    const auto push_string = lua_api().push_string;
    char buffer[24];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), cockpit_catalog_version());
    if (!push_string || result.ec != std::errc{}) {
        return 0;
    }
    push_string(state, buffer, static_cast<std::size_t>(result.ptr - buffer));
    return 1;
}

extern "C" __declspec(dllexport) int __cdecl dcs_eyes_scan_cockpits(lua_State* state) noexcept {
    using namespace dcs_eyes;
    const auto profile = lua_string(state);
    try {
        start_cockpit_scan(profile.size() <= 32767 ? profile : std::string_view{});
    } catch (...) {
        // Keep exporter failures outside the DCS Lua callback.
    }
    return 0;
}

extern "C" __declspec(dllexport) int __cdecl dcs_eyes_submit_cockpit_view(lua_State* state) noexcept {
    using namespace dcs_eyes;
    const auto payload = lua_string(state);
    if (payload.data()) {
        try {
            receive_sample(payload);
        } catch (...) {
            // Keep exceptions from crossing the Lua C API boundary.
        }
    }
    return 0;
}
