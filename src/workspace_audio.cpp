#include "workspace_audio.h"

#include <audioclient.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include <string>
#include <unordered_map>
#include <unordered_set>

using Microsoft::WRL::ComPtr;

namespace {
using ProcessIds = std::unordered_set<DWORD>;

ProcessIds desktopProcesses(HDESK desktop, bool visibleOnly = true) {
    ProcessIds processes;
    if (!desktop) return processes;
    struct Enumeration {
        ProcessIds& processes;
        bool visibleOnly;
    } enumeration{processes, visibleOnly};
    EnumDesktopWindows(desktop, [](HWND window, LPARAM data) -> BOOL {
        auto& enumeration = *reinterpret_cast<Enumeration*>(data);
        if (!enumeration.visibleOnly || IsWindowVisible(window)) {
            DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            if (pid) enumeration.processes.insert(pid);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&enumeration));
    return processes;
}

std::unordered_map<DWORD, DWORD> parentProcesses() {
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
bool parentExistedAtCreation(DWORD child, DWORD parent) {
    HANDLE childHandle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child);
    HANDLE parentHandle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, parent);
    FILETIME childTime{}, parentTime{}, exitTime{}, kernel{}, user{};
    const bool valid = childHandle && parentHandle &&
        GetProcessTimes(childHandle, &childTime, &exitTime, &kernel, &user) &&
        GetProcessTimes(parentHandle, &parentTime, &exitTime, &kernel, &user) &&
        CompareFileTime(&parentTime, &childTime) <= 0;
    if (childHandle) CloseHandle(childHandle);
    if (parentHandle) CloseHandle(parentHandle);
    return valid;
}

class WorkspaceProcesses {
public:
    WorkspaceProcesses(DWORD controllerPid, const wchar_t* name)
        : controllerPid_(controllerPid) {
        HDESK workspace = OpenDesktopW(name, 0, FALSE, DESKTOP_READOBJECTS | DESKTOP_ENUMERATE);
        if (!workspace) return;
        alternate_ = desktopProcesses(workspace);
        CloseDesktop(workspace);
        HDESK main = OpenDesktopW(L"Default", 0, FALSE, DESKTOP_READOBJECTS | DESKTOP_ENUMERATE);
        if (!main) return;
        primary_ = desktopProcesses(main, false);
        CloseDesktop(main);
        parents_ = parentProcesses();
        available_ = true;
    }

    bool contains(DWORD pid) const {
        if (!available_ || pid == controllerPid_ || pid == GetCurrentProcessId()) return false;
        for (size_t steps = 0; pid && steps <= parents_.size(); ++steps) {
            if (pid == controllerPid_) return true;
            if (pid == GetCurrentProcessId() || primary_.contains(pid)) return false;
            if (alternate_.contains(pid)) return true;
            auto parent = parents_.find(pid);
            if (parent == parents_.end() || parent->second == pid ||
                !parentExistedAtCreation(pid, parent->second)) break;
            pid = parent->second;
        }
        return false;
    }
    bool available() const { return available_; }

private:
    DWORD controllerPid_;
    bool available_ = false;
    ProcessIds alternate_, primary_;
    std::unordered_map<DWORD, DWORD> parents_;
};

template<class Visitor>
void visitSessions(IMMDeviceEnumerator* enumerator, Visitor visitor) {
    ComPtr<IMMDeviceCollection> devices;
    if (!enumerator || FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices))) return;
    UINT count = 0;
    if (FAILED(devices->GetCount(&count))) return;
    for (UINT deviceIndex = 0; deviceIndex < count; ++deviceIndex) {
        ComPtr<IMMDevice> device;
        ComPtr<IAudioSessionManager2> manager;
        ComPtr<IAudioSessionEnumerator> sessions;
        if (FAILED(devices->Item(deviceIndex, &device)) ||
            FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                reinterpret_cast<void**>(manager.GetAddressOf()))) ||
            FAILED(manager->GetSessionEnumerator(&sessions))) continue;
        int sessionCount = 0;
        if (FAILED(sessions->GetCount(&sessionCount))) continue;
        for (int index = 0; index < sessionCount; ++index) {
            ComPtr<IAudioSessionControl> control;
            ComPtr<IAudioSessionControl2> detail;
            ComPtr<ISimpleAudioVolume> volume;
            if (FAILED(sessions->GetSession(index, &control)) ||
                FAILED(control.As(&detail)) || FAILED(control.As(&volume))) continue;
            DWORD pid = 0;
            // Cross-process and system sounds sessions can include audio
            // unrelated to the alternate desktop.
            if (detail->GetProcessId(&pid) != S_OK || !pid ||
                detail->IsSystemSoundsSession() == S_OK) continue;
            LPWSTR instance = nullptr;
            if (FAILED(detail->GetSessionInstanceIdentifier(&instance)) || !instance) continue;
            std::wstring id(instance);
            CoTaskMemFree(instance);
            visitor(pid, id, control.Get(), volume);
        }
    }
}
} // namespace

struct WorkspaceAudio::State {
    struct MutedSession {
        DWORD pid;
        ComPtr<ISimpleAudioVolume> volume;
    };

