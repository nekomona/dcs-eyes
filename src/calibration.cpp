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
#include <atomic>
#include <charconv>
#include <cmath>
#include <limits>
#include <locale>
#include <numbers>
#include <span>
#include <sstream>
#include <string>
#include <string_view>

namespace dcs_eyes {
namespace {

using namespace std::chrono_literals;
constexpr auto settling_time = 1s;
constexpr auto sampling_time = 2000ms;
constexpr auto attempt_time = settling_time + sampling_time;
constexpr auto feedback_time = 250ms;
constexpr auto point_timeout = 10s;
constexpr auto minimum_sample_interval = 5ms;
constexpr auto maximum_boundary_gap = 100ms;
constexpr auto maximum_sample_gap = 150ms;
constexpr unsigned maximum_retries = 2;
constexpr std::size_t minimum_samples = 30;
constexpr std::size_t minimum_fit_points = 7;
constexpr float minimum_extent = 0.06f;
constexpr float maximum_extent = 0.85f;
constexpr float minimum_gain = 0.4f;
constexpr float maximum_gain = 2.5f;
constexpr float maximum_offset = 0.45f;
constexpr float maximum_pitch_to_yaw_gain = 0.10f;
constexpr float fixation_tolerance = 0.035f;
constexpr float drift_tolerance = 0.028f;
constexpr float maximum_fit_error = 0.025f;

constexpr std::array<std::string_view, 6> calibration_keys{
    "Version", "YawGain", "YawOffsetRadians", "PitchGain", "PitchOffsetRadians", "PitchToYawGain",
};

struct AxisFit {
    float gain;
    float offset;
    float pitch_to_yaw_gain{};
};

struct AngleMean {
    void add(GazeAngles angles) noexcept {
        yaw += angles.yaw;
        pitch += angles.pitch;
        ++count;
    }

    GazeAngles value() const noexcept {
        const auto scale = 1.0 / static_cast<double>(count);
        return {static_cast<float>(yaw * scale), static_cast<float>(pitch * scale)};
    }

