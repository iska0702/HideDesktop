#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <tlhelp32.h>
#include "workspace_audio.h"
#include "browser_launch.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <regex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {
const wchar_t* desktopName = L"HideDesktop.Workspace";
const wchar_t* qualifiedName = L"WinSta0\\HideDesktop.Workspace";
constexpr wchar_t panelClass[] = L"HideDesktop.Panel";
constexpr wchar_t backgroundClass[] = L"HideDesktop.Background";
constexpr DWORD desktopAccess = DESKTOP_CREATEWINDOW | DESKTOP_CREATEMENU |
    DESKTOP_ENUMERATE | DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS |
    DESKTOP_SWITCHDESKTOP | DESKTOP_HOOKCONTROL;
constexpr UINT trayMessage = WM_APP + 1;
enum ControlId { CreateSpace = 100, RemoveSpace, SwitchSpace, Launch, Save, HotkeyField, Exit, Show };
constexpr COLORREF bg = RGB(24, 25, 29), surface = RGB(39, 41, 48),
    fg = RGB(239, 242, 249), accent = RGB(108, 166, 250), muted = RGB(166, 175, 191);

struct Key {
    UINT modifiers = MOD_CONTROL | MOD_ALT;
    UINT vk = VK_F9;
    bool operator==(const Key&) const = default;
};
struct Panel {
    bool alternate = false;
    HWND window = nullptr, status = nullptr, field = nullptr;
    HFONT font = nullptr, title = nullptr;
    int registeredId = 0;
    bool toggleDown = false;
    Key current{};
    std::vector<HWND> backgrounds;
};
HINSTANCE instance;
HDESK primary, workspace;
HANDLE recoveryProcess;
HANDLE audioChanged;
HBRUSH backgroundBrush, surfaceBrush;
HICON icon;
UINT taskbarCreated;
bool selfTest = false;
std::thread worker;
std::atomic_bool running{}, stopping{}, busy{};
std::atomic<ULONGLONG> lastSwitch{};
std::mutex stateMutex, processMutex, keyboardMutex;
std::mutex audioEventMutex;
std::condition_variable changed;
bool ready{}, pending{}, updated{};
DWORD startupError{};
Key configured{}, requested{};
std::vector<HANDLE> processes;
std::filesystem::path configPath;

void alert(HWND owner, const wchar_t* text, DWORD code = 0) {
    std::wstring message(text);
    if (code) {
        wchar_t* buffer = nullptr;
        FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0,
            reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
        message += L"\n\n" + std::to_wstring(code);
        if (buffer) { message += L": "; message += buffer; LocalFree(buffer); }
    }
    if (selfTest) {
        std::ofstream log("HideDesktop-selftest.log", std::ios::app);
        int size = WideCharToMultiByte(CP_UTF8, 0, message.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string utf8(static_cast<size_t>(size), '\0');
        if (size > 0) {
            WideCharToMultiByte(CP_UTF8, 0, message.c_str(), -1, utf8.data(), size, nullptr, nullptr);
            log << utf8.c_str() << '\n';
        }
    } else MessageBoxW(owner, message.c_str(), L"HideDesktop", MB_ICONWARNING);
}
std::wstring nameOf(HDESK desktop) {
    DWORD bytes = 0;
    GetUserObjectInformationW(desktop, UOI_NAME, nullptr, 0, &bytes);
    if (!bytes) return {};
    std::wstring name(bytes / sizeof(wchar_t), L'\0');
    if (!GetUserObjectInformationW(desktop, UOI_NAME, name.data(), bytes, &bytes)) return {};
    name.resize(wcslen(name.c_str()));
    return name;
}
std::wstring inputName() {
    HDESK desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!desktop) return {};
    auto name = nameOf(desktop);
    CloseDesktop(desktop);
    return name;
}
std::wstring audioEventName(DWORD pid) {
    return L"Local\\HideDesktop.AudioChanged." + std::to_wstring(pid);
}
void notifyAudioChanged() {
    std::lock_guard lock(audioEventMutex);
    if (audioChanged) SetEvent(audioChanged);
}
bool returning() {
    if (_wcsicmp(inputName().c_str(), desktopName) != 0) return true;
    if (!SwitchDesktop(primary)) return false;
    lastSwitch = GetTickCount64();
    notifyAudioChanged();
    return true;
}
bool switchTo(HDESK desktop, HWND owner) {
    const auto active = inputName();
    if (_wcsicmp(active.c_str(), L"Default") && _wcsicmp(active.c_str(), desktopName)) {
        alert(owner, L"Windows is using a locked or secure desktop.");
        return false;
    }
    SetLastError(0);
    if (desktop && SwitchDesktop(desktop)) {
        lastSwitch = GetTickCount64();
        notifyAudioChanged();
        return true;
    }
    alert(owner, L"Desktop switching failed.", GetLastError());
    return false;
}
bool valid(Key key) {
    constexpr UINT mods = MOD_CONTROL | MOD_SHIFT | MOD_ALT;
    return key.modifiers && !(key.modifiers & ~mods) && key.vk && key.vk <= 255 &&
        key.vk != VK_F12 && key.vk != VK_SHIFT && key.vk != VK_CONTROL && key.vk != VK_MENU;
}
Key loadConfig() {
    PWSTR folder = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &folder))) return {};
    configPath = std::filesystem::path(folder) / L"HideDesktop" / L"config.json";
    CoTaskMemFree(folder);
    std::ifstream file(configPath, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(file)), {});
    std::regex pattern(R"(^\s*\{\s*"modifiers"\s*:\s*([0-9]{1,3})\s*,\s*"key"\s*:\s*([0-9]{1,3})\s*\}\s*$)");
    std::smatch match;
    if (!std::regex_match(text, match, pattern)) return {};
    Key key{static_cast<UINT>(std::stoul(match[1])), static_cast<UINT>(std::stoul(match[2]))};
    return valid(key) ? key : Key{};
}
bool saveConfig(Key key) {
    if (configPath.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(configPath.parent_path(), ec);
    if (ec) return false;
    auto temp = configPath;
    temp += L".tmp";
    std::ofstream file(temp, std::ios::binary | std::ios::trunc);
    file << "{\n  \"modifiers\": " << key.modifiers << ",\n  \"key\": " << key.vk << "\n}\n";
    file.close();
    return file && MoveFileExW(temp.c_str(), configPath.c_str(),
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}
bool registerKey(Panel& panel, Key key) {
    if (panel.registeredId && key == panel.current) return true;
    int id = panel.registeredId == 1 ? 2 : 1;
    if (!RegisterHotKey(panel.window, id, key.modifiers | MOD_NOREPEAT, key.vk)) {
        // User32 can reserve the combination across all desktops in a session.
        // The controller owns that registration. The alternate panel has a
        // local fallback for systems on which WM_HOTKEY stays on the controller.
        if (!panel.alternate || GetLastError() != ERROR_HOTKEY_ALREADY_REGISTERED) return false;
        if (panel.registeredId) UnregisterHotKey(panel.window, panel.registeredId);
        panel.registeredId = 0;
        panel.current = key;
        return true;
    }
    if (panel.registeredId) UnregisterHotKey(panel.window, panel.registeredId);
    panel.registeredId = id;
    panel.current = key;
    return true;
}
DWORD startEmergencyMonitor(HDESK desktop, std::jthread& monitor) {
    std::promise<DWORD> initialized;
    auto result = initialized.get_future();
    try {
        monitor = std::jthread([desktop, ready = std::move(initialized)](std::stop_token stop) mutable {
            if (!SetThreadDesktop(desktop)) {
                ready.set_value(GetLastError());
                return;
            }
            // F12 is reserved for debuggers by RegisterHotKey. Check the
            // emergency combination independently of the panel message loop.
            constexpr LONG intervalMs = 5;
            HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
                CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE);
            if (!timer) {
                ready.set_value(GetLastError());
                return;
            }
            LARGE_INTEGER due{};
            due.QuadPart = -10000LL * intervalMs;
            if (!SetWaitableTimer(timer, &due, intervalMs, nullptr, nullptr, FALSE)) {
                DWORD error = GetLastError();
                CloseHandle(timer);
                ready.set_value(error);
                return;
            }
            ready.set_value(ERROR_SUCCESS);
            bool handled = false;
            while (!stop.stop_requested()) {
                if (WaitForSingleObject(timer, intervalMs * 2) == WAIT_FAILED) Sleep(intervalMs);
                const bool down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
                    (GetAsyncKeyState(VK_MENU) & 0x8000) && (GetAsyncKeyState(VK_F12) & 0x8000);
                if (!down) handled = false;
                else if (!handled) {
                    std::lock_guard lock(keyboardMutex);
                    handled = returning();
                }
            }
            CancelWaitableTimer(timer);
            CloseHandle(timer);
        });
    } catch (const std::system_error& error) {
        return static_cast<DWORD>(error.code().value());
    }
    return result.get();
}
int recover(DWORD pid, const wchar_t* eventName) {
    HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, pid);
    HANDLE readyEvent = OpenEventW(EVENT_MODIFY_STATE, FALSE, eventName);
    HDESK original = OpenDesktopW(L"Default", 0, FALSE, DESKTOP_SWITCHDESKTOP);
    HANDLE wakeAudio = OpenEventW(SYNCHRONIZE, FALSE, audioEventName(pid).c_str());
    if (!parent || !readyEvent || !original) {
        if (parent) CloseHandle(parent);
        if (readyEvent) CloseHandle(readyEvent);
        if (original) CloseDesktop(original);
        if (wakeAudio) CloseHandle(wakeAudio);
        return 1;
    }
    SetEvent(readyEvent);
    CloseHandle(readyEvent);
    {
        // Keep audio state with the recovery process so that a controller
        // crash still restores every session that we muted.
        WorkspaceAudio audio(pid, desktopName);
        for (;;) {
            const auto active = inputName();
            audio.update(_wcsicmp(active.c_str(), desktopName) != 0);
            HANDLE events[] = {parent, wakeAudio};
            DWORD waitResult = wakeAudio ? WaitForMultipleObjects(2, events, FALSE, 150) :
                WaitForSingleObject(parent, 150);
            if (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_FAILED) break;
        }
        audio.restore();
    }
    if (wakeAudio) CloseHandle(wakeAudio);
    CloseHandle(parent);
    for (;;) {
        auto active = inputName();
        if (!_wcsicmp(active.c_str(), desktopName)) {
            if (SwitchDesktop(original)) break;
        } else if (!active.empty()) break;
        Sleep(500);
    }
    CloseDesktop(original);
    return 0;
}
bool ensureRecovery(HWND owner) {
    if (recoveryProcess && WaitForSingleObject(recoveryProcess, 0) == WAIT_TIMEOUT) return true;
    if (recoveryProcess) { CloseHandle(recoveryProcess); recoveryProcess = nullptr; }
    {
        std::lock_guard lock(audioEventMutex);
        if (audioChanged) CloseHandle(audioChanged);
        audioChanged = CreateEventW(nullptr, FALSE, FALSE, audioEventName(GetCurrentProcessId()).c_str());
    }
    const auto eventName = L"Local\\HideDesktop.Recovery." + std::to_wstring(GetCurrentProcessId());
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, eventName.c_str());
    if (!event) { alert(owner, L"Recovery event could not be created.", GetLastError()); return false; }
    ResetEvent(event);
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    std::wstring cmd = L"\"" + path + L"\" --watch " + std::to_wstring(GetCurrentProcessId()) +
        L" \"" + eventName + L"\" \"" + desktopName + L"\"";
    STARTUPINFOW si{sizeof(si)};
    wchar_t target[] = L"WinSta0\\Default";
    si.lpDesktop = target;
    PROCESS_INFORMATION pi{};
    BOOL created = CreateProcessW(path.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    if (created) { CloseHandle(pi.hThread); recoveryProcess = pi.hProcess; }
    bool ok = created && WaitForSingleObject(event, 5000) == WAIT_OBJECT_0 &&
        WaitForSingleObject(recoveryProcess, 0) == WAIT_TIMEOUT;
    CloseHandle(event);
    if (!ok) alert(owner, L"Recovery process is unavailable. Switching has been disabled.");
    return ok;
}
bool hasApplications() {
    std::lock_guard lock(processMutex);
    for (auto it = processes.begin(); it != processes.end();) {
        if (WaitForSingleObject(*it, 0) == WAIT_OBJECT_0) {
            CloseHandle(*it); it = processes.erase(it);
        } else ++it;
    }
    if (!processes.empty()) return true;
    bool found = false;
    SetLastError(0);
    BOOL ok = EnumDesktopWindows(workspace, [](HWND hwnd, LPARAM data) -> BOOL {
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid != GetCurrentProcessId() && IsWindowVisible(hwnd)) {
            *reinterpret_cast<bool*>(data) = true;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&found));
    return found || (!ok && GetLastError());
}

