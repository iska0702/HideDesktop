#include "workspace_taskbar.h"

#include <algorithm>
#include <cwchar>
#include <string>
#include <utility>
#include <vector>
#include <windowsx.h>
#include <dwmapi.h>

namespace {
constexpr wchar_t className[] = L"HideDesktop.WorkspaceTaskbar";
constexpr COLORREF background = RGB(27, 28, 33);
constexpr COLORREF buttonColor = RGB(42, 44, 52);
constexpr COLORREF activeColor = RGB(62, 78, 105);
constexpr COLORREF textColor = RGB(239, 242, 249);
constexpr COLORREF mutedColor = RGB(174, 183, 198);
constexpr COLORREF accentColor = RGB(108, 166, 250);

struct WindowEntry {
    HWND window;
    DWORD pid;
    std::wstring title;
    bool operator==(const WindowEntry&) const = default;
};

std::vector<WindowEntry> monitorWindows(HMONITOR monitor) {
    struct Enumeration {
        HMONITOR monitor;
        std::vector<WindowEntry> windows;
    } enumeration{monitor, {}};
    EnumDesktopWindows(GetThreadDesktop(GetCurrentThreadId()), [](HWND window, LPARAM data) -> BOOL {
        auto& state = *reinterpret_cast<Enumeration*>(data);
        DWORD pid = 0;
        GetWindowThreadProcessId(window, &pid);
        if (!pid || pid == GetCurrentProcessId() || !IsWindowVisible(window) ||
            (state.monitor && MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST) != state.monitor)) return TRUE;
        const auto style = GetWindowLongPtrW(window, GWL_EXSTYLE);
        if ((style & WS_EX_TOOLWINDOW) && !(style & WS_EX_APPWINDOW)) return TRUE;
        HWND owner = GetWindow(window, GW_OWNER);
        if (owner && IsWindowVisible(owner) && !(style & WS_EX_APPWINDOW)) return TRUE;
        wchar_t title[256]{};
        if (GetWindowTextW(window, title, 256) > 0)
            state.windows.push_back({window, pid, title});
        return TRUE;
    }, reinterpret_cast<LPARAM>(&enumeration));
    return enumeration.windows;
}

bool validWindow(const WindowEntry& entry) {
    DWORD pid = 0;
    GetWindowThreadProcessId(entry.window, &pid);
    return pid == entry.pid && IsWindow(entry.window);
}
bool onWorkspace(HWND window) {
    if (!window) return false;
    struct Match { HWND window; bool found = false; } match{window};
    EnumDesktopWindows(GetThreadDesktop(GetCurrentThreadId()), [](HWND candidate, LPARAM data) -> BOOL {
        auto& match = *reinterpret_cast<Match*>(data);
        if (candidate != match.window) return TRUE;
        match.found = true;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&match));
    return match.found;
}
bool fullscreenWindow(HWND window, HMONITOR monitor, const RECT& area) {
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (!pid || pid == GetCurrentProcessId() || !IsWindowVisible(window) || IsIconic(window) ||
        MonitorFromWindow(window, MONITOR_DEFAULTTONULL) != monitor || !onWorkspace(window)) return false;
    const auto covers = [&](const RECT& rect) {
        constexpr int tolerance = 3;
        return rect.left <= area.left + tolerance && rect.top <= area.top + tolerance &&
            rect.right >= area.right - tolerance && rect.bottom >= area.bottom - tolerance;
    };
    RECT client{};
    if (GetClientRect(window, &client)) {
        POINT corners[2]{{client.left, client.top}, {client.right, client.bottom}};
        if (ClientToScreen(window, &corners[0]) && ClientToScreen(window, &corners[1]) &&
            covers({corners[0].x, corners[0].y, corners[1].x, corners[1].y})) return true;
    }
    RECT bounds{};
    return !(GetWindowLongPtrW(window, GWL_STYLE) & WS_CAPTION) &&
        GetWindowRect(window, &bounds) && covers(bounds);
}
bool floatingInputIndicator(HWND window) {
    wchar_t name[128]{};
    GetClassNameW(window, name, 128);
    return !_wcsicmp(name, L"UAC Input Indicator") ||
        !_wcsicmp(name, L"UAC_InputIndicatorOverlayWnd") ||
        !_wcsicmp(name, L"TF_FloatingLangBar_WndTitle");
}
void hideFloatingInputIndicator() {
    EnumDesktopWindows(GetThreadDesktop(GetCurrentThreadId()), [](HWND window, LPARAM) -> BOOL {
        // Affect only the language UI on this Desktop. TSF may create it
        // inside the foreground application instead of the controller.
        if (IsWindowVisible(window) && floatingInputIndicator(window))
            ShowWindowAsync(window, SW_HIDE);
        return TRUE;
    }, 0);
}
std::wstring languageLabel(HKL layout) {
    wchar_t name[16]{};
    const LANGID language = LOWORD(reinterpret_cast<ULONG_PTR>(layout));
    if (!GetLocaleInfoW(MAKELCID(language, SORT_DEFAULT), LOCALE_SISO639LANGNAME2, name, 16) &&
        !GetLocaleInfoW(MAKELCID(language, SORT_DEFAULT), LOCALE_SABBREVLANGNAME, name, 16))
        return L"—";
    CharUpperBuffW(name, static_cast<DWORD>(wcslen(name)));
    return name;
}

