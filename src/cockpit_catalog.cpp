#include "cockpit_catalog.hpp"

#include <json/json.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>

namespace dcs_eyes {
namespace {

using Models = std::vector<std::shared_ptr<const CockpitModel>>;
using Clock = std::chrono::steady_clock;
constexpr auto max_file_size = 32 * 1024 * 1024;
constexpr float infinity = std::numeric_limits<float>::infinity();

std::atomic<std::shared_ptr<const Models>> models;
std::atomic_uint64_t version;

struct File {
    std::filesystem::file_time_type modified;
    std::uintmax_t size;
    std::shared_ptr<const CockpitModel> model;
};

struct Catalog {
    std::mutex mutex;
    std::filesystem::path directory;
    std::map<std::filesystem::path, File> files;
    Clock::time_point next_check;
};

Catalog catalog;

void require(bool valid, const char* message) {
    if (!valid) {
        throw std::runtime_error(message);
    }
}

bool identifier(std::string_view value) noexcept {
    return !value.empty() && value.size() <= 128 &&
           std::ranges::none_of(value, [](unsigned char ch) { return ch < 32 || ch == 127; });
}

bool name_matches(std::string_view a, std::string_view b) noexcept {
    const auto lower = [](unsigned char ch) { return ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch; };
    return std::ranges::equal(a, b, {}, lower, lower);
}

double number(const Json::Value& value) {
    require(value.isNumeric() && std::isfinite(value.asDouble()), "invalid numeric value");
    return value.asDouble();
}

float float_number(const Json::Value& value) {
    const auto parsed = number(value);
    require(std::abs(parsed) <= std::numeric_limits<float>::max(), "numeric value outside float range");
    return static_cast<float>(parsed);
}

int argument(const Json::Value& value) {
    require(value.isInt() && value.asInt() >= 0, "invalid draw argument");
    return value.asInt();
}

std::array<double, 3> vector(const Json::Value& value) {
    require(value.isArray() && value.size() == 3, "expected a three-component position");
    return {number(value[0]), number(value[1]), number(value[2])};
}

CockpitSeat read_seat(const Json::Value& data) {
    require(data["seat"].isInt() && data["seat"].asInt() > 0, "invalid seat index");
    CockpitSeat seat{data["seat"].asInt() - 1, vector(data["eye_point"]), vector(data["cockpit_local_point"]), {}, {}};
    constexpr const char* axes[] = {"x", "y", "z"};
    for (unsigned i = 0; i < 3; ++i) {
        const auto& range = data["head_limits"][axes[i]];
        require(range.isArray() && range.size() == 2, "invalid head limit");
        seat.lower[i] = number(range[0]);
        seat.upper[i] = number(range[1]);
        require(seat.lower[i] <= seat.upper[i], "reversed head limit");
    }
    return seat;
}

CockpitControl read_control(const Json::Value& data, std::set<int>& arguments) {
    auto name = data["name"].asString();
    auto hint = data["hint"].asString();
    require(identifier(name) && hint.size() <= 2048, "invalid control name or hint");
    CockpitControl control{std::move(name), std::move(hint), vector(data["position"]),
                           data["sweep_m"].isNull() ? 0.0 : number(data["sweep_m"]), {}, {}, {}};
    require(control.sweep >= 0.0, "invalid motion sweep");
    const auto& axis_ids = data["animated_by_arguments"];
    const auto& poses = data["poses"];
    require((axis_ids.isNull() || axis_ids.isArray()) && axis_ids.size() <= 20 &&
            (poses.isNull() || poses.isArray()) && poses.size() <= 1024, "invalid motion table");
    std::set<int> axis_arguments;
    for (const auto& id : axis_ids) {
        const auto index = argument(id);
        require(axis_arguments.insert(index).second, "duplicate motion axis");
        control.axes.push_back({index, {}});
        arguments.insert(index);
    }
    std::set<std::vector<float>> pose_keys;
    for (const auto& data_pose : poses) {
        CockpitMotionPose pose{{}, vector(data_pose["position"])};
        const auto& values = data_pose["values"];
        require(values.isArray() && values.size() == control.axes.size(), "pose has incorrect axis count");
        for (Json::ArrayIndex i = 0; i < values.size(); ++i) {
            const auto value = float_number(values[i]);
            pose.values.push_back(value);
            control.axes[i].samples.push_back(value);
        }
        require(pose_keys.insert(pose.values).second, "duplicate draw pose");
        control.poses.push_back(std::move(pose));
    }
    for (auto& axis : control.axes) {
        require(!axis.samples.empty(), "animated control has no poses");
        std::ranges::sort(axis.samples);
        const auto duplicates = std::ranges::unique(axis.samples);
        axis.samples.erase(duplicates.begin(), duplicates.end());
    }
    const auto& visibility = data["visible_when"];
    require((visibility.isNull() || visibility.isArray()) && visibility.size() <= 1024,
            "invalid visibility table");
    for (const auto& range : visibility) {
        const auto index = argument(range["argument"]);
        const auto low = range["from"].isNull() ? -infinity : float_number(range["from"]);
        const auto high = range["to"].isNull() ? infinity : float_number(range["to"]);
        require(low <= high, "reversed visibility range");
        control.visibility.push_back({index, low, high});
        arguments.insert(index);
    }
    return control;
}

std::shared_ptr<const CockpitModel> read_model(const std::filesystem::path& path, std::uintmax_t size) {
    require(size > 0 && size <= max_file_size, "cockpit JSON has an invalid file size");
    std::ifstream input(path, std::ios::binary);
    std::string text(static_cast<std::size_t>(size), '\0');
    require(static_cast<bool>(input.read(text.data(), static_cast<std::streamsize>(text.size()))),
            "could not read cockpit JSON");
    Json::CharReaderBuilder builder;
    Json::CharReaderBuilder::strictMode(&builder.settings_);
    builder["stackLimit"] = 64;
    const std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    Json::Value data;
    std::string errors;
    if (!reader->parse(text.data(), text.data() + text.size(), &data, &errors)) {
        throw std::runtime_error(errors);
    }
    require(data.isObject() && data["format"] == "dcs-cockpit-controls/1", "unsupported cockpit JSON format");
    const auto& frame = data["frame"];
    require(frame["units"] == "metres" && frame["axes"]["x"] == "forward" && frame["axes"]["y"] == "up" &&
            frame["axes"]["z"] == "right", "unsupported cockpit coordinate frame");
    auto model = std::make_shared<CockpitModel>();
    model->module = data["aircraft"].asString();
    model->unit_type = data["unit_type"].isNull() ? model->module : data["unit_type"].asString();
    require(identifier(model->module) && identifier(model->unit_type), "invalid aircraft name");
    const auto& seats = data["seats"];
    require(seats.isArray() && !seats.empty() && seats.size() <= 64, "no usable cockpit seats");
    for (const auto& seat : seats) {
        const auto parsed = read_seat(seat);
        require(std::ranges::none_of(model->seats, [&](const auto& previous) { return previous.index == parsed.index; }),
                "duplicate cockpit seat");
        model->seats.push_back(parsed);
    }
    const auto& controls = data["controls"];
    require(controls.isArray() && controls.size() <= 4096, "invalid control list");
    std::set<int> arguments;
    for (const auto& control : controls) {
        if (control.get("in_model", true).asBool() && !control["position"].isNull() &&
            control["commands"].isArray() && !control["commands"].empty()) {
            model->controls.push_back(read_control(control, arguments));
        }
    }
    require(!model->controls.empty() && arguments.size() <= 1024, "no usable cockpit controls or too many draw arguments");
    model->arguments.assign(arguments.begin(), arguments.end());
    return model;
}

void scan(const std::filesystem::path& directory, std::map<std::filesystem::path, File>& next,
          bool& changed, void (*log)(std::string_view)) {
    std::error_code error;
    auto entry = std::filesystem::directory_iterator(directory, error);
    const std::filesystem::directory_iterator end;
    if (error && error != std::errc::no_such_file_or_directory) {
        // Keep the last loaded files if the directory is temporarily inaccessible.
        for (const auto& [path, file] : catalog.files) {
            if (path.parent_path() == directory) {
                next.emplace(path, file);
            }
        }
    }
    for (; entry != end; entry.increment(error)) {
        const auto& path = entry->path();
        if (path.extension() != L".json" || !entry->is_regular_file(error)) {
            continue;
        }
        const auto modified = entry->last_write_time(error);
        if (error) {
            continue;
        }
        const auto size = entry->file_size(error);
        if (error) {
            continue;
        }
        const auto previous = catalog.files.find(path);
        if (previous != catalog.files.end() && previous->second.modified == modified && previous->second.size == size) {
            next.emplace(*previous);
            continue;
        }
        File file{modified, size, previous != catalog.files.end() ? previous->second.model : nullptr};
        try {
            file.model = read_model(path, size);
            changed = true;
        } catch (const std::exception& problem) {
            if (log) {
                const auto name = path.filename().u8string();
                log("DCS Eyes cockpit configuration " + std::string(name.begin(), name.end()) + ": " + problem.what());
            }
        }
        next.emplace(path, std::move(file));
    }
}

} // namespace

void refresh_cockpit_catalog(const std::filesystem::path& directory, void (*log)(std::string_view)) {
    std::lock_guard lock(catalog.mutex);
    const auto now = Clock::now();
    const bool moved = catalog.directory != directory;
    if (!moved && now < catalog.next_check) {
        return;
    }
    catalog.next_check = now + std::chrono::milliseconds(750);
    if (moved) {
        catalog.files.clear();
        catalog.directory = directory;
    }
    bool changed = moved;
    std::map<std::filesystem::path, File> next;
    const auto defaults = directory / L"cockpits-defaults";
    const auto custom = directory / L"cockpits";
    scan(defaults, next, changed, log);
    scan(custom, next, changed, log);
    if (changed || std::ranges::any_of(catalog.files, [&](const auto& entry) { return !next.contains(entry.first); })) {
        auto updated = std::make_shared<Models>();
        for (const auto& folder : {custom, defaults}) {
            for (const auto& [path, file] : next) {
                if (file.model && path.parent_path() == folder) {
                    updated->push_back(file.model);
                }
            }
        }
        models.store(std::move(updated));
        ++version;
    }
    catalog.files = std::move(next);
}

std::shared_ptr<const CockpitModel> find_cockpit(std::string_view aircraft) noexcept {
    if (const auto current = models.load()) {
        const auto found = std::ranges::find_if(*current, [&](const auto& model) {
            return name_matches(model->unit_type, aircraft) || name_matches(model->module, aircraft);
        });
        if (found != current->end()) {
            return *found;
        }
    }
    return {};
}

std::uint64_t cockpit_catalog_version() noexcept {
    return version.load();
}

} // namespace dcs_eyes
