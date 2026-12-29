#include "console_launch.h"
#include <shlobj.h>
#include <exdisp.h>
#include <shldisp.h>
#include <shlguid.h>
#include <wrl/client.h>
#include <filesystem>

namespace {
using Microsoft::WRL::ComPtr;

struct Handle {
    HANDLE value;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

// Ask the interactive shell to start the asInvoker helper in the signed-in
// user's session. Console hosts and Chromium sandboxes need a normal user token.
HRESULT startViaExplorer(const std::wstring& path, const std::wstring& pipe) {
    ComPtr<IShellWindows> windows;
    HRESULT hr = CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&windows));
    if (FAILED(hr)) return hr;
    VARIANT location{}, empty{};
    location.vt = VT_I4;
    location.lVal = CSIDL_DESKTOP;
    long hwnd{};
    ComPtr<IDispatch> desktop;
    hr = windows->FindWindowSW(&location, &empty, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, &desktop);
    if (hr != S_OK || !desktop) return E_FAIL;
    ComPtr<IServiceProvider> services;
    ComPtr<IShellBrowser> browser;
    ComPtr<IShellView> view;
    ComPtr<IDispatch> dispatch;
    ComPtr<IShellFolderViewDual> folder;
    ComPtr<IDispatch> application;
    ComPtr<IShellDispatch2> shell;
    if (FAILED(hr = desktop.As(&services)) ||
        FAILED(hr = services->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) ||
        FAILED(hr = browser->QueryActiveShellView(&view)) ||
        FAILED(hr = view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&dispatch))) ||
        FAILED(hr = dispatch.As(&folder)) ||
        FAILED(hr = folder->get_Application(&application)) ||
        FAILED(hr = application.As(&shell))) return hr;

    BSTR file = SysAllocString(path.c_str());
    VARIANT args{};
    args.vt = VT_BSTR;
    args.bstrVal = SysAllocString(pipe.c_str());
    hr = file && args.bstrVal ? shell->ShellExecute(file, args, empty, empty, empty) : E_OUTOFMEMORY;
    VariantClear(&args);
    SysFreeString(file);
    return hr;
}

bool expectedHelper(HANDLE process, const std::wstring& path) {
    std::wstring image(32768, L'\0');
    DWORD length = static_cast<DWORD>(image.size());
    return ordinaryProcess(process) && QueryFullProcessImageNameW(process, 0, image.data(), &length)
        && _wcsicmp(image.c_str(), path.c_str()) == 0;
}
}

DWORD launchViaExplorer(const wchar_t* executable, const std::wstring& command,
        const std::wstring& directory, const wchar_t* desktop, PROCESS_INFORMATION& process) {
    std::wstring module(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size()));
    if (!length || length >= module.size()) return ERROR_BAD_PATHNAME;
    module.resize(length);
    const auto helper = (std::filesystem::path(module).parent_path() / L"HideDesktopLauncher.exe").wstring();
    if (GetFileAttributesW(helper.c_str()) == INVALID_FILE_ATTRIBUTES) return GetLastError();

    GUID id{};
    wchar_t suffix[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, suffix, ARRAYSIZE(suffix))) return ERROR_GEN_FAILURE;
    const std::wstring name = std::wstring(L"\\\\.\\pipe\\HideDesktop.Console.") + suffix;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE) return ERROR_GEN_FAILURE;
    const HRESULT launched = startViaExplorer(helper, name);
    if (SUCCEEDED(initialized)) CoUninitialize();
    if (FAILED(launched)) return HRESULT_FACILITY(launched) == FACILITY_WIN32
        ? HRESULT_CODE(launched) : static_cast<DWORD>(launched);

    const ULONGLONG deadline = GetTickCount64() + 5000;
    Handle pipe{INVALID_HANDLE_VALUE};
    while (true) {
        // Never delegate the controller's elevated credentials to the pipe server.
        pipe.value = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
            OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (pipe.value != INVALID_HANDLE_VALUE) break;
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PIPE_BUSY) return error;
        if (GetTickCount64() >= deadline) return ERROR_TIMEOUT;
        Sleep(10);
    }
    ULONG pid{};
    if (!GetNamedPipeServerProcessId(pipe.value, &pid)) return GetLastError();
    Handle client{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_DUP_HANDLE, FALSE, pid)};
    if (!client.value || !expectedHelper(client.value, helper)) return ERROR_ACCESS_DENIED;

    std::wstring request;
    for (const wchar_t* field : {desktop, executable, command.c_str(), directory.c_str()})
        request.append(field, wcslen(field) + 1);
    if (request.size() > 4 * 32768) return ERROR_BUFFER_OVERFLOW;
    const DWORD size = static_cast<DWORD>(request.size() * sizeof(wchar_t));
    DWORD bytes{};
    if (!WriteFile(pipe.value, request.data(), size, &bytes, nullptr)) return GetLastError();
    if (bytes != size) return ERROR_WRITE_FAULT;

    LaunchResult result{};
    while (true) {
        if (!PeekNamedPipe(pipe.value, nullptr, 0, nullptr, &bytes, nullptr)) return GetLastError();
        if (bytes >= sizeof(result)) break;
        if (GetTickCount64() >= deadline) return ERROR_TIMEOUT;
        Sleep(10);
    }
    if (!ReadFile(pipe.value, &result, sizeof(result), &bytes, nullptr)) return GetLastError();
    if (bytes != sizeof(result)) return ERROR_INVALID_DATA;
    if (result.error) return result.error;
    HANDLE child{};
    if (!DuplicateHandle(client.value, result.process, GetCurrentProcess(), &child,
            SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, 0))
        return GetLastError();
    const DWORD childPid = GetProcessId(child);
    if (!childPid || !ordinaryProcess(child)) {
        CloseHandle(child);
        return ERROR_ACCESS_DENIED;
    }
    process.hProcess = child;
    process.dwProcessId = childPid;
    const BYTE acknowledgment = 1;
    WriteFile(pipe.value, &acknowledgment, sizeof(acknowledgment), &bytes, nullptr);
    return ERROR_SUCCESS;
}
