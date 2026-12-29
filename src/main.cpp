#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <tlhelp32.h>
#include "workspace_audio.h"
#include "console_launch.h"
#include "browser_launch.h"
#include "workspace_taskbar.h"
#include "workspace_overlay.h"
#include "workspace_screenshot.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <optional>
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
constexpr UINT screenshotMessage = WM_APP + 2;
constexpr UINT cycleWindowMessage = WM_APP + 3;
constexpr int screenshotHotkeyId = 3;
constexpr wchar_t settingsEventName[] = L"Local\\HideDesktop.ShowSettings";
enum ControlId { CreateSpace = 100, RemoveSpace, SwitchSpace, Launch, Save, HotkeyField, Exit, Show, TraySetting,
    ShortcutPath, BrowseShortcut, SaveShortcut, SavedShortcuts, DeleteShortcut };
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
    bool screenshotRegistered = false;
    bool toggleDown = false;
    bool workspaceWasActive = false;
    Key current{};
    std::wstring notice;
    ULONGLONG noticeUntil = 0;
    std::vector<HWND> backgrounds;
    HWND shortcutList = nullptr;
    HIMAGELIST shortcutIcons = nullptr;
    std::vector<std::filesystem::path> shortcuts;
    unsigned shortcutRevision = 0;
    std::unique_ptr<WorkspaceTaskbars> taskbars;
    std::unique_ptr<WorkspaceOverlay> overlay;
};
HINSTANCE instance;
HDESK primary, workspace;
HANDLE recoveryProcess;
HANDLE audioChanged;
HANDLE settingsEvent;
HBRUSH backgroundBrush, surfaceBrush;
HICON icon;
UINT taskbarCreated;
bool selfTest = false;
bool showTrayIcon = true;
std::thread worker;
std::atomic_bool running{}, stopping{}, busy{};
std::atomic_uint shortcutRevision{};
std::atomic<ULONGLONG> lastSwitch{};
std::mutex stateMutex, processMutex, keyboardMutex;
std::mutex audioEventMutex;
std::mutex recoveryMutex;
std::condition_variable changed;
bool ready{}, pending{}, updated{};
DWORD startupError{};
Key configured{}, requested{};
std::vector<HANDLE> processes;
struct LaunchRecord {
    HANDLE process;
    DWORD pid;
    std::filesystem::path executable;
    std::wstring command;
    bool onPrimary;
    std::filesystem::path directory;
};
std::vector<LaunchRecord> launchRecords;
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
void alertLaunchFailure(HWND owner, const std::filesystem::path& executable, DWORD error) {
    if (error == ERROR_ELEVATION_REQUIRED) {
        const std::wstring message = L"Windows требует прав администратора для запуска «" +
            executable.filename().wstring() + L"».\n\n"
            L"HideDesktop запускает приложения с обычными правами. "
            L"Запуск отменён. Код ошибки Windows 740.";
        alert(owner, message.c_str());
        return;
    }
    alert(owner, L"Не удалось запустить приложение.", error);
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
        key.vk != VK_F12 && key.vk != VK_SNAPSHOT && key.vk != VK_SHIFT && key.vk != VK_CONTROL &&
        key.vk != VK_MENU && !(key.vk == VK_TAB && (key.modifiers == MOD_ALT || key.modifiers == (MOD_ALT | MOD_SHIFT))) &&
        !(key.vk == VK_F11 && key.modifiers == (MOD_CONTROL | MOD_ALT | MOD_SHIFT));
}
Key loadConfig() {
    PWSTR folder = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &folder))) return {};
    configPath = std::filesystem::path(folder) / L"HideDesktop" / L"config.json";
    CoTaskMemFree(folder);
    std::ifstream file(configPath, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(file)), {});
    std::regex pattern(R"(^\s*\{\s*"modifiers"\s*:\s*([0-9]{1,3})\s*,\s*"key"\s*:\s*([0-9]{1,3})(?:\s*,\s*"showTrayIcon"\s*:\s*(true|false))?\s*\}\s*$)");
    std::smatch match;
    if (!std::regex_match(text, match, pattern)) return {};
    if (match[3].matched) showTrayIcon = match[3] == "true";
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
    file << "{\n  \"modifiers\": " << key.modifiers << ",\n  \"key\": " << key.vk <<
        ",\n  \"showTrayIcon\": " << (showTrayIcon ? "true" : "false") << "\n}\n";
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
DWORD startEmergencyMonitor(HDESK desktop, HWND panelWindow, bool screenshotRegistered, std::jthread& monitor) {
    std::promise<DWORD> initialized;
    auto result = initialized.get_future();
    try {
        monitor = std::jthread([desktop, panelWindow, screenshotRegistered,
                ready = std::move(initialized)](std::stop_token stop) mutable {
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
            bool screenshotHeld = false;
            bool altTabHeld = false, cycling = false;
            while (!stop.stop_requested()) {
                if (WaitForSingleObject(timer, intervalMs * 2) == WAIT_FAILED) Sleep(intervalMs);
                const bool down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
                    (GetAsyncKeyState(VK_MENU) & 0x8000) && (GetAsyncKeyState(VK_F12) & 0x8000);
                if (!down) handled = false;
                else if (!handled) {
                    std::lock_guard lock(keyboardMutex);
                    handled = returning();
                }
                const bool screenshot = (GetAsyncKeyState(VK_SNAPSHOT) & 0x8000) ||
                    (!screenshotRegistered && (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                        (GetAsyncKeyState(VK_SHIFT) & 0x8000) && (GetAsyncKeyState(VK_F11) & 0x8000));
                if (screenshot && !screenshotHeld)
                    PostMessageW(panelWindow, screenshotMessage, 0, 0);
                screenshotHeld = screenshot;
                const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                const bool tab = alt && (GetAsyncKeyState(VK_TAB) & 0x8000) &&
                    !(GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
                    !(GetAsyncKeyState(VK_LWIN) & 0x8000) && !(GetAsyncKeyState(VK_RWIN) & 0x8000);
                if (tab && !altTabHeld) {
                    PostMessageW(panelWindow, cycleWindowMessage,
                        (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 2 : 1, 0);
                    cycling = true;
                }
                if (cycling && (GetAsyncKeyState(VK_ESCAPE) & 0x8000)) {
                    PostMessageW(panelWindow, cycleWindowMessage, 3, 0);
                    cycling = false;
                }
                if (!alt && cycling) {
                    PostMessageW(panelWindow, cycleWindowMessage, 0, 0);
                    cycling = false;
                }
                altTabHeld = tab;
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
    std::unique_lock recoveryLock(recoveryMutex);
    if (recoveryProcess && WaitForSingleObject(recoveryProcess, 0) == WAIT_TIMEOUT) return true;
    if (recoveryProcess) { CloseHandle(recoveryProcess); recoveryProcess = nullptr; }
    {
        std::lock_guard lock(audioEventMutex);
        if (audioChanged) CloseHandle(audioChanged);
        audioChanged = CreateEventW(nullptr, FALSE, FALSE, audioEventName(GetCurrentProcessId()).c_str());
    }
    const auto eventName = L"Local\\HideDesktop.Recovery." + std::to_wstring(GetCurrentProcessId());
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, eventName.c_str());
    if (!event) {
        const DWORD error = GetLastError();
        recoveryLock.unlock();
        alert(owner, L"Recovery event could not be created.", error);
        return false;
    }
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
    recoveryLock.unlock();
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
std::filesystem::path processImage(HANDLE process) {
    std::wstring image(32768, L'\0');
    DWORD length = static_cast<DWORD>(image.size());
    if (!QueryFullProcessImageNameW(process, 0, image.data(), &length)) return {};
    image.resize(length);
    return image;
}
bool sameExecutable(HANDLE process, const std::filesystem::path& executable) {
    const auto image = processImage(process);
    if (image.empty()) return false;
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

std::vector<ApplicationWindow> instanceWindows(HDESK desktop,
        const std::filesystem::path& executable, DWORD onlyPid, DWORD helperPid = 0) {
    auto windows = executableWindows(desktop, executable, false);
    if (onlyPid) {
        std::erase_if(windows, [onlyPid](const ApplicationWindow& window) {
            return window.instancePid != onlyPid;
        });
        if (helperPid && helperPid != onlyPid) {
            for (auto window : applicationWindows(desktop, false)) {
                if (window.pid != helperPid) continue;
                if (std::none_of(windows.begin(), windows.end(), [&](const ApplicationWindow& existing) {
                        return existing.window == window.window;
                    })) {
                    window.instancePid = onlyPid;
                    windows.push_back(window);
                }
            }
        }
    }
    return windows;
}
DWORD startUserProcess(const std::filesystem::path& executable, std::wstring& command,
        const std::wstring& directory, DWORD flags, STARTUPINFOW& startup, PROCESS_INFORMATION& process) {
    // Chromium needs a normal user token to create its own sandboxed child processes.
    if (!ordinaryProcess(GetCurrentProcess()))
        return launchViaExplorer(executable.c_str(), command, directory, startup.lpDesktop, process);
    return CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
        flags, nullptr, directory.c_str(), &startup, &process) ? ERROR_SUCCESS : GetLastError();
}
bool closeApplicationInstance(HDESK source, const wchar_t* sourceName,
        const std::filesystem::path& executable, DWORD onlyPid = 0, DWORD helperPid = 0) {
    ClosingApplications apps;
    const auto windows = instanceWindows(source, executable, onlyPid, helperPid);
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
    if (onlyPid && !apps.contains(onlyPid)) {
        HANDLE process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, onlyPid);
        if (!process || !sameExecutable(process, executable)) {
            if (process) CloseHandle(process);
            return false;
        }
        apps.targets.push_back({process, onlyPid, false});
    }
    const bool steam = isSteamClient(executable);
    if (steam && !apps.targets.empty()) {
        // Closing Steam's main window only minimizes it to the tray. Ask
        // the client itself to perform its normal shutdown instead.
        std::wstring command = L"\"" + executable.wstring() + L"\" -shutdown";
        const auto directory = executable.parent_path().wstring();
        std::wstring target = sourceName;
        STARTUPINFOW si{sizeof(si)};
        si.lpDesktop = target.data();
        PROCESS_INFORMATION request{};
        if (startUserProcess(executable, command, directory, 0, si, request) != ERROR_SUCCESS) return false;
        if (request.hThread) CloseHandle(request.hThread);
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
        if (exited && instanceWindows(source, executable, onlyPid, helperPid).empty()) return true;
        Sleep(100);
    } while (GetTickCount64() < deadline);
    return false;
}
bool closePrimaryInstance(const std::filesystem::path& executable, DWORD onlyPid = 0) {
    return closeApplicationInstance(primary, L"WinSta0\\Default", executable, onlyPid);
}
struct LaunchAttempt {
    HANDLE process = nullptr;
    DWORD pid = 0;
    DWORD error = 0;
};
LaunchAttempt startOnWorkspace(const std::filesystem::path& executable, std::wstring command,
        std::wstring target, const std::filesystem::path& workingDirectory = {},
        HWND runtimeOwner = nullptr) {
    const auto directory = (workingDirectory.empty() ? executable.parent_path() : workingDirectory).wstring();
    STARTUPINFOW si{sizeof(si)};
    si.lpDesktop = target.data();
    PROCESS_INFORMATION pi{};
    DWORD error = startUserProcess(executable, command, directory, CREATE_NEW_CONSOLE, si, pi);
    if (error == ERROR_ELEVATION_REQUIRED && runtimeOwner && !ordinaryProcess(GetCurrentProcess())) {
        const auto prompt = L"Запустить с правами администратора на втором рабочем столе?\n\n" +
            executable.wstring();
        if (MessageBoxW(runtimeOwner, prompt.c_str(), L"HideDesktop",
                MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
            return {nullptr, 0, ERROR_CANCELLED};
        error = CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
            CREATE_NEW_CONSOLE, nullptr, directory.c_str(), &si, &pi) ? ERROR_SUCCESS : GetLastError();
    }
    if (error != ERROR_SUCCESS) return {nullptr, 0, error};
    if (pi.hThread) CloseHandle(pi.hThread);
    return {pi.hProcess, pi.dwProcessId, 0};
}
void pruneLaunchRecords() {
    std::erase_if(launchRecords, [](const LaunchRecord& record) {
        if (WaitForSingleObject(record.process, 0) == WAIT_TIMEOUT) return false;
        CloseHandle(record.process);
        return true;
    });
}
void rememberLaunch(const LaunchAttempt& attempt, const std::filesystem::path& executable,
        const std::wstring& command, bool onPrimary, const std::filesystem::path& directory) {
    HANDLE copy = nullptr;
    if (!attempt.process || !DuplicateHandle(GetCurrentProcess(), attempt.process,
            GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS)) return;
    std::lock_guard lock(processMutex);
    pruneLaunchRecords();
    launchRecords.push_back({copy, attempt.pid, executable, command, onPrimary, directory});
}
void trackWorkspaceLaunch(const LaunchAttempt& attempt, const std::filesystem::path& executable,
        const std::wstring& command, const std::filesystem::path& directory = {}) {
    rememberLaunch(attempt, executable, command, false, directory);
    std::lock_guard lock(processMutex);
    processes.push_back(attempt.process);
}
DWORD movedPrimaryInstance(const std::filesystem::path& executable) {
    std::lock_guard lock(processMutex);
    pruneLaunchRecords();
    for (auto it = launchRecords.rbegin(); it != launchRecords.rend(); ++it) {
        if (it->onPrimary && sameExecutable(it->process, executable)) return it->pid;
    }
    return 0;
}
bool isolatedBrowserCommand(const std::wstring& command) {
    return command.find(L" --user-data-dir=") != std::wstring::npos ||
        command.find(L" -no-remote -profile ") != std::wstring::npos;
}
struct MovePlan {
    DWORD pid;
    std::filesystem::path executable;
    std::wstring command;
    std::filesystem::path directory;
};
std::optional<MovePlan> selectedApplication(DWORD selectedPid) {
    HANDLE selected = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, selectedPid);
    if (!selected) return {};
    const auto selectedImage = processImage(selected);
    const bool selectedSteamHelper = steamWebHelper(selected);
    FILETIME childTime{}, exitTime{}, kernel{}, user{};
    const bool haveTime = GetProcessTimes(selected, &childTime, &exitTime, &kernel, &user) != FALSE;
    CloseHandle(selected);
    if (selectedImage.empty()) return {};
    DWORD pid = selectedPid;
    const auto parents = processParents();
    for (size_t step = 0; step <= parents.size() && pid && pid != GetCurrentProcessId(); ++step) {
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!process) break;
        FILETIME created{};
        if (pid != selectedPid && (!haveTime || !GetProcessTimes(process, &created, &exitTime, &kernel, &user) ||
                CompareFileTime(&created, &childTime) > 0)) {
            CloseHandle(process);
            break;
        }
        const auto image = processImage(process);
        const bool appropriateRoot = pid == selectedPid || sameExecutable(process, selectedImage) ||
            (selectedSteamHelper && isSteamClient(image));
        CloseHandle(process);
        if (appropriateRoot) {
            std::lock_guard lock(processMutex);
            pruneLaunchRecords();
            for (const auto& record : launchRecords) {
                if (!record.onPrimary && record.pid == pid)
                    return MovePlan{record.pid, record.executable, record.command, record.directory};
            }
        }
        if (selectedSteamHelper && isSteamClient(image))
            return MovePlan{pid, image, L"\"" + image.wstring() + L"\"", {}};
        const auto parent = parents.find(pid);
        if (parent == parents.end() || parent->second == pid) break;
        if (pid != selectedPid) childTime = created;
        pid = parent->second;
    }
    // Helper executables need a corresponding application launcher.
    if (selectedSteamHelper) return {};
    std::wstring command;
    std::error_code error;
    const auto profileRoot = configPath.empty() ? std::filesystem::path{} :
        configPath.parent_path() / L"BrowserProfiles";
    if (!workspaceLaunchCommand(selectedImage, profileRoot, command, error)) return {};
    return MovePlan{selectedPid, selectedImage, command, {}};
}
bool moveToPrimary(Panel& panel, HWND window, DWORD pid, bool interactive = true) {
    if (!panel.alternate || !running || stopping || busy.exchange(true)) return false;
    struct BusyGuard { ~BusyGuard() { busy = false; } } guard;
    const auto windows = applicationWindows(workspace);
    if (std::none_of(windows.begin(), windows.end(), [&](const ApplicationWindow& item) {
            return item.window == window && item.pid == pid;
        })) return false;
    const auto plan = selectedApplication(pid);
    if (!plan) {
        alert(panel.window, L"Не удалось определить приложение для переноса.");
        return false;
    }
    // A shared process may also own primary-desktop windows. Closing that
    // process could disturb an application outside the selected workspace.
    if (!instanceWindows(primary, plan->executable, plan->pid).empty()) {
        alert(panel.window, L"У этого экземпляра уже есть окна на основном рабочем столе.");
        return false;
    }
    const auto primaryName = nameOf(primary);
    if (primaryName.empty()) return false;
    const std::wstring message = L"Перенести «" + plan->executable.filename().wstring() +
        L"» на основной рабочий стол?\n\n"
        L"Приложение будет штатно закрыто и открыто заново. "
        L"Сохраните работу перед подтверждением.";
    if (interactive && MessageBoxW(panel.window, message.c_str(), L"HideDesktop",
            MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return false;
    if (!closeApplicationInstance(workspace, qualifiedName, plan->executable, plan->pid, pid)) {
        alert(panel.window, L"Программа ещё работает. Сохраните данные, закройте её "
            L"и повторите перенос.");
        return false;
    }
    std::wstring command = plan->command;
    if (command.find(L" --user-data-dir=") != std::wstring::npos)
        command += L" --restore-last-session";
    LaunchAttempt moved = startOnWorkspace(plan->executable, command, L"WinSta0\\" + primaryName, plan->directory);
    if (!moved.process) {
        // The source has already closed; try to reopen it on its original
        // desktop so the user still has access to the application.
        const LaunchAttempt restored = startOnWorkspace(plan->executable, plan->command, qualifiedName, plan->directory);
        if (restored.process) trackWorkspaceLaunch(restored, plan->executable, plan->command, plan->directory);
        alert(panel.window, restored.process
            ? L"Перенос не удался. Приложение повторно запущено во втором пространстве."
            : L"Не удалось запустить приложение после переноса.", moved.error);
        return false;
    }
    rememberLaunch(moved, plan->executable, plan->command, true, plan->directory);
    CloseHandle(moved.process);
    if (interactive) switchTo(primary, panel.window);
    return true;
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
    // Closing an existing instance cannot satisfy a Windows elevation request.
    if (attempt.error == ERROR_ELEVATION_REQUIRED) return false;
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
void launch(Panel& panel, const std::filesystem::path& selectedPath = {},
        const std::wstring& arguments = {}, const std::filesystem::path& directory = {},
        HWND runtimeOwner = nullptr) {
    if (!running || stopping || busy.exchange(true)) return;
    struct BusyGuard {
        ~BusyGuard() { busy = false; }
    } guard;
    if (stopping) return;
    std::filesystem::path path = selectedPath;
    if (path.empty()) {
        std::vector<wchar_t> buffer(32768);
        OPENFILENAMEW picker{sizeof(picker)};
        picker.hwndOwner = panel.window;
        picker.lpstrFilter = L"Windows applications (*.exe)\0*.exe\0\0";
        picker.lpstrFile = buffer.data();
        picker.nMaxFile = static_cast<DWORD>(buffer.size());
        picker.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
        if (!GetOpenFileNameW(&picker)) return;
        path = buffer.data();
    }
    std::wstring command, target = qualifiedName;
    std::error_code profileError;
    const auto profileRoot = configPath.empty() ? std::filesystem::path{} :
        configPath.parent_path() / L"BrowserProfiles";
    if (!workspaceLaunchCommand(path, profileRoot, command, profileError)) {
        alert(panel.window, L"Не удалось создать отдельный профиль браузера.", static_cast<DWORD>(profileError.value()));
        return;
    }
    if (!arguments.empty()) {
        if (isolatedBrowserCommand(command)) {
            std::wstring lower = arguments;
            CharLowerBuffW(lower.data(), static_cast<DWORD>(lower.size()));
            if (lower.find(L"--user-data-dir") != std::wstring::npos ||
                (command.find(L" -no-remote -profile ") != std::wstring::npos &&
                    (lower.find(L"-profile") != std::wstring::npos || lower.find(L"-p ") != std::wstring::npos))) {
                alert(panel.window, L"Ярлык задаёт собственный профиль браузера. Уберите параметр профиля из ярлыка.");
                return;
            }
        }
        command += L" " + arguments;
    }
    const DWORD movedPid = movedPrimaryInstance(path);
    const bool openOnPrimary = movedPid || !executableWindows(primary, path, false).empty();
    const bool blockedSteam = steamBlockedOnPrimary(path);
    const bool blockedMovedBrowser = movedPid && isolatedBrowserCommand(command);
    // Steam is a known single-instance application, including when its
    // windows are hidden in the tray. Ask before starting another client.
    LaunchAttempt attempt = blockedSteam || blockedMovedBrowser ?
        LaunchAttempt{} : startOnWorkspace(path, command, target, directory, runtimeOwner);
    bool retry = false;
    if (openOnPrimary && launchDidNotOpenWorkspace(path, attempt)) {
        if (attempt.process) { CloseHandle(attempt.process); attempt = {}; }
        if (movedPid || !executableWindows(primary, path, false).empty()) {
            if (!movedPid && isolatedBrowserCommand(command)) {
                alert(panel.window, L"Профиль второго пространства может быть открыт на основном столе. "
                    L"Закройте окно этого профиля и повторите запуск.");
                return;
            }
            const std::wstring message = L"Приложение «" + path.filename().wstring() +
                L"» уже открыто на основном рабочем столе.\n\n"
                L"Закрыть его и повторить запуск во втором пространстве?";
            if (MessageBoxW(panel.window, message.c_str(), L"HideDesktop",
                    MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return;
            if (panel.alternate && !switchTo(primary, panel.window)) return;
            if (!closePrimaryInstance(path, movedPid)) {
                if (panel.alternate) switchTo(workspace, panel.window);
                alert(panel.window, L"Программа ещё работает на основном столе. "
                    L"Сохраните данные и закройте её, затем повторите запуск.");
                return;
            }
        }
        retry = true;
        attempt = startOnWorkspace(path, command, target, directory, runtimeOwner);
    }
    if (!attempt.process) {
        if (retry && panel.alternate) switchTo(workspace, panel.window);
        if (attempt.error == ERROR_CANCELLED) return;
        alertLaunchFailure(panel.window, path, attempt.error);
        return;
    }
    if (retry && launchDidNotOpenWorkspace(path, attempt)) {
        CloseHandle(attempt.process);
        if (panel.alternate) switchTo(workspace, panel.window);
        alert(panel.window, L"После повторного запуска окно приложения не появилось.");
        return;
    }
    trackWorkspaceLaunch(attempt, path, command, directory);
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
void refreshShortcuts(Panel& panel);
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
        button(showTrayIcon ? L"Значок в трее: вкл." : L"Значок в трее: скрыт", TraySetting, 28, 390, 232);
        button(L"Выход", Exit, 272, 390, 240);
        child(panel, L"STATIC", L"Аварийный возврат — Ctrl + Alt + F12",
            SS_LEFT, 0, 29, 450, 480, 26);
        child(panel, L"STATIC", L"Снимок второго стола — Print Screen или Ctrl + Alt + Shift + F11",
            SS_LEFT, 0, 29, 478, 480, 28);
        child(panel, L"STATIC", L"Добавить ярлык на второй стол (.exe или .lnk)", SS_LEFT, 0, 28, 515, 480, 24);
        HWND path = child(panel, L"EDIT", L"", WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL,
            ShortcutPath, 28, 545, 295, 45);
        SendMessageW(path, EM_SETLIMITTEXT, 32767, 0);
        SendMessageW(path, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"Путь к файлу"));
        button(L"Обзор…", BrowseShortcut, 330, 545, 85);
        button(L"Добавить", SaveShortcut, 422, 545, 90);
        HWND saved = child(panel, L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST |
            WS_VSCROLL | CBS_HASSTRINGS, SavedShortcuts, 28, 602, 367, 185);
        SetWindowTheme(saved, L"DarkMode_Explorer", nullptr);
        button(L"Удалить ярлык", DeleteShortcut, 402, 602, 110);
        refreshShortcuts(panel);
    }
}
void refresh(Panel& panel) {
    const wchar_t* text = !panel.notice.empty() && GetTickCount64() < panel.noticeUntil ?
        panel.notice.c_str() : panel.alternate ? L"Рабочее пространство активно" :
        running ? L"●  Пространство готово" : L"○  Пространство не создано";
    wchar_t previous[128]{};
    GetWindowTextW(panel.status, previous, 128);
    if (wcscmp(previous, text)) SetWindowTextW(panel.status, text);
    if (!panel.alternate) {
        EnableWindow(GetDlgItem(panel.window, CreateSpace), !running);
        for (int id : {RemoveSpace, SwitchSpace, Launch}) EnableWindow(GetDlgItem(panel.window, id), running);
    }
}
void captureScreenshot(Panel& panel) {
    if (!panel.alternate || !running || stopping) return;
    std::filesystem::path saved;
    bool success = false;
    try { success = saveWorkspaceScreenshot(desktopName, panel.window, saved); }
    catch (const std::exception&) { success = false; }
    panel.notice = success ? L"Снимок сохранён: " + saved.filename().wstring() :
        L"Не удалось сделать снимок экрана.";
    panel.noticeUntil = GetTickCount64() + 5000;
    refresh(panel);
}
struct ShortcutTarget {
    std::filesystem::path executable, directory;
    std::wstring arguments;
};
std::optional<ShortcutTarget> readShortcut(const std::filesystem::path& path) {
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE) return {};
    struct ComGuard {
        HRESULT result;
        ~ComGuard() { if (SUCCEEDED(result)) CoUninitialize(); }
    } guard{initialized};
    Microsoft::WRL::ComPtr<IShellLinkW> link;
    Microsoft::WRL::ComPtr<IPersistFile> file;
    if (FAILED(CoCreateInstance(__uuidof(ShellLink), nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&link))) || FAILED(link.As(&file)) ||
        FAILED(file->Load(path.c_str(), STGM_READ))) return {};
    std::vector<wchar_t> executable(32768), arguments(32768), directory(32768);
    if (FAILED(link->GetPath(executable.data(), static_cast<int>(executable.size()), nullptr, 0)) ||
        !executable[0] || FAILED(link->GetArguments(arguments.data(), static_cast<int>(arguments.size()))) ||
        FAILED(link->GetWorkingDirectory(directory.data(), static_cast<int>(directory.size())))) return {};
    ShortcutTarget target{executable.data(), directory.data(), arguments.data()};
    if (_wcsicmp(target.executable.extension().c_str(), L".exe")) return {};
    return target;
}
bool testShortcut(const std::filesystem::path& executable) {
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized)) return false;
    const auto path = std::filesystem::temp_directory_path() /
        (L"HideDesktop.ShortcutTest." + std::to_wstring(GetCurrentProcessId()) + L".lnk");
    const auto directory = executable.parent_path();
    const wchar_t* arguments = L"--probe-desktop \"Test desktop\"";
    bool passed = false;
    {
        Microsoft::WRL::ComPtr<IShellLinkW> link;
        Microsoft::WRL::ComPtr<IPersistFile> file;
        if (SUCCEEDED(CoCreateInstance(__uuidof(ShellLink), nullptr, CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&link))) && SUCCEEDED(link.As(&file)) &&
            SUCCEEDED(link->SetPath(executable.c_str())) && SUCCEEDED(link->SetArguments(arguments)) &&
            SUCCEEDED(link->SetWorkingDirectory(directory.c_str())) && SUCCEEDED(file->Save(path.c_str(), TRUE))) {
            link.Reset();
            file.Reset();
            const auto target = readShortcut(path);
            passed = target && target->executable == executable && target->directory == directory &&
                target->arguments == arguments;
        }
    }
    std::error_code error;
    std::filesystem::remove(path, error);
    CoUninitialize();
    return passed;
}
std::filesystem::path shortcutFolder() {
    return configPath.empty() ? std::filesystem::path{} : configPath.parent_path() / L"Shortcuts";
}
constexpr int runtimeItem = 1;
constexpr wchar_t runtimeLabel[] = L"Process-Hider";
constexpr int firstImportedItem = runtimeItem + 1;
std::filesystem::path runtimeExecutable() {
#ifdef HIDEDESKTOP_RUNTIME_PATH
    const std::filesystem::path source = HIDEDESKTOP_RUNTIME_PATH;
    std::error_code error;
    if (std::filesystem::is_regular_file(source, error)) return source;
#endif
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return {};
    path.resize(length);
    return std::filesystem::path(path).parent_path() / L"runtime" / L"Process-Hider.exe";
}
void refreshShortcuts(Panel& panel) {
    const HWND saved = panel.alternate ? nullptr : GetDlgItem(panel.window, SavedShortcuts);
    if (!panel.shortcutList && !saved) return;
    panel.shortcutRevision = shortcutRevision.load();
    std::filesystem::path selected;
    if (saved) {
        const auto index = SendMessageW(saved, CB_GETCURSEL, 0, 0);
        if (index >= 0 && static_cast<size_t>(index) < panel.shortcuts.size()) selected = panel.shortcuts[index];
        SendMessageW(saved, CB_RESETCONTENT, 0, 0);
    }
    panel.shortcuts.clear();
    const auto folder = shortcutFolder();
    std::error_code error;
    if (!folder.empty()) {
        for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
            if (it->is_regular_file(error) && !_wcsicmp(it->path().extension().c_str(), L".lnk"))
                panel.shortcuts.push_back(it->path());
        }
    }
    std::sort(panel.shortcuts.begin(), panel.shortcuts.end());
    if (saved) {
        int selection = 0;
        for (size_t i = 0; i < panel.shortcuts.size(); ++i) {
            const auto name = panel.shortcuts[i].stem().wstring();
            SendMessageW(saved, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name.c_str()));
            if (panel.shortcuts[i] == selected) selection = static_cast<int>(i);
        }
        if (panel.shortcuts.empty()) {
            SendMessageW(saved, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Нет сохранённых ярлыков"));
        }
        SendMessageW(saved, CB_SETCURSEL, selection, 0);
        EnableWindow(saved, !panel.shortcuts.empty());
        EnableWindow(GetDlgItem(panel.window, DeleteShortcut), !panel.shortcuts.empty());
        return;
    }
    ListView_DeleteAllItems(panel.shortcutList);
    ImageList_RemoveAll(panel.shortcutIcons);
    auto insert = [&](std::wstring label, HICON itemIcon) {
        LVITEMW item{};
        item.mask = LVIF_TEXT | LVIF_IMAGE;
        item.iItem = ListView_GetItemCount(panel.shortcutList);
        item.pszText = label.data();
        item.iImage = ImageList_AddIcon(panel.shortcutIcons, itemIcon ? itemIcon : icon);
        ListView_InsertItem(panel.shortcutList, &item);
    };
    insert(L"Добавить ярлык", icon);
    const auto runtime = runtimeExecutable();
    SHFILEINFOW runtimeInfo{};
    if (!runtime.empty())
        SHGetFileInfoW(runtime.c_str(), 0, &runtimeInfo, sizeof(runtimeInfo), SHGFI_ICON | SHGFI_LARGEICON);
    insert(runtimeLabel, runtimeInfo.hIcon);
    if (runtimeInfo.hIcon) DestroyIcon(runtimeInfo.hIcon);
    for (const auto& path : panel.shortcuts) {
        SHFILEINFOW info{};
        SHGetFileInfoW(path.c_str(), 0, &info, sizeof(info), SHGFI_ICON | SHGFI_LARGEICON);
        const auto name = path.stem().wstring();
        insert(_wcsicmp(name.c_str(), runtimeLabel) == 0 ? name + L" (пользовательский)" : name, info.hIcon);
        if (info.hIcon) DestroyIcon(info.hIcon);
    }
}
bool createExecutableShortcut(const std::filesystem::path& source, const std::filesystem::path& destination) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(com) && com != RPC_E_CHANGED_MODE) return false;
    bool saved = false;
    {
        Microsoft::WRL::ComPtr<IShellLinkW> link;
        Microsoft::WRL::ComPtr<IPersistFile> file;
        saved = SUCCEEDED(CoCreateInstance(__uuidof(ShellLink), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) &&
            SUCCEEDED(link.As(&file)) && SUCCEEDED(link->SetPath(source.c_str())) &&
            SUCCEEDED(link->SetWorkingDirectory(source.parent_path().c_str())) &&
            SUCCEEDED(file->Save(destination.c_str(), TRUE));
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return saved;
}
bool importShortcut(Panel& panel, HWND owner, const std::filesystem::path& source) {
    const auto folder = shortcutFolder();
    const bool executable = !_wcsicmp(source.extension().c_str(), L".exe");
    const bool link = !_wcsicmp(source.extension().c_str(), L".lnk");
    std::error_code error;
    if (!std::filesystem::is_regular_file(source, error) || (!executable && (!link || !readShortcut(source)))) {
        alert(owner, L"Укажите существующий EXE-файл или ярлык EXE-приложения.");
        return false;
    }
    if (!folder.empty()) std::filesystem::create_directories(folder, error);
    if (folder.empty() || error) { alert(owner, L"Не удалось создать папку ярлыков."); return false; }
    auto destination = folder / (source.stem().wstring() + L".lnk");
    const bool replace = std::filesystem::exists(destination, error);
    if (replace && std::filesystem::equivalent(source, destination, error)) return true;
    if (replace &&
        MessageBoxW(owner, L"Ярлык с таким именем уже существует. Заменить его?", L"HideDesktop",
            MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return false;
    const auto temporary = folder / (L".shortcut-" + std::to_wstring(GetCurrentThreadId()) + L".tmp");
    const bool prepared = executable ? createExecutableShortcut(std::filesystem::absolute(source, error), temporary) :
        std::filesystem::copy_file(source, temporary, std::filesystem::copy_options::overwrite_existing, error);
    if (!prepared || !MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH |
        (replace ? MOVEFILE_REPLACE_EXISTING : 0))) {
        const DWORD code = prepared ? GetLastError() : static_cast<DWORD>(error.value());
        std::filesystem::remove(temporary, error);
        alert(owner, L"Не удалось сохранить ярлык.", code);
        return false;
    }
    ++shortcutRevision;
    refreshShortcuts(panel);
    return true;
}
std::optional<std::filesystem::path> chooseShortcut(HWND owner) {
    PWSTR desktop = nullptr;
    SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop);
    std::vector<wchar_t> buffer(32768);
    OPENFILENAMEW picker{sizeof(picker)};
    picker.hwndOwner = owner;
    picker.lpstrFilter = L"Приложения и ярлыки (*.exe;*.lnk)\0*.exe;*.lnk\0\0";
    picker.lpstrInitialDir = desktop;
    picker.lpstrFile = buffer.data();
    picker.nMaxFile = static_cast<DWORD>(buffer.size());
    picker.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER | OFN_NODEREFERENCELINKS;
    const bool selected = GetOpenFileNameW(&picker) != FALSE;
    CoTaskMemFree(desktop);
    if (selected) return std::filesystem::path(buffer.data());
    return {};
}
void addShortcut(Panel& panel, HWND owner) {
    if (const auto path = chooseShortcut(owner)) importShortcut(panel, owner, *path);
}
void saveShortcutFromField(Panel& panel) {
    HWND field = GetDlgItem(panel.window, ShortcutPath);
    std::wstring path(static_cast<size_t>(GetWindowTextLengthW(field)) + 1, L'\0');
    path.resize(GetWindowTextW(field, path.data(), static_cast<int>(path.size())));
    const auto first = path.find_first_not_of(L" \t\"");
    if (first == std::wstring::npos) {
        alert(panel.window, L"Укажите путь к EXE-файлу или ярлыку.");
        return;
    }
    path = path.substr(first, path.find_last_not_of(L" \t\"") - first + 1);
    if (importShortcut(panel, panel.window, path)) {
        SetWindowTextW(field, L"");
        panel.notice = L"Ярлык добавлен на второй стол.";
        panel.noticeUntil = GetTickCount64() + 5000;
        refresh(panel);
    }
}
void openShortcut(Panel& panel, HWND owner, int item) {
    if (item == 0) { addShortcut(panel, owner); return; }
    if (item == runtimeItem) {
        const auto path = runtimeExecutable();
        std::error_code error;
        if (path.empty() || !std::filesystem::is_regular_file(path, error)) {
            alert(owner, L"Файл Process-Hider.exe не найден в папке runtimes проекта или в папке runtime рядом с HideDesktop.exe.");
            return;
        }
        launch(panel, path, {}, {}, owner);
        return;
    }
    if (item < firstImportedItem || static_cast<size_t>(item - firstImportedItem) >= panel.shortcuts.size()) return;
    const auto target = readShortcut(panel.shortcuts[item - firstImportedItem]);
    if (!target) { alert(owner, L"Не удалось прочитать ярлык приложения."); return; }
    launch(panel, target->executable, target->arguments, target->directory);
}
void removeShortcut(Panel& panel, HWND owner, size_t index) {
    if (index >= panel.shortcuts.size()) return;
    const auto path = panel.shortcuts[index];
    std::error_code error;
    std::filesystem::remove(path, error);
    if (error) alert(owner, L"Не удалось удалить ярлык.", static_cast<DWORD>(error.value()));
    else {
        ++shortcutRevision;
        panel.notice = L"Ярлык удалён.";
        panel.noticeUntil = GetTickCount64() + 5000;
    }
    refreshShortcuts(panel);
}
void shortcutMenu(Panel& panel, HWND owner, int item) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 1, L"Добавить ярлык с основного стола");
    const bool imported = item >= firstImportedItem &&
        static_cast<size_t>(item - firstImportedItem) < panel.shortcuts.size();
    if (item == runtimeItem || imported) {
        AppendMenuW(menu, MF_STRING, 2, L"Запустить");
        if (imported) AppendMenuW(menu, MF_STRING, 3, L"Удалить ярлык");
    }
    POINT cursor{};
    GetCursorPos(&cursor);
    const UINT action = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, cursor.x, cursor.y, 0, owner, nullptr);
    DestroyMenu(menu);
    if (action == 1) addShortcut(panel, owner);
    else if (action == 2) openShortcut(panel, owner, item);
    else if (action == 3 && imported) removeShortcut(panel, owner, static_cast<size_t>(item - firstImportedItem));
}
BOOL CALLBACK monitorProc(HMONITOR, HDC, LPRECT rect, LPARAM data) {
    auto& panel = *reinterpret_cast<Panel*>(data);
    HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, backgroundClass, nullptr,
        WS_POPUP, rect->left, rect->top, rect->right - rect->left, rect->bottom - rect->top,
        nullptr, nullptr, instance, &panel);
    if (window) {
        panel.backgrounds.push_back(window);
        if (!configPath.empty() && !panel.shortcutList && rect->left == 0 && rect->top == 0) {
            const int dpi = static_cast<int>(GetDpiForWindow(window));
            panel.shortcutList = CreateWindowExW(0, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE |
                LVS_ICON | LVS_ALIGNLEFT | LVS_SINGLESEL | LVS_AUTOARRANGE | LVS_SHOWSELALWAYS,
                0, 0, rect->right - rect->left, std::max(1L, rect->bottom - rect->top - MulDiv(64, dpi, 96)),
                window, nullptr, instance, nullptr);
            if (panel.shortcutList) {
                const int size = MulDiv(48, dpi, 96);
                panel.shortcutIcons = ImageList_Create(size, size, ILC_COLOR32 | ILC_MASK, 8, 8);
                ListView_SetImageList(panel.shortcutList, panel.shortcutIcons, LVSIL_NORMAL);
                ListView_SetBkColor(panel.shortcutList, bg);
                ListView_SetTextBkColor(panel.shortcutList, bg);
                ListView_SetTextColor(panel.shortcutList, fg);
                ListView_SetIconSpacing(panel.shortcutList, MulDiv(112, dpi, 96), MulDiv(96, dpi, 96));
                SetWindowTheme(panel.shortcutList, L"DarkMode_Explorer", nullptr);
                refreshShortcuts(panel);
            }
        }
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
void toggleTray(Panel& panel) {
    if (panel.alternate || !settingsEvent) return;
    if (showTrayIcon) {
        tray(panel, false);
        showTrayIcon = false;
    } else {
        if (!tray(panel, true)) {
            alert(panel.window, L"Не удалось показать значок в трее.");
            return;
        }
        showTrayIcon = true;
    }
    HWND button = GetDlgItem(panel.window, TraySetting);
    SetWindowTextW(button, showTrayIcon ? L"Значок в трее: вкл." : L"Значок в трее: скрыт");
    InvalidateRect(button, nullptr, TRUE);
    if (!saveConfig(configured)) alert(panel.window, L"Не удалось сохранить настройку трея.");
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
    if (panel.shortcutRevision != shortcutRevision.load()) refreshShortcuts(panel);
    if (panel.alternate) {
        if (panel.taskbars) {
            const bool active = !_wcsicmp(inputName().c_str(), desktopName);
            if (active) {
                if (!panel.workspaceWasActive) panel.taskbars->restoreForeground();
                panel.taskbars->rememberForeground();
            } else if (panel.workspaceWasActive) panel.taskbars->endWindowCycle(false);
            panel.workspaceWasActive = active;
        }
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
    } else if (running) {
        std::unique_lock lock(recoveryMutex, std::try_to_lock);
        if (lock && recoveryProcess && WaitForSingleObject(recoveryProcess, 0) == WAIT_OBJECT_0) returning();
    }
    if (!panel.alternate && settingsEvent && WaitForSingleObject(settingsEvent, 0) == WAIT_OBJECT_0) {
        returning();
        ShowWindow(panel.window, SW_RESTORE);
        SetForegroundWindow(panel.window);
    }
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
    if (message == taskbarCreated && !panel->alternate) {
        if (showTrayIcon) tray(*panel, true);
        return 0;
    }
    switch (message) {
    case WM_CREATE:
        buildControls(*panel);
        return SetTimer(window, 1, 50, nullptr) ? 0 : -1;
    case WM_TIMER: tick(*panel); return 0;
    case screenshotMessage: captureScreenshot(*panel); return 0;
    case cycleWindowMessage:
        if (panel->alternate && panel->taskbars) {
            if (!wp) panel->taskbars->endWindowCycle(!_wcsicmp(inputName().c_str(), desktopName));
            else if (wp == 3) panel->taskbars->endWindowCycle(false);
            else if (!_wcsicmp(inputName().c_str(), desktopName)) panel->taskbars->cycleWindow(wp == 2);
        }
        return 0;
    case WM_HOTKEY:
        if (panel->alternate && wp == screenshotHotkeyId) captureScreenshot(*panel);
        else if (panel->registeredId && static_cast<int>(wp) == panel->registeredId) keyboardToggle(*panel);
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case CreateSpace: createWorkspace(*panel); break;
        case RemoveSpace: removeWorkspace(*panel); break;
        case SwitchSpace: toggle(*panel); break;
        case Launch: launch(*panel); break;
        case Save: applyKey(*panel); break;
        case TraySetting: toggleTray(*panel); break;
        case BrowseShortcut:
            if (const auto path = chooseShortcut(window)) SetDlgItemTextW(window, ShortcutPath, path->c_str());
            break;
        case SaveShortcut: saveShortcutFromField(*panel); break;
        case DeleteShortcut: {
            const auto index = SendDlgItemMessageW(window, SavedShortcuts, CB_GETCURSEL, 0, 0);
            if (index >= 0) removeShortcut(*panel, window, static_cast<size_t>(index));
            break;
        }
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
    case WM_DISPLAYCHANGE:
        if (panel->alternate) {
            backgrounds(*panel);
            if (panel->taskbars) panel->taskbars->rebuild();
        }
        return 0;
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
        if (panel->screenshotRegistered) UnregisterHotKey(window, screenshotHotkeyId);
        if (!panel->alternate) tray(*panel, false);
        panel->taskbars.reset();
        panel->overlay.reset();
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
    auto panel = reinterpret_cast<Panel*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (panel && message == WM_NOTIFY) {
        auto* header = reinterpret_cast<NMHDR*>(lp);
        if (header->hwndFrom == panel->shortcutList) {
            auto* action = reinterpret_cast<NMITEMACTIVATE*>(lp);
            if (header->code == NM_DBLCLK) { openShortcut(*panel, window, action->iItem); return 0; }
            if (header->code == NM_RCLICK) { shortcutMenu(*panel, window, action->iItem); return 0; }
            if (header->code == NM_CLICK && action->iItem == -1) {
                SendMessageW(window, WM_LBUTTONUP, 0, 0);
                return 0;
            }
        }
    }
    if (panel && message == WM_DESTROY && panel->shortcutList && GetParent(panel->shortcutList) == window) {
        DestroyWindow(panel->shortcutList);
        panel->shortcutList = nullptr;
        if (panel->shortcutIcons) ImageList_Destroy(panel->shortcutIcons);
        panel->shortcutIcons = nullptr;
    }
    if (panel && message == WM_RBUTTONUP) { shortcutMenu(*panel, window, -1); return 0; }
    if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (message == WM_LBUTTONUP) {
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
        MulDiv(panel.alternate ? 268 : 670, static_cast<int>(dpi), 96)};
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
    const HRESULT com = error ? E_FAIL : CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (!error) {
        backgrounds(panel);
        if (!makePanel(panel)) error = GetLastError();
        else if (!registerKey(panel, key)) error = GetLastError();
        else {
            panel.screenshotRegistered = RegisterHotKey(panel.window, screenshotHotkeyId,
                MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, VK_F11) != FALSE;
            error = startEmergencyMonitor(desktop, panel.window, panel.screenshotRegistered, emergency);
            if (!error) {
                panel.overlay = std::make_unique<WorkspaceOverlay>(instance);
                panel.taskbars = std::make_unique<WorkspaceTaskbars>(instance,
                    [&panel] {
                        if (IsWindow(panel.window)) {
                            ShowWindow(panel.window, SW_RESTORE);
                            SetForegroundWindow(panel.window);
                            launch(panel);
                        }
                    },
                    [&panel] {
                        if (IsWindow(panel.window)) {
                            ShowWindow(panel.window, SW_RESTORE);
                            SetForegroundWindow(panel.window);
                        }
                    },
                    [&panel] { if (IsWindow(panel.window)) switchTo(primary, panel.window); },
                    [&panel] { if (panel.overlay) panel.overlay->toggle(); },
                    [&panel] { captureScreenshot(panel); },
                    [&panel](HWND window, DWORD pid) {
                        if (IsWindow(panel.window)) moveToPrimary(panel, window, pid);
                    });
                panel.taskbars->rebuild();
                panel.taskbars->setControlPanel(panel.window);
                ShowWindow(panel.window, SW_SHOW);
            }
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
    if (SUCCEEDED(com)) CoUninitialize();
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
        alert(panel.window, L"Choose a combination with Ctrl, Alt or Shift. The emergency and screenshot shortcuts are reserved.");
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
    std::vector<PROCESS_INFORMATION> children;
    children.reserve(2);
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
        PROCESS_INFORMATION child{};
        passed = CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
            CREATE_SUSPENDED, nullptr, directory.c_str(), &si, &child) != FALSE;
        if (!passed) break;
        children.push_back(child);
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
bool captureTestDesktop(const wchar_t* filename) {
    MONITORINFO monitor{sizeof(monitor)};
    POINT origin{};
    if (!GetMonitorInfoW(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY), &monitor)) return false;
    const int width = monitor.rcMonitor.right - monitor.rcMonitor.left;
    const int height = monitor.rcMonitor.bottom - monitor.rcMonitor.top;
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384) return false;
    HDC screen = GetDC(nullptr);
    if (!screen) return false;
    HDC memory = CreateCompatibleDC(screen);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    HBITMAP bitmap = memory ? CreateDIBSection(screen, &info, DIB_RGB_COLORS, &pixels, nullptr, 0) : nullptr;
    bool success = false;
    if (bitmap && pixels) {
        auto oldBitmap = SelectObject(memory, bitmap);
        if (BitBlt(memory, 0, 0, width, height, screen, monitor.rcMonitor.left,
                monitor.rcMonitor.top, SRCCOPY | CAPTUREBLT)) {
            const DWORD bytes = static_cast<DWORD>(width * height * 4);
            BITMAPFILEHEADER header{};
            header.bfType = 0x4d42;
            header.bfOffBits = sizeof(header) + sizeof(info.bmiHeader);
            header.bfSize = header.bfOffBits + bytes;
            std::ofstream file(std::filesystem::path(filename), std::ios::binary);
            file.write(reinterpret_cast<const char*>(&header), sizeof(header));
            file.write(reinterpret_cast<const char*>(&info.bmiHeader), sizeof(info.bmiHeader));
            file.write(static_cast<const char*>(pixels), bytes);
            success = !!file;
        }
        SelectObject(memory, oldBitmap);
        DeleteObject(bitmap);
    }
    if (memory) DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    return success;
}
LRESULT CALLBACK screenshotProbeProc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
    if (message == WM_NCCREATE) {
        SetWindowLongPtrW(window, GWLP_USERDATA,
            reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
    }
    if (message == screenshotMessage || (message == WM_HOTKEY && wp == screenshotHotkeyId)) {
        auto count = reinterpret_cast<int*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (count) ++*count;
        return 0;
    }
    return DefWindowProcW(window, message, wp, lp);
}
bool testScreenshotShortcut() {
    INPUT keys[4]{};
    const WORD codes[] = {VK_CONTROL, VK_MENU, VK_SHIFT, VK_F11};
    for (size_t i = 0; i < 4; ++i) {
        keys[i].type = INPUT_KEYBOARD;
        keys[i].ki.wVk = codes[i];
    }
    const UINT pressed = SendInput(4, keys, sizeof(INPUT));
    Sleep(60);
    for (size_t i = 0; i < 4; ++i) {
        keys[i].ki.wVk = codes[3 - i];
        keys[i].ki.dwFlags = KEYEVENTF_KEYUP;
    }
    const UINT released = SendInput(4, keys, sizeof(INPUT));
    return pressed == 4 && released == 4;
}
int testShortcutUi(HINSTANCE module, const std::filesystem::path& root, bool importing) {
    instance = module;
    selfTest = true;
    configPath = root / L"config.json";
    desktopName = L"HideDesktop.ShortcutUiTest";
    qualifiedName = L"WinSta0\\HideDesktop.ShortcutUiTest";
    std::error_code storageError;
    if (importing && !std::filesystem::create_directory(shortcutFolder(), storageError)) return 2;
    const auto probe = readShortcut((importing ? root : shortcutFolder()) / L"Probe.lnk");
    std::wstring executablePath(32768, L'\0');
    executablePath.resize(GetModuleFileNameW(nullptr, executablePath.data(), static_cast<DWORD>(executablePath.size())));
    if (!probe || _wcsicmp(probe->executable.c_str(), executablePath.c_str()) ||
        probe->arguments != L"--probe-desktop HideDesktop.ShortcutUiTest") return 2;
    std::ofstream log(root / (importing ? L"import.log" : L"restart.log"));
    primary = CreateDesktopW(L"HideDesktop.ShortcutUiTest.Primary", nullptr, nullptr, 0, desktopAccess, nullptr);
    workspace = CreateDesktopW(desktopName, nullptr, nullptr, 0, desktopAccess, nullptr);
    if (!primary || !workspace) return 2;
    bool passed = false;
    std::thread test([&] {
        if (!SetThreadDesktop(workspace)) return;
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_WIN95_CLASSES};
        InitCommonControlsEx(&controls);
        backgroundBrush = CreateSolidBrush(bg);
        surfaceBrush = CreateSolidBrush(surface);
        icon = LoadIconW(nullptr, IDI_APPLICATION);
        WNDCLASSW cls{};
        cls.hInstance = module;
        cls.lpfnWndProc = backgroundProc;
        cls.lpszClassName = backgroundClass;
        cls.hbrBackground = backgroundBrush;
        RegisterClassW(&cls);
        cls.lpfnWndProc = panelProc;
        cls.lpszClassName = panelClass;
        RegisterClassW(&cls);
        Panel panel{};
        panel.alternate = true;
        backgrounds(panel);
        running = true;
        bool stored = panel.shortcutList != nullptr;
        if (stored && importing) {
            Panel settings{};
            const HWND window = makePanel(settings);
            stored = window != nullptr;
            if (stored) {
                std::vector<wchar_t> system(32768);
                GetSystemDirectoryW(system.data(), static_cast<UINT>(system.size()));
                const auto executable = std::filesystem::path(system.data()) / L"charmap.exe";
                SetDlgItemTextW(window, ShortcutPath, executable.c_str());
                SendMessageW(window, WM_COMMAND, SaveShortcut, 0);
                const auto generated = readShortcut(shortcutFolder() / L"charmap.lnk");
                const bool exeAdded = generated && !_wcsicmp(generated->executable.c_str(), executable.c_str());
                log << "EXE added from main settings: " << exeAdded << "\n";
                std::error_code error;
                refreshShortcuts(panel);
                const auto item = SendDlgItemMessageW(window, SavedShortcuts, CB_FINDSTRINGEXACT,
                    static_cast<WPARAM>(-1), reinterpret_cast<LPARAM>(L"charmap"));
                if (exeAdded && item != CB_ERR && SendDlgItemMessageW(window, SavedShortcuts,
                        CB_SETCURSEL, item, 0) == item) {
                    SendMessageW(window, WM_COMMAND, DeleteShortcut, 0);
                }
                const bool deletionChanged = panel.shortcutRevision != shortcutRevision.load();
                refreshShortcuts(panel);
                const bool removed = deletionChanged && panel.shortcuts.empty() &&
                    ListView_GetItemCount(panel.shortcutList) == firstImportedItem &&
                    !std::filesystem::exists(shortcutFolder() / L"charmap.lnk", error);
                log << "Deleted shortcut removed from storage and workspace: " << removed << "\n";
                SetDlgItemTextW(window, ShortcutPath, (root / L"Probe.lnk").c_str());
                SendMessageW(window, WM_COMMAND, SaveShortcut, 0);
                const bool listChanged = panel.shortcutRevision != shortcutRevision.load();
                if (listChanged) refreshShortcuts(panel);
                log << "Existing workspace received updated shortcuts: " << listChanged << "\n";
                stored = exeAdded && removed && listChanged && std::filesystem::exists(shortcutFolder() / L"Probe.lnk", error);
                DestroyWindow(window);
            }
        }
        wchar_t label[64]{};
        if (panel.shortcutList) ListView_GetItemText(panel.shortcutList, runtimeItem, 0, label, ARRAYSIZE(label));
        const bool fixedItem = wcscmp(label, L"Process-Hider") == 0;
        log << "Permanent shortcut Process-Hider: " << fixedItem << "\n";
        const bool loaded = stored && fixedItem && panel.shortcuts.size() == 1 && panel.shortcuts.front().filename() == L"Probe.lnk" &&
            ListView_GetItemCount(panel.shortcutList) == firstImportedItem + 1;
        log << "Shortcut present in list: " << loaded << "\n";
        bool launched = false;
        bool singleClickIdle = false;
        RECT bounds{};
        if (loaded && ListView_GetItemRect(panel.shortcutList, firstImportedItem, &bounds, LVIR_ICON)) {
            const LPARAM point = MAKELPARAM((bounds.left + bounds.right) / 2, (bounds.top + bounds.bottom) / 2);
            auto pump = [] {
                MSG msg{};
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            };
            PostMessageW(panel.shortcutList, WM_LBUTTONDOWN, MK_LBUTTON, point);
            PostMessageW(panel.shortcutList, WM_LBUTTONUP, 0, point);
            pump();
            singleClickIdle = processes.empty();
            PostMessageW(panel.shortcutList, WM_LBUTTONDOWN, MK_LBUTTON, point);
            PostMessageW(panel.shortcutList, WM_LBUTTONUP, 0, point);
            PostMessageW(panel.shortcutList, WM_LBUTTONDBLCLK, MK_LBUTTON, point);
            PostMessageW(panel.shortcutList, WM_LBUTTONUP, 0, point);
            pump();
            DWORD exitCode = 1;
            launched = processes.size() == 1 && WaitForSingleObject(processes.front(), 5000) == WAIT_OBJECT_0 &&
                GetExitCodeProcess(processes.front(), &exitCode) && exitCode == 0;
        }
        log << "Single click did not launch: " << singleClickIdle << "\n";
        log << "Double-click launched probe on target desktop: " << launched << "\n";
        passed = loaded && singleClickIdle && launched;
        for (HWND window : panel.backgrounds) DestroyWindow(window);
        for (HANDLE process : processes) CloseHandle(process);
        for (const auto& record : launchRecords) CloseHandle(record.process);
        DeleteObject(backgroundBrush);
        DeleteObject(surfaceBrush);
        if (SUCCEEDED(com)) CoUninitialize();
    });
    test.join();
    CloseDesktop(workspace);
    CloseDesktop(primary);
    log << "Result: " << (passed ? 0 : 2) << "\n";
    return passed ? 0 : 2;
}
int testWorkspaceUi(HINSTANCE module) {
    instance = module;
    selfTest = true;
    std::ofstream log("HideDesktop-workspace-ui-test.log", std::ios::trunc);
    const auto suffix = std::to_wstring(GetCurrentProcessId());
    const std::wstring primaryName = L"HideDesktop.UiTest.Primary." + suffix;
    const std::wstring workspaceName = L"HideDesktop.UiTest.Workspace." + suffix;
    const std::wstring qualified = L"WinSta0\\" + workspaceName;
    desktopName = workspaceName.c_str();
    qualifiedName = qualified.c_str();
    std::thread creator([&] {
        primary = CreateDesktopW(primaryName.c_str(), nullptr, nullptr, 0, desktopAccess, nullptr);
        workspace = CreateDesktopW(workspaceName.c_str(), nullptr, nullptr, 0, desktopAccess, nullptr);
    });
    creator.join();
    if (!primary || !workspace) {
        log << "Could not create test desktops.\n";
        if (primary) CloseDesktop(primary);
        if (workspace) CloseDesktop(workspace);
        return 2;
    }
    bool passed = false;
    running = true;
    std::thread test([&] {
        if (!SetThreadDesktop(workspace)) return;
        Panel panel{};
        panel.alternate = true;
        // Reuse the real taskbar on a private Desktop without touching the
        // user's running controller or applications.
        bool moved = false;
        panel.taskbars = std::make_unique<WorkspaceTaskbars>(instance, [] {}, [] {}, [] {}, [] {}, [] {},
            [&](HWND window, DWORD pid) { moved = moveToPrimary(panel, window, pid, false); });
        panel.taskbars->rebuild();
        std::wstring path(32768, L'\0');
        path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
        const std::filesystem::path executable(path);
        const bool shortcutPassed = testShortcut(executable);
        log << "Shortcut target, arguments and directory restored: " << shortcutPassed << "\n";
        const std::wstring command = L"\"" + path + L"\" --single-instance-probe Local\\HideDesktop.UiTest." + suffix;
        const auto workingDirectory = std::filesystem::temp_directory_path();
        const LaunchAttempt app = startOnWorkspace(executable, command, qualified, workingDirectory);
        if (!app.process) return;
        trackWorkspaceLaunch(app, executable, command, workingDirectory);
        auto pump = [] {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        };
        HWND appWindow = nullptr;
        for (int i = 0; i < 40 && !appWindow; ++i) {
            for (const auto& window : applicationWindows(workspace))
                if (window.pid == app.pid) { appWindow = window.window; break; }
            pump();
            Sleep(100);
        }
        panel.taskbars->rebuild();
        pump();
        size_t monitorCount = 0;
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR, HDC, LPRECT, LPARAM value) -> BOOL {
            ++*reinterpret_cast<size_t*>(value);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&monitorCount));
        const auto bars = panel.taskbars->visibleBars();
        auto findListedWindow = [&] {
            for (const auto& window : applicationWindows(workspace)) {
                if (window.pid == app.pid && panel.taskbars->listsWindow(window.window)) {
                    appWindow = window.window;
                    return true;
                }
            }
            return false;
        };
        bool listed = findListedWindow();
        log << "Monitors: " << monitorCount << "\n"
            << "Visible taskbars: " << bars << "\n";
        log.flush();
        bool visualTestRun = false, fullscreenHidden = false, fullscreenRestored = false;
        bool screenshotSaved = false, screenshotShortcut = false,
            languageShown = false, languageOverlayHidden = false;
        bool windowCyclePassed = false, foregroundRestored = false, panelOnlyCycle = false;
        const bool overlay = appWindow && testWorkspaceOverlay(instance, app.pid, log, [&] {
            pump();
            // Only preview on the standard desktop, with an independent
            // recovery process ready to return us if anything goes wrong.
            HDESK original = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS | DESKTOP_SWITCHDESKTOP);
            if (!original) return;
            bool captured = false;
            if (!_wcsicmp(nameOf(original).c_str(), L"Default") && ensureRecovery(nullptr) &&
                SwitchDesktop(workspace)) {
                visualTestRun = true;
                struct Restore {
                    HDESK original;
                    ~Restore() { SwitchDesktop(original); }
                } restore{original};
                for (int i = 0; i < 8; ++i) {
                    pump();
                    Sleep(50);
                }
                listed = findListedWindow() || listed;
                if (!_wcsicmp(inputName().c_str(), workspaceName.c_str()))
                    captured = captureTestDesktop(L"HideDesktop-workspace-test.bmp");
                languageShown = !panel.taskbars->inputLanguage().empty() &&
                    panel.taskbars->inputLanguage() != L"—";
                const LONG_PTR style = GetWindowLongPtrW(appWindow, GWL_STYLE);
                RECT prior{};
                MONITORINFO monitor{sizeof(monitor)};
                if (GetWindowRect(appWindow, &prior) &&
                    GetMonitorInfoW(MonitorFromWindow(appWindow, MONITOR_DEFAULTTOPRIMARY), &monitor)) {
                    SetWindowLongPtrW(appWindow, GWL_STYLE, WS_POPUP | WS_VISIBLE);
                    SetWindowPos(appWindow, HWND_TOP, monitor.rcMonitor.left, monitor.rcMonitor.top,
                        monitor.rcMonitor.right - monitor.rcMonitor.left,
                        monitor.rcMonitor.bottom - monitor.rcMonitor.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
                    SetForegroundWindow(appWindow);
                    for (int i = 0; i < 12; ++i) { pump(); Sleep(50); }
                    fullscreenHidden = panel.taskbars->visibleBars() + 1 == bars;
                    languageOverlayHidden = panel.taskbars->visibleLanguageOverlays() == 0;
                    std::filesystem::path screenshot;
                    screenshotSaved = saveWorkspaceScreenshot(workspaceName.c_str(), appWindow,
                        screenshot, std::filesystem::current_path() / L"Screenshots-Test", false);
                    int requests = 0;
                    WNDCLASSW probeClass{};
                    probeClass.hInstance = module;
                    probeClass.lpszClassName = L"HideDesktop.ScreenshotProbe";
                    probeClass.lpfnWndProc = screenshotProbeProc;
                    RegisterClassW(&probeClass);
                    HWND receiver = CreateWindowExW(0, probeClass.lpszClassName, nullptr, 0,
                        0, 0, 0, 0, HWND_MESSAGE, nullptr, module, &requests);
                    std::jthread keyboard;
                    const bool registered = receiver && RegisterHotKey(receiver, screenshotHotkeyId,
                        MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, VK_F11) != FALSE;
                    if (receiver && startEmergencyMonitor(workspace, receiver, registered, keyboard) == ERROR_SUCCESS) {
                        const bool sent = testScreenshotShortcut();
                        for (int i = 0; i < 8 && !requests; ++i) { pump(); Sleep(50); }
                        const bool keyboardReceived = sent && requests == 1;
                        log << "Screenshot shortcut registered: " << registered << "\n"
                            << "Screenshot test input sent: " << sent << "\n"
                            << "Screenshot keyboard shortcut received: " << keyboardReceived << "\n";
                        if (!sent) {
                            // SendInput may be denied on the test desktop. Verify
                            // routing for the selected registration or polling path.
                            requests = 0;
                            PostMessageW(receiver, registered ? WM_HOTKEY : screenshotMessage,
                                registered ? screenshotHotkeyId : 0, 0);
                            pump();
                            screenshotShortcut = requests == 1;
                        } else screenshotShortcut = keyboardReceived;
                    }
                    if (keyboard.joinable()) { keyboard.request_stop(); keyboard.join(); }
                    if (registered) UnregisterHotKey(receiver, screenshotHotkeyId);
                    if (receiver) DestroyWindow(receiver);
                    const auto secondCommand = L"\"" + path + L"\" --single-instance-probe Local\\HideDesktop.UiCycle." + suffix;
                    const auto second = startOnWorkspace(executable, secondCommand, qualified);
                    HWND secondWindow = nullptr;
                    if (second.process) {
                        for (int i = 0; i < 40 && !secondWindow; ++i) {
                            for (const auto& candidate : applicationWindows(workspace)) {
                                if (candidate.pid == second.pid) { secondWindow = candidate.window; break; }
                            }
                            pump(); Sleep(50);
                        }
                        if (secondWindow) {
                            const auto waitForeground = [&](HWND expected) {
                                for (int i = 0; i < 20; ++i) {
                                    if (GetForegroundWindow() == expected) return true;
                                    pump(); Sleep(50);
                                }
                                return false;
                            };
                            SetForegroundWindow(appWindow);
                            waitForeground(appWindow);
                            const HWND initial = GetForegroundWindow();
                            const HWND next = initial == appWindow ? secondWindow : appWindow;
                            const bool readyToCycle = initial == appWindow || initial == secondWindow;
                            const bool forwardRequested = panel.taskbars->cycleWindow(false) &&
                                panel.taskbars->switcherVisible() && panel.taskbars->cycleWindowCount() == 2 &&
                                GetForegroundWindow() == initial;
                            const bool switched = panel.taskbars->endWindowCycle() && waitForeground(next);
                            const bool reverseRequested = panel.taskbars->cycleWindow(true) &&
                                panel.taskbars->switcherVisible() && GetForegroundWindow() == next;
                            const bool reversed = panel.taskbars->endWindowCycle() && waitForeground(initial);
                            log << "Cycle requests accepted: " << forwardRequested << ", " << reverseRequested << "\n";
                            log << "Cycle forward: " << switched << "\nCycle backward: " << reversed << "\n";
                            windowCyclePassed = readyToCycle && forwardRequested && reverseRequested && switched && reversed;
                            if (initial != appWindow && panel.taskbars->cycleWindow(false)) {
                                panel.taskbars->endWindowCycle();
                                waitForeground(appWindow);
                            }
                            panel.taskbars->rememberForeground();
                            if (SwitchDesktop(original) && SwitchDesktop(workspace)) {
                                SetForegroundWindow(secondWindow);
                                panel.taskbars->restoreForeground();
                                RECT bounds{};
                                foregroundRestored = waitForeground(appWindow) && GetWindowRect(appWindow, &bounds) &&
                                    EqualRect(&bounds, &monitor.rcMonitor);
                            }
                            WNDCLASSW testPanelClass{};
                            testPanelClass.hInstance = module;
                            testPanelClass.lpfnWndProc = DefWindowProcW;
                            testPanelClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
                            testPanelClass.lpszClassName = L"HideDesktop.TestSwitcherPanel";
                            RegisterClassW(&testPanelClass);
                            HWND testPanel = CreateWindowExW(WS_EX_TOOLWINDOW, testPanelClass.lpszClassName, L"Второе пространство",
                                WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE, 50, 50, 360, 180,
                                nullptr, nullptr, module, nullptr);
                            if (testPanel) {
                                panel.taskbars->setControlPanel(testPanel);
                                ShowWindow(appWindow, SW_SHOW);
                                ShowWindow(secondWindow, SW_SHOW);
                                for (int i = 0; i < 6; ++i) { pump(); Sleep(50); }
                                log << "Foreground before panel-only selection: " <<
                                    (GetForegroundWindow() == testPanel ? "panel" : GetForegroundWindow() == appWindow ? "app" :
                                        GetForegroundWindow() == secondWindow ? "second" : GetForegroundWindow() ? "other" : "none") << "\n";
                                const bool allShown = panel.taskbars->cycleWindow(false);
                                const size_t allCount = panel.taskbars->cycleWindowCount();
                                const bool allWindows = allShown && allCount == 3 && panel.taskbars->switcherVisible();
                                log << "Switcher item count with two apps and panel: " << allCount << "\n";
                                for (int i = 0; i < 6; ++i) { pump(); Sleep(50); }
                                captureTestDesktop(L"HideDesktop-switcher-test.bmp");
                                panel.taskbars->endWindowCycle(false);
                                ShowWindow(appWindow, SW_HIDE);
                                ShowWindow(secondWindow, SW_HIDE);
                                for (int i = 0; i < 6; ++i) { pump(); Sleep(50); }
                                const bool panelShown = panel.taskbars->cycleWindow(false);
                                const size_t panelCount = panel.taskbars->cycleWindowCount();
                                const bool panelSelected = panel.taskbars->endWindowCycle();
                                const bool panelFocused = waitForeground(testPanel);
                                log << "All windows in switcher: " << allWindows << "\n"
                                    << "Panel-only switcher shown/count/selected/focused: " << panelShown << "/" <<
                                        panelCount << "/" << panelSelected << "/" << panelFocused << "\n";
                                panelOnlyCycle = allWindows && panelShown && panelCount == 1 && panelSelected && panelFocused;
                                ShowWindow(appWindow, SW_SHOW);
                                ShowWindow(secondWindow, SW_SHOW);
                                panel.taskbars->setControlPanel(nullptr);
                                DestroyWindow(testPanel);
                            }
                            PostMessageW(secondWindow, WM_CLOSE, 0, 0);
                        }
                        if (WaitForSingleObject(second.process, 2000) == WAIT_TIMEOUT) TerminateProcess(second.process, ERROR_CANCELLED);
                        CloseHandle(second.process);
                    }
                    SetWindowLongPtrW(appWindow, GWL_STYLE, style);
                    SetWindowPos(appWindow, HWND_TOP, prior.left, prior.top,
                        prior.right - prior.left, prior.bottom - prior.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
                    for (int i = 0; i < 12; ++i) { pump(); Sleep(50); }
                    fullscreenRestored = panel.taskbars->visibleBars() == bars;
                }
            }
            const bool restored = !_wcsicmp(inputName().c_str(), nameOf(original).c_str());
            CloseDesktop(original);
            log << "Visual preview captured: " << captured << "\n"
                << "Original desktop restored: " << restored << "\n";
            log.flush();
        });
        listed = findListedWindow() || listed;
        log << "Test application listed: " << listed << "\n";
        const auto plan = selectedApplication(app.pid);
        const bool directoryPreserved = plan && plan->directory == workingDirectory;
        log << "Working directory retained for transfer: " << directoryPreserved << "\n";
        const bool moveRequested = listed && panel.taskbars->requestMove(appWindow);
        bool targetWindow = false;
        if (moveRequested && moved) {
            for (int i = 0; i < 50; ++i) {
                if (!executableWindows(primary, executable).empty()) {
                    targetWindow = true;
                    break;
                }
                Sleep(100);
            }
        }
        const bool sourceClosed = WaitForSingleObject(app.process, 0) == WAIT_OBJECT_0 &&
            executableWindows(workspace, executable).empty();
        log << "Taskbar move action invoked: " << moveRequested << "\n"
            << "Original application stopped: " << sourceClosed << "\n"
            << "Application reopened on target desktop: " << targetWindow << "\n";
        log << "Fullscreen test ran: " << visualTestRun << "\n"
            << "Taskbar hides in fullscreen: " << fullscreenHidden << "\n"
            << "Taskbar restores after fullscreen: " << fullscreenRestored << "\n"
            << "Screenshot saved in fullscreen test: " << screenshotSaved << "\n"
            << "Screenshot shortcut message routing: " << screenshotShortcut << "\n"
            << "Keyboard language indicator displayed: " << languageShown << "\n"
            << "Floating language overlays hidden: " << languageOverlayHidden << "\n";
        log << "Window cycling in both directions: " << windowCyclePassed << "\n"
            << "Fullscreen foreground and bounds restored: " << foregroundRestored << "\n"
            << "Control panel included and selectable with no open apps: " << panelOnlyCycle << "\n";
        passed = directoryPreserved && shortcutPassed && monitorCount && bars == monitorCount && listed && overlay && moved &&
            sourceClosed && targetWindow && (!visualTestRun ||
                (fullscreenHidden && fullscreenRestored && screenshotSaved && screenshotShortcut &&
                    languageShown && languageOverlayHidden && windowCyclePassed && foregroundRestored && panelOnlyCycle));
        // Only close the test probe processes. Other user desktops have
        // different handles and are never enumerated for cleanup.
        for (HDESK desktop : {primary, workspace})
            for (const auto& window : executableWindows(desktop, executable))
                PostMessageW(window.window, WM_CLOSE, 0, 0);
        panel.taskbars.reset();
    });
    test.join();
    running = false;
    for (HANDLE process : processes) {
        if (WaitForSingleObject(process, 2000) == WAIT_TIMEOUT)
            TerminateProcess(process, ERROR_CANCELLED);
        CloseHandle(process);
    }
    for (const auto& record : launchRecords) {
        if (WaitForSingleObject(record.process, 2000) == WAIT_TIMEOUT)
            TerminateProcess(record.process, ERROR_CANCELLED);
        CloseHandle(record.process);
    }
    CloseDesktop(workspace);
    CloseDesktop(primary);
    if (audioChanged) CloseHandle(audioChanged);
    if (recoveryProcess) CloseHandle(recoveryProcess);
    log << "Result: " << (passed ? 0 : 2) << "\n";
    return passed ? 0 : 2;
}
} // namespace

