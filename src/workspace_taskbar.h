#pragma once

#include <windows.h>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>

class WorkspaceTaskbars {
public:
    using Action = std::function<void()>;
    using WindowAction = std::function<void(HWND, DWORD)>;

    WorkspaceTaskbars(HINSTANCE instance, Action launch, Action settings,
        Action returnToPrimary, Action toggleOverlay, Action screenshot, WindowAction moveToPrimary);
    ~WorkspaceTaskbars();
    WorkspaceTaskbars(const WorkspaceTaskbars&) = delete;
    WorkspaceTaskbars& operator=(const WorkspaceTaskbars&) = delete;

    void rebuild();
    size_t visibleBars() const;
    bool listsWindow(HWND window) const;
    bool requestMove(HWND window);
    void setControlPanel(HWND window);
    void rememberForeground();
    void restoreForeground();
    bool cycleWindow(bool reverse);
    bool endWindowCycle(bool select = true);
    size_t cycleWindowCount() const;
    bool switcherVisible() const;
    std::wstring inputLanguage() const;
    size_t visibleLanguageOverlays() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};