struct ApplicationWindow {
    HWND window;
    DWORD pid;
    DWORD instancePid = 0;
};
std::vector<ApplicationWindow> applicationWindows(HDESK desktop, bool visibleOnly = true) {
    std::vector<ApplicationWindow> windows;
    if (!desktop) return windows;
    struct Enumeration {
        std::vector<ApplicationWindow>& windows;
        bool visibleOnly;
    } enumeration{windows, visibleOnly};
    EnumDesktopWindows(desktop, [](HWND window, LPARAM data) -> BOOL {
        DWORD pid = 0;
        GetWindowThreadProcessId(window, &pid);
        auto& enumeration = *reinterpret_cast<Enumeration*>(data);
        if (pid && pid != GetCurrentProcessId() && (!enumeration.visibleOnly || IsWindowVisible(window)))
            enumeration.windows.push_back({window, pid});
        return TRUE;
    }, reinterpret_cast<LPARAM>(&enumeration));
    return windows;
}
bool hasWindow(const std::vector<ApplicationWindow>& windows, DWORD pid) {
    return std::any_of(windows.begin(), windows.end(),
        [pid](const ApplicationWindow& window) { return window.pid == pid; });
}
bool sameExecutable(HANDLE process, const std::filesystem::path& executable) {
    std::wstring image(32768, L'\0');
    DWORD length = static_cast<DWORD>(image.size());
    if (!QueryFullProcessImageNameW(process, 0, image.data(), &length)) return false;
    image.resize(length);
    if (!_wcsicmp(image.c_str(), executable.c_str())) return true;
    std::error_code error;
    return std::filesystem::equivalent(image, executable, error);
}
bool isSteamClient(const std::filesystem::path& executable) {
    return _wcsicmp(executable.filename().c_str(), L"steam.exe") == 0;
}
bool steamWebHelper(HANDLE process) {
    std::wstring image(32768, L'\0');
    DWORD length = static_cast<DWORD>(image.size());
    if (!QueryFullProcessImageNameW(process, 0, image.data(), &length)) return false;
    image.resize(length);
    return _wcsicmp(std::filesystem::path(image).filename().c_str(), L"steamwebhelper.exe") == 0;
}
std::unordered_map<DWORD, DWORD> processParents() {
    std::unordered_map<DWORD, DWORD> parents;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return parents;
    PROCESSENTRY32W entry{sizeof(entry)};
    if (Process32FirstW(snapshot, &entry)) {
        do {
            parents.emplace(entry.th32ProcessID, entry.th32ParentProcessID);
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return parents;
}
DWORD steamInstanceForHelper(HANDLE helper, DWORD pid, const std::filesystem::path& executable,
        const std::unordered_map<DWORD, DWORD>& parents) {
    if (!steamWebHelper(helper)) return 0;
    FILETIME childTime{}, exitTime{}, kernel{}, user{};
    if (!GetProcessTimes(helper, &childTime, &exitTime, &kernel, &user)) return 0;
    for (size_t step = 0; step < parents.size(); ++step) {
        const auto parent = parents.find(pid);
        if (parent == parents.end() || !parent->second || parent->second == pid) return 0;
        pid = parent->second;
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!process) return 0;
        FILETIME parentTime{};
        const bool valid = GetProcessTimes(process, &parentTime, &exitTime, &kernel, &user) &&
            CompareFileTime(&parentTime, &childTime) <= 0;
        const bool root = valid && sameExecutable(process, executable);
        const bool helperParent = valid && steamWebHelper(process);
        CloseHandle(process);
        if (root) return pid;
        if (!helperParent) return 0;
        childTime = parentTime;
    }
    return 0;
}
std::vector<ApplicationWindow> executableWindows(HDESK desktop,
        const std::filesystem::path& executable, bool visibleOnly = true) {
    auto windows = applicationWindows(desktop, visibleOnly);
    const bool steam = isSteamClient(executable);
    const auto parents = steam ? processParents() : std::unordered_map<DWORD, DWORD>{};
    std::erase_if(windows, [&](ApplicationWindow& window) {
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, window.pid);
        if (!process) return true;
        if (sameExecutable(process, executable)) window.instancePid = window.pid;
        else if (steam) window.instancePid = steamInstanceForHelper(process, window.pid, executable, parents);
        CloseHandle(process);
        return !window.instancePid;
    });
    return windows;
}
struct ClosingApplications {
    struct Process {
        HANDLE handle;
        DWORD pid;
        bool launchedByController;
    };
    std::vector<Process> targets;
    ~ClosingApplications() {
        for (const auto& process : targets) CloseHandle(process.handle);
    }
    bool contains(DWORD pid) const {
        return std::any_of(targets.begin(), targets.end(),
            [pid](const Process& process) { return process.pid == pid; });
    }
};
bool exitApplications(HDESK desktop, const ClosingApplications& apps) {
    const auto visible = applicationWindows(desktop);
    if (!visible.empty()) return false;
    const auto mainWindows = applicationWindows(primary);
    for (const auto& app : apps.targets) {
        // An application shared with the main desktop can keep its process
        // alive once all of its second-desktop windows have closed.
        if (WaitForSingleObject(app.handle, 0) != WAIT_OBJECT_0 &&
            !hasWindow(mainWindows, app.pid)) return false;
    }
    return true;
}
bool waitForApplications(HDESK desktop, const ClosingApplications& apps, DWORD milliseconds) {
    const ULONGLONG deadline = GetTickCount64() + milliseconds;
    do {
        if (exitApplications(desktop, apps)) return true;
        Sleep(50);
    } while (GetTickCount64() < deadline);
    return exitApplications(desktop, apps);
}
bool closeWorkspaceApplications(Panel& panel) {
    if (busy.exchange(true)) {
        alert(panel.window, L"Сначала закройте диалог запуска приложения.");
        return false;
    }
    struct BusyGuard {
        ~BusyGuard() { busy = false; }
    } guard;
    if (!returning()) {
        alert(panel.window, L"Не удалось вернуться на основной рабочий стол.");
        return false;
    }
    HDESK target = workspace ? workspace :
        OpenDesktopW(desktopName, 0, FALSE, DESKTOP_READOBJECTS | DESKTOP_ENUMERATE);
    struct DesktopGuard {
        HDESK handle;
        ~DesktopGuard() { if (handle) CloseDesktop(handle); }
    } opened{workspace ? nullptr : target};

    ClosingApplications apps;
    {
        std::lock_guard lock(processMutex);
        for (HANDLE process : processes) {
            if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0) continue;
            DWORD pid = GetProcessId(process);
            HANDLE copy = nullptr;
            if (pid && DuplicateHandle(GetCurrentProcess(), process, GetCurrentProcess(),
                    &copy, 0, FALSE, DUPLICATE_SAME_ACCESS))
                apps.targets.push_back({copy, pid, true});
        }
    }
    const auto windows = applicationWindows(target);
    for (const auto& window : windows) {
        if (!apps.contains(window.pid)) {
            HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                FALSE, window.pid);
            if (process) apps.targets.push_back({process, window.pid, false});
        }
        // Leave owned dialogs, including unsaved-document prompts, to the
        // owning application instead of closing them independently.
        HWND owner = GetWindow(window.window, GW_OWNER);
        if (!owner || !IsWindowVisible(owner)) PostMessageW(window.window, WM_CLOSE, 0, 0);
    }
    if (waitForApplications(target, apps, 5000)) return true;

    const auto mainWindows = applicationWindows(primary);
    std::vector<const ClosingApplications::Process*> force;
    for (const auto& app : apps.targets) {
        if (app.launchedByController && WaitForSingleObject(app.handle, 0) == WAIT_TIMEOUT &&
            !hasWindow(mainWindows, app.pid)) force.push_back(&app);
    }
    if (!force.empty()) {
        std::wstring message = L"Некоторые запущенные программы ещё работают:\n";
        for (const auto* app : force) {
            std::wstring path(32768, L'\0');
            DWORD size = static_cast<DWORD>(path.size());
            if (QueryFullProcessImageNameW(app->handle, 0, path.data(), &size)) {
                path.resize(size);
                message += std::filesystem::path(path).filename().wstring();
            } else message += L"PID " + std::to_wstring(app->pid);
            message += L"\n";
        }
        message += L"\nПринудительно завершить их? Несохранённые данные могут быть потеряны.\n\n"
            L"Нажмите «Нет», чтобы сохранить данные и закрыть программы самостоятельно.";
        if (selfTest) return false;
        if (MessageBoxW(panel.window, message.c_str(), L"HideDesktop",
                MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return false;
        const auto currentMainWindows = applicationWindows(primary);
        for (const auto* app : force) {
            if (WaitForSingleObject(app->handle, 0) == WAIT_TIMEOUT &&
                !hasWindow(currentMainWindows, app->pid))
                TerminateProcess(app->handle, ERROR_CANCELLED);
        }
        if (waitForApplications(target, apps, 3000)) return true;
    }
    alert(panel.window, L"Некоторые приложения второго пространства ещё открыты. "
        L"Сохраните данные и закройте их, затем повторите выход из HideDesktop.");
    return false;
}

bool closePrimaryInstance(const std::filesystem::path& executable) {
    ClosingApplications apps;
    const auto windows = executableWindows(primary, executable, false);
    for (const auto& window : windows) {
        if (!apps.contains(window.instancePid)) {
            HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, window.instancePid);
            if (!process || !sameExecutable(process, executable)) {
                if (process) CloseHandle(process);
                return false;
            }
            apps.targets.push_back({process, window.instancePid, false});
        }
    }
    const bool steam = isSteamClient(executable);
    if (steam && !apps.targets.empty()) {
        // Closing Steam's main window only minimizes it to the tray. Ask
        // the client itself to perform its normal shutdown instead.
        std::wstring command = L"\"" + executable.wstring() + L"\" -shutdown";
        const auto directory = executable.parent_path().wstring();
        wchar_t target[] = L"WinSta0\\Default";
        STARTUPINFOW si{sizeof(si)};
        si.lpDesktop = target;
        PROCESS_INFORMATION request{};
        if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
                0, nullptr, directory.c_str(), &si, &request)) return false;
        CloseHandle(request.hThread);
        CloseHandle(request.hProcess);
    } else {
        for (const auto& window : windows) {
            if (!IsWindowVisible(window.window)) continue;
            DWORD pid = 0;
            GetWindowThreadProcessId(window.window, &pid);
            if (pid != window.pid) continue;
            HWND owner = GetWindow(window.window, GW_OWNER);
            if (!owner || !IsWindowVisible(owner)) PostMessageW(window.window, WM_CLOSE, 0, 0);
        }
    }
    const ULONGLONG deadline = GetTickCount64() + (steam ? 20000 : 8000);
    do {
        const bool exited = std::all_of(apps.targets.begin(), apps.targets.end(),
            [](const ClosingApplications::Process& process) {
                return WaitForSingleObject(process.handle, 0) == WAIT_OBJECT_0;
            });
        if (exited && executableWindows(primary, executable, false).empty()) return true;
        Sleep(100);
    } while (GetTickCount64() < deadline);
    return false;
}
struct LaunchAttempt {
    HANDLE process = nullptr;
    DWORD pid = 0;
    DWORD error = 0;
};
LaunchAttempt startOnWorkspace(const std::filesystem::path& executable, std::wstring command,
        std::wstring target) {
    const auto directory = executable.parent_path().wstring();
    STARTUPINFOW si{sizeof(si)};
    si.lpDesktop = target.data();
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
            CREATE_NEW_CONSOLE, nullptr, directory.c_str(), &si, &pi))
        return {nullptr, 0, GetLastError()};
    CloseHandle(pi.hThread);
    return {pi.hProcess, pi.dwProcessId, 0};
}
bool workspaceWindowAppeared(const std::filesystem::path& executable, DWORD pid) {
    return (pid && hasWindow(applicationWindows(workspace), pid)) ||
        !executableWindows(workspace, executable, !isSteamClient(executable)).empty();
}
bool steamBlockedOnPrimary(const std::filesystem::path& executable) {
    return isSteamClient(executable) && !executableWindows(primary, executable, false).empty() &&
        executableWindows(workspace, executable, false).empty();
}
bool launchDidNotOpenWorkspace(const std::filesystem::path& executable, const LaunchAttempt& attempt) {
    if (!attempt.process) return true;
    const ULONGLONG deadline = GetTickCount64() + 4000;
    do {
        if (workspaceWindowAppeared(executable, attempt.pid)) return false;
        if (attempt.pid && hasWindow(applicationWindows(primary), attempt.pid)) return true;
        if (WaitForSingleObject(attempt.process, 0) == WAIT_OBJECT_0) {
            // Some applications exit a launcher process before its new window appears.
            Sleep(600);
            return !workspaceWindowAppeared(executable, attempt.pid);
        }
        Sleep(100);
    } while (GetTickCount64() < deadline);
    // A still-running process might simply need more time to initialize.
    return false;
}
void launch(Panel& panel) {
    if (!running || stopping || busy.exchange(true)) return;
    struct BusyGuard {
        ~BusyGuard() { busy = false; }
    } guard;
    if (stopping) return;
    std::vector<wchar_t> buffer(32768);
    OPENFILENAMEW picker{sizeof(picker)};
    picker.hwndOwner = panel.window;
    picker.lpstrFilter = L"Windows applications (*.exe)\0*.exe\0\0";
    picker.lpstrFile = buffer.data();
    picker.nMaxFile = static_cast<DWORD>(buffer.size());
    picker.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
    bool selected = GetOpenFileNameW(&picker) != FALSE;
    if (!selected) return;
    std::filesystem::path path(buffer.data());
    std::wstring command, target = qualifiedName;
    std::error_code profileError;
    const auto profileRoot = configPath.empty() ? std::filesystem::path{} :
        configPath.parent_path() / L"BrowserProfiles";
    if (!workspaceLaunchCommand(path, profileRoot, command, profileError)) {
        alert(panel.window, L"Не удалось создать отдельный профиль браузера.", static_cast<DWORD>(profileError.value()));
        return;
    }
    const bool openOnPrimary = !executableWindows(primary, path, false).empty();
    const bool blockedSteam = steamBlockedOnPrimary(path);
    // Steam is a known single-instance application, including when its
    // windows are hidden in the tray. Ask before starting another client.
    LaunchAttempt attempt = blockedSteam ? LaunchAttempt{} : startOnWorkspace(path, command, target);
    bool retry = false;
    if (openOnPrimary && launchDidNotOpenWorkspace(path, attempt)) {
        if (attempt.process) { CloseHandle(attempt.process); attempt = {}; }
        if (!executableWindows(primary, path, false).empty()) {
            const std::wstring message = L"Приложение «" + path.filename().wstring() +
                L"» уже открыто на основном рабочем столе.\n\n"
                L"Закрыть его и повторить запуск во втором пространстве?";
            if (MessageBoxW(panel.window, message.c_str(), L"HideDesktop",
                    MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return;
            if (panel.alternate && !switchTo(primary, panel.window)) return;
            if (!closePrimaryInstance(path)) {
                if (panel.alternate) switchTo(workspace, panel.window);
                alert(panel.window, L"Программа ещё работает на основном столе. "
                    L"Сохраните данные и закройте её, затем повторите запуск.");
                return;
            }
        }
        retry = true;
        attempt = startOnWorkspace(path, command, target);
    }
    if (!attempt.process) {
        if (retry && panel.alternate) switchTo(workspace, panel.window);
        alert(panel.window, L"Не удалось запустить приложение.", attempt.error);
        return;
    }
    if (retry && launchDidNotOpenWorkspace(path, attempt)) {
        CloseHandle(attempt.process);
        if (panel.alternate) switchTo(workspace, panel.window);
        alert(panel.window, L"После повторного запуска окно приложения не появилось.");
        return;
    }
    { std::lock_guard lock(processMutex); processes.push_back(attempt.process); }
    if ((!panel.alternate || retry) && ensureRecovery(panel.window)) switchTo(workspace, panel.window);
}

int px(HWND window, int value) { return MulDiv(value, static_cast<int>(GetDpiForWindow(window)), 96); }
HWND child(Panel& panel, const wchar_t* cls, const wchar_t* text, DWORD style,
    int id, int x, int y, int w, int h) {
    HWND window = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style,
        px(panel.window, x), px(panel.window, y), px(panel.window, w), px(panel.window, h),
        panel.window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
    SendMessageW(window, WM_SETFONT, reinterpret_cast<WPARAM>(panel.font), TRUE);
    return window;
}
void setField(Panel& panel, Key key) {
    UINT modifiers = 0;
    if (key.modifiers & MOD_CONTROL) modifiers |= HOTKEYF_CONTROL;
    if (key.modifiers & MOD_ALT) modifiers |= HOTKEYF_ALT;
    if (key.modifiers & MOD_SHIFT) modifiers |= HOTKEYF_SHIFT;
    SendMessageW(panel.field, HKM_SETHOTKEY, MAKEWORD(key.vk, modifiers), 0);
}
Key getField(Panel& panel) {
    WORD value = static_cast<WORD>(SendMessageW(panel.field, HKM_GETHOTKEY, 0, 0));
    UINT mods = 0;
    if (HIBYTE(value) & HOTKEYF_CONTROL) mods |= MOD_CONTROL;
    if (HIBYTE(value) & HOTKEYF_ALT) mods |= MOD_ALT;
    if (HIBYTE(value) & HOTKEYF_SHIFT) mods |= MOD_SHIFT;
    return {mods, LOBYTE(value)};
}
void buildControls(Panel& panel) {
    panel.font = CreateFontW(-px(panel.window, 15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    panel.title = CreateFontW(-px(panel.window, 30), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    auto title = child(panel, L"STATIC", panel.alternate ? L"Второе пространство" : L"HideDesktop",
        SS_LEFT, 0, 28, 25, 480, 44);
    SendMessageW(title, WM_SETFONT, reinterpret_cast<WPARAM>(panel.title), TRUE);
    child(panel, L"STATIC", panel.alternate ? L"Запускайте приложения и возвращайтесь в любой момент." :
        L"Управление отдельным рабочим пространством Windows.", SS_LEFT, 0, 29, 76, 480, 25);
    panel.status = child(panel, L"STATIC", L"", SS_LEFT, 0, 29, 115, 480, 25);
    auto button = [&](const wchar_t* label, int id, int x, int y, int w) {
        return child(panel, L"BUTTON", label, BS_OWNERDRAW | WS_TABSTOP, id, x, y, w, 45);
    };
    if (panel.alternate) {
        button(L"Запустить приложение", Launch, 28, 154, 232);
        button(L"Вернуться на основной стол", SwitchSpace, 272, 154, 240);
        child(panel, L"STATIC", L"Аварийный возврат — Ctrl + Alt + F12", SS_LEFT, 0, 29, 222, 480, 25);
    } else {
        button(L"Создать пространство", CreateSpace, 28, 154, 232);
        button(L"Удалить пространство", RemoveSpace, 272, 154, 240);
        button(L"Переключить", SwitchSpace, 28, 212, 232);
        button(L"Запустить приложение", Launch, 272, 212, 240);
        child(panel, L"STATIC", L"Горячая клавиша переключения", SS_LEFT, 0, 28, 290, 480, 25);
        panel.field = child(panel, HOTKEY_CLASSW, L"", WS_TABSTOP | WS_BORDER,
            HotkeyField, 28, 326, 285, 45);
        SetWindowTheme(panel.field, L"DarkMode_Explorer", nullptr);
        setField(panel, configured);
        button(L"Сохранить", Save, 327, 326, 185);
        child(panel, L"STATIC", L"Аварийный возврат — Ctrl + Alt + F12   •   Сворачивание в трей",
            SS_LEFT, 0, 29, 400, 480, 26);
    }
}
void refresh(Panel& panel) {
    const wchar_t* text = panel.alternate ? L"Рабочее пространство активно" :
        running ? L"●  Пространство готово" : L"○  Пространство не создано";
    wchar_t previous[128]{};
    GetWindowTextW(panel.status, previous, 128);
    if (wcscmp(previous, text)) SetWindowTextW(panel.status, text);
    if (!panel.alternate) {
        EnableWindow(GetDlgItem(panel.window, CreateSpace), !running);
        for (int id : {RemoveSpace, SwitchSpace, Launch}) EnableWindow(GetDlgItem(panel.window, id), running);
    }
}
BOOL CALLBACK monitorProc(HMONITOR, HDC, LPRECT rect, LPARAM data) {
    auto& panel = *reinterpret_cast<Panel*>(data);
    HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, backgroundClass, nullptr,
        WS_POPUP, rect->left, rect->top, rect->right - rect->left, rect->bottom - rect->top,
        nullptr, nullptr, instance, &panel);
    if (window) {
        panel.backgrounds.push_back(window);
        SetWindowPos(window, HWND_BOTTOM, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE);
    }
    return TRUE;
}
void backgrounds(Panel& panel) {
    for (HWND window : panel.backgrounds) DestroyWindow(window);
    panel.backgrounds.clear();
    EnumDisplayMonitors(nullptr, nullptr, monitorProc, reinterpret_cast<LPARAM>(&panel));
}
bool tray(Panel& panel, bool add) {
    NOTIFYICONDATAW data{sizeof(data)};
    data.hWnd = panel.window;
    data.uID = 1;
    data.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    data.uCallbackMessage = trayMessage;
    data.hIcon = icon;
    wcscpy_s(data.szTip, L"HideDesktop");
    return Shell_NotifyIconW(add ? NIM_ADD : NIM_DELETE, &data) != FALSE;
}
void trayMenu(Panel& panel) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, Show, L"Открыть настройки");
    AppendMenuW(menu, MF_STRING | (running ? MF_GRAYED : 0), CreateSpace, L"Создать пространство");
    AppendMenuW(menu, MF_STRING | (!running ? MF_GRAYED : 0), SwitchSpace, L"Переключить");
    AppendMenuW(menu, MF_STRING | (!running ? MF_GRAYED : 0), Launch, L"Запустить приложение");
    AppendMenuW(menu, MF_STRING | (!running ? MF_GRAYED : 0), RemoveSpace, L"Удалить пространство");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, Exit, L"Выход");
    POINT point{};
    GetCursorPos(&point);
    SetForegroundWindow(panel.window);
    UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, point.x, point.y,
        0, panel.window, nullptr);
    DestroyMenu(menu);
    if (command) SendMessageW(panel.window, WM_COMMAND, command, 0);
    PostMessageW(panel.window, WM_NULL, 0, 0);
}
bool createWorkspace(Panel&);
bool removeWorkspace(Panel&);
void applyKey(Panel&);
void toggle(Panel& panel) {
    if (panel.alternate) switchTo(primary, panel.window);
    else if ((running || createWorkspace(panel)) && ensureRecovery(panel.window))
        switchTo(workspace, panel.window);
}
bool keyDown(int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; }
void keyboardToggle(Panel& panel) {
    std::lock_guard lock(keyboardMutex);
    if (GetTickCount64() - lastSwitch.load() < 250) return;
    const auto active = inputName();
    if (panel.alternate) {
        if (!_wcsicmp(active.c_str(), desktopName)) toggle(panel);
    } else if (!_wcsicmp(active.c_str(), L"Default")) toggle(panel);
    else if (!_wcsicmp(active.c_str(), desktopName)) returning();
}
void pollToggle(Panel& panel) {
    if (!panel.alternate || panel.registeredId) return;
    const auto key = panel.current;
    const bool down = keyDown(static_cast<int>(key.vk)) &&
        keyDown(VK_CONTROL) == ((key.modifiers & MOD_CONTROL) != 0) &&
        keyDown(VK_MENU) == ((key.modifiers & MOD_ALT) != 0) &&
        keyDown(VK_SHIFT) == ((key.modifiers & MOD_SHIFT) != 0);
    if (down && !panel.toggleDown) keyboardToggle(panel);
    panel.toggleDown = down;
}
void tick(Panel& panel) {
    pollToggle(panel);
    if (panel.alternate) {
        {
            std::lock_guard lock(stateMutex);
            if (pending) {
                updated = registerKey(panel, requested);
                pending = false;
                changed.notify_all();
            }
        }
        if (stopping && !busy) {
            DestroyWindow(panel.window);
            return;
        }
    } else if (workspace && !running) {
        returning();
        if (worker.joinable()) worker.join();
        CloseDesktop(workspace);
        workspace = nullptr;
    } else if (running && recoveryProcess &&
        WaitForSingleObject(recoveryProcess, 0) == WAIT_OBJECT_0) returning();
    refresh(panel);
}
LRESULT CALLBACK panelProc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
    if (message == WM_NCCREATE) {
        auto panel = static_cast<Panel*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        panel->window = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(panel));
    }
    auto panel = reinterpret_cast<Panel*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (!panel) return DefWindowProcW(window, message, wp, lp);
    if (message == taskbarCreated && !panel->alternate) { tray(*panel, true); return 0; }
    switch (message) {
    case WM_CREATE:
        buildControls(*panel);
        return SetTimer(window, 1, 50, nullptr) ? 0 : -1;
    case WM_TIMER: tick(*panel); return 0;
    case WM_HOTKEY:
        if (panel->registeredId && static_cast<int>(wp) == panel->registeredId) keyboardToggle(*panel);
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case CreateSpace: createWorkspace(*panel); break;
        case RemoveSpace: removeWorkspace(*panel); break;
        case SwitchSpace: toggle(*panel); break;
        case Launch: launch(*panel); break;
        case Save: applyKey(*panel); break;
        case Show: ShowWindow(window, SW_RESTORE); SetForegroundWindow(window); break;
        case Exit:
            if (closeWorkspaceApplications(*panel)) DestroyWindow(window);
            break;
        }
        return 0;
    case WM_CLOSE:
        if (panel->alternate) switchTo(primary, window);
        else ShowWindow(window, SW_HIDE);
        return 0;
    case WM_QUERYENDSESSION: returning(); return TRUE;
    case WM_ENDSESSION: if (wp) { returning(); DestroyWindow(window); } return 0;
    case WM_DISPLAYCHANGE: if (panel->alternate) backgrounds(*panel); return 0;
    case WM_DPICHANGED: {
        auto rect = reinterpret_cast<RECT*>(lp);
        SetWindowPos(window, nullptr, rect->left, rect->top, rect->right - rect->left,
            rect->bottom - rect->top, SWP_NOZORDER);
        while (HWND control = GetWindow(window, GW_CHILD)) DestroyWindow(control);
        DeleteObject(panel->font); DeleteObject(panel->title);
        buildControls(*panel);
        refresh(*panel);
        return 0;
    }
    case WM_ERASEBKGND: {
        RECT rect{};
        GetClientRect(window, &rect);
        FillRect(reinterpret_cast<HDC>(wp), &rect, backgroundBrush);
        return TRUE;
    }
    case WM_CTLCOLORSTATIC:
        SetTextColor(reinterpret_cast<HDC>(wp), fg);
        SetBkMode(reinterpret_cast<HDC>(wp), TRANSPARENT);
        return reinterpret_cast<LRESULT>(backgroundBrush);
    case WM_CTLCOLOREDIT:
        SetTextColor(reinterpret_cast<HDC>(wp), fg);
        SetBkColor(reinterpret_cast<HDC>(wp), surface);
        return reinterpret_cast<LRESULT>(surfaceBrush);
    case WM_DRAWITEM: {
        auto& draw = *reinterpret_cast<DRAWITEMSTRUCT*>(lp);
        bool primaryButton = draw.CtlID == SwitchSpace || draw.CtlID == Save;
        COLORREF fill = draw.itemState & ODS_DISABLED ? RGB(36, 37, 42) :
            draw.itemState & ODS_SELECTED ? RGB(74, 85, 103) : primaryButton ? accent : surface;
        HBRUSH brush = CreateSolidBrush(fill);
        HPEN pen = CreatePen(PS_SOLID, 1, draw.itemState & ODS_FOCUS ? accent : fill);
        auto oldBrush = SelectObject(draw.hDC, brush), oldPen = SelectObject(draw.hDC, pen);
        RoundRect(draw.hDC, draw.rcItem.left, draw.rcItem.top, draw.rcItem.right,
            draw.rcItem.bottom, px(window, 9), px(window, 9));
        SelectObject(draw.hDC, oldBrush); SelectObject(draw.hDC, oldPen);
        DeleteObject(brush); DeleteObject(pen);
        wchar_t label[128]{};
        GetWindowTextW(draw.hwndItem, label, 128);
        SetBkMode(draw.hDC, TRANSPARENT);
        SetTextColor(draw.hDC, draw.itemState & ODS_DISABLED ? muted : primaryButton ? bg : fg);
        auto oldFont = SelectObject(draw.hDC, panel->font);
        DrawTextW(draw.hDC, label, -1, &draw.rcItem, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        SelectObject(draw.hDC, oldFont);
        return TRUE;
    }
    case trayMessage:
        if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) trayMenu(*panel);
        else if (lp == WM_LBUTTONDBLCLK) SendMessageW(window, WM_COMMAND, Show, 0);
        return 0;
    case WM_DESTROY:
        KillTimer(window, 1);
        if (panel->registeredId) UnregisterHotKey(window, panel->registeredId);
        if (!panel->alternate) tray(*panel, false);
        for (HWND background : panel->backgrounds) DestroyWindow(background);
        panel->backgrounds.clear();
        DeleteObject(panel->font); DeleteObject(panel->title);
        PostQuitMessage(0);
        return 0;
    default: return DefWindowProcW(window, message, wp, lp);
    }
}
LRESULT CALLBACK backgroundProc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
    if (message == WM_NCCREATE) {
        auto panel = reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(panel));
    }
    if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (message == WM_LBUTTONUP) {
        auto panel = reinterpret_cast<Panel*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (panel && panel->window) {
            ShowWindow(panel->window, SW_RESTORE);
            SetWindowPos(panel->window, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
            SetForegroundWindow(panel->window);
        }
        return 0;
    }
    return DefWindowProcW(window, message, wp, lp);
}
HWND makePanel(Panel& panel) {
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    const DWORD extendedStyle = WS_EX_TOOLWINDOW;
    UINT dpi = GetDpiForSystem();
    RECT rect{0, 0, MulDiv(540, static_cast<int>(dpi), 96),
        MulDiv(panel.alternate ? 268 : 450, static_cast<int>(dpi), 96)};
    AdjustWindowRectExForDpi(&rect, style, FALSE, extendedStyle, dpi);
    HWND window = CreateWindowExW(extendedStyle, panelClass, L"HideDesktop", style, CW_USEDEFAULT, CW_USEDEFAULT,
        rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr, instance, &panel);
    if (!window) return nullptr;
    BOOL dark = TRUE;
    DwmSetWindowAttribute(window, 20, &dark, sizeof(dark));
    MONITORINFO info{sizeof(info)};
    if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY), &info)) {
        int width = rect.right - rect.left, height = rect.bottom - rect.top;
        SetWindowPos(window, nullptr, info.rcWork.left + (info.rcWork.right - info.rcWork.left - width) / 2,
            info.rcWork.top + (info.rcWork.bottom - info.rcWork.top - height) / 2, 0, 0,
            SWP_NOZORDER | SWP_NOSIZE);
    }
    return window;
}
void loop(HWND window) {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(window, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
}
void workspaceThread(Key key) {
    HDESK desktop = OpenDesktopW(desktopName, 0, FALSE, desktopAccess);
    if (!desktop) desktop = CreateDesktopW(desktopName, nullptr, nullptr, 0, desktopAccess, nullptr);
    DWORD error = desktop ? 0 : GetLastError();
    std::jthread emergency;
    Panel panel{};
    panel.alternate = true;
    if (!error && !SetThreadDesktop(desktop)) error = GetLastError();
    if (!error) {
        backgrounds(panel);
        if (!makePanel(panel)) error = GetLastError();
        else if (!registerKey(panel, key)) error = GetLastError();
        else {
            error = startEmergencyMonitor(desktop, emergency);
            if (!error) ShowWindow(panel.window, SW_SHOW);
        }
    }
    {
        std::lock_guard lock(stateMutex);
        workspace = desktop;
        startupError = error;
        ready = true;
        running = !error;
    }
    changed.notify_all();
    if (!error) loop(panel.window);
    else {
        if (panel.window) DestroyWindow(panel.window);
        for (HWND window : panel.backgrounds) DestroyWindow(window);
    }
    if (emergency.joinable()) {
        emergency.request_stop();
        emergency.join();
    }
    if (!stopping) returning();
    running = false;
}
bool createWorkspace(Panel& panel) {
    if (running) return true;
    if (!ensureRecovery(panel.window)) return false;
    if (worker.joinable()) worker.join();
    if (workspace) { CloseDesktop(workspace); workspace = nullptr; }
    stopping = false;
    {
        std::lock_guard lock(stateMutex);
        ready = false;
        startupError = 0;
        pending = false;
    }
    try { worker = std::thread(workspaceThread, configured); }
    catch (const std::system_error&) { alert(panel.window, L"Could not start the workspace."); return false; }
    std::unique_lock lock(stateMutex);
    changed.wait(lock, [] { return ready; });
    DWORD error = startupError;
    lock.unlock();
    if (error) {
        worker.join();
        if (workspace) { CloseDesktop(workspace); workspace = nullptr; }
        alert(panel.window, L"Workspace initialization or hotkey registration failed.", error);
        return false;
    }
    refresh(panel);
    return true;
}
bool removeWorkspace(Panel& panel) {
    if (!running) return true;
    if (busy.exchange(true)) {
        alert(panel.window, L"Close applications and dialogs in the workspace first.");
        return false;
    }
    if (hasApplications()) {
        busy = false;
        alert(panel.window, L"Close applications and dialogs in the workspace first.");
        return false;
    }
    if (!returning()) {
        busy = false;
        alert(panel.window, L"Could not restore the main desktop.");
        return false;
    }
    stopping = true;
    busy = false;
    worker.join();
    if (!CloseDesktop(workspace)) {
        alert(panel.window, L"Could not close the desktop handle.", GetLastError());
        return false;
    }
    workspace = nullptr;
    refresh(panel);
    return true;
}
bool updateWorker(Key key) {
    if (!running) return true;
    std::unique_lock lock(stateMutex);
    requested = key;
    pending = true;
    bool complete = changed.wait_for(lock, std::chrono::seconds(3), [] { return !pending; });
    if (!complete) pending = false;
    return complete && updated;
}
void applyKey(Panel& panel) {
    Key key = getField(panel), old = configured;
    if (!valid(key)) {
        alert(panel.window, L"Choose a combination with Ctrl, Alt or Shift. F12 is reserved.");
        setField(panel, old);
        return;
    }
    if (panel.registeredId && panel.current == key) {
        if (!saveConfig(key)) alert(panel.window, L"config.json could not be saved.");
        return;
    }
    const int newId = panel.registeredId == 1 ? 2 : 1;
    if (!RegisterHotKey(panel.window, newId, key.modifiers | MOD_NOREPEAT, key.vk)) {
        alert(panel.window, L"The hotkey is unavailable.", GetLastError());
        setField(panel, old);
        return;
    }
    if (!updateWorker(key)) {
        UnregisterHotKey(panel.window, newId);
        alert(panel.window, L"The hotkey could not be registered in the workspace.");
        setField(panel, configured);
        return;
    }
    if (panel.registeredId) UnregisterHotKey(panel.window, panel.registeredId);
    panel.registeredId = newId;
    panel.current = key;
    configured = key;
    if (!saveConfig(key)) alert(panel.window, L"The hotkey is active, but config.json could not be saved.");
}
HICON makeIcon() {
    HDC screen = GetDC(nullptr), dc = CreateCompatibleDC(screen);
    HBITMAP color = CreateCompatibleBitmap(screen, 32, 32);
    HBITMAP mask = CreateBitmap(32, 32, 1, 1, nullptr);
    auto old = SelectObject(dc, color);
    RECT box{0, 0, 32, 32}, back{4, 4, 24, 23}, front{10, 11, 29, 29}, outline{12, 13, 27, 27};
    HBRUSH blue = CreateSolidBrush(accent);
    FillRect(dc, &box, backgroundBrush); FillRect(dc, &back, blue);
    FillRect(dc, &front, surfaceBrush); FrameRect(dc, &outline, blue);
    SelectObject(dc, mask);
    PatBlt(dc, 0, 0, 32, 32, BLACKNESS);
    SelectObject(dc, old);
    ICONINFO info{TRUE, 0, 0, mask, color};
    HICON result = CreateIconIndirect(&info);
    DeleteObject(blue); DeleteObject(color); DeleteObject(mask);
    DeleteDC(dc); ReleaseDC(nullptr, screen);
    return result;
}

bool testTrayExit(Panel& panel, std::ostream& log) {
    if (!createWorkspace(panel)) return false;
    wchar_t systemDirectory[MAX_PATH]{};
    if (!GetSystemDirectoryW(systemDirectory, MAX_PATH)) return false;
    struct TestProcess {
        HANDLE handle;
        DWORD pid;
        const wchar_t* name;
    };
    std::vector<TestProcess> children;
    bool started = true;
    for (const wchar_t* name : {L"charmap.exe", L"winver.exe"}) {
        const auto path = std::filesystem::path(systemDirectory) / name;
        std::wstring command = L"\"" + path.wstring() + L"\"", target = qualifiedName;
        STARTUPINFOW si{sizeof(si)};
        si.lpDesktop = target.data();
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
                nullptr, systemDirectory, &si, &pi)) {
            started = false;
            break;
        }
        CloseHandle(pi.hThread);
        children.push_back({pi.hProcess, pi.dwProcessId, name});
        if (children.size() == 1) {
            HANDLE copy = nullptr;
            if (DuplicateHandle(GetCurrentProcess(), pi.hProcess, GetCurrentProcess(),
                    &copy, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
                std::lock_guard lock(processMutex);
                processes.push_back(copy);
            } else started = false;
        }
    }
    bool readyToClose = false;
    for (int attempt = 0; started && attempt < 60; ++attempt) {
        const auto visible = applicationWindows(workspace);
        if (std::all_of(children.begin(), children.end(), [&](const TestProcess& child) {
                return hasWindow(visible, child.pid);
            })) {
            readyToClose = true;
            break;
        }
        Sleep(50);
    }
    log << "Tray exit test windows: " << readyToClose << "\n";
    if (readyToClose) SendMessageW(panel.window, WM_COMMAND, Exit, 0);
    bool controllerClosed = readyToClose && !IsWindow(panel.window);
    bool allClosed = controllerClosed;
    for (const auto& child : children) {
        const bool closed = WaitForSingleObject(child.handle, 1000) == WAIT_OBJECT_0;
        log << "Tray exit process " << std::filesystem::path(child.name).string()
            << ": " << closed << "\n";
        allClosed = allClosed && closed;
        // Only dispose of processes that this isolated test itself created.
        if (!closed) {
            TerminateProcess(child.handle, ERROR_CANCELLED);
            WaitForSingleObject(child.handle, 2000);
        }
        CloseHandle(child.handle);
    }
    log << "Tray exit controller: " << controllerClosed << "\n";
    return allClosed;
}