bool activate(const WindowEntry& entry) {
    if (!validWindow(entry)) return false;
    ShowWindow(entry.window, IsIconic(entry.window) ? SW_RESTORE : SW_SHOW);
    if (GetForegroundWindow() == entry.window || SetForegroundWindow(entry.window)) return true;
    if (GetWindowThreadProcessId(entry.window, nullptr) == GetCurrentThreadId()) {
        SetWindowPos(entry.window, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        BringWindowToTop(entry.window);
        SetActiveWindow(entry.window);
        if (GetForegroundWindow() == entry.window || SetForegroundWindow(entry.window)) return true;
    }
    // A desktop without Explorer has no shell process to transfer focus.
    // Briefly share the active window's input queue on this desktop.
    const HWND active = GetForegroundWindow();
    if (!onWorkspace(active) || !onWorkspace(entry.window)) return false;
    const DWORD foregroundThread = GetWindowThreadProcessId(active, nullptr);
    const DWORD currentThread = GetCurrentThreadId();
    if (!foregroundThread || foregroundThread == currentThread ||
        !AttachThreadInput(currentThread, foregroundThread, TRUE)) return false;
    BringWindowToTop(entry.window);
    const bool focused = SetForegroundWindow(entry.window) != FALSE || GetForegroundWindow() == entry.window;
    AttachThreadInput(currentThread, foregroundThread, FALSE);
    return focused;
}

void fill(HDC dc, const RECT& rect, COLORREF color) {
    HBRUSH brush = CreateSolidBrush(color);
    FillRect(dc, &rect, brush);
    DeleteObject(brush);
}
} // namespace

struct WorkspaceTaskbars::State {
    struct Bar {
        State& state;
        HMONITOR monitor;
        HWND window = nullptr;
        HFONT font = nullptr;
        HWND foreground = nullptr;
        bool fullscreenHidden = false;
        std::vector<WindowEntry> windows;
        std::vector<WindowEntry> displayedWindows;
        RECT monitorRect{};
        RECT launchRect{}, settingsRect{}, osdRect{}, screenshotRect{}, returnRect{}, languageRect{}, clockRect{}, overflowRect{};
        std::vector<RECT> appRects;
        std::wstring clock;
        std::wstring language;
        size_t visibleCount = 0;

        Bar(State& state, HMONITOR monitor, RECT rect)
            : state(state), monitor(monitor), monitorRect(rect) {}
        ~Bar() {
            if (window) DestroyWindow(window);
            if (font) DeleteObject(font);
        }

