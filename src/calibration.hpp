#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>

namespace dcs_eyes {

struct GazeAngles {
    float yaw;
    float pitch;
};

struct GazeCalibration {
    float yaw_gain{1.0f};
    float yaw_offset{};
    float pitch_gain{1.0f};
    float pitch_offset{};
    float pitch_to_yaw_gain{};

    GazeAngles apply(GazeAngles raw) const noexcept;
};

struct CalibrationMeasurement {
    GazeAngles target;  // Radians in the current headset view.
    GazeAngles average;
    std::size_t sample_count{};
    std::optional<bool> used_for_fit;
};

inline constexpr std::size_t calibration_point_count = 9;

enum class CalibrationPhase { idle, settling, sampling, feedback, complete, failed, cancelled };
enum class CalibrationCue { none, point_entered, point_retried, point_completed, completed, failed };
enum class CalibrationFailure { none, invalid_extent, timeout, poor_fit };

struct CalibrationStatus {
    CalibrationPhase phase;
    std::size_t point;
    GazeAngles target;
    float progress;
    std::size_t samples;
    CalibrationFailure failure;
};

struct CalibrationUpdate {
    CalibrationCue cue{CalibrationCue::none};
    std::optional<GazeCalibration> correction;
};

class GazeCalibrationSequence {
public:
    using Time = std::chrono::steady_clock::time_point;

    // Positive yaw and pitch extents define the right and top points in radians.
    bool start(Time now, GazeAngles extents) noexcept;
    void restart_point(Time now) noexcept;
    CalibrationUpdate advance(Time now, std::optional<GazeAngles> raw) noexcept;
    CalibrationStatus status(Time now) const noexcept;
    std::span<const CalibrationMeasurement> measurements() const noexcept;
    bool active() const noexcept;
    void cancel() noexcept;

private:
    struct Measurement {
        Time time;
        GazeAngles angles;
    };

    static constexpr std::size_t sample_capacity = 401;

    GazeAngles target(std::size_t index) const noexcept;
    void begin_point(Time now) noexcept;
    std::optional<CalibrationMeasurement> point_estimate() const noexcept;

    CalibrationPhase phase_{CalibrationPhase::idle};
    CalibrationFailure failure_{CalibrationFailure::none};
    GazeAngles extents_{};
    std::size_t point_{};
    Time point_started_{};
    Time point_deadline_{};
    Time last_update_{};
    Time last_sampling_tick_{};
    std::array<Measurement, sample_capacity> samples_{};
    std::size_t sample_count_{};
    std::size_t sampling_ticks_{};
    unsigned retries_{};
    std::array<CalibrationMeasurement, calibration_point_count> measurements_{};
    std::size_t measurement_count_{};
};

std::optional<GazeCalibration> load_gaze_calibration(const std::filesystem::path& path) noexcept;
struct IniDocument;
std::optional<GazeCalibration> load_saved_gaze_calibration(const std::filesystem::path& config,
                                                           bool migrate_legacy = false,
                                                           const IniDocument* snapshot = nullptr) noexcept;
bool save_gaze_calibration(const std::filesystem::path& path, const GazeCalibration& correction) noexcept;

} // namespace dcs_eyes