int testWorkspaceAudio() {
    std::ofstream log("HideDesktop-audio-test.log", std::ios::trunc);
    const std::wstring suffix = std::to_wstring(GetCurrentProcessId());
    const std::wstring name = L"HideDesktop.AudioTest." + suffix;
    HDESK testDesktop = nullptr;
    std::thread createDesktop([&] {
        testDesktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, desktopAccess, nullptr);
    });
    createDesktop.join();
    if (!testDesktop) {
        log << "Test Desktop creation failed.\n";
        return 2;
    }
    const std::wstring alternateReadyName = L"Local\\HideDesktop.AudioTest.AltReady." + suffix;
    const std::wstring primaryReadyName = L"Local\\HideDesktop.AudioTest.MainReady." + suffix;
    const std::wstring stopName = L"Local\\HideDesktop.AudioTest.Stop." + suffix;
    HANDLE alternateReady = CreateEventW(nullptr, TRUE, FALSE, alternateReadyName.c_str());
    HANDLE primaryReady = CreateEventW(nullptr, TRUE, FALSE, primaryReadyName.c_str());
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, stopName.c_str());
    if (!alternateReady || !primaryReady || !stop) {
        if (alternateReady) CloseHandle(alternateReady);
        if (primaryReady) CloseHandle(primaryReady);
        if (stop) CloseHandle(stop);
        CloseDesktop(testDesktop);
        return 2;
    }
    std::thread primaryProbe([&] { runSilentAudioProbe(primaryReadyName.c_str(), stopName.c_str()); });
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    std::wstring command = L"\"" + path + L"\" --audio-probe \"" +
        alternateReadyName + L"\" \"" + stopName + L"\"";
    std::wstring target = L"WinSta0\\" + name;
    STARTUPINFOW si{sizeof(si)};
    si.lpDesktop = target.data();
    PROCESS_INFORMATION child{};
    const bool started = CreateProcessW(path.c_str(), command.data(), nullptr, nullptr,
        FALSE, 0, nullptr, nullptr, &si, &child) != FALSE;
    if (started) CloseHandle(child.hThread);
    HANDLE readyEvents[] = {alternateReady, primaryReady};
    const bool probesReady = started && WaitForMultipleObjects(2, readyEvents, TRUE, 5000) == WAIT_OBJECT_0;
    bool altBefore = false, mainBefore = false, altHidden = false, mainHidden = false,
        altRestored = false, mainRestored = false;
    bool before = false, hidden = false, restored = false;
    if (probesReady) {
        WorkspaceAudio audio(GetCurrentProcessId(), name.c_str());
        for (int attempt = 0; attempt < 20 && !before; ++attempt) {
            before = queryAudioProbeMute(child.dwProcessId, altBefore) &&
                queryAudioProbeMute(GetCurrentProcessId(), mainBefore);
            if (!before) Sleep(100);
        }
        for (int attempt = 0; before && attempt < 20; ++attempt) {
            audio.update(true);
            hidden = queryAudioProbeMute(child.dwProcessId, altHidden) &&
                queryAudioProbeMute(GetCurrentProcessId(), mainHidden) &&
                altHidden && mainHidden == mainBefore;
            if (hidden) break;
            Sleep(100);
        }
        audio.update(false);
        restored = queryAudioProbeMute(child.dwProcessId, altRestored) &&
            queryAudioProbeMute(GetCurrentProcessId(), mainRestored) &&
            altRestored == altBefore && mainRestored == mainBefore;
    }
    bool automaticMute = false;
    if (probesReady && before && hidden && restored) {
        // Exercise the real recovery process while the test Desktop is
        // invisible, in addition to testing both audio policy transitions.
        desktopName = name.c_str();
        if (ensureRecovery(nullptr)) {
            for (int attempt = 0; attempt < 30; ++attempt) {
                bool alternateMuted = false, primaryMuted = false;
                automaticMute = queryAudioProbeMute(child.dwProcessId, alternateMuted) &&
                    queryAudioProbeMute(GetCurrentProcessId(), primaryMuted) &&
                    alternateMuted && primaryMuted == mainBefore;
                if (automaticMute) break;
                Sleep(100);
            }
        }
    }
    const bool passed = probesReady && before && !altBefore && hidden && restored && automaticMute;
    log << "Silent WASAPI render sessions: " << probesReady << "\n"
        << "Initial session mutes known: " << before << "\n"
        << "Alternate session muted: " << (hidden && altHidden) << "\n"
        << "Primary session preserved: " << (hidden && mainHidden == mainBefore) << "\n"
        << "Original mute states restored: " << restored << "\n"
        << "Recovery process muted hidden desktop automatically: " << automaticMute << "\n"
        << "Result: " << (passed ? 0 : 2) << "\n";
    SetEvent(stop);
    primaryProbe.join();
    if (started) {
        WaitForSingleObject(child.hProcess, 5000);
        CloseHandle(child.hProcess);
    }
    CloseHandle(alternateReady);
    CloseHandle(primaryReady);
    CloseHandle(stop);
    CloseDesktop(testDesktop);
    return passed ? 0 : 2;
}

