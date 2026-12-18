#pragma once

#include <windows.h>
#include <functional>
#include <memory>
#include <ostream>
#include <string>

class WorkspaceOverlay {
public:
    explicit WorkspaceOverlay(HINSTANCE instance,
        const wchar_t* rtssMapping = L"RTSSSharedMemoryV2",
        const wchar_t* afterburnerMapping = L"MAHMSharedMemory");
    ~WorkspaceOverlay();
    WorkspaceOverlay(const WorkspaceOverlay&) = delete;
    WorkspaceOverlay& operator=(const WorkspaceOverlay&) = delete;

    void toggle();
    bool visible() const;
    std::wstring displayedText() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

bool testWorkspaceOverlay(HINSTANCE instance, DWORD testApplicationPid,
    std::ostream& log, const std::function<void()>& preview);
