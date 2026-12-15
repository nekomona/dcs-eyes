#pragma once

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace dcs_eyes {

struct CockpitModel;

enum class TelemetryStatus { waiting, unsupported, inactive, no_gaze, tracking };

struct TelemetrySnapshot {
    TelemetryStatus status{TelemetryStatus::waiting};
    bool enabled{};
    bool xr_focused{};
    bool foreground{};
    std::string_view eye_gaze_interaction{};
    std::string_view view{};
    std::string_view menu_mapping{};
    std::string_view calibration_state{};
    unsigned calibration_point{};
    std::string_view depth_state{};
    std::optional<float> depth_metres;
    std::string_view snap_state{};
    std::string_view snap_control{};
    std::shared_ptr<const CockpitModel> snap_model;
    std::string_view snap_issue{};
    std::optional<unsigned> snap_candidates;
    std::optional<std::array<float, 2>> gaze;
    std::optional<std::array<float, 2>> target;
    std::optional<std::array<float, 2>> cursor;
};

class Telemetry {
public:
    explicit Telemetry(std::string config, void (*log)(std::string_view) = nullptr) noexcept;
    ~Telemetry();

    Telemetry(const Telemetry&) = delete;
    Telemetry& operator=(const Telemetry&) = delete;

    // The owner serializes start and stop with calls to the other methods.
    void start() noexcept;
    void stop() noexcept;
    bool connected() const noexcept;
    bool recording() const noexcept;
    void publish(const TelemetrySnapshot& snapshot) noexcept;

private:
    class State;
    std::string config_;
    void (*log_)(std::string_view);
    std::unique_ptr<State> state_;
};

} // namespace dcs_eyes