int testBrowserIsolation(const std::filesystem::path& executable) {
    std::ofstream log("HideDesktop-browser-test.log", std::ios::trunc);
    const auto suffix = std::to_wstring(GetCurrentProcessId());
    const std::wstring names[] = {L"HideDesktop.BrowserTest.A." + suffix, L"HideDesktop.BrowserTest.B." + suffix};
    HDESK desktops[2]{};
    std::thread createDesktops([&] {
        for (size_t index = 0; index < 2; ++index)
            desktops[index] = CreateDesktopW(names[index].c_str(), nullptr, nullptr, 0, desktopAccess, nullptr);
    });
    createDesktops.join();
    HDESK original = OpenDesktopW(L"Default", 0, FALSE, DESKTOP_READOBJECTS | DESKTOP_ENUMERATE);
    std::error_code error;
    const auto temporary = std::filesystem::temp_directory_path(error);
    const auto profileRoot = temporary / (L"HideDesktop.BrowserTest." + suffix);
    const bool profilesCreated = !error && std::filesystem::create_directory(profileRoot, error) && !error;
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    PROCESS_INFORMATION children[2]{};
    auto jobWindows = [&](HDESK desktop) {
        auto windows = applicationWindows(desktop);
        std::erase_if(windows, [&](const ApplicationWindow& window) {
            HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, window.pid);
            BOOL member = FALSE;
            if (process) {
                IsProcessInJob(process, job, &member);
                CloseHandle(process);
            }
            return !member;
        });
        return windows;
    };
    bool passed = desktops[0] && desktops[1] && original && profilesCreated && job &&
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    DWORD owners[2]{};
    for (size_t index = 0; passed && index < 2; ++index) {
        std::wstring command;
        passed = workspaceLaunchCommand(executable, profileRoot / (index == 0 ? L"one" : L"two"),
            command, error);
        if (!passed || command == L"\"" + executable.wstring() + L"\"") {
            passed = false;
            break;
        }
        if (command.find(L"--user-data-dir=") != std::wstring::npos)
            command += L" --disable-background-networking --disable-sync";
        command += L" about:blank";
        std::wstring target = L"WinSta0\\" + names[index];
        const std::wstring directory = executable.parent_path().wstring();
        STARTUPINFOW si{sizeof(si)};
        si.lpDesktop = target.data();
        auto& child = children[index];
        passed = CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
            CREATE_SUSPENDED, nullptr, directory.c_str(), &si, &child) != FALSE;
        if (!passed) break;
        if (!AssignProcessToJobObject(job, child.hProcess)) {
            // This is a suspended, test-only process with a new empty profile.
            TerminateProcess(child.hProcess, ERROR_CANCELLED);
            passed = false;
            break;
        }
        ResumeThread(child.hThread);
        for (int attempt = 0; attempt < 200; ++attempt) {
            const auto windows = jobWindows(desktops[index]);
            if (!windows.empty()) {
                owners[index] = windows.front().pid;
                break;
            }
            Sleep(100);
        }
        passed = owners[index] != 0;
        log << "Browser instance " << index + 1 << " has workspace window: " << passed << "\n";
    }
    const bool simultaneous = passed && owners[0] != owners[1] &&
        !jobWindows(desktops[0]).empty() && !jobWindows(desktops[1]).empty();
    const bool primaryUnaffected = original && job && jobWindows(original).empty();
    passed = simultaneous && primaryUnaffected;
    log << "Two independent visible browser instances: " << simultaneous << "\n"
        << "No test browser window on actual primary desktop: " << primaryUnaffected << "\n"
        << "Result: " << (passed ? 0 : 2) << "\n";
    if (job) {
        for (HDESK desktop : desktops) {
            if (desktop) for (const auto& window : jobWindows(desktop))
                PostMessageW(window.window, WM_CLOSE, 0, 0);
        }
        for (const auto& child : children) if (child.hProcess) WaitForSingleObject(child.hProcess, 2000);
        CloseHandle(job);
    }
    for (const auto& child : children) {
        if (child.hThread) CloseHandle(child.hThread);
        if (child.hProcess) {
            WaitForSingleObject(child.hProcess, 2000);
            CloseHandle(child.hProcess);
        }
    }
    for (HDESK desktop : desktops) if (desktop) CloseDesktop(desktop);
    if (original) CloseDesktop(original);
    if (profilesCreated) std::filesystem::remove_all(profileRoot, error);
    return passed ? 0 : 2;
}

