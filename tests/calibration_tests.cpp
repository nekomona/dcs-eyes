#include "calibration.hpp"
#include "settings_ini.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iostream>
#include <limits>
#include <thread>

using namespace dcs_eyes;

namespace {

using namespace std::chrono_literals;
using Time = GazeCalibrationSequence::Time;
constexpr GazeAngles extents{0.27f, 0.18f};

bool close(float actual, float expected, float tolerance = 0.002f) {
    return std::abs(actual - expected) <= tolerance;
}

bool equivalent(const GazeCalibration& actual, const GazeCalibration& expected, float tolerance = 0.002f) {
    return close(actual.yaw_gain, expected.yaw_gain, tolerance) && close(actual.yaw_offset, expected.yaw_offset, tolerance) &&
           close(actual.pitch_gain, expected.pitch_gain, tolerance) && close(actual.pitch_offset, expected.pitch_offset, tolerance) &&
           close(actual.pitch_to_yaw_gain, expected.pitch_to_yaw_gain, tolerance);
}

bool acquire_grid(GazeCalibrationSequence& sequence, Time start, const GazeCalibration& model,
                  bool use_outliers, bool stuck, CalibrationUpdate& finish) {
    if (!sequence.start(start, extents) || !sequence.measurements().empty()) {
        return false;
    }
    for (std::size_t i = 0; i < calibration_point_count; ++i) {
        const auto info = sequence.status(start);
        const float expected_yaw = (static_cast<float>(i % 3) - 1.0f) * extents.yaw;
        const float expected_pitch = (1.0f - static_cast<float>(i / 3)) * extents.pitch;
        if (info.point != i || info.phase != CalibrationPhase::settling ||
            !close(info.target.yaw, expected_yaw) || !close(info.target.pitch, expected_pitch)) {
            return false;
        }
        const auto settling = sequence.advance(start + 990ms, GazeAngles{-0.9f, 0.9f});
        if (settling.cue != CalibrationCue::none || sequence.status(start + 990ms).samples != 0) {
            return false;
        }

        const float raw_pitch = (info.target.pitch - model.pitch_offset) / model.pitch_gain;
        const float raw_yaw = (info.target.yaw - model.yaw_offset - model.pitch_to_yaw_gain * raw_pitch) / model.yaw_gain;
        auto raw = stuck ? GazeAngles{0.05f, -0.03f} : GazeAngles{raw_yaw, raw_pitch};
        if (use_outliers && i == 5) {
            raw.yaw -= 0.3f;
            raw.pitch += 0.3f;
        }
        double yaw_sum{}, pitch_sum{};
        std::size_t valid_samples{};
        for (int frame = 0; frame <= 200; ++frame) {
            const auto now = start + 1s + 10ms * frame;
            // This stable noise has a mean of zero and a nonzero median.
            const float jitter = frame % 4 == 3 ? 0.012f : -0.004f;
            GazeAngles sample{raw.yaw + jitter, raw.pitch - jitter};
            if (use_outliers && frame % 11 == 0) {
                sample.yaw += 0.12f;
                sample.pitch -= 0.18f;
            } else {
                yaw_sum += sample.yaw;
                pitch_sum += sample.pitch;
                ++valid_samples;
            }
            const auto update = sequence.advance(now, sample);
            if (frame < 200 && update.cue != CalibrationCue::none) {
                return false;
            }
            if (frame == 200) {
                finish = update;
            }
        }
        const auto points = sequence.measurements();
        if (points.size() != i + 1) {
            return false;
        }
        const auto& accepted = points.back();
        const auto count = static_cast<double>(valid_samples);
        if (!close(accepted.target.yaw, expected_yaw) || !close(accepted.target.pitch, expected_pitch) ||
            !close(accepted.average.yaw, static_cast<float>(yaw_sum / count), 0.00001f) ||
            !close(accepted.average.pitch, static_cast<float>(pitch_sum / count), 0.00001f) ||
            accepted.sample_count != valid_samples) {
            return false;
        }
        if (i + 1 == calibration_point_count) {
            break;
        }

        const auto feedback = sequence.status(start + 3s);
        if (finish.cue != CalibrationCue::point_completed || finish.correction ||
            feedback.phase != CalibrationPhase::feedback || feedback.point != i || !sequence.active() ||
            sequence.advance(start + 3249ms, std::nullopt).cue != CalibrationCue::none) {
            return false;
        }
        start += 3250ms;
        if (sequence.advance(start, std::nullopt).cue != CalibrationCue::point_entered) {
            return false;
        }
    }
    return true;
}

bool fit_and_repeat() {
    GazeCalibrationSequence sequence;
    CalibrationUpdate finish;
    constexpr GazeCalibration first{1.14f, -0.07f, 0.92f, 0.045f};
    if (!acquire_grid(sequence, Time{}, first, true, false, finish) ||
        finish.cue != CalibrationCue::completed || !finish.correction ||
        !equivalent(*finish.correction, first) || sequence.active()) {
        return false;
    }
    for (std::size_t i = 0; i < calibration_point_count; ++i) {
        const auto& point = sequence.measurements()[i];
        const bool use = i != 5;
        const auto corrected = finish.correction->apply(point.average);
        if (point.used_for_fit != use ||
            (use && (!close(corrected.yaw, point.target.yaw) || !close(corrected.pitch, point.target.pitch)))) {
            return false;
        }
    }
    const auto center = finish.correction->apply({-first.yaw_offset / first.yaw_gain,
                                                   -first.pitch_offset / first.pitch_gain});
    constexpr GazeCalibration second{0.8f, 0.04f, 1.12f, -0.02f};
    return close(center.yaw, 0) && close(center.pitch, 0) &&
           acquire_grid(sequence, Time{} + 40s, second, false, false, finish) &&
           finish.cue == CalibrationCue::completed && finish.correction &&
           equivalent(*finish.correction, second) && !sequence.active() &&
           std::ranges::all_of(sequence.measurements(), [](const auto& point) { return point.used_for_fit == true; });
}

bool poor_fit_and_invalid_extent() {
    GazeCalibrationSequence sequence;
    CalibrationUpdate finish;
    if (!acquire_grid(sequence, Time{}, {}, false, true, finish) || finish.correction ||
        finish.cue != CalibrationCue::failed ||
        sequence.status(Time{} + 30s).failure != CalibrationFailure::poor_fit ||
        sequence.measurements().size() != calibration_point_count ||
        std::ranges::any_of(sequence.measurements(), [](const auto& point) { return point.used_for_fit.has_value(); })) {
        return false;
    }
    constexpr float nan = std::numeric_limits<float>::quiet_NaN();
    const auto now = Time{} + 40s;
    return !sequence.start(now, {nan, extents.pitch}) &&
           sequence.status(now).failure == CalibrationFailure::invalid_extent;
}

bool pitch_to_yaw_correction() {
    GazeCalibrationSequence sequence;
    CalibrationUpdate finish;
    constexpr GazeCalibration model{1.09f, -0.057f, 0.91f, 0.034f, 0.061f};
    if (!acquire_grid(sequence, Time{}, model, false, false, finish) ||
        finish.cue != CalibrationCue::completed || !finish.correction ||
        !equivalent(*finish.correction, model)) {
        return false;
    }
    const auto left = finish.correction->apply({-0.12f, 0.18f});
    const auto right = finish.correction->apply({0.14f, 0.18f});
    const auto expected_yaw = model.yaw_gain * -0.12f + model.pitch_to_yaw_gain * 0.18f + model.yaw_offset;
    const auto expected_pitch = model.pitch_gain * 0.18f + model.pitch_offset;
    if (!close(left.yaw, expected_yaw) || !close(left.pitch, expected_pitch) || !close(left.pitch, right.pitch)) {
        return false;
    }

    constexpr GazeCalibration outside_bound{1.04f, 0.02f, 1.0f, 0.035f, 0.14f};
    // With pitch omitted, observed yaw variance includes its cross-axis contribution.
    constexpr float pitch_component = outside_bound.pitch_to_yaw_gain * extents.pitch / outside_bound.pitch_gain;
    constexpr float yaw_variance = extents.yaw * extents.yaw;
    constexpr float independent_gain = outside_bound.yaw_gain * yaw_variance /
                                       (yaw_variance + pitch_component * pitch_component);
    constexpr float mean_raw_pitch = -outside_bound.pitch_offset / outside_bound.pitch_gain;
    constexpr float mean_raw_yaw = (-outside_bound.yaw_offset - outside_bound.pitch_to_yaw_gain * mean_raw_pitch) /
                                   outside_bound.yaw_gain;
    return acquire_grid(sequence, Time{} + 40s, outside_bound, false, false, finish) &&
           finish.cue == CalibrationCue::completed && finish.correction &&
           finish.correction->pitch_to_yaw_gain == 0.0f &&
           close(finish.correction->yaw_gain, independent_gain) &&
           close(finish.correction->yaw_offset, -independent_gain * mean_raw_yaw) &&
           close(finish.correction->pitch_gain, outside_bound.pitch_gain) &&
           close(finish.correction->pitch_offset, outside_bound.pitch_offset);
}

bool retries_unstable_or_uncovered_points() {
    GazeCalibrationSequence sequence;
    const Time start{};
    constexpr GazeAngles fixation{0.03f, 0.04f};
    if (!sequence.start(start, extents)) {
        return false;
    }
    // More than the minimum number of samples still cannot fill a long gap.
    for (int frame = 0; frame < 200; ++frame) {
        const auto sample = frame >= 70 && frame < 92 ? std::nullopt : std::optional{fixation};
        if (sequence.advance(start + 1s + 10ms * frame, sample).cue != CalibrationCue::none) {
            return false;
        }
    }
    const auto dropped = sequence.advance(start + 3s, fixation);
    if (dropped.cue != CalibrationCue::point_retried || dropped.correction || sequence.status(start + 3s).point != 0) {
        return false;
    }

    // Both ends of this slow drift are inside the outlier band around the median.
    for (int frame = 0; frame < 200; ++frame) {
        const GazeAngles drifting{fixation.yaw + 0.00025f * static_cast<float>(frame), fixation.pitch};
        if (sequence.advance(start + 4s + 10ms * frame, drifting).cue != CalibrationCue::none) {
            return false;
        }
    }
    const auto drifted = sequence.advance(start + 6s, GazeAngles{0.08f, fixation.pitch});
    if (drifted.cue != CalibrationCue::point_retried || drifted.correction || sequence.status(start + 6s).point != 0) {
        return false;
    }

    // A short blink is tolerable when valid readings cover the rest of the window.
    for (int frame = 0; frame < 200; ++frame) {
        const auto sample = frame >= 70 && frame < 80 ? std::nullopt : std::optional{fixation};
        if (sequence.advance(start + 7s + 10ms * frame, sample).cue != CalibrationCue::none) {
            return false;
        }
    }
    const auto accepted = sequence.advance(start + 9s + 5ms, GazeAngles{0.9f, 0.9f});
    sequence.cancel();
    const auto points = sequence.measurements();
    return accepted.cue == CalibrationCue::point_completed && !accepted.correction &&
           sequence.status(start + 9s).phase == CalibrationPhase::cancelled &&
           points.size() == 1 && !points[0].used_for_fit.has_value() &&
           close(points[0].target.yaw, -extents.yaw) && close(points[0].target.pitch, extents.pitch) &&
           close(points[0].average.yaw, fixation.yaw) && close(points[0].average.pitch, fixation.pitch);
}

bool retries_and_restarts_are_bounded() {
    GazeCalibrationSequence sequence;
    constexpr GazeAngles fixation{0.03f, 0.04f};
    const Time start{};
    if (!sequence.start(start, extents)) {
        return false;
    }
    // Many short dropouts can still leave enough samples and no individually long gap.
    for (int frame = 0; frame < 200; ++frame) {
        const auto sample = frame % 3 == 0 ? std::optional{fixation} : std::nullopt;
        sequence.advance(start + 1s + 10ms * frame, sample);
    }
    if (sequence.advance(start + 3s, fixation).cue != CalibrationCue::point_retried ||
        sequence.advance(start + 6s, std::nullopt).cue != CalibrationCue::point_retried ||
        sequence.advance(start + 9s, std::nullopt).cue != CalibrationCue::failed ||
        sequence.status(start + 9s).failure != CalibrationFailure::timeout || sequence.active()) {
        return false;
    }
    const auto restarted = start + 20s;
    if (!sequence.start(restarted, extents)) {
        return false;
    }
    for (int frame = 0; frame < 9; ++frame) {
        sequence.advance(restarted + 1s + 25ms * frame, fixation);
    }
    if (sequence.status(restarted + 1250ms).samples != 9) {
        return false;
    }
    sequence.restart_point(restarted + 1250ms);
    if (sequence.status(restarted + 1500ms).phase != CalibrationPhase::settling ||
        sequence.status(restarted + 1500ms).samples || sequence.status(restarted + 1500ms).point != 0) {
        return false;
    }
    sequence.restart_point(restarted + 9s);
    if (sequence.advance(restarted + 10s, std::nullopt).cue != CalibrationCue::failed ||
        sequence.status(restarted + 10s).failure != CalibrationFailure::timeout || sequence.active()) {
        return false;
    }
    sequence.start(restarted + 11s, extents);
    sequence.cancel();
    return !sequence.active() && sequence.status(restarted + 11s).phase == CalibrationPhase::cancelled;
}

struct Fixture {
    std::filesystem::path directory =
        std::filesystem::current_path() / (L"dcs-eyes-calibration-test-" + std::to_wstring(GetCurrentProcessId()));
    std::filesystem::path settings = directory / L"dcs-eyes.ini";
    std::filesystem::path legacy = directory / L"dcs-eyes-calibration.ini";
    std::filesystem::path corrupt = directory / L"incomplete.ini";
    bool created = std::filesystem::create_directory(directory);