int WINAPI wWinMain(_In_ HINSTANCE module, _In_opt_ HINSTANCE, _In_ PWSTR, _In_ int) {
    int argc = 0;
    LPWSTR* args = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (args && argc == 4 && wcscmp(args[1], L"--shortcut-ui-test") == 0) {
        const std::filesystem::path root(args[2]);
        const bool importing = wcscmp(args[3], L"import") == 0;
        LocalFree(args);
        return testShortcutUi(module, root, importing);
    }
    if (args && argc == 2 && wcscmp(args[1], L"--workspace-ui-self-test") == 0) {
        LocalFree(args);
        return testWorkspaceUi(module);
    }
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
        const bool existing = singleton != nullptr;
        if (singleton) CloseHandle(singleton);
        if (existing && !selfTest) {
            HANDLE event = nullptr;
            for (int attempt = 0; attempt < 10 && !event; ++attempt) {
                event = OpenEventW(EVENT_MODIFY_STATE, FALSE, settingsEventName);
                if (!event) Sleep(100);
            }
            if (event) {
                HWND controller = FindWindowW(panelClass, L"HideDesktop");
                DWORD pid = 0;
                if (controller) GetWindowThreadProcessId(controller, &pid);
                if (pid) AllowSetForegroundWindow(pid);
                SetEvent(event);
                CloseHandle(event);
                return 0;
            }
        }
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
    settingsEvent = CreateEventW(nullptr, FALSE, FALSE, settingsEventName);
    configured = selfTest ? Key{} : loadConfig();
    if (!settingsEvent) showTrayIcon = true;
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
            const bool trayAvailable = !showTrayIcon || tray(main, true);
            if (!showTrayIcon || !trayAvailable || !registered) ShowWindow(window, SW_SHOW);
            loop(window);
        }
    } else alert(nullptr, L"Could not create the controller window.", GetLastError());
    returning();
    stopping = true;
    if (worker.joinable()) worker.join();
    if (workspace) CloseDesktop(workspace);
    for (HANDLE process : processes) CloseHandle(process);
    for (const auto& record : launchRecords) CloseHandle(record.process);
    if (recoveryProcess) CloseHandle(recoveryProcess);
    if (audioChanged) CloseHandle(audioChanged);
    if (settingsEvent) CloseHandle(settingsEvent);
    CloseDesktop(primary);
    CloseHandle(singleton);
    DestroyIcon(icon);
    DeleteObject(backgroundBrush); DeleteObject(surfaceBrush);
    return result;
}