LRESULT CALLBACK instanceProbeProc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
    if (message == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wp, lp);
}
int singleInstanceProbe(HINSTANCE module, const wchar_t* name) {
    HANDLE singleton = CreateMutexW(nullptr, FALSE, name);
    if (!singleton) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(singleton);
        return 0;
    }
    WNDCLASSW cls{};
    cls.hInstance = module;
    cls.lpszClassName = L"HideDesktop.SingleInstanceProbe";
    cls.lpfnWndProc = instanceProbeProc;
    cls.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    RegisterClassW(&cls);
    HWND window = CreateWindowExW(0, cls.lpszClassName, L"Single instance probe",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 320, 180,
        nullptr, nullptr, module, nullptr);
    if (window) loop(window);
    CloseHandle(singleton);
    return window ? 0 : 1;
}
int testSingleInstanceLaunch() {
    std::ofstream log("HideDesktop-single-instance-test.log", std::ios::trunc);
    const auto suffix = std::to_wstring(GetCurrentProcessId());
    const std::wstring primaryName = L"HideDesktop.InstanceTest.Main." + suffix;
    const std::wstring workspaceName = L"HideDesktop.InstanceTest.Secondary." + suffix;
    std::thread creator([&] {
        primary = CreateDesktopW(primaryName.c_str(), nullptr, nullptr, 0, desktopAccess, nullptr);
        workspace = CreateDesktopW(workspaceName.c_str(), nullptr, nullptr, 0, desktopAccess, nullptr);
    });
    creator.join();
    std::wstring image(32768, L'\0');
    image.resize(GetModuleFileNameW(nullptr, image.data(), static_cast<DWORD>(image.size())));
    const std::filesystem::path executable(image);
    const std::wstring command = L"\"" + image + L"\" --single-instance-probe Local\\HideDesktop.InstanceTest." + suffix;
    LaunchAttempt original{}, failed{}, moved{};
    auto waitWindow = [&](HDESK desktop, DWORD pid) {
        for (int attempt = 0; attempt < 50; ++attempt) {
            if (hasWindow(applicationWindows(desktop), pid)) return true;
            Sleep(100);
        }
        return false;
    };
    if (primary && workspace) original = startOnWorkspace(executable, command, L"WinSta0\\" + primaryName);
    const bool opened = original.process && waitWindow(primary, original.pid);
    if (opened) failed = startOnWorkspace(executable, command, L"WinSta0\\" + workspaceName);
    const bool detected = opened && !executableWindows(primary, executable).empty() &&
        launchDidNotOpenWorkspace(executable, failed);
    const bool preserved = detected && WaitForSingleObject(original.process, 0) == WAIT_TIMEOUT;
    const bool closed = preserved && closePrimaryInstance(executable) &&
        WaitForSingleObject(original.process, 0) == WAIT_OBJECT_0;
    if (closed) moved = startOnWorkspace(executable, command, L"WinSta0\\" + workspaceName);
    const bool retried = moved.process && waitWindow(workspace, moved.pid) &&
        executableWindows(primary, executable).empty();
    log << "Original application on primary desktop: " << opened << "\n"
        << "Blocked second launch detected: " << detected << "\n"
        << "Original process remains before confirmation: " << preserved << "\n"
        << "Confirmed close completed: " << closed << "\n"
        << "Application reopened on workspace: " << retried << "\n"
        << "Result: " << (retried ? 0 : 2) << "\n";
    for (const auto& window : applicationWindows(workspace)) PostMessageW(window.window, WM_CLOSE, 0, 0);
    for (const auto& test : {original, failed, moved}) {
        if (!test.process) continue;
        if (WaitForSingleObject(test.process, 2000) == WAIT_TIMEOUT)
            TerminateProcess(test.process, ERROR_CANCELLED);
        CloseHandle(test.process);
    }
    if (workspace) CloseDesktop(workspace);
    if (primary) CloseDesktop(primary);
    return retried ? 0 : 2;
}
int testSteamDetection(const std::filesystem::path& executable) {
    std::ofstream log("HideDesktop-steam-test.log", std::ios::trunc);
    primary = OpenDesktopW(L"Default", 0, FALSE, DESKTOP_READOBJECTS | DESKTOP_ENUMERATE);
    workspace = OpenDesktopW(desktopName, 0, FALSE, DESKTOP_READOBJECTS | DESKTOP_ENUMERATE);
    const auto visible = executableWindows(primary, executable);
    const auto allPrimary = executableWindows(primary, executable, false);
    const auto allWorkspace = executableWindows(workspace, executable, false);
    const bool prompt = steamBlockedOnPrimary(executable);
    log << "Visible Steam windows on primary: " << visible.size() << "\n"
        << "All Steam windows on primary: " << allPrimary.size() << "\n"
        << "Steam windows on secondary: " << allWorkspace.size() << "\n"
        << "Offer to close Steam before launching: " << prompt << "\n"
        << "Result: " << (prompt ? 0 : 2) << "\n";
    if (workspace) CloseDesktop(workspace);
    if (primary) CloseDesktop(primary);
    return prompt ? 0 : 2;
}
} // namespace

