#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace fpga::core {

// Lossless UTF-8 path conversions that never depend on the Windows ANSI code page (CP_ACP).
[[nodiscard]] inline std::string pathToUtf8(const std::filesystem::path& path) {
    const auto u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

[[nodiscard]] inline std::string pathToGenericUtf8(const std::filesystem::path& path) {
    const auto u8 = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

[[nodiscard]] inline std::filesystem::path pathFromUtf8(std::string_view utf8) {
    std::u8string u8;
    u8.reserve(utf8.size());
    for (const char ch : utf8) {
        u8.push_back(static_cast<char8_t>(static_cast<unsigned char>(ch)));
    }
    return std::filesystem::path(std::move(u8));
}

// Quotes an argument for the platform shell (POSIX sh on macOS/Linux, cmd.exe on Windows).
[[nodiscard]] inline std::string shellQuoteArg(std::string_view value) {
#ifdef _WIN32
    std::string quoted;
    quoted.reserve(value.size() + 2);
    quoted.push_back('"');
    std::size_t pendingBackslashes = 0;
    for (const char ch : value) {
        if (ch == '\\') {
            ++pendingBackslashes;
        } else if (ch == '"') {
            quoted.append(pendingBackslashes * 2 + 1, '\\');
            quoted.push_back('"');
            pendingBackslashes = 0;
        } else {
            quoted.append(pendingBackslashes, '\\');
            pendingBackslashes = 0;
            quoted.push_back(ch);
        }
    }
    quoted.append(pendingBackslashes * 2, '\\');
    quoted.push_back('"');
    return quoted;
#else
    std::string quoted = "'";
    for (const char ch : value) {
        if (ch == '\'') quoted += "'\\''";
        else quoted.push_back(ch);
    }
    quoted.push_back('\'');
    return quoted;
#endif
}

#ifdef _WIN32
[[nodiscard]] inline std::wstring utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) return {};
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

[[nodiscard]] inline std::string wideToUtf8(std::wstring_view wide) {
    if (wide.empty()) return {};
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string utf8(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), needed, nullptr, nullptr);
    return utf8;
}
#endif

} // namespace fpga::core
