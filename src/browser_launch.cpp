#include "browser_launch.h"

#include <windows.h>
#include <cstdint>
#include <iomanip>
#include <sstream>

namespace {
enum class Browser { Unknown, Chromium, Firefox };

std::wstring lowerCase(std::wstring value) {
    if (!value.empty()) CharLowerBuffW(value.data(), static_cast<DWORD>(value.size()));
    return value;
}

Browser browserType(const std::filesystem::path& executable) {
    const auto name = lowerCase(executable.filename().wstring());
    if (name == L"firefox.exe") return Browser::Firefox;
    if (name == L"chrome.exe" || name == L"msedge.exe" || name == L"brave.exe" ||
        name == L"vivaldi.exe" || name == L"chromium.exe" || name == L"opera.exe")
        return Browser::Chromium;
    return Browser::Unknown;
}

std::wstring installationDirectory(const std::filesystem::path& executable) {
    // Separate browser installations and channels even when they have the
    // same executable name. Canonical path aliases share the same profile.
    std::error_code error;
    const auto canonical = std::filesystem::weakly_canonical(executable, error);
    const auto path = lowerCase((error ? executable.lexically_normal() : canonical).wstring());
    uint64_t hash = 14695981039346656037ULL;
    for (wchar_t character : path) {
        hash ^= static_cast<uint16_t>(character);
        hash *= 1099511628211ULL;
    }
    std::wostringstream directory;
    directory << lowerCase(executable.stem().wstring()) << L'-' <<
        std::hex << std::setw(16) << std::setfill(L'0') << hash;
    return directory.str();
}
} // namespace

bool workspaceLaunchCommand(const std::filesystem::path& executable,
    const std::filesystem::path& profileRoot, std::wstring& command, std::error_code& error) {
    command = L"\"" + executable.wstring() + L"\"";
    error.clear();
    const auto browser = browserType(executable);
    if (browser == Browser::Unknown) return true;
    if (profileRoot.empty()) {
        error = std::make_error_code(std::errc::no_such_file_or_directory);
        return false;
    }
    const auto profile = profileRoot / installationDirectory(executable);
    std::filesystem::create_directories(profile, error);
    if (error) return false;
    if (browser == Browser::Firefox) {
        command += L" -no-remote -profile \"" + profile.wstring() + L"\"";
    } else {
        command += L" --user-data-dir=\"" + profile.wstring() +
            L"\" --new-window --no-first-run --no-default-browser-check --disable-background-mode";
    }
    return true;
}