int WINAPI wWinMain(HINSTANCE module, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* args = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (args && argc == 3 && wcscmp(args[1], L"--steam-detection-test") == 0) {
        const auto executable = std::filesystem::path(args[2]);
        LocalFree(args);
        return testSteamDetection(executable);
    }
    if (args && argc == 3 && wcscmp(args[1], L"--single-instance-probe") == 0) {
        int result = singleInstanceProbe(module, args[2]);
        LocalFree(args);
        return result;
    }
    if (args && argc == 2 && wcscmp(args[1], L"--single-instance-self-test") == 0) {
        LocalFree(args);
        return testSingleInstanceLaunch();
    }
    if (args && argc == 3 && wcscmp(args[1], L"--browser-self-test") == 0) {
        const auto browser = std::filesystem::path(args[2]);
        LocalFree(args);
        return testBrowserIsolation(browser);
    }
    if (args && argc == 2 && wcscmp(args[1], L"--audio-self-test") == 0) {
        LocalFree(args);
        return testWorkspaceAudio();
    }
    if (args && argc == 3 && wcscmp(args[1], L"--probe-desktop") == 0) {
        const bool correct = _wcsicmp(nameOf(GetThreadDesktop(GetCurrentThreadId())).c_str(), args[2]) == 0;
        LocalFree(args);
        return correct ? 0 : 3;
    }
    if (args && argc == 4 && wcscmp(args[1], L"--audio-probe") == 0) {
        int code = runSilentAudioProbe(args[2], args[3]);
        LocalFree(args);
        return code;
    }
    if (args && (argc == 4 || argc == 5) && wcscmp(args[1], L"--watch") == 0) {
        if (argc == 5) desktopName = args[4];
        int code = recover(wcstoul(args[2], nullptr, 10), args[3]);
        LocalFree(args);
        return code;
    }
    selfTest = args && argc == 2 && wcscmp(args[1], L"--self-test") == 0;
    if (args) LocalFree(args);
    std::wstring testName, testQualifiedName;
    if (selfTest) {
        std::ofstream("HideDesktop-selftest.log", std::ios::trunc);
        testName = L"HideDesktop.SelfTest." + std::to_wstring(GetCurrentProcessId());
        testQualifiedName = L"WinSta0\\" + testName;
        desktopName = testName.c_str();
        qualifiedName = testQualifiedName.c_str();
    }
    HANDLE singleton = CreateMutexW(nullptr, FALSE, L"Local\\HideDesktop.Controller");
    if (!singleton || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (singleton) CloseHandle(singleton);
        alert(nullptr, L"HideDesktop is already running or its instance lock is unavailable.");
        return 1;
    }
    instance = module;
    primary = OpenDesktopW(L"Default", 0, FALSE, DESKTOP_READOBJECTS | DESKTOP_SWITCHDESKTOP);
    if (!primary || _wcsicmp(nameOf(GetThreadDesktop(GetCurrentThreadId())).c_str(), L"Default")) {
        alert(nullptr, L"Start HideDesktop from the normal Windows desktop.");
        if (primary) CloseDesktop(primary);
        CloseHandle(singleton);
        return 1;
    }
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_WIN95_CLASSES | ICC_HOTKEY_CLASS};
    InitCommonControlsEx(&controls);
    backgroundBrush = CreateSolidBrush(bg);
    surfaceBrush = CreateSolidBrush(surface);
    icon = makeIcon();
    WNDCLASSEXW cls{sizeof(cls)};
    cls.hInstance = instance;
    cls.lpfnWndProc = panelProc;
    cls.lpszClassName = panelClass;
    cls.hIcon = icon;
    cls.hIconSm = icon;
    cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cls.hbrBackground = backgroundBrush;
    RegisterClassExW(&cls);
    cls.lpfnWndProc = backgroundProc;
    cls.lpszClassName = backgroundClass;
    RegisterClassExW(&cls);
    taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    configured = selfTest ? Key{} : loadConfig();
    std::error_code configError;
    if (!selfTest && !configPath.empty() && !std::filesystem::exists(configPath, configError))
        saveConfig(configured);
    Panel main{};
    HWND window = makePanel(main);
    int result = window ? 0 : 1;
    if (window) {
        bool registered = registerKey(main, configured);
        if (!registered) alert(window, L"The switching hotkey is unavailable. Choose another.", GetLastError());
        refresh(main);
        if (selfTest) {
            const bool backgroundController = !IsWindowVisible(window) &&
                (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0;
            const bool created = registered && createWorkspace(main);
            const bool correctDesktop = created && !_wcsicmp(nameOf(workspace).c_str(), desktopName);
            bool childCorrect = false;
            if (correctDesktop) {
                std::wstring path(32768, L'\0');
                path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
                std::wstring cmd = L"\"" + path + L"\" --probe-desktop \"" + desktopName + L"\"", target = qualifiedName;
                STARTUPINFOW si{sizeof(si)};
                si.lpDesktop = target.data();
                PROCESS_INFORMATION pi{};
                if (CreateProcessW(path.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
                    DWORD code = 3;
                    childCorrect = WaitForSingleObject(pi.hProcess, 5000) == WAIT_OBJECT_0 &&
                        GetExitCodeProcess(pi.hProcess, &code) && code == 0;
                    CloseHandle(pi.hThread);
                    CloseHandle(pi.hProcess);
                }
            }
            Key alternative{MOD_CONTROL | MOD_ALT, VK_F10};
            bool changedKey = created && registerKey(main, alternative) && updateWorker(alternative)
                && registerKey(main, configured) && updateWorker(configured);
            const bool removed = created && removeWorkspace(main);
            std::ofstream log("HideDesktop-selftest.log", std::ios::app);
            log << "Background controller: " << backgroundController << "\n"
                << "Default hotkey: " << registered << "\n"
                << "Recovery process and desktop: " << correctDesktop << "\n"
                << "Child desktop assignment: " << childCorrect << "\n"
                << "Hotkey update and restore: " << changedKey << "\n"
                << "Workspace removal: " << removed << "\n";
            bool trayExit = removed && testTrayExit(main, log);
            result = backgroundController && correctDesktop && childCorrect && changedKey &&
                removed && trayExit ? 0 : 2;
            log << "Result: " << result << "\n";
            if (IsWindow(window)) DestroyWindow(window);
        } else {
            const bool trayAvailable = tray(main, true);
            if (!trayAvailable || !registered) ShowWindow(window, SW_SHOW);
            loop(window);
        }
    } else alert(nullptr, L"Could not create the controller window.", GetLastError());
    returning();
    stopping = true;
    if (worker.joinable()) worker.join();
    if (workspace) CloseDesktop(workspace);
    for (HANDLE process : processes) CloseHandle(process);
    if (recoveryProcess) CloseHandle(recoveryProcess);
    if (audioChanged) CloseHandle(audioChanged);
    CloseDesktop(primary);
    CloseHandle(singleton);
    DestroyIcon(icon);
    DeleteObject(backgroundBrush); DeleteObject(surfaceBrush);
    return result;
}
