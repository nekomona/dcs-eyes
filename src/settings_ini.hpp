#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace dcs_eyes {

std::string_view trim(std::string_view text) noexcept;
bool ini_equals(std::string_view left, std::string_view right) noexcept;
std::optional<std::string_view> ini_header(std::string_view line) noexcept;

struct IniLine {
    std::size_t begin;
    std::size_t text_end;
    std::size_t end;
};

IniLine ini_line(std::string_view text, std::size_t begin) noexcept;

struct IniDocument {
    std::string bytes;
    std::string ascii_units;
    std::size_t bom{};
    std::size_t unit_size{1};
    std::size_t ascii_byte{};

    std::optional<std::string_view> get(std::string_view section, std::string_view key) const noexcept;

    std::string_view text() const noexcept {
        if (unit_size == 1) {
            return std::string_view(bytes).substr(bom);
        }
        return ascii_units;
    }

    std::string_view original(std::size_t begin, std::size_t end) const noexcept {
        return std::string_view(bytes).substr(bom + begin * unit_size, (end - begin) * unit_size);
    }

    void append_ascii(std::string& destination, std::string_view ascii) const {
        if (unit_size == 1) {
            destination.append(ascii);
            return;
        }
        for (const auto character : ascii) {
            destination.append(ascii_byte, '\0');
            destination.push_back(character);
            destination.append(unit_size - ascii_byte - 1, '\0');
        }
    }
};

std::optional<IniDocument> read_ini(const std::filesystem::path& path);

} // namespace dcs_eyes
