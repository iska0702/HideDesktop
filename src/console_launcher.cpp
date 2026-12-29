#include "console_launch.h"
#include <shellapi.h>
#include <string_view>
#include <vector>

int WINAPI wWinMain(_In_ HINSTANCE, _In_opt_ HINSTANCE, _In_ PWSTR pipeName, _In_ int) {
    if (!ordinaryProcess(GetCurrentProcess()) ||
        !std::wstring_view(pipeName).starts_with(L"\\\\.\\pipe\\HideDesktop.Console.")) return 1;
    HANDLE pipe = CreateNamedPipeW(pipeName, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 4096, 4 * 32768 * sizeof(wchar_t), 0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) return 2;
    const ULONGLONG deadline = GetTickCount64() + 5000;
    while (!ConnectNamedPipe(pipe, nullptr)) {
        const DWORD error = GetLastError();
        if (error == ERROR_PIPE_CONNECTED) break;
        if (error != ERROR_PIPE_LISTENING || GetTickCount64() >= deadline) {
            CloseHandle(pipe);
            return 2;
        }
        Sleep(10);
    }
    DWORD mode = PIPE_READMODE_MESSAGE | PIPE_WAIT;
    if (!SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr)) {
        CloseHandle(pipe);
        return 2;
    }

    // A single message contains four NUL-terminated strings. Keep the command
    // line intact, including quotes and arguments from imported shortcuts.
    std::vector<wchar_t> request(4 * 32768);
    DWORD bytes{};
    if (!ReadFile(pipe, request.data(), static_cast<DWORD>(request.size() * sizeof(wchar_t)), &bytes, nullptr)
        || !bytes || bytes % sizeof(wchar_t) || request[bytes / sizeof(wchar_t) - 1] != L'\0') {
        CloseHandle(pipe);
        return 3;
    }
    wchar_t* fields[4]{};
    wchar_t* next = request.data();
    const wchar_t* end = next + bytes / sizeof(wchar_t);
    for (auto& field : fields) {
        if (next >= end) {
            CloseHandle(pipe);
            return 3;
        }
        field = next;
        next += wcslen(field) + 1;
    }
    if (next != end || !std::wstring_view(fields[0]).starts_with(L"WinSta0\\")) {
        CloseHandle(pipe);
        return 3;
    }

    STARTUPINFOW startup{sizeof(startup)};
    startup.lpDesktop = fields[0];
    PROCESS_INFORMATION child{};
    LaunchResult result{};
    const DWORD flags = SHGetFileInfoW(fields[1], 0, nullptr, 0, SHGFI_EXETYPE) == IMAGE_NT_SIGNATURE
        ? CREATE_NEW_CONSOLE : 0;
    if (CreateProcessW(fields[1], fields[2], nullptr, nullptr, FALSE, flags,
            nullptr, fields[3], &startup, &child)) {
        CloseHandle(child.hThread);
        result.process = child.hProcess;
    } else {
        result.error = GetLastError();
    }
    // Keep the child's handle valid until the controller has duplicated it.
    bool delivered = WriteFile(pipe, &result, sizeof(result), &bytes, nullptr) && bytes == sizeof(result);
    if (delivered && result.process) {
        BYTE acknowledgment{};
        delivered = ReadFile(pipe, &acknowledgment, sizeof(acknowledgment), &bytes, nullptr)
            && bytes == sizeof(acknowledgment) && acknowledgment == 1;
    }
    if (result.process) CloseHandle(result.process);
    CloseHandle(pipe);
    return delivered && !result.error ? 0 : 4;
}