    double yaw{};
    double pitch{};
    std::size_t count{};
};

using Grid = std::array<CalibrationMeasurement, calibration_point_count>;
using Inliers = std::array<bool, calibration_point_count>;

bool valid_gain(float gain) noexcept {
    return std::isfinite(gain) && gain >= minimum_gain && gain <= maximum_gain;
}

bool valid_offset(float offset) noexcept {
    return std::isfinite(offset) && std::abs(offset) <= maximum_offset;
}

bool valid_pitch_to_yaw_gain(float gain) noexcept {
    return std::isfinite(gain) && std::abs(gain) <= maximum_pitch_to_yaw_gain;
}

bool valid_calibration(const GazeCalibration& correction) noexcept {
    return valid_gain(correction.yaw_gain) && valid_gain(correction.pitch_gain) &&
           valid_offset(correction.yaw_offset) && valid_offset(correction.pitch_offset) &&
           valid_pitch_to_yaw_gain(correction.pitch_to_yaw_gain);
}

bool valid_angles(GazeAngles angles) noexcept {
    constexpr float right_angle = std::numbers::pi_v<float> / 2.0f;
    return std::isfinite(angles.yaw) && std::isfinite(angles.pitch) &&
           std::abs(angles.yaw) < right_angle && std::abs(angles.pitch) < right_angle;
}

float median(std::span<float> values) noexcept {
    const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
    std::nth_element(values.begin(), middle, values.end());
    return values.size() % 2 ? *middle : (*std::max_element(values.begin(), middle) + *middle) / 2.0f;
}

std::optional<AxisFit> estimate_axis(const Grid& points, float GazeAngles::*axis) noexcept {
    // Point pairs with different target angles provide candidate slopes.
    constexpr std::size_t pairs = calibration_point_count * (calibration_point_count - 1) / 2;
    std::array<float, pairs> slopes{};
    std::size_t count{};
    for (std::size_t i = 0; i < calibration_point_count; ++i) {
        for (std::size_t j = i + 1; j < calibration_point_count; ++j) {
            const float dx = points[j].average.*axis - points[i].average.*axis;
            const float dy = points[j].target.*axis - points[i].target.*axis;
            if (std::abs(dx) > 0.001f && dy != 0.0f) {
                const float gain = dy / dx;
                if (valid_gain(gain)) {
                    slopes[count++] = gain;
                }
            }
        }
    }
    if (!count) {
        return std::nullopt;
    }
    const float gain = median({slopes.data(), count});
    std::array<float, calibration_point_count> offsets{};
    for (std::size_t i = 0; i < calibration_point_count; ++i) {
        offsets[i] = points[i].target.*axis - gain * points[i].average.*axis;
    }
    return AxisFit{gain, median(offsets)};
}

std::optional<AxisFit> fit_axis(const Grid& points, const Inliers& inliers, float GazeAngles::*axis) noexcept {
    double x_sum{}, y_sum{};
    std::size_t count{};
    for (std::size_t i = 0; i < calibration_point_count; ++i) {
        if (inliers[i]) {
            x_sum += points[i].average.*axis;
            y_sum += points[i].target.*axis;
            ++count;
        }
    }
    if (count < minimum_fit_points) {
        return std::nullopt;
    }
    const auto n = static_cast<double>(count);
    const double x_mean = x_sum / n;
    const double y_mean = y_sum / n;
    double covariance{}, variance{};
    for (std::size_t i = 0; i < calibration_point_count; ++i) {
        if (inliers[i]) {
            const double x = points[i].average.*axis - x_mean;
            const double y = points[i].target.*axis - y_mean;
            covariance += x * y;
            variance += x * x;
        }
    }
    if (variance <= 0.001) {
        return std::nullopt;
    }
    const auto gain = static_cast<float>(covariance / variance);
    const auto offset = static_cast<float>(y_mean - gain * x_mean);
    if (!valid_gain(gain) || !valid_offset(offset)) {
        return std::nullopt;
    }
    double error_sq{};
    for (std::size_t i = 0; i < calibration_point_count; ++i) {
        if (inliers[i]) {
            const double correction = static_cast<double>(gain) * points[i].average.*axis + offset;
            const double error = correction - points[i].target.*axis;
            error_sq += error * error;
        }
    }
    if (error_sq / n > maximum_fit_error * maximum_fit_error) {
        return std::nullopt;
    }
    return AxisFit{gain, offset};
}

AxisFit refine_yaw_with_pitch(const Grid& points, const Inliers& inliers, AxisFit independent) noexcept {
    double yaw_sum{}, pitch_sum{}, target_sum{};
    std::size_t count{};
    for (std::size_t i = 0; i < points.size(); ++i) {
        if (inliers[i]) {
            yaw_sum += points[i].average.yaw;
            pitch_sum += points[i].average.pitch;
            target_sum += points[i].target.yaw;
            ++count;
        }
    }
    const auto n = static_cast<double>(count);
    const double mean_yaw = yaw_sum / n;
    const double mean_pitch = pitch_sum / n;
    const double mean_target = target_sum / n;
    double yy{}, pp{}, yp{}, yt{}, pt{};
    for (std::size_t i = 0; i < points.size(); ++i) {
        if (inliers[i]) {
            const double yaw = points[i].average.yaw - mean_yaw;
            const double pitch = points[i].average.pitch - mean_pitch;
            const double target = points[i].target.yaw - mean_target;
            yy += yaw * yaw;
            pp += pitch * pitch;
            yp += yaw * pitch;
            yt += yaw * target;
            pt += pitch * target;
        }
    }
    // Near-collinear measurements cannot identify how much motion each axis contributes.
    const double determinant = yy * pp - yp * yp;
    if (yy <= 0.001 || pp <= 0.001 || determinant <= 0.01 * yy * pp) {
        return independent;
    }
    const auto gain = static_cast<float>((pp * yt - yp * pt) / determinant);
    const auto pitch_gain = static_cast<float>((yy * pt - yp * yt) / determinant);
    const auto offset = static_cast<float>(mean_target - gain * mean_yaw - pitch_gain * mean_pitch);
    if (!valid_gain(gain) || !valid_offset(offset) || !valid_pitch_to_yaw_gain(pitch_gain)) {
        return independent;
    }
    double error_sq{}, independent_error_sq{};
    for (std::size_t i = 0; i < points.size(); ++i) {
        if (inliers[i]) {
            const double yaw = points[i].average.yaw;
            const double pitch = points[i].average.pitch;
            const double target = points[i].target.yaw;
            const double error = gain * yaw + pitch_gain * pitch + offset - target;
            const double independent_error = independent.gain * yaw + independent.offset - target;
            error_sq += error * error;
            independent_error_sq += independent_error * independent_error;
        }
    }
    if (error_sq > independent_error_sq || error_sq / n > maximum_fit_error * maximum_fit_error) {
        return independent;
    }
    return {gain, offset, pitch_gain};
}

std::optional<GazeCalibration> fit_calibration(Grid& points) noexcept {
    const auto yaw = estimate_axis(points, &GazeAngles::yaw);
    const auto pitch = estimate_axis(points, &GazeAngles::pitch);
    if (!yaw || !pitch) {
        return std::nullopt;
    }

    Inliers inliers{};
    for (std::size_t i = 0; i < calibration_point_count; ++i) {
        const auto& target = points[i].target;
        const auto& average = points[i].average;
        inliers[i] = std::abs(yaw->gain * average.yaw + yaw->offset - target.yaw) <= fixation_tolerance &&
                     std::abs(pitch->gain * average.pitch + pitch->offset - target.pitch) <= fixation_tolerance;
    }
    const auto refined_yaw = fit_axis(points, inliers, &GazeAngles::yaw);
    const auto refined_pitch = fit_axis(points, inliers, &GazeAngles::pitch);
    if (!refined_yaw || !refined_pitch) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < calibration_point_count; ++i) {
        points[i].used_for_fit = inliers[i];
    }
    const auto coupled_yaw = refine_yaw_with_pitch(points, inliers, *refined_yaw);
    return GazeCalibration{coupled_yaw.gain, coupled_yaw.offset, refined_pitch->gain, refined_pitch->offset,
                           coupled_yaw.pitch_to_yaw_gain};
}

std::size_t calibration_key(std::string_view line, std::size_t equal) noexcept {
    if (equal == line.npos) {
        return calibration_keys.size();
    }
    const auto name = trim(line.substr(0, equal));
    const auto found = std::ranges::find_if(calibration_keys, [name](auto key) { return ini_equals(name, key); });
    return static_cast<std::size_t>(found - calibration_keys.begin());
}

struct CalibrationRead {
    bool found{};
    std::optional<GazeCalibration> correction;
};

CalibrationRead read_correction(std::string_view text) noexcept {
    CalibrationRead result;
    bool in_calibration{};
    std::array<std::optional<std::string_view>, calibration_keys.size()> fields{};
    for (std::size_t offset = 0; offset < text.size();) {
        const auto [begin, text_end, end] = ini_line(text, offset);
        const auto line = text.substr(begin, text_end - begin);
        offset = end;
        if (const auto header = ini_header(line)) {
            in_calibration = ini_equals(*header, "Calibration");
            result.found = result.found || in_calibration;
        } else if (in_calibration) {
            const auto equal = line.find('=');
            const auto field = calibration_key(line, equal);
            if (field == fields.size()) {
                continue;
            }
            if (fields[field]) {
                return result;
            }
            auto value = line.substr(equal + 1);
            value = trim(value.substr(0, value.find_first_of(";#")));
            if (value.size() >= 2 && (value.front() == '\'' || value.front() == '"') && value.back() == value.front()) {
                value = value.substr(1, value.size() - 2);
            }
            fields[field] = value;
        }
    }
    if (fields[0] != "1" || std::ranges::any_of(fields.begin(), fields.end() - 1, [](const auto& v) { return !v; })) {
        return result;
    }
    std::array<float, calibration_keys.size() - 1> numbers{};
    for (std::size_t field = 1; field < fields.size() && fields[field]; ++field) {
        auto value = *fields[field];
        if (value.starts_with('+')) {
            value.remove_prefix(1);
            if (value.starts_with('-')) {
                return result;
            }
        }
        if (value.empty()) {
            return result;
        }
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), numbers[field - 1]);
        if (error != std::errc{} || end != value.data() + value.size()) {
            return result;
        }
    }
    const GazeCalibration correction{numbers[0], numbers[1], numbers[2], numbers[3], numbers[4]};
    if (valid_calibration(correction)) {
        result.correction = correction;
    }
    return result;
}

