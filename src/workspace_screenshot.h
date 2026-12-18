#pragma once

#include <windows.h>
#include <filesystem>

bool saveWorkspaceScreenshot(const wchar_t* expectedDesktop, HWND clipboardOwner,
    std::filesystem::path& savedPath, const std::filesystem::path& outputDirectory = {},
    bool copyToClipboard = true);
