#pragma once

#include <filesystem>
#include <string>
#include <system_error>

bool workspaceLaunchCommand(const std::filesystem::path& executable,
    const std::filesystem::path& profileRoot, std::wstring& command, std::error_code& error);