class SettingsLock {
public:
    SettingsLock() noexcept : handle_(CreateMutexW(nullptr, FALSE, L"Local\\DcsEyes.Settings")) {
        if (handle_) {
            const auto result = WaitForSingleObject(handle_, 2000);
            acquired_ = result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
        }
    }

    ~SettingsLock() {
        if (acquired_) {
            ReleaseMutex(handle_);
        }
        if (handle_) {
            CloseHandle(handle_);
        }
    }

    SettingsLock(const SettingsLock&) = delete;
    SettingsLock& operator=(const SettingsLock&) = delete;
    explicit operator bool() const noexcept { return acquired_; }

private:
    HANDLE handle_;
    bool acquired_{};
};

std::string updated_calibration(const IniDocument& document, const GazeCalibration& correction) {
    const auto text = document.text();
    const auto first_line = ini_line(text, 0);
    const auto newline = first_line.text_end == first_line.end ? "\r\n" :
        text.substr(first_line.text_end, first_line.end - first_line.text_end);
    std::ostringstream values;
    values.imbue(std::locale::classic());
    values.precision(std::numeric_limits<float>::max_digits10);
    values << "Version=1" << newline;
    const std::array numbers{correction.yaw_gain, correction.yaw_offset, correction.pitch_gain,
                             correction.pitch_offset, correction.pitch_to_yaw_gain};
    for (std::size_t i = 0; i < numbers.size(); ++i) {
        values << calibration_keys[i + 1] << '=' << numbers[i] << newline;
    }
    if (!values) {
        return {};
    }

    const auto entries = values.str();
    bool in_calibration{}, written{};
    std::string output(document.bytes, 0, document.bom);
    for (std::size_t offset = 0; offset < text.size();) {
        const auto [begin, text_end, end] = ini_line(text, offset);
        const auto line = text.substr(begin, text_end - begin);
        offset = end;
        if (const auto header = ini_header(line)) {
            in_calibration = ini_equals(*header, "Calibration");
            output += document.original(begin, end);
            if (in_calibration && !written) {
                if (text_end == end) {
                    document.append_ascii(output, newline);
                }
                document.append_ascii(output, entries);
                written = true;
            }
        } else if (!in_calibration || calibration_key(line, line.find('=')) == calibration_keys.size()) {
            output += document.original(begin, end);
        }
    }
    if (!written) {
        if (!text.empty()) {
            if (!text.ends_with('\r') && !text.ends_with('\n')) {
                document.append_ascii(output, newline);
            }
            document.append_ascii(output, newline);
        }
        document.append_ascii(output, "[Calibration]");
        document.append_ascii(output, newline);
        document.append_ascii(output, entries);
    }
    return output;
}

