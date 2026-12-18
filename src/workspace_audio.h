#pragma once

#include <windows.h>
#include <memory>

class WorkspaceAudio {
public:
    WorkspaceAudio(DWORD controllerPid, const wchar_t* desktopName);
    ~WorkspaceAudio();

    WorkspaceAudio(const WorkspaceAudio&) = delete;
    WorkspaceAudio& operator=(const WorkspaceAudio&) = delete;

    void update(bool workspaceHidden);
    void restore();

private:
    struct State;
    std::unique_ptr<State> state_;
};

// Creates a silent render session for the integration test.
int runSilentAudioProbe(const wchar_t* readyEvent, const wchar_t* stopEvent);
bool queryAudioProbeMute(DWORD pid, bool& muted);