    ~Fixture() {
        if (created) {
            std::error_code error;
            std::filesystem::remove(settings, error);
            std::filesystem::remove(legacy, error);
            std::filesystem::remove(corrupt, error);
            std::filesystem::remove(directory, error);
        }
    }
};

void write_bytes(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream(path, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string read_bytes(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

constexpr std::string_view legacy_ini = "[ Calibration ] ; original fit\nversion=1\nYawGAIN=+1.14\n"
                                        "YawOffsetRadians=-0.07\nPitchGain=+0.92\nPitchOffsetRadians=0.045\n";

bool atomic_persistence() {
    const Fixture fixture;
    constexpr GazeCalibration first{1.14f, -0.07f, 0.92f, 0.045f};
    constexpr GazeCalibration second{0.8f, 0.04f, 1.12f, -0.02f, -0.041f};
    if (!fixture.created || load_gaze_calibration(fixture.settings) ||
        !save_gaze_calibration(fixture.settings, first)) {
        return false;
    }

    const HANDLE locked = CreateFileW(fixture.settings.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (locked == INVALID_HANDLE_VALUE) {
        return false;
    }
    const bool modified_while_locked = save_gaze_calibration(fixture.settings, second);
    CloseHandle(locked);
    const auto retained = load_gaze_calibration(fixture.settings);
    if (modified_while_locked || !retained || !equivalent(*retained, first, 0.0f) ||
        !save_gaze_calibration(fixture.settings, second) ||
        save_gaze_calibration(fixture.settings, {-1, 0, 1, 0})) {
        return false;
    }
    const auto replaced = load_gaze_calibration(fixture.settings);
    std::ofstream(fixture.corrupt) << legacy_ini;
    const auto legacy = load_gaze_calibration(fixture.corrupt);
    if (!legacy || !equivalent(*legacy, first, 0.0f)) {
        return false;
    }
    std::ofstream(fixture.corrupt) << legacy_ini << "PitchToYawGain=0.2\n";
    if (load_gaze_calibration(fixture.corrupt)) {
        return false;
    }
    std::ofstream(fixture.corrupt) << "[Calibration]\nVersion=1\nYawGain=1\n";
    const auto files = std::distance(std::filesystem::directory_iterator(fixture.directory),
                                     std::filesystem::directory_iterator{});
    return replaced && equivalent(*replaced, second, 0.0f) && !load_gaze_calibration(fixture.corrupt) && files == 2;
}

bool shared_settings_preservation() {
    const Fixture fixture;
    constexpr GazeCalibration fit{0.8f, 0.04f, 1.12f, -0.02f, -0.041f};
    constexpr std::string_view before = "[Bindings]\r\nToggleKey=Ctrl+F8\r\n\r\n[cALIBRATION] ; preserve header\r\n";
    constexpr std::string_view old_fit = "VERSION=1\r\nyawgain=not-a-number\r\nYawGain=1.0\r\n";
    constexpr std::string_view after = "\r\n[Other]\nOpaqueField=stay\n\n[Gaze]\r\nSmoothMilliseconds=20";
    if (!fixture.created) {
        return false;
    }
    for (const int layout : {0, 1, 2, 3}) {
        const auto encode = [layout](std::string_view text) {
            if (layout < 2) {
                return std::string(text);
            }
            std::string encoded;
            for (const auto character : text) {
                encoded.push_back(layout == 2 ? character : '\0');
                encoded.push_back(layout == 2 ? '\0' : character);
            }
            return encoded;
        };
        const std::array<std::string_view, 4> boms{"", "\xef\xbb\xbf", "\xff\xfe", "\xfe\xff"};
        const auto prefix = std::string(boms[layout]) + encode(before);
        auto suffix = encode("; keep ");
        if (layout < 2) {
            suffix += layout == 0 ? "\xe9" : "\xe4\xb8\xad";
        } else {
            suffix += layout == 2 ? "\x2d\x4e" : "\x4e\x2d";
        }
        suffix += encode("\r\nFutureSetting=preserved");
        suffix += encode(after);
        write_bytes(fixture.settings, prefix + encode(old_fit) + suffix);
        const auto config = read_ini(fixture.settings);
        if (!config || config->get("bindings", "togglekey") != "Ctrl+F8" ||
            config->get("Gaze", "SmoothMilliseconds") != "20") {
            return false;
        }
        if (load_saved_gaze_calibration(fixture.settings) || !save_gaze_calibration(fixture.settings, fit)) {
            return false;
        }
        const auto saved = read_bytes(fixture.settings);
        const auto parsed = load_saved_gaze_calibration(fixture.settings);
        if (!saved.starts_with(prefix) || !saved.ends_with(suffix) || !parsed || !equivalent(*parsed, fit, 0.0f)) {
            return false;
        }
    }
    return true;
}

bool startup_migration() {
    const Fixture fixture;
    constexpr GazeCalibration legacy_fit{1.14f, -0.07f, 0.92f, 0.045f};
    constexpr GazeCalibration explicit_fit{0.8f, 0.04f, 1.12f, -0.02f, -0.041f};
    constexpr std::string_view settings = "[Bindings]\nToggleKey=Ctrl+F9\n\n[Gaze]\nSmoothMilliseconds=20";
    if (!fixture.created) {
        return false;
    }
    write_bytes(fixture.settings, settings);
    write_bytes(fixture.legacy, legacy_ini);
    const auto fallback = load_saved_gaze_calibration(fixture.settings);
    if (!fallback || !equivalent(*fallback, legacy_fit, 0.0f) || read_bytes(fixture.settings) != settings) {
        return false;
    }
    const auto migrated = load_saved_gaze_calibration(fixture.settings, true);
    const auto stored = load_gaze_calibration(fixture.settings);
    if (!migrated || !stored || !equivalent(*migrated, legacy_fit, 0.0f) || !equivalent(*stored, legacy_fit, 0.0f) ||
        !read_bytes(fixture.settings).starts_with(settings) || read_bytes(fixture.legacy) != legacy_ini ||
        !save_gaze_calibration(fixture.settings, explicit_fit)) {
        return false;
    }
    const auto preferred = load_saved_gaze_calibration(fixture.settings, true);
    if (!preferred || !equivalent(*preferred, explicit_fit, 0.0f)) {
        return false;
    }

    const std::string invalid = std::string(settings) + "\n\n[cAlIbRaTiOn] ; blocked\nVersion=1\nYawGain=+9\n";
    write_bytes(fixture.settings, invalid);
    return !load_saved_gaze_calibration(fixture.settings, true) && read_bytes(fixture.settings) == invalid &&
           read_bytes(fixture.legacy) == legacy_ini;
}

bool coordinated_writer() {
    const Fixture fixture;
    if (!fixture.created) {
        return false;
    }

    const HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\DcsEyes.Settings");
    if (!mutex) {
        return false;
    }
    const auto acquired = WaitForSingleObject(mutex, 2000);
    if (acquired != WAIT_OBJECT_0 && acquired != WAIT_ABANDONED) {
        CloseHandle(mutex);
        return false;
    }
    constexpr GazeCalibration fit{0.8f, 0.04f, 1.12f, -0.02f, -0.041f};
    constexpr auto edited = "[Gaze]\nSmoothMilliseconds=88\n";
    write_bytes(fixture.settings, "[Gaze]\nSmoothMilliseconds=22\n");
    bool result{};
    std::thread writer([&] { result = save_gaze_calibration(fixture.settings, fit); });
    Sleep(30);
    write_bytes(fixture.settings, edited);
    ReleaseMutex(mutex);
    writer.join();
    const auto saved = load_saved_gaze_calibration(fixture.settings);
    if (!result || !saved || !equivalent(*saved, fit, 0.0f) || !read_bytes(fixture.settings).starts_with(edited)) {
        CloseHandle(mutex);
        return false;
    }

    // Exiting a thread while owning the mutex leaves it abandoned while this handle stays open.
    DWORD abandoned_owner{};
    std::thread abandoned([&] { abandoned_owner = WaitForSingleObject(mutex, 2000); });
    abandoned.join();
    const bool recovered = save_gaze_calibration(fixture.settings, fit);
    CloseHandle(mutex);
    return (abandoned_owner == WAIT_OBJECT_0 || abandoned_owner == WAIT_ABANDONED) && recovered;
}

} // namespace

int main() {
    if (!fit_and_repeat()) {
        std::cerr << "Nine-point calibration did not recover the affine model\n";
        return 1;
    }
    if (!poor_fit_and_invalid_extent()) {
        std::cerr << "A poor fit or invalid extent was accepted\n";
        return 1;
    }
    if (!pitch_to_yaw_correction()) {
        std::cerr << "Calibration did not fit or bound pitch-to-yaw correction\n";
        return 1;
    }
    if (!retries_unstable_or_uncovered_points()) {
        std::cerr << "Calibration did not retry incomplete or drifting fixation samples\n";
        return 1;
    }
    if (!retries_and_restarts_are_bounded()) {
        std::cerr << "Calibration retries exceeded their bounds\n";
        return 1;
    }
    if (!atomic_persistence()) {
        std::cerr << "Calibration persistence did not preserve or replace the correction atomically\n";
        return 1;
    }
    if (!shared_settings_preservation() || !startup_migration() || !coordinated_writer()) {
        std::cerr << "Shared settings preservation, calibration migration, or writer coordination failed\n";
        return 1;
    }
}