bool replace_ini(const std::filesystem::path& path, const std::string& content) {
    if (content.empty() || content.size() > std::numeric_limits<DWORD>::max()) {
        return false;
    }
    static std::atomic<unsigned> sequence{};
    std::filesystem::path temporary;
    HANDLE file = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 8 && file == INVALID_HANDLE_VALUE; ++attempt) {
        temporary = path;
        temporary += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(++sequence);
        file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_EXISTS) {
            return false;
        }
    }
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    const auto length = static_cast<DWORD>(content.size());
    DWORD written{};
    const bool flushed = WriteFile(file, content.data(), length, &written, nullptr) &&
                         written == length && FlushFileBuffers(file);
    const bool closed = CloseHandle(file) != 0;
    if (flushed && closed && MoveFileExW(temporary.c_str(), path.c_str(),
                                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return true;
    }
    DeleteFileW(temporary.c_str());
    return false;
}

} // namespace

GazeAngles GazeCalibration::apply(GazeAngles raw) const noexcept {
    return {std::fma(raw.pitch, pitch_to_yaw_gain, std::fma(raw.yaw, yaw_gain, yaw_offset)),
            std::fma(raw.pitch, pitch_gain, pitch_offset)};
}

bool GazeCalibrationSequence::start(Time now, GazeAngles extents) noexcept {
    measurement_count_ = 0;
    if (!valid_angles(extents) || extents.yaw < minimum_extent || extents.pitch < minimum_extent ||
        extents.yaw > maximum_extent || extents.pitch > maximum_extent) {
        phase_ = CalibrationPhase::failed;
        failure_ = CalibrationFailure::invalid_extent;
        extents_ = {};
        point_ = sample_count_ = 0;
        return false;
    }
    extents_ = extents;
    failure_ = CalibrationFailure::none;
    point_ = 0;
    last_update_ = now;
    begin_point(now);
    return true;
}