        int scale(int value) const {
            const UINT dpi = window ? GetDpiForWindow(window) : GetDpiForSystem();
            return MulDiv(value, static_cast<int>(dpi ? dpi : 96), 96);
        }
        void position() {
            const int height = scale(48);
            SetWindowPos(window, HWND_TOPMOST, monitorRect.left, monitorRect.bottom - height,
                monitorRect.right - monitorRect.left, height,
                SWP_NOACTIVATE | (fullscreenHidden ? SWP_HIDEWINDOW : SWP_SHOWWINDOW));
        }
        void updateFont() {
            if (font) DeleteObject(font);
            font = CreateFontW(-scale(14), 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        }
        void update() {
            auto current = monitorWindows(monitor);
            // Retain taskbar positions when foreground activation changes
            // the desktop's Z-order.
            std::vector<WindowEntry> ordered;
            for (const auto& previous : windows) {
                auto entry = std::find_if(current.begin(), current.end(), [&](const WindowEntry& item) {
                    return item.window == previous.window && item.pid == previous.pid;
                });
                if (entry != current.end()) {
                    ordered.push_back(std::move(*entry));
                    current.erase(entry);
                }
            }
            for (auto& entry : current) ordered.push_back(std::move(entry));
            HWND active = GetForegroundWindow();
            hideFloatingInputIndicator();
            const bool fullscreen = fullscreenWindow(active, monitor, monitorRect);
            if (fullscreen != fullscreenHidden) {
                fullscreenHidden = fullscreen;
                if (fullscreen) ShowWindow(window, SW_HIDE);
                else position();
            }
            const DWORD activeThread = onWorkspace(active) ? GetWindowThreadProcessId(active, nullptr) : 0;
            const auto currentLanguage = languageLabel(GetKeyboardLayout(activeThread));
            SYSTEMTIME time{};
            GetLocalTime(&time);
            wchar_t hhmm[16]{};
            if (!GetTimeFormatW(LOCALE_USER_DEFAULT, TIME_NOSECONDS, &time, nullptr, hhmm, 16))
                swprintf_s(hhmm, L"%02u:%02u", static_cast<unsigned>(time.wHour),
                    static_cast<unsigned>(time.wMinute));
            if (ordered != windows || active != foreground || clock != hhmm || language != currentLanguage) {
                windows = std::move(ordered);
                foreground = active;
                clock = hhmm;
                language = currentLanguage;
                InvalidateRect(window, nullptr, FALSE);
            }
        }
        void layout(RECT client) {
            const int gap = scale(5);
            const int top = scale(6), bottom = client.bottom - top;
            const int left = scale(8);
            const int launchWidth = scale(78);
            const int settingsWidth = scale(74);
            const int osdWidth = scale(50);
            const int screenshotWidth = scale(68);
            const int returnWidth = scale(138);
            const int languageWidth = scale(48);
            const int clockWidth = scale(70);
            launchRect = {left, top, left + launchWidth, bottom};
            settingsRect = {launchRect.right + gap, top, launchRect.right + gap + settingsWidth, bottom};
            osdRect = {settingsRect.right + gap, top, settingsRect.right + gap + osdWidth, bottom};
            screenshotRect = {osdRect.right + gap, top, osdRect.right + gap + screenshotWidth, bottom};
            clockRect = {std::max(client.right - clockWidth - left, screenshotRect.right), top,
                client.right - left, bottom};
            languageRect = {std::max(clockRect.left - gap - languageWidth, screenshotRect.right), top,
                clockRect.left - gap, bottom};
            returnRect = {std::max(languageRect.left - gap - returnWidth, screenshotRect.right), top,
                languageRect.left - gap, bottom};
            const int start = screenshotRect.right + gap;
            const int width = std::max(0L, returnRect.left - gap - start);
            size_t capacity = static_cast<size_t>(width / std::max(1, scale(105)));
            const bool overflow = windows.size() > capacity;
            const int overflowWidth = overflow ? std::min(width, scale(36)) : 0;
            const int appWidth = std::max(0, width - overflowWidth - (overflowWidth ? gap : 0));
            visibleCount = std::min(windows.size(),
                static_cast<size_t>(appWidth / std::max(1, scale(105))));
            const int itemWidth = visibleCount ? std::min(scale(208),
                (appWidth - gap * static_cast<int>(visibleCount - 1)) / static_cast<int>(visibleCount)) : 0;
            appRects.clear();
            int x = start;
            for (size_t i = 0; i < visibleCount; ++i) {
                appRects.push_back({x, top, x + itemWidth, bottom});
                x += itemWidth + gap;
            }
            overflowRect = overflowWidth ? RECT{start + appWidth + gap, top,
                start + appWidth + overflowWidth + gap, bottom} : RECT{};
        }
        void drawButton(HDC dc, RECT rect, const std::wstring& text, bool selected = false,
                HICON applicationIcon = nullptr) {
            if (rect.right <= rect.left || rect.bottom <= rect.top) return;
            const COLORREF color = selected ? activeColor : buttonColor;
            HBRUSH brush = CreateSolidBrush(color);
            auto oldBrush = SelectObject(dc, brush);
            auto oldPen = SelectObject(dc, GetStockObject(NULL_PEN));
            RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, scale(8), scale(8));
            SelectObject(dc, oldPen);
            SelectObject(dc, oldBrush);
            DeleteObject(brush);
            if (selected) {
                RECT indicator{rect.left + scale(12), rect.bottom - scale(2),
                    rect.right - scale(12), rect.bottom};
                fill(dc, indicator, accentColor);
            }
            RECT label{rect.left + scale(8), rect.top, rect.right - scale(8), rect.bottom};
            if (applicationIcon && rect.right - rect.left > scale(44)) {
                const int size = scale(18);
                DrawIconEx(dc, label.left, rect.top + (rect.bottom - rect.top - size) / 2,
                    applicationIcon, size, size, 0, nullptr, DI_NORMAL);
                label.left += size + scale(6);
            }
            SetTextColor(dc, textColor);
            DrawTextW(dc, text.c_str(), -1, &label,
                DT_SINGLELINE | DT_VCENTER | (applicationIcon ? DT_LEFT : DT_CENTER) |
                DT_END_ELLIPSIS | DT_NOPREFIX);
        }
        void paint() {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(window, &ps);
            RECT client{};
            GetClientRect(window, &client);
            layout(client);
            displayedWindows = windows;
            fill(dc, client, background);
            SetBkMode(dc, TRANSPARENT);
            auto oldFont = SelectObject(dc, font ? font : GetStockObject(DEFAULT_GUI_FONT));
            drawButton(dc, launchRect, L"Запуск");
            drawButton(dc, settingsRect, L"Панель");
            drawButton(dc, osdRect, L"OSD");
            drawButton(dc, screenshotRect, L"Снимок");
            for (size_t i = 0; i < appRects.size(); ++i) {
                HICON icon = reinterpret_cast<HICON>(GetClassLongPtrW(windows[i].window, GCLP_HICONSM));
                if (!icon) icon = reinterpret_cast<HICON>(GetClassLongPtrW(windows[i].window, GCLP_HICON));
                if (!icon) icon = LoadIconW(nullptr, IDI_APPLICATION);
                drawButton(dc, appRects[i], windows[i].title, windows[i].window == foreground, icon);
            }
            if (visibleCount < windows.size()) drawButton(dc, overflowRect, L"…");
            drawButton(dc, returnRect, L"Основной стол");
            drawButton(dc, languageRect, language);
            SetTextColor(dc, mutedColor);
            DrawTextW(dc, clock.c_str(), -1, &clockRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(dc, oldFont);
            EndPaint(window, &ps);
        }
        void windowMenu(const WindowEntry& entry, POINT point) {
            if (!validWindow(entry)) return;
            HMENU menu = CreatePopupMenu();
            if (!menu) return;
            AppendMenuW(menu, MF_STRING, 1, L"Открыть");
            AppendMenuW(menu, MF_STRING, 2, L"Свернуть");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, 3, L"Перенести на основной стол");
            AppendMenuW(menu, MF_STRING, 4, L"Закрыть окно");
            const auto moveAction = state.move;
            HWND owner = window;
            ClientToScreen(owner, &point);
            SetForegroundWindow(owner);
            const UINT selected = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN,
                point.x, point.y, 0, owner, nullptr);
            DestroyMenu(menu);
            if (!validWindow(entry)) return;
            switch (selected) {
            case 1: activate(entry); break;
            case 2: ShowWindow(entry.window, SW_MINIMIZE); break;
            case 3: moveAction(entry.window, entry.pid); break;
            case 4: PostMessageW(entry.window, WM_CLOSE, 0, 0); break;
            }
        }
        void overflowMenu(POINT point) {
            // Each overflow item has its own submenu, including the move action.
            HMENU menu = CreatePopupMenu();
            if (!menu) return;
            const auto entries = displayedWindows;
            const size_t first = visibleCount;
            for (size_t i = first; i < entries.size(); ++i) {
                HMENU item = CreatePopupMenu();
                if (!item) continue;
                const UINT id = 100 + static_cast<UINT>((i - first) * 2);
                AppendMenuW(item, MF_STRING, id, L"Открыть");
                AppendMenuW(item, MF_STRING, id + 1, L"Перенести на основной стол");
                AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(item), entries[i].title.c_str());
            }
            const auto moveAction = state.move;
            HWND owner = window;
            ClientToScreen(owner, &point);
            SetForegroundWindow(owner);
            const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_BOTTOMALIGN,
                point.x, point.y, 0, owner, nullptr);
            DestroyMenu(menu);
            if (command < 100) return;
            const size_t index = first + (command - 100) / 2;
            if (index >= entries.size() || !validWindow(entries[index])) return;
            if ((command - 100) % 2 == 0) activate(entries[index]);
            else moveAction(entries[index].window, entries[index].pid);
        }
        void languageMenu(POINT point) {
            HWND target = GetForegroundWindow();
            if (!onWorkspace(target)) return;
            const DWORD thread = GetWindowThreadProcessId(target, nullptr);
            GUITHREADINFO info{sizeof(info)};
            if (GetGUIThreadInfo(thread, &info) && info.hwndFocus) target = info.hwndFocus;
            const int count = GetKeyboardLayoutList(0, nullptr);
            if (count <= 0) return;
            std::vector<HKL> layouts(static_cast<size_t>(count));
            const int received = GetKeyboardLayoutList(count, layouts.data());
            if (received <= 0) return;
            layouts.resize(static_cast<size_t>(received));
            HMENU menu = CreatePopupMenu();
            if (!menu) return;
            const HKL active = GetKeyboardLayout(thread);
            for (size_t index = 0; index < layouts.size(); ++index) {
                const auto label = languageLabel(layouts[index]);
                AppendMenuW(menu, MF_STRING | (layouts[index] == active ? MF_CHECKED : 0),
                    static_cast<UINT_PTR>(index + 1), label.c_str());
            }
            ClientToScreen(window, &point);
            const UINT selected = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_BOTTOMALIGN,
                point.x, point.y, 0, window, nullptr);
            DestroyMenu(menu);
            if (selected && selected <= layouts.size()) {
                DWORD owner = 0;
                GetWindowThreadProcessId(target, &owner);
                if (owner) PostMessageW(target, WM_INPUTLANGCHANGEREQUEST, INPUTLANGCHANGE_SYSCHARSET,
                    reinterpret_cast<LPARAM>(layouts[selected - 1]));
            }
        }
        void click(POINT point, bool context) {
            // Use the last painted list so a timer-driven refresh cannot
            // redirect a click to a different application's button.
            if (!context) {
                if (PtInRect(&launchRect, point)) { state.launch(); return; }
                if (PtInRect(&settingsRect, point)) { state.settings(); return; }
                if (PtInRect(&osdRect, point)) { state.toggleOverlay(); return; }
                if (PtInRect(&screenshotRect, point)) { state.screenshot(); return; }
                if (PtInRect(&returnRect, point)) { state.returnPrimary(); return; }
                if (PtInRect(&languageRect, point)) { languageMenu(point); return; }
            }
            if (visibleCount < displayedWindows.size() && PtInRect(&overflowRect, point)) {
                overflowMenu(point);
                return;
            }
            for (size_t index = 0; index < appRects.size(); ++index) {
                if (!PtInRect(&appRects[index], point)) continue;
                const auto entry = displayedWindows[index];
                if (context) windowMenu(entry, point);
                else if (validWindow(entry)) {
                    if (GetForegroundWindow() == entry.window && !IsIconic(entry.window))
                        ShowWindow(entry.window, SW_MINIMIZE);
                    else activate(entry);
                }
                return;
            }
        }
    };

    HINSTANCE instance;
    Action launch, settings, returnPrimary, toggleOverlay, screenshot;
    WindowAction move;
    std::vector<std::unique_ptr<Bar>> bars;
    WindowEntry lastForeground{};
    std::vector<WindowEntry> cycle;
    size_t cycleIndex = 0;
    HWND controlPanel = nullptr, switcher = nullptr;
    HFONT switcherFont = nullptr;
    std::vector<HTHUMBNAIL> thumbnails;
    size_t firstTile = 0, tileCount = 0, columns = 1;
    int tileWidth = 220, tileHeight = 144, tileGap = 12, margin = 20, header = 42;

    State(HINSTANCE instance, Action launch, Action settings, Action returnPrimary, Action toggleOverlay, Action screenshot,
            WindowAction move)
        : instance(instance), launch(std::move(launch)), settings(std::move(settings)),
          returnPrimary(std::move(returnPrimary)), toggleOverlay(std::move(toggleOverlay)),
          screenshot(std::move(screenshot)), move(std::move(move)) {}

    ~State() { closeSwitcher(); }

    RECT tileRect(size_t offset) const {
        const int x = margin + static_cast<int>(offset % columns) * (tileWidth + tileGap);
        const int y = header + static_cast<int>(offset / columns) * (tileHeight + tileGap);
        return {x, y, x + tileWidth, y + tileHeight};
    }
    void closeSwitcher() {
        for (auto thumbnail : thumbnails) if (thumbnail) DwmUnregisterThumbnail(thumbnail);
        thumbnails.clear();
        if (switcher) DestroyWindow(switcher);
        switcher = nullptr;
        if (switcherFont) DeleteObject(switcherFont);
        switcherFont = nullptr;
    }
    static LRESULT CALLBACK switcherProc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
        if (message == WM_NCCREATE) {
            SetWindowLongPtrW(window, GWLP_USERDATA,
                reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
        }
        auto* state = reinterpret_cast<State*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (state && message == WM_PAINT) {
            PAINTSTRUCT paint{};
            HDC dc = BeginPaint(window, &paint);
            RECT client{};
            GetClientRect(window, &client);
            fill(dc, client, background);
            const auto oldFont = SelectObject(dc, state->switcherFont);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, textColor);
            RECT heading{state->margin, 0, client.right - state->margin, state->header};
            const std::wstring label = L"Открытые окна  " + std::to_wstring(state->cycleIndex + 1) + L" / " +
                std::to_wstring(state->cycle.size());
            DrawTextW(dc, label.c_str(), -1, &heading, DT_SINGLELINE | DT_VCENTER);
            for (size_t i = 0; i < state->tileCount; ++i) {
                const size_t index = state->firstTile + i;
                const auto& entry = state->cycle[index];
                RECT tile = state->tileRect(i);
                fill(dc, tile, index == state->cycleIndex ? accentColor : buttonColor);
                InflateRect(&tile, -3, -3);
                fill(dc, tile, index == state->cycleIndex ? activeColor : buttonColor);
                if (i >= state->thumbnails.size() || !state->thumbnails[i]) {
                    HICON icon = reinterpret_cast<HICON>(GetClassLongPtrW(entry.window, GCLP_HICON));
                    if (!icon) icon = LoadIconW(nullptr, IDI_APPLICATION);
                    DrawIconEx(dc, (tile.left + tile.right - 32) / 2, (tile.top + tile.bottom - 56) / 2,
                        icon, 32, 32, 0, nullptr, DI_NORMAL);
                }
                RECT title{tile.left + 8, tile.bottom - 27, tile.right - 8, tile.bottom};
                DrawTextW(dc, entry.title.c_str(), -1, &title, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS);
            }
            SelectObject(dc, oldFont);
            EndPaint(window, &paint);
            return 0;
        }
        if (message == WM_ERASEBKGND) return 1;
        if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        return DefWindowProcW(window, message, wp, lp);
    }
    bool showSwitcher() {
        MONITORINFO monitor{sizeof(monitor)};
        if (!GetMonitorInfoW(MonitorFromWindow(GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY), &monitor)) return false;
        if (!switcher) {
            WNDCLASSW cls{};
            cls.hInstance = instance;
            cls.lpfnWndProc = switcherProc;
            cls.lpszClassName = L"HideDesktop.WindowSwitcher";
            cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            RegisterClassW(&cls);
            switcher = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
                cls.lpszClassName, L"Открытые окна", WS_POPUP, monitor.rcWork.left, monitor.rcWork.top,
                1, 1, nullptr, nullptr, instance, this);
            if (!switcher) return false;
            const int dpi = static_cast<int>(GetDpiForWindow(switcher));
            tileWidth = MulDiv(220, dpi, 96);
            tileHeight = MulDiv(144, dpi, 96);
            tileGap = MulDiv(12, dpi, 96);
            margin = MulDiv(20, dpi, 96);
            header = MulDiv(42, dpi, 96);
            switcherFont = CreateFontW(-MulDiv(15, dpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            const DWORD rounded = 2;
            DwmSetWindowAttribute(switcher, 33, &rounded, sizeof(rounded));
        }
        const int availableWidth = monitor.rcWork.right - monitor.rcWork.left;
        const int availableHeight = monitor.rcWork.bottom - monitor.rcWork.top;
        tileWidth = std::min(tileWidth, std::max(1, availableWidth - 2 * margin));
        tileHeight = std::min(tileHeight, std::max(1, availableHeight - header - margin));
        columns = std::min(cycle.size(), static_cast<size_t>(std::clamp((availableWidth - 2 * margin + tileGap) /
            (tileWidth + tileGap), 1, 4)));
        const size_t rows = static_cast<size_t>(std::max(1, (availableHeight - header - margin + tileGap) / (tileHeight + tileGap)));
        const size_t pageSize = columns * rows;
        const size_t pageStart = (cycleIndex / pageSize) * pageSize;
        const size_t count = std::min(pageSize, cycle.size() - pageStart);
        const bool rebuildPreviews = thumbnails.empty() || pageStart != firstTile || count != tileCount;
        firstTile = pageStart;
        tileCount = count;
        const int width = 2 * margin + static_cast<int>(columns) * (tileWidth + tileGap) - tileGap;
        const int height = header + margin + static_cast<int>((count + columns - 1) / columns) * (tileHeight + tileGap) - tileGap;
        SetWindowPos(switcher, HWND_TOPMOST, monitor.rcWork.left + (availableWidth - width) / 2,
            monitor.rcWork.top + (availableHeight - height) / 2, width, height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        if (rebuildPreviews) {
            for (auto thumbnail : thumbnails) if (thumbnail) DwmUnregisterThumbnail(thumbnail);
            thumbnails.assign(count, nullptr);
            for (size_t i = 0; i < count; ++i) {
                HTHUMBNAIL thumbnail{};
                if (FAILED(DwmRegisterThumbnail(switcher, cycle[firstTile + i].window, &thumbnail))) continue;
                RECT destination = tileRect(i);
                InflateRect(&destination, -8, -8);
                destination.bottom -= 27;
                SIZE size{};
                if (SUCCEEDED(DwmQueryThumbnailSourceSize(thumbnail, &size)) && size.cx > 0 && size.cy > 0 &&
                    destination.right > destination.left && destination.bottom > destination.top) {
                    const int w = destination.right - destination.left, h = destination.bottom - destination.top;
                    const double scale = std::min(static_cast<double>(w) / size.cx, static_cast<double>(h) / size.cy);
                    const int scaledWidth = std::max(1, static_cast<int>(size.cx * scale));
                    const int scaledHeight = std::max(1, static_cast<int>(size.cy * scale));
                    destination.left += (w - scaledWidth) / 2;
                    destination.top += (h - scaledHeight) / 2;
                    destination.right = destination.left + scaledWidth;
                    destination.bottom = destination.top + scaledHeight;
                    DWM_THUMBNAIL_PROPERTIES properties{};
                    properties.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE;
                    properties.rcDestination = destination;
                    properties.fVisible = TRUE;
                    if (SUCCEEDED(DwmUpdateThumbnailProperties(thumbnail, &properties))) {
                        thumbnails[i] = thumbnail;
                        continue;
                    }
                }
                DwmUnregisterThumbnail(thumbnail);
            }
        }
        InvalidateRect(switcher, nullptr, FALSE);
        UpdateWindow(switcher);
        return true;
    }

    static LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
        if (message == WM_NCCREATE) {
            auto bar = static_cast<Bar*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            bar->window = window;
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(bar));
        }
        auto bar = reinterpret_cast<Bar*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (!bar) return DefWindowProcW(window, message, wp, lp);
        switch (message) {
        case WM_CREATE:
            bar->updateFont();
            return SetTimer(window, 1, 150, nullptr) ? 0 : -1;
        case WM_TIMER: bar->update(); return 0;
        case WM_PAINT: bar->paint(); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_LBUTTONUP: bar->click({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, false); return 0;
        case WM_RBUTTONUP: bar->click({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}, true); return 0;
        case WM_DPICHANGED: bar->updateFont(); bar->position(); return 0;
        case WM_DESTROY: KillTimer(window, 1); return 0;
        case WM_NCDESTROY:
            bar->window = nullptr;
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            break;
        }
        return DefWindowProcW(window, message, wp, lp);
    }

    void rebuild() {
        bars.clear();
        WNDCLASSW cls{};
        cls.hInstance = instance;
        cls.lpszClassName = className;
        cls.lpfnWndProc = windowProc;
        cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT rectangle, LPARAM data) -> BOOL {
            auto& state = *reinterpret_cast<State*>(data);
            auto bar = std::make_unique<Bar>(state, monitor, *rectangle);
            HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, className, L"HideDesktop taskbar",
                WS_POPUP, rectangle->left, rectangle->bottom - 48,
                rectangle->right - rectangle->left, 48, nullptr, nullptr, state.instance, bar.get());
            if (window) {
                bar->position();
                bar->update();
                state.bars.push_back(std::move(bar));
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(this));
    }
};

