#include "workspace_overlay.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <ctime>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {
constexpr wchar_t className[] = L"HideDesktop.PerformanceOverlay";
constexpr DWORD rtssSignature = 0x52545353;
constexpr DWORD mahmSignature = 0x4D41484D;

// Read-only prefixes of the documented RTSS and MSI Afterburner SDK
// shared-memory layouts. Entry offsets and strides come from the producer.
struct RtssHeader {
    DWORD signature, version;
    DWORD appEntrySize, appOffset, appCount;
    DWORD osdEntrySize, osdOffset, osdCount, osdFrame;
};
struct RtssApp {
    DWORD pid;
    char name[MAX_PATH];
    DWORD flags, time0, time1, frames, frameTime;
};
struct AfterburnerHeader {
    DWORD signature, version, headerSize, entryCount, entrySize, pollingTime;
};
struct AfterburnerEntry {
    char name[MAX_PATH], units[MAX_PATH], localizedName[MAX_PATH],
        localizedUnits[MAX_PATH], format[MAX_PATH];
    float value, minLimit, maxLimit;
    DWORD flags, gpu, sourceId;
};

class ReadMapping {
public:
    explicit ReadMapping(const wchar_t* name) {
        mapping_ = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
        if (!mapping_) {
            const std::wstring global = std::wstring(L"Global\\") + name;
            mapping_ = OpenFileMappingW(FILE_MAP_READ, FALSE, global.c_str());
        }
        if (!mapping_) return;
        view_ = static_cast<const std::byte*>(MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, 0));
        if (!view_) return;
        MEMORY_BASIC_INFORMATION region{};
        if (VirtualQuery(view_, &region, sizeof(region)) && region.State == MEM_COMMIT &&
            !(region.Protect & (PAGE_NOACCESS | PAGE_GUARD))) length_ = region.RegionSize;
    }
    ~ReadMapping() {
        if (view_) UnmapViewOfFile(view_);
        if (mapping_) CloseHandle(mapping_);
    }
    ReadMapping(const ReadMapping&) = delete;
    ReadMapping& operator=(const ReadMapping&) = delete;

    bool contains(size_t offset, size_t length) const {
        return view_ && offset <= length_ && length <= length_ - offset;
    }
    bool arrayValid(size_t offset, size_t stride, size_t count, size_t minimumStride) const {
        return stride >= minimumStride && contains(offset, 0) &&
            count <= (length_ - offset) / stride;
    }
    template<class T>
    bool read(size_t offset, T& output) const {
        if (!contains(offset, sizeof(T))) return false;
        std::memcpy(&output, view_ + offset, sizeof(T));
        return true;
    }
    std::string text(size_t offset, size_t capacity) const {
        if (!contains(offset, capacity)) return {};
        std::string value(reinterpret_cast<const char*>(view_ + offset), capacity);
        const auto end = value.find('\0');
        if (end != std::string::npos) value.resize(end);
        return value;
    }
private:
    HANDLE mapping_ = nullptr;
    const std::byte* view_ = nullptr;
    size_t length_ = 0;
};

