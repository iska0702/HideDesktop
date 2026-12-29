#pragma once
#include <windows.h>
#include <string>

struct LaunchResult {
    DWORD error;
    HANDLE process;
};

DWORD launchViaExplorer(const wchar_t* executable, const std::wstring& command,
    const std::wstring& directory, const wchar_t* desktop, PROCESS_INFORMATION& process);

inline bool ordinaryProcess(HANDLE process) {
    HANDLE token{};
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elevation{};
    DWORD size{};
    const bool ordinary = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size)
        && !elevation.TokenIsElevated;
    CloseHandle(token);
    return ordinary;
}