void GazeCalibrationSequence::begin_point(Time now) noexcept {
    point_started_ = now;
    point_deadline_ = now + point_timeout;
    sample_count_ = sampling_ticks_ = 0;
    retries_ = 0;
    phase_ = CalibrationPhase::settling;
}

void GazeCalibrationSequence::restart_point(Time now) noexcept {
    if ((phase_ == CalibrationPhase::settling || phase_ == CalibrationPhase::sampling) && now >= last_update_) {
        // Drawing delays reset fixation collection, while the original point deadline still applies.
        point_started_ = last_update_ = now;
        sample_count_ = sampling_ticks_ = 0;
        phase_ = CalibrationPhase::settling;
    }
}

GazeAngles GazeCalibrationSequence::target(std::size_t index) const noexcept {
    return {(static_cast<float>(index % 3) - 1.0f) * extents_.yaw,
            (1.0f - static_cast<float>(index / 3)) * extents_.pitch};
}

bool GazeCalibrationSequence::active() const noexcept {
    return phase_ == CalibrationPhase::settling || phase_ == CalibrationPhase::sampling ||
           phase_ == CalibrationPhase::feedback;
}

void GazeCalibrationSequence::cancel() noexcept {
    if (active()) {
        phase_ = CalibrationPhase::cancelled;
        sample_count_ = 0;
    }
}

CalibrationStatus GazeCalibrationSequence::status(Time now) const noexcept {
    float progress = phase_ == CalibrationPhase::complete || phase_ == CalibrationPhase::feedback ? 1.0f : 0.0f;
    const auto seconds = [](auto duration) { return std::chrono::duration<float>(duration).count(); };
    if (phase_ == CalibrationPhase::settling) {
        progress = std::clamp(seconds(now - point_started_) / seconds(settling_time), 0.0f, 1.0f);
    } else if (phase_ == CalibrationPhase::sampling) {
        const float elapsed = seconds(now - point_started_ - settling_time) / seconds(sampling_time);
        const float samples = static_cast<float>(sample_count_) / static_cast<float>(minimum_samples);
        progress = std::clamp(std::min(elapsed, samples), 0.0f, 1.0f);
    }
    return {phase_, point_, target(point_), progress, sample_count_, failure_};
}

std::span<const CalibrationMeasurement> GazeCalibrationSequence::measurements() const noexcept {
    return {measurements_.data(), measurement_count_};
}

std::optional<CalibrationMeasurement> GazeCalibrationSequence::point_estimate() const noexcept {
    if (sample_count_ < minimum_samples) {
        return std::nullopt;
    }
    std::array<float, sample_capacity> yaw{};
    std::array<float, sample_capacity> pitch{};
    for (std::size_t i = 0; i < sample_count_; ++i) {
        const auto& sample = samples_[i];
        yaw[i] = sample.angles.yaw;
        pitch[i] = sample.angles.pitch;
    }
    const GazeAngles center{median({yaw.data(), sample_count_}), median({pitch.data(), sample_count_})};

    const auto start = point_started_ + settling_time;
    const auto end = start + sampling_time;
    auto last = start;
    AngleMean all, early, late;
    for (std::size_t i = 0; i < sample_count_; ++i) {
        const auto& sample = samples_[i];
        if (std::abs(sample.angles.yaw - center.yaw) <= fixation_tolerance &&
            std::abs(sample.angles.pitch - center.pitch) <= fixation_tolerance) {
            const auto gap_limit = all.count ? maximum_sample_gap : maximum_boundary_gap;
            if (sample.time - last > gap_limit) {
                return std::nullopt;
            }
            last = sample.time;
            all.add(sample.angles);
            if (sample.time <= start + sampling_time / 4) {
                early.add(sample.angles);
            } else if (sample.time >= end - sampling_time / 4) {
                late.add(sample.angles);
            }
        }
    }
    if (all.count < minimum_samples || all.count * 10 < sample_count_ * 9 || all.count * 5 < sampling_ticks_ * 4 ||
        end - last > maximum_boundary_gap || !early.count || !late.count) {
        return std::nullopt;
    }
    const auto first_quarter = early.value();
    const auto last_quarter = late.value();
    if (std::abs(first_quarter.yaw - last_quarter.yaw) > drift_tolerance ||
        std::abs(first_quarter.pitch - last_quarter.pitch) > drift_tolerance) {
        return std::nullopt;
    }
    return CalibrationMeasurement{target(point_), all.value(), all.count, std::nullopt};
}