std::wstring ansiText(const std::string& value) {
    if (value.empty()) return {};
    int length = MultiByteToWideChar(CP_ACP, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (!length) return {};
    std::wstring result(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_ACP, 0, value.data(), static_cast<int>(value.size()), result.data(), length);
    return result;
}
std::wstring boundedText(const char* data, size_t capacity) {
    const auto end = std::find(data, data + capacity, '\0');
    return ansiText(std::string(data, end));
}
std::wstring plainOsdText(const std::string& value) {
    const auto source = ansiText(value);
    std::wstring result;
    for (size_t i = 0; i < source.size() && result.size() < 3000; ++i) {
        wchar_t character = source[i];
        if (character == L'<' && i + 1 < source.size()) {
            const auto end = source.find(L'>', i + 1);
            const wchar_t first = source[i + 1];
            // RTSS supports visual formatting and embedded objects. Display
            // the plain text, leaving the graphical commands to RTSS itself.
            if (end != std::wstring::npos && end - i <= 256 &&
                ((first >= L'A' && first <= L'Z') || (first >= L'a' && first <= L'z'))) {
                i = end;
                continue;
            }
        }
        if (character == L'\r') continue;
        if (character == L'\t') result += L"  ";
        else if (character == L'\n' || character >= L' ') result += character;
    }
    return result;
}
void appendLines(std::wstring& output, const std::wstring& text) {
    size_t lines = static_cast<size_t>(std::count(output.begin(), output.end(), L'\n'));
    size_t start = 0;
    while (start < text.size() && lines < 18) {
        size_t end = text.find(L'\n', start);
        if (end == std::wstring::npos) end = text.size();
        auto line = text.substr(start, std::min<size_t>(end - start, 220));
        if (line.find_first_not_of(L" \t\r") != std::wstring::npos) {
            if (!output.empty()) output += L'\n';
            output += line;
            ++lines;
        }
        if (end == text.size()) break;
        start = end + 1;
    }
}

struct WorkspaceWindows {
    DWORD foregroundPid = 0;
    HMONITOR monitor = nullptr;
    bool fullscreen = false;
    std::unordered_set<DWORD> processes;
};
WorkspaceWindows workspaceWindows() {
    WorkspaceWindows result;
    const HWND foreground = GetForegroundWindow();
    struct Enumeration {
        WorkspaceWindows& result;
        HWND foreground;
    } data{result, foreground};
    EnumDesktopWindows(GetThreadDesktop(GetCurrentThreadId()), [](HWND window, LPARAM param) -> BOOL {
        auto& data = *reinterpret_cast<Enumeration*>(param);
        if (!IsWindowVisible(window)) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(window, &pid);
        if (pid && pid != GetCurrentProcessId()) {
            data.result.processes.insert(pid);
            if (window == data.foreground || window == GetAncestor(data.foreground, GA_ROOT)) {
                data.result.foregroundPid = pid;
                data.result.monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
                MONITORINFO monitor{sizeof(monitor)};
                RECT client{};
                if (GetMonitorInfoW(data.result.monitor, &monitor) && GetClientRect(window, &client)) {
                    POINT topLeft{client.left, client.top}, bottomRight{client.right, client.bottom};
                    if (ClientToScreen(window, &topLeft) && ClientToScreen(window, &bottomRight))
                        data.result.fullscreen = topLeft.x <= monitor.rcMonitor.left + 3 &&
                            topLeft.y <= monitor.rcMonitor.top + 3 &&
                            bottomRight.x >= monitor.rcMonitor.right - 3 &&
                            bottomRight.y >= monitor.rcMonitor.bottom - 3;
                }
            }
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&data));
    if (!result.monitor) {
        POINT origin{};
        result.monitor = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    }
    return result;
}

struct RtssData {
    bool connected = false;
    std::wstring fps;
    std::wstring text;
};
RtssData readRtss(const WorkspaceWindows& windows, const wchar_t* mappingName = L"RTSSSharedMemoryV2") {
    ReadMapping mapping(mappingName);
    RtssHeader header{};
    if (!mapping.read(0, header) || header.signature != rtssSignature ||
        (header.version >> 16) != 2) return {};
    if (header.version >= 0x0002000e) {
        DWORD busy = 0;
        if (!mapping.read(sizeof(header), busy) || (busy & 1)) return {};
    }
    RtssData output;
    output.connected = true;
    if (header.appCount <= 4096 && mapping.arrayValid(header.appOffset, header.appEntrySize,
            header.appCount, sizeof(RtssApp))) {
        RtssApp best{};
        // RTSS stores tick timestamps as DWORDs. Unsigned subtraction handles wraparound.
        const DWORD now = static_cast<DWORD>(GetTickCount64());
        for (DWORD index = 0; index < header.appCount; ++index) {
            RtssApp app{};
            const size_t offset = static_cast<size_t>(header.appOffset) +
                static_cast<size_t>(index) * header.appEntrySize;
            if (!mapping.read(offset, app) || !windows.processes.contains(app.pid) ||
                !app.time0 || !app.frames || app.time1 == app.time0 ||
                now - app.time1 > 5000) continue;
            if (!best.pid || app.pid == windows.foregroundPid ||
                (best.pid != windows.foregroundPid && now - app.time1 < now - best.time1)) best = app;
        }
        if (best.pid) {
            const double fps = 1000.0 * best.frames / (best.time1 - best.time0);
            std::wostringstream line;
            line << std::filesystem::path(boundedText(best.name, sizeof(best.name))).filename().wstring()
                << L"  " << std::fixed << std::setprecision(1) << fps << L" FPS";
            appendLines(output.fps, line.str());
        }
    }
    if (header.osdCount <= 64 && mapping.arrayValid(header.osdOffset, header.osdEntrySize,
            header.osdCount, 512)) {
        for (DWORD index = 0; index < header.osdCount; ++index) {
            const size_t offset = static_cast<size_t>(header.osdOffset) +
                static_cast<size_t>(index) * header.osdEntrySize;
            if (mapping.text(offset + 256, 256).empty()) continue;
            std::string value;
            constexpr size_t extended2 = 512 + 4096 + 262144;
            if (header.version >= 0x00020014 && header.osdEntrySize >= extended2 + 4096)
                value = mapping.text(offset + extended2, 4096);
            if (value.empty() && header.version >= 0x00020007 && header.osdEntrySize >= 512 + 4096)
                value = mapping.text(offset + 512, 4096);
            if (value.empty()) value = mapping.text(offset, 256);
            appendLines(output.text, plainOsdText(value));
        }
    }
    return output;
}
bool defaultSensor(DWORD source) {
    switch (source) {
    case 0x00: case 0x20: case 0x30: case 0x60: case 0x80: case 0x90: case 0x91: return true;
    default: return false;
    }
}
std::wstring readAfterburner(const wchar_t* mappingName = L"MAHMSharedMemory") {
    ReadMapping mapping(mappingName);
    AfterburnerHeader header{};
    if (!mapping.read(0, header) || header.signature != mahmSignature ||
        (header.version >> 16) != 2 || header.headerSize < sizeof(header) ||
        header.entryCount > 4096 ||
        !mapping.arrayValid(header.headerSize, header.entrySize, header.entryCount, sizeof(AfterburnerEntry))) return {};
    const auto now = std::time(nullptr);
    if (!header.pollingTime || (now > header.pollingTime && now - header.pollingTime > 60)) return {};
    std::wstring configured, defaults;
    std::unordered_set<std::wstring> defaultNames;
    for (DWORD index = 0; index < header.entryCount; ++index) {
        AfterburnerEntry entry{};
        const size_t offset = static_cast<size_t>(header.headerSize) +
            static_cast<size_t>(index) * header.entrySize;
        if (!mapping.read(offset, entry) || !std::isfinite(entry.value) ||
            std::abs(entry.value) > 1.0e20f || (entry.sourceId >= 0x50 && entry.sourceId <= 0x56))
            continue;
        auto name = boundedText(entry.localizedName, sizeof(entry.localizedName));
        if (name.empty()) name = boundedText(entry.name, sizeof(entry.name));
        if (name.empty()) continue;
        auto units = boundedText(entry.localizedUnits, sizeof(entry.localizedUnits));
        if (units.empty()) units = boundedText(entry.units, sizeof(entry.units));
        std::wostringstream line;
        line << name << L": " << std::fixed << std::setprecision(1) << entry.value;
        if (!units.empty()) line << L" " << units;
        if (entry.flags & 1) appendLines(configured, line.str());
        if (defaultSensor(entry.sourceId) && defaultNames.insert(name).second)
            appendLines(defaults, line.str());
    }
    return configured.empty() ? defaults : configured;
}
} // namespace

struct WorkspaceOverlay::State {
    State(HINSTANCE instance, const wchar_t* rtssMapping, const wchar_t* afterburnerMapping)
        : rtssMapping(rtssMapping), afterburnerMapping(afterburnerMapping) {
        WNDCLASSW cls{};
        cls.hInstance = instance;
        cls.lpszClassName = className;
        cls.lpfnWndProc = windowProc;
        cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;
        window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE |
            WS_EX_TRANSPARENT | WS_EX_LAYERED, className, L"HideDesktop OSD", WS_POPUP,
            0, 0, 330, 80, nullptr, nullptr, instance, this);
        if (window) {
            SetLayeredWindowAttributes(window, 0, 235, LWA_ALPHA);
            update();
        }
    }
    ~State() {
        if (window) DestroyWindow(window);
        if (font) DeleteObject(font);
    }

    HWND window = nullptr;
    HFONT font = nullptr;
    HMONITOR monitor = nullptr;
    bool enabled = true;
    std::wstring text;
    std::wstring rtssMapping, afterburnerMapping;

    int scale(int value) const {
        const UINT dpi = window ? GetDpiForWindow(window) : GetDpiForSystem();
        return MulDiv(value, static_cast<int>(dpi ? dpi : 96), 96);
    }
    void updateFont() {
        if (font) DeleteObject(font);
        font = CreateFontW(-scale(14), 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    }
    void fit() {
        if (!window || !monitor || text.empty()) return;
        MONITORINFO information{sizeof(information)};
        if (!GetMonitorInfoW(monitor, &information)) return;
        const int maximumWidth = std::min(scale(350), static_cast<int>(
            information.rcMonitor.right - information.rcMonitor.left) - scale(24));
        if (maximumWidth <= scale(40)) return;
        HDC dc = GetDC(window);
        if (!dc) return;
        auto oldFont = SelectObject(dc, font ? font : GetStockObject(DEFAULT_GUI_FONT));
        RECT textBounds{0, 0, maximumWidth - scale(20), 0};
        DrawTextW(dc, text.c_str(), -1, &textBounds, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, oldFont);
        ReleaseDC(window, dc);
        const int width = std::min(maximumWidth, std::max(scale(130),
            static_cast<int>(textBounds.right) + scale(20)));
        const int height = std::min(static_cast<int>(textBounds.bottom) + scale(20),
            static_cast<int>(information.rcMonitor.bottom - information.rcMonitor.top) - scale(24));
        SetWindowPos(window, HWND_TOPMOST, information.rcMonitor.left + scale(12),
            information.rcMonitor.top + scale(12), width, height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    void update() {
        if (!enabled || !window) return;
        const auto windows = workspaceWindows();
        const auto rtss = readRtss(windows, rtssMapping.c_str());
        std::wstring current;
        // Afterburner can provide configured monitoring values even when
        // RTSS has not published a readable text slot yet.
        if (!rtss.fps.empty() || !rtss.text.empty()) {
            current = L"RTSS";
            appendLines(current, rtss.fps);
            appendLines(current, rtss.text);
        }
        if (rtss.connected && windows.fullscreen && windows.foregroundPid && rtss.fps.empty())
            appendLines(current, L"RTSS: FPS игры недоступен");
        if (rtss.text.empty()) {
            const auto afterburner = readAfterburner(afterburnerMapping.c_str());
            if (!afterburner.empty()) {
                appendLines(current, L"MSI Afterburner");
                appendLines(current, afterburner);
            }
        }
        if (current.empty()) {
            text.clear();
            ShowWindow(window, SW_HIDE);
            return;
        }
        const bool changed = current != text || monitor != windows.monitor;
        text = std::move(current);
        monitor = windows.monitor;
        if (changed || !IsWindowVisible(window)) {
            fit();
            InvalidateRect(window, nullptr, FALSE);
        }
    }
    void toggle() {
        enabled = !enabled;
        if (!window) return;
        if (enabled) update();
        else ShowWindow(window, SW_HIDE);
    }
    void paint() {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(window, &ps);
        RECT rect{};
        GetClientRect(window, &rect);
        HBRUSH background = CreateSolidBrush(RGB(22, 25, 29));
        FillRect(dc, &rect, background);
        DeleteObject(background);
        auto oldFont = SelectObject(dc, font ? font : GetStockObject(DEFAULT_GUI_FONT));
        InflateRect(&rect, -scale(10), -scale(10));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(158, 224, 169));
        DrawTextW(dc, text.c_str(), -1, &rect, DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, oldFont);
        EndPaint(window, &ps);
    }
    static LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
        if (message == WM_NCCREATE) {
            auto state = static_cast<State*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            state->window = window;
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
        }
        auto state = reinterpret_cast<State*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (!state) return DefWindowProcW(window, message, wp, lp);
        switch (message) {
        case WM_CREATE:
            state->updateFont();
            return SetTimer(window, 1, 500, nullptr) ? 0 : -1;
        case WM_TIMER: state->update(); return 0;
        case WM_PAINT: state->paint(); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_NCHITTEST: return HTTRANSPARENT;
        case WM_DPICHANGED: state->updateFont(); state->monitor = nullptr; return 0;
        case WM_DESTROY: KillTimer(window, 1); return 0;
        case WM_NCDESTROY:
            state->window = nullptr;
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            break;
        }
        return DefWindowProcW(window, message, wp, lp);
    }
};

WorkspaceOverlay::WorkspaceOverlay(HINSTANCE instance, const wchar_t* rtssMapping, const wchar_t* afterburnerMapping)
    : state_(std::make_unique<State>(instance, rtssMapping, afterburnerMapping)) {}
WorkspaceOverlay::~WorkspaceOverlay() = default;
void WorkspaceOverlay::toggle() { state_->toggle(); }
bool WorkspaceOverlay::visible() const { return state_->window && IsWindowVisible(state_->window); }
std::wstring WorkspaceOverlay::displayedText() const { return state_->text; }

bool testWorkspaceOverlay(HINSTANCE instance, DWORD testApplicationPid,
        std::ostream& log, const std::function<void()>& preview) {
    ReadMapping live(L"RTSSSharedMemoryV2");
    RtssHeader actual{};
    const bool liveRtss = live.read(0, actual) && actual.signature == rtssSignature &&
        (actual.version >> 16) == 2;
    const auto liveData = readRtss(workspaceWindows());
    log << "Live RTSS mapping accessible: " << liveRtss << "\n"
        << "Live RTSS OSD text present: " << !liveData.text.empty() << "\n"
        << "Live Afterburner data present: " << !readAfterburner().empty() << "\n";

    struct FixtureMapping {
        HANDLE handle = nullptr;
        std::byte* data = nullptr;
        FixtureMapping(const std::wstring& name, DWORD bytes) {
            handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, bytes, name.c_str());
            if (!handle) return;
            if (GetLastError() == ERROR_ALREADY_EXISTS) return;
            data = static_cast<std::byte*>(MapViewOfFile(handle, FILE_MAP_WRITE, 0, 0, bytes));
            if (data) std::memset(data, 0, bytes);
        }
        ~FixtureMapping() {
            if (data) UnmapViewOfFile(data);
            if (handle) CloseHandle(handle);
        }
    };
    const std::wstring suffix = std::to_wstring(GetCurrentProcessId());
    const auto rtssName = L"Local\\HideDesktop.RtssFixture." + suffix;
    const auto afterburnerName = L"Local\\HideDesktop.AfterburnerFixture." + suffix;
    constexpr DWORD appOffset = sizeof(RtssHeader) + sizeof(DWORD);
    constexpr DWORD slotOffset = appOffset + sizeof(RtssApp);
    constexpr DWORD slotSize = 512 + 4096;
    FixtureMapping rtss(rtssName, slotOffset + slotSize);
    FixtureMapping afterburner(afterburnerName, sizeof(AfterburnerHeader) + sizeof(AfterburnerEntry));
    if (!rtss.data || !afterburner.data) return false;

    const RtssHeader header{rtssSignature, 0x0002000e, sizeof(RtssApp), appOffset, 1,
        slotSize, slotOffset, 1, 1};
    std::memcpy(rtss.data, &header, sizeof(header));
    RtssApp app{};
    app.pid = testApplicationPid;
    strcpy_s(app.name, "Workspace test application");
    app.time1 = static_cast<DWORD>(GetTickCount64());
    app.time0 = app.time1 - 1000;
    app.frames = 60;
    std::memcpy(rtss.data + appOffset, &app, sizeof(app));
    constexpr char owner[] = "HideDesktop test";
    constexpr char osd[] = "<C=00FF00>GPU 55 C\nCPU 20%";
    std::memcpy(rtss.data + slotOffset + 256, owner, sizeof(owner));
    std::memcpy(rtss.data + slotOffset + 512, osd, sizeof(osd));
    const AfterburnerHeader hardware{mahmSignature, 0x00020000, sizeof(AfterburnerHeader),
        1, sizeof(AfterburnerEntry), static_cast<DWORD>(std::time(nullptr))};
    AfterburnerEntry sensor{};
    strcpy_s(sensor.name, "GPU temperature");
    strcpy_s(sensor.units, "C");
    sensor.value = 55.5f;
    sensor.flags = 1;
    std::memcpy(afterburner.data, &hardware, sizeof(hardware));
    std::memcpy(afterburner.data + sizeof(hardware), &sensor, sizeof(sensor));
    WorkspaceOverlay overlay(instance, rtssName.c_str(), afterburnerName.c_str());
    const auto shown = overlay.displayedText();
    const bool fps = shown.find(L"60.0 FPS") != std::wstring::npos;
    const bool osdText = shown.find(L"GPU 55 C") != std::wstring::npos && shown.find(L"<C=") == std::wstring::npos;
    const bool visible = overlay.visible();
    if (preview && visible) preview();
    overlay.toggle();
    const bool hidden = !overlay.visible();
    std::memset(rtss.data + slotOffset, 0, slotSize);
    overlay.toggle();
    const bool fallback = overlay.visible() &&
        overlay.displayedText().find(L"GPU temperature: 55.5 C") != std::wstring::npos;
    log << "Fixture FPS displayed: " << fps << "\n"
        << "Fixture RTSS OSD text displayed: " << osdText << "\n"
        << "Overlay window visible: " << visible << "\n"
        << "OSD toggle hides overlay: " << hidden << "\n"
        << "Afterburner fallback displayed after RTSS slot clears: " << fallback << "\n";
    return fps && osdText && visible && hidden && fallback;
}