    State(DWORD controllerPid, const wchar_t* desktopName)
        : controllerPid(controllerPid), desktopName(desktopName) {
        initialized = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        if (initialized && FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                IID_PPV_ARGS(&enumerator)))) enumerator.Reset();
    }
    ~State() {
        restore();
        muted.clear();
        enumerator.Reset();
        if (initialized) CoUninitialize();
    }

    void restore() {
        for (auto it = muted.begin(); it != muted.end();) {
            if (SUCCEEDED(it->second.volume->SetMute(FALSE, nullptr))) it = muted.erase(it);
            else ++it;
        }
    }

    DWORD controllerPid;
    std::wstring desktopName;
    bool initialized = false;
    ComPtr<IMMDeviceEnumerator> enumerator;
    std::unordered_map<std::wstring, MutedSession> muted;
};

WorkspaceAudio::WorkspaceAudio(DWORD controllerPid, const wchar_t* desktopName)
    : state_(std::make_unique<State>(controllerPid, desktopName)) {}
WorkspaceAudio::~WorkspaceAudio() = default;

void WorkspaceAudio::restore() { state_->restore(); }

void WorkspaceAudio::update(bool workspaceHidden) {
    if (!workspaceHidden) {
        restore();
        return;
    }
    if (!state_->enumerator) return;
    const WorkspaceProcesses processes(state_->controllerPid, state_->desktopName.c_str());
    if (!processes.available()) {
        restore();
        return;
    }
    // A process may open a window on the primary desktop after starting.
    for (auto it = state_->muted.begin(); it != state_->muted.end();) {
        if (!processes.contains(it->second.pid) &&
            SUCCEEDED(it->second.volume->SetMute(FALSE, nullptr))) it = state_->muted.erase(it);
        else ++it;
    }
    visitSessions(state_->enumerator.Get(), [&](DWORD pid, const std::wstring& id,
            IAudioSessionControl* control, const ComPtr<ISimpleAudioVolume>& volume) {
        if (!processes.contains(pid)) return;
        AudioSessionState state = AudioSessionStateInactive;
        if (FAILED(control->GetState(&state)) || state != AudioSessionStateActive) return;
        BOOL muted = FALSE;
        if (FAILED(volume->GetMute(&muted)) || muted) return;
        // Record only sessions we actually change. Already muted sessions
        // keep their original state and the volume level is never modified.
        const auto [entry, inserted] = state_->muted.try_emplace(id, State::MutedSession{pid, volume});
        if (FAILED(volume->SetMute(TRUE, nullptr)) && inserted) state_->muted.erase(entry);
    });
}

bool queryAudioProbeMute(DWORD pid, bool& muted) {
    bool found = false;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(initialized)) return false;
    {
        ComPtr<IMMDeviceEnumerator> devices;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                IID_PPV_ARGS(&devices)))) {
            visitSessions(devices.Get(), [&](DWORD owner, const std::wstring&,
                    IAudioSessionControl* control, const ComPtr<ISimpleAudioVolume>& volume) {
                if (owner != pid) return;
                AudioSessionState state{};
                BOOL value = FALSE;
                if (SUCCEEDED(control->GetState(&state)) && state == AudioSessionStateActive &&
                    SUCCEEDED(volume->GetMute(&value))) {
                    found = true;
                    muted = value != FALSE;
                }
            });
        }
    }
    CoUninitialize();
    return found;
}

int runSilentAudioProbe(const wchar_t* readyEvent, const wchar_t* stopEvent) {
    HANDLE ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, readyEvent);
    HANDLE stop = OpenEventW(SYNCHRONIZE, FALSE, stopEvent);
    if (!ready || !stop) {
        if (ready) CloseHandle(ready);
        if (stop) CloseHandle(stop);
        return 1;
    }
    int result = 1;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(initialized)) {
        ComPtr<IMMDeviceEnumerator> devices;
        ComPtr<IMMDevice> endpoint;
        ComPtr<IAudioClient> client;
        ComPtr<IAudioRenderClient> renderer;
        WAVEFORMATEX* format = nullptr;
        GUID session{};
        if (SUCCEEDED(CoCreateGuid(&session)) &&
            SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                IID_PPV_ARGS(&devices))) &&
            SUCCEEDED(devices->GetDefaultAudioEndpoint(eRender, eConsole, &endpoint)) &&
            SUCCEEDED(endpoint->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                reinterpret_cast<void**>(client.GetAddressOf()))) &&
            SUCCEEDED(client->GetMixFormat(&format)) &&
            SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, format, &session)) &&
            SUCCEEDED(client->GetService(IID_PPV_ARGS(&renderer)))) {
            UINT32 frames = 0;
            BYTE* data = nullptr;
            if (SUCCEEDED(client->GetBufferSize(&frames)) &&
                SUCCEEDED(renderer->GetBuffer(frames, &data)) &&
                SUCCEEDED(renderer->ReleaseBuffer(frames, AUDCLNT_BUFFERFLAGS_SILENT)) &&
                SUCCEEDED(client->Start())) {
                SetEvent(ready);
                result = 0;
                while (WaitForSingleObject(stop, 25) == WAIT_TIMEOUT) {
                    UINT32 padding = 0;
                    if (FAILED(client->GetCurrentPadding(&padding)) || padding > frames) {
                        result = 1;
                        break;
                    }
                    const UINT32 available = frames - padding;
                    if (available && (FAILED(renderer->GetBuffer(available, &data)) ||
                            FAILED(renderer->ReleaseBuffer(available, AUDCLNT_BUFFERFLAGS_SILENT)))) {
                        result = 1;
                        break;
                    }
                }
                client->Stop();
            }
        }
        CoTaskMemFree(format);
        renderer.Reset();
        client.Reset();
        endpoint.Reset();
        devices.Reset();
        CoUninitialize();
    }
    CloseHandle(ready);
    CloseHandle(stop);
    return result;
}
