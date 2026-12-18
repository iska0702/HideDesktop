# HideDesktop

HideDesktop is a C++20 Win32 application for Windows 11 that creates an independent desktop object in the interactive window station of the current Windows session.

[Download the latest Windows x64 release](https://github.com/iska0702/HideDesktop/releases/latest)

## Features

- Two independent workspaces: the primary desktop (`Default`) and `HideDesktop.Workspace`.
- Switch workspaces with Ctrl + Alt + F9, or configure your own shortcut.
- Return to the primary desktop in an emergency with Ctrl + Alt + F12.
- Launch EXE applications directly in the secondary workspace.
- Run supported browsers independently in both workspaces with a persistent secondary browser profile.
- Detect a blocked launch when the selected executable is already open on the primary desktop, and offer to close it and retry.
- Keep application windows and processes running while switching workspaces.
- Automatically mute audio from the hidden secondary workspace and restore it on return.
- Switch all monitors in the current session, with a separate background window on each monitor.
- Russian-language control panel, dark theme, DPI-aware layout, and system tray integration.
- Independent recovery process that monitors the controller.
- Settings stored in `config.json`.

## Download and run

Download `HideDesktop.exe` from [Releases](https://github.com/iska0702/HideDesktop/releases/latest) and launch it from your primary Windows desktop. The application requires Windows 11 x64 and runs with standard user permissions. If Windows reports a missing MSVC runtime DLL, install the [Microsoft Visual C++ Redistributable (x64)](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist?view=msvc-170).

## Build from source

In Visual Studio Installer, install the **Desktop development with C++** workload, the MSVC compiler, and the Windows 11 SDK. CMake 3.20 or later is required (CMake 4.2 or later for the Visual Studio 2026 generator).

### Visual Studio 2026

Open PowerShell in the project root and run:

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release
```

### Visual Studio 2022

```powershell
cmake -S . -B build-vs2022 -G "Visual Studio 17 2022" -A x64
cmake --build build-vs2022 --config Release
```

The executable is produced in the corresponding build directory:

- `build/Release/HideDesktop.exe`
- `build-vs2022/Release/HideDesktop.exe`

Alternatively, open the generated solution or the project root in Visual Studio, select the Release configuration, and build.

## Usage

1. Launch **HideDesktop.exe** from the primary Windows desktop. The application starts in the background with an icon in the notification area. Double-click the icon to open settings.
2. Select **Create workspace** (`Создать пространство`).
3. Select **Switch workspace** (`Переключить`) or press Ctrl + Alt + F9. Pressing the shortcut before creating a workspace will create it automatically.
4. In the secondary workspace, select **Launch application** (`Запустить приложение`) and choose an EXE file. Its window will appear in the secondary workspace if the application supports the specified Win32 Desktop.
5. Return to the primary desktop using the same shortcut or **Return to primary desktop** (`Вернуться на основной стол`).
6. Press Ctrl + Alt + F12 for an emergency return.
7. To change the shortcut, select the hotkey field, enter a new combination using Ctrl, Alt, or Shift, and select **Save** (`Сохранить`).
8. Close applications in the secondary workspace before removing it. HideDesktop will notify you if running processes or open windows remain.

Closing the main settings window sends the controller to the system tray. Double-click the tray icon to open settings, or right-click it for the tray menu. Clicking an empty area of the secondary workspace background brings its control panel to the front.

When you select **Exit** (`Выход`) from the tray menu, HideDesktop requests a normal close for open windows in the secondary workspace and waits up to five seconds for their application processes to exit. For processes launched by HideDesktop that remain running, you can confirm forced termination. If you decline, the controller remains active so you can save your work and close the applications manually. Applications with windows on the primary desktop keep their processes running after their secondary workspace windows close.

The main and secondary panels use the Win32 tool-window style. During normal background operation, HideDesktop is visible as a Windows process. Windows determines Task Manager process categories.

### Running browsers in both workspaces

Chrome and other supported Chromium browsers (Edge, Brave, Vivaldi, Chromium, and Opera when launching `opera.exe`) use a separate user data directory when launched through HideDesktop. Firefox uses an independent profile with `-no-remote`.

Launch the browser normally on the primary desktop and use **Launch application** in the secondary workspace to select the same browser EXE. The two instances can run at the same time. The secondary profile is stored under `%LOCALAPPDATA%\HideDesktop\BrowserProfiles` and reused on subsequent launches. Browser settings, bookmarks, and sign-ins are independent, and each installed browser executable has its own secondary profile.

Enterprise policies that override the browser's user data directory and other single-instance applications can still restrict parallel launches.

### Single-instance applications

If HideDesktop starts an application but its window fails to appear in the secondary workspace and the same executable is already running on the primary desktop, it offers to close the primary instance and retry. Detection includes windows hidden in the system tray. Declining the prompt leaves the original application open.

After confirmation, HideDesktop requests a normal window close and waits for the original process to exit. You can respond to any save prompts on the primary desktop. If the application remains running, HideDesktop asks you to close it manually and retry. Applications that start successfully in both workspaces, including browsers using independent profiles, require no confirmation.

Steam has dedicated support because its main window can be hidden and its interface can belong to Steam WebHelper processes. When Steam is already running on the primary desktop, HideDesktop asks before launching another client and, after confirmation, uses Steam's `-shutdown` command and waits for it to exit before reopening it in the secondary workspace.

## Configuration

HideDesktop creates a configuration file for the current user at `%LOCALAPPDATA%\HideDesktop\config.json` with the following defaults:

```json
{
  "modifiers": 3,
  "key": 120
}
```

The `modifiers` field is a Win32 modifier bitmask (Alt = 1, Ctrl = 2, Shift = 4). The `key` field is the decimal virtual-key code (F9 = 120).

Use the application interface to edit settings. The configuration is written to a temporary file and then replaced.

## Architecture and limitations

- The main thread runs on `Default`, holds the desktop handles, and manages configuration, the system tray, and the controller.
- A dedicated GUI thread opens the existing secondary desktop with `OpenDesktopW` or creates it with `CreateDesktopW`. It calls `SetThreadDesktop` before creating windows.
- `SwitchDesktop` switches the interactive desktop while processes remain running. Win32 Desktop objects exist independently of Explorer's virtual desktops managed through Win + Tab.
- `RegisterHotKey` registers the switching shortcut. Windows may return `ERROR_HOTKEY_ALREADY_REGISTERED` when the same combination is registered on the secondary Desktop. HideDesktop then uses the controller registration together with a local keyboard-state check every 50 ms in the secondary workspace. A 250 ms debounce prevents repeated switching.
- Microsoft reserves F12 for debuggers. For Ctrl + Alt + F12, HideDesktop uses `GetAsyncKeyState` in a dedicated secondary-desktop thread with a high-resolution 5 ms timer. Emergency return operates independently of the panel's message queue, subject to UIPI and Win32 Desktop API keyboard-access limitations.
- A separate copy of the EXE monitors the controller process. If the controller crashes while the secondary Desktop is active, the recovery process calls `SwitchDesktop(Default)`. If the input Desktop is unavailable, it waits until a Desktop becomes available.
- Applications are started with `CreateProcessW` and `STARTUPINFOW.lpDesktop = WinSta0\HideDesktop.Workspace`.
- The recovery process monitors the active Desktop and WASAPI audio sessions on all active playback devices. When the secondary workspace is hidden, it mutes associated audio sessions, saves their original mute state, and restores it on return or exit. Shared cross-process sessions, system sounds, and applications with visible windows on the primary desktop are skipped because a shared audio session cannot be controlled separately for each workspace.
- HideDesktop uses the standard `asInvoker` user context. Standard Windows monitoring tools can see all processes.
- The secondary Desktop has its own background and control panel. Explorer, the Start menu, the system tray, and certain Windows integrations belong to the primary desktop. Universal apps, single-instance applications, Windows Terminal, and applications that use launch brokers may redirect their windows to the primary desktop or fail to launch.
- Windows restricts switching while a UAC secure desktop, lock screen, or certain service sessions are active. Elevated processes and protected windows can restrict keyboard-state access.
- Desktop switching applies to the entire interactive session, so the secondary workspace uses all monitors together.
- Windows releases a Desktop when all associated handles are closed and threads using it have exited. An application holding its own Desktop reference may keep it alive after the control panel is removed.

### Win32 API documentation

- [CreateDesktopW](https://learn.microsoft.com/windows/win32/api/winuser/nf-winuser-createdesktopw)
- [SetThreadDesktop](https://learn.microsoft.com/windows/win32/api/winuser/nf-winuser-setthreaddesktop)
- [SwitchDesktop](https://learn.microsoft.com/windows/win32/api/winuser/nf-winuser-switchdesktop)
- [RegisterHotKey](https://learn.microsoft.com/windows/win32/api/winuser/nf-winuser-registerhotkey)
- [GetAsyncKeyState](https://learn.microsoft.com/windows/win32/api/winuser/nf-winuser-getasynckeystate)
- [STARTUPINFOW](https://learn.microsoft.com/windows/win32/api/processthreadsapi/ns-processthreadsapi-startupinfow)

## Testing

The built-in self-test creates an isolated Desktop without switching the screen. It verifies child process desktop assignment, shortcut changes, the recovery process, and workspace removal. A separate step starts `charmap.exe` and `winver.exe` in the test Desktop and confirms that the tray Exit command closes both processes and the controller window.

From the directory containing the EXE, with HideDesktop closed, run:

```powershell
$p = Start-Process .\HideDesktop.exe -ArgumentList "--self-test" -Wait -PassThru
$p.ExitCode
Get-Content .\HideDesktop-selftest.log
```

Exit code 0 indicates that all checks passed.

For an interactive switching test, open a test application in the secondary workspace, return using Ctrl + Alt + F9, switch back, and verify that its window remains open. Then test emergency return using Ctrl + Alt + F12.

An additional audio test creates two silent WASAPI sessions to verify secondary workspace muting, preservation of primary workspace audio, restoration of the original mute states, and automatic muting by the recovery process.

```powershell
$p = Start-Process .\HideDesktop.exe -ArgumentList "--audio-self-test" -Wait -PassThru
$p.ExitCode
Get-Content .\HideDesktop-audio-test.log
```

The browser isolation test launches two instances of an installed browser in two temporary Win32 Desktops using separate test profiles. It checks both instances concurrently without switching the user's visible desktop or changing existing browser profiles.

```powershell
$p = Start-Process .\HideDesktop.exe -ArgumentList '--browser-self-test "C:\Program Files\Google\Chrome\Application\chrome.exe"' -Wait -PassThru
$p.ExitCode
Get-Content .\HideDesktop-browser-test.log
```

The single-instance test uses an isolated test application to verify that a blocked second launch is detected, the original process remains running before confirmation, and the application can be reopened in the secondary workspace after a normal close.

```powershell
$p = Start-Process .\HideDesktop.exe -ArgumentList "--single-instance-self-test" -Wait -PassThru
$p.ExitCode
Get-Content .\HideDesktop-single-instance-test.log
```

With Steam running on the primary desktop, the following read-only diagnostic checks that HideDesktop detects the Steam instance and will offer to close it before launching. It does not shut down the Steam client.

```powershell
$p = Start-Process .\HideDesktop.exe -ArgumentList '--steam-detection-test "C:\Program Files (x86)\Steam\Steam.exe"' -Wait -PassThru
$p.ExitCode
Get-Content .\HideDesktop-steam-test.log
```

## Project structure

```text
HideDesktop/
├── CMakeLists.txt
├── README.md
├── .gitignore
└── src/
    ├── main.cpp            # UI, controller, Desktop thread, recovery
    ├── workspace_audio.h
    ├── workspace_audio.cpp # WASAPI audio session management
    ├── browser_launch.h
    ├── browser_launch.cpp  # Independent browser profiles
    ├── app.manifest        # PerMonitorV2 DPI, asInvoker, common controls
    └── app.rc              # Application resources
```