WorkspaceTaskbars::WorkspaceTaskbars(HINSTANCE instance, Action launch, Action settings,
        Action returnToPrimary, Action toggleOverlay, Action screenshot, WindowAction moveToPrimary)
    : state_(std::make_unique<State>(instance, std::move(launch), std::move(settings),
        std::move(returnToPrimary), std::move(toggleOverlay), std::move(screenshot), std::move(moveToPrimary))) {}
WorkspaceTaskbars::~WorkspaceTaskbars() = default;
void WorkspaceTaskbars::rebuild() { state_->rebuild(); }
size_t WorkspaceTaskbars::visibleBars() const {
    return static_cast<size_t>(std::count_if(state_->bars.begin(), state_->bars.end(), [](const auto& bar) {
        return bar->window && IsWindowVisible(bar->window);
    }));
}
bool WorkspaceTaskbars::listsWindow(HWND window) const {
    for (const auto& bar : state_->bars) {
        if (std::any_of(bar->windows.begin(), bar->windows.end(), [window](const WindowEntry& entry) {
                return entry.window == window && validWindow(entry);
            })) return true;
    }
    return false;
}
bool WorkspaceTaskbars::requestMove(HWND window) {
    for (const auto& bar : state_->bars) {
        for (const auto& entry : bar->windows) {
            if (entry.window != window || !validWindow(entry)) continue;
            const auto selected = entry;
            state_->move(selected.window, selected.pid);
            return true;
        }
    }
    return false;
}
void WorkspaceTaskbars::setControlPanel(HWND window) { state_->controlPanel = window; }
void WorkspaceTaskbars::rememberForeground() {
    const HWND active = GetForegroundWindow();
    if (active && active == state_->controlPanel) {
        state_->lastForeground = {active, GetCurrentProcessId(), L"Второе пространство"};
        return;
    }
    if (active == state_->lastForeground.window && validWindow(state_->lastForeground)) return;
    const auto windows = monitorWindows(nullptr);
    const auto found = std::find_if(windows.begin(), windows.end(), [active](const WindowEntry& entry) {
        return entry.window == active;
    });
    if (found != windows.end()) state_->lastForeground = *found;
}
void WorkspaceTaskbars::restoreForeground() {
    const auto& entry = state_->lastForeground;
    if (!validWindow(entry) || !onWorkspace(entry.window) || !IsWindowVisible(entry.window)) {
        if (IsWindow(state_->controlPanel) && monitorWindows(nullptr).empty())
            activate({state_->controlPanel, GetCurrentProcessId(), L"Второе пространство"});
        return;
    }
    if (GetForegroundWindow() != entry.window || IsIconic(entry.window)) activate(entry);
}
bool WorkspaceTaskbars::cycleWindow(bool reverse) {
    auto& windows = state_->cycle;
    if (windows.empty()) {
        windows = monitorWindows(nullptr);
        if (IsWindow(state_->controlPanel)) windows.push_back({state_->controlPanel, GetCurrentProcessId(), L"Второе пространство"});
        if (windows.empty()) return false;
        const HWND active = GetForegroundWindow();
        const auto found = std::find_if(windows.begin(), windows.end(), [active](const WindowEntry& entry) {
            return entry.window == active;
        });
        state_->cycleIndex = found == windows.end() ? (reverse ? 0 : windows.size() - 1) :
            static_cast<size_t>(found - windows.begin());
    }
    for (size_t i = 0; i < windows.size(); ++i) {
        auto& index = state_->cycleIndex;
        index = reverse ? (index + windows.size() - 1) % windows.size() : (index + 1) % windows.size();
        if (!validWindow(windows[index]) || (!IsWindowVisible(windows[index].window) &&
                windows[index].window != state_->controlPanel)) continue;
        return state_->showSwitcher();
    }
    return false;
}
bool WorkspaceTaskbars::endWindowCycle(bool select) {
    WindowEntry chosen{};
    if (select && !state_->cycle.empty()) chosen = state_->cycle[state_->cycleIndex];
    state_->closeSwitcher();
    state_->cycle.clear();
    return select && validWindow(chosen) && activate(chosen);
}
size_t WorkspaceTaskbars::cycleWindowCount() const { return state_->cycle.size(); }
bool WorkspaceTaskbars::switcherVisible() const { return state_->switcher && IsWindowVisible(state_->switcher); }
std::wstring WorkspaceTaskbars::inputLanguage() const {
    return state_->bars.empty() ? std::wstring{} : state_->bars.front()->language;
}
size_t WorkspaceTaskbars::visibleLanguageOverlays() const {
    size_t count = 0;
    EnumDesktopWindows(GetThreadDesktop(GetCurrentThreadId()), [](HWND window, LPARAM value) -> BOOL {
        if (IsWindowVisible(window) && floatingInputIndicator(window))
            ++*reinterpret_cast<size_t*>(value);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&count));
    return count;
}