CalibrationUpdate GazeCalibrationSequence::advance(Time now, std::optional<GazeAngles> raw) noexcept {
    if (!active() || now < last_update_) {
        return {};
    }
    last_update_ = now;
    const auto elapsed = now - point_started_;
    if (phase_ == CalibrationPhase::feedback) {
        if (elapsed < feedback_time) {
            return {};
        }
        ++point_;
        begin_point(now);
        return {CalibrationCue::point_entered, std::nullopt};
    }
    if (now >= point_deadline_) {
        phase_ = CalibrationPhase::failed;
        failure_ = CalibrationFailure::timeout;
        return {CalibrationCue::failed, std::nullopt};
    }
    if (elapsed < settling_time) {
        return {};
    }

    phase_ = CalibrationPhase::sampling;
    if (elapsed <= attempt_time && (!sampling_ticks_ || now - last_sampling_tick_ >= minimum_sample_interval)) {
        last_sampling_tick_ = now;
        ++sampling_ticks_;
        if (sample_count_ < sample_capacity && raw && valid_angles(*raw)) {
            samples_[sample_count_++] = {now, *raw};
        }
    }
    if (elapsed < attempt_time) {
        return {};
    }
    const auto estimate = point_estimate();
    if (!estimate) {
        if (retries_ < maximum_retries && now + attempt_time < point_deadline_) {
            ++retries_;
            restart_point(now);
            return {CalibrationCue::point_retried, std::nullopt};
        }
        phase_ = CalibrationPhase::failed;
        failure_ = CalibrationFailure::timeout;
        return {CalibrationCue::failed, std::nullopt};
    }
    measurements_[measurement_count_++] = *estimate;
    if (point_ + 1 < calibration_point_count) {
        point_started_ = now;
        phase_ = CalibrationPhase::feedback;
        return {CalibrationCue::point_completed, std::nullopt};
    }

    if (const auto correction = fit_calibration(measurements_)) {
        phase_ = CalibrationPhase::complete;
        return {CalibrationCue::completed, correction};
    }
    phase_ = CalibrationPhase::failed;
    failure_ = CalibrationFailure::poor_fit;
    return {CalibrationCue::failed, std::nullopt};
}

std::optional<GazeCalibration> load_gaze_calibration(const std::filesystem::path& path) noexcept {
    try {
        const auto document = read_ini(path);
        return document ? read_correction(document->text()).correction : std::nullopt;
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<GazeCalibration> load_saved_gaze_calibration(const std::filesystem::path& config,
                                                           bool migrate_legacy, const IniDocument* snapshot) noexcept {
    try {
        if (config.empty()) {
            return std::nullopt;
        }
        const auto document = snapshot ? std::nullopt : read_ini(config);
        if (!snapshot && !document) {
            return std::nullopt;
        }
        const auto shared = read_correction((snapshot ? *snapshot : *document).text());
        if (shared.found) {
            return shared.correction;
        }
        const auto legacy = load_gaze_calibration(config.parent_path() / L"dcs-eyes-calibration.ini");
        if (!legacy || !migrate_legacy) {
            return legacy;
        }
        const SettingsLock lock;
        const auto latest = read_ini(config);
        if (!latest) {
            return std::nullopt;
        }
        const auto current = read_correction(latest->text());
        if (current.found) {
            return current.correction;
        }
        if (lock) {
            replace_ini(config, updated_calibration(*latest, *legacy));
        }
        return legacy;
    } catch (...) {
        return std::nullopt;
    }
}

bool save_gaze_calibration(const std::filesystem::path& path, const GazeCalibration& correction) noexcept {
    if (!valid_calibration(correction) || path.empty()) {
        return false;
    }
    try {
        const SettingsLock lock;
        if (!lock) {
            return false;
        }
        const auto document = read_ini(path);
        return document && replace_ini(path, updated_calibration(*document, correction));
    } catch (...) {
        return false;
    }
}

} // namespace dcs_eyes
