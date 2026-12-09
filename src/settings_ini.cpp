#include "settings_ini.hpp"

#include <windows.h>

#include <algorithm>
#include <limits>
#include <memory>

namespace dcs_eyes {

std::string_view trim(std::string_view text) noexcept {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == text.npos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

bool ini_equals(std::string_view left, std::string_view right) noexcept {
    const auto lower = [](char character) {
        return character >= 'A' && character <= 'Z' ? character + ('a' - 'A') : character;
    };
    return std::ranges::equal(left, right, {}, lower, lower);
}

std::optional<std::string_view> ini_header(std::string_view line) noexcept {
    line = trim(line);
    const auto end = line.find(']');
    if (!line.starts_with('[') || end == line.npos || end <= 1) {
        return std::nullopt;
    }
    const auto suffix = trim(line.substr(end + 1));
    if (!suffix.empty() && !suffix.starts_with(';') && !suffix.starts_with('#')) {
        return std::nullopt;
    }
    return trim(line.substr(1, end - 1));
}

IniLine ini_line(std::string_view text, std::size_t begin) noexcept {
    const auto separator = text.find_first_of("\r\n", begin);
    if (separator == text.npos) {
        return {begin, text.size(), text.size()};
    }
    const bool crlf = text.substr(separator, 2) == "\r\n";
    return {begin, separator, separator + (crlf ? 2 : 1)};
}

std::optional<std::string_view> IniDocument::get(std::string_view section, std::string_view key) const noexcept {
    bool in_section{};
    const auto source = text();
    for (std::size_t offset = 0; offset < source.size();) {
        const auto [begin, text_end, end] = ini_line(source, offset);
        const auto line = trim(source.substr(begin, text_end - begin));
        offset = end;
        if (const auto header = ini_header(line)) {
            if (in_section) {
                break;
            }
            in_section = ini_equals(*header, section);
        } else if (in_section && !line.starts_with(';') && !line.starts_with('#')) {
            const auto equal = line.find('=');
            if (equal != line.npos && ini_equals(trim(line.substr(0, equal)), key)) {
                auto value = trim(line.substr(equal + 1));
                if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') &&
                    value.back() == value.front()) {
                    value = value.substr(1, value.size() - 2);
                }
                return value;
            }
        }
    }
    return std::nullopt;
}

struct CloseWinHandle {
    void operator()(void* handle) const noexcept { CloseHandle(handle); }
};

std::optional<IniDocument> read_ini(const std::filesystem::path& path) {
    IniDocument document;
    const auto opened = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (opened == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
            return document;
        }
        return std::nullopt;
    }
    const std::unique_ptr<void, CloseWinHandle> file(opened);
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.get(), &size) || size.QuadPart < 0 || size.QuadPart > std::numeric_limits<DWORD>::max()) {
        return std::nullopt;
    }
    const auto length = static_cast<DWORD>(size.QuadPart);
    DWORD read{};
    document.bytes.resize(length);
    if (length && (!ReadFile(file.get(), document.bytes.data(), length, &read, nullptr) || read != length)) {
        return std::nullopt;
    }

    const std::string_view bytes = document.bytes;
    if (bytes.starts_with(std::string_view("\xff\xfe\0\0", 4))) {
        document.bom = document.unit_size = 4;
    } else if (bytes.starts_with(std::string_view("\0\0\xfe\xff", 4))) {
        document.bom = document.unit_size = 4;
        document.ascii_byte = 3;
    } else if (bytes.starts_with("\xff\xfe")) {
        document.bom = document.unit_size = 2;
    } else if (bytes.starts_with("\xfe\xff")) {
        document.bom = document.unit_size = 2;
        document.ascii_byte = 1;
    } else if (bytes.starts_with("\xef\xbb\xbf")) {
        document.bom = 3;
    }
    if ((bytes.size() - document.bom) % document.unit_size != 0) {
        return std::nullopt;
    }
    if (document.unit_size > 1) {
        // Only ASCII syntax matters. Keep the original bytes, including complete non-ASCII units, for rewriting.
        document.ascii_units.reserve((bytes.size() - document.bom) / document.unit_size);
        for (auto index = document.bom; index < bytes.size(); index += document.unit_size) {
            auto character = bytes[index + document.ascii_byte];
            for (std::size_t byte = 0; byte < document.unit_size; ++byte) {
                if (byte != document.ascii_byte && bytes[index + byte] != '\0') {
                    character = '\x7f';
                    break;
                }
            }
            document.ascii_units.push_back(character);
        }
    }
    return document;
}

} // namespace dcs_eyes
