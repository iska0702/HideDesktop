# HideDesktop

HideDesktop is a C++20 Win32 application for Windows 11 that creates an independent desktop object in the interactive window station of the current Windows session.

[Download the latest Windows x64 release](https://github.com/iska0702/HideDesktop/releases/latest)

## Features

- Two independent workspaces: the primary desktop (`Default`) and `HideDesktop.Workspace`.
- Switch workspaces with Ctrl + Alt + F9, or configure your own shortcut.
- Return to the primary desktop in an emergency with Ctrl + Alt + F12.
- Launch EXE applications directly in the secondary workspace.
- Secondary workspace taskbar on every monitor, with application buttons, a launcher, keyboard language, settings, a clock, and a return-to-primary-desktop control. The taskbar automatically hides behind fullscreen applications.
- Screenshots of the active monitor in the secondary workspace with Print Screen or Ctrl + Alt + Shift + F11.
- Read-only OSD integration with RTSS and MSI Afterburner running on the primary desktop.
- Return an application to the primary desktop from its secondary-workspace taskbar menu by closing and reopening its instance.
- Run supported browsers independently in both workspaces with a persistent secondary browser profile.
- Detect a blocked launch when the selected executable is already open on the primary desktop, and offer to close it and retry.
- Keep application windows and processes running while switching workspaces.
- Automatically mute audio from the hidden secondary workspace and restore it on return.
- Switch all monitors in the current session, with a separate background window on each monitor.
- Russian-language control panel, dark theme, DPI-aware layout, and system tray integration.
- Independent recovery process that monitors the controller.
- Settings stored in `config.json`.

## Download and run

Download the Windows x64 ZIP from [Releases](https://github.com/iska0702/HideDesktop/releases/latest) and extract it. Keep `HideDesktop.exe` and `HideDesktopLauncher.exe` together and start `HideDesktop.exe` from your primary Windows desktop. HideDesktop requires Windows 11 x64 and administrator privileges. Approve the Windows UAC prompt when starting it from a standard desktop session. If Windows reports a missing MSVC runtime DLL, install the [Microsoft Visual C++ Redistributable (x64)](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist?view=msvc-170).

The optional **Process-Hider** shortcut requires a separate executable. To use it, place your copy at `runtime/Process-Hider.exe` relative to `HideDesktop.exe`.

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

The build produces `HideDesktop.exe` and `HideDesktopLauncher.exe` in the same Release directory. Keep both files together and start `HideDesktop.exe`.

When `runtimes/Process-Hider.exe` exists at configuration time, the build copies it to `runtime/Process-Hider.exe` in the output directory. The **Process-Hider** shortcut on the secondary desktop launches the original file from the project directory when available and uses the bundled copy otherwise.

Controller paths:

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

Closing the main settings window keeps the controller running. Double-click the tray icon to open settings, or right-click it for the tray menu. Use the **Tray icon** (`Значок в трее`) setting to hide the icon. The workspace and hotkeys remain active, and running HideDesktop.exe again opens the existing controller's settings. Clicking an empty area of the secondary workspace background brings its control panel to the front.

### Secondary taskbar and returning applications

In the main settings window, enter a path to an `.exe` or `.lnk` file, or use **Browse** (`Обзор`), and select **Add** (`Добавить`). You can also double-click **Add shortcut** (`Добавить ярлык`) on the secondary desktop to select a file. Double-click an imported icon to launch its EXE with the shortcut arguments and working directory. To remove an imported shortcut, select it in the main settings dropdown and choose **Delete shortcut** (`Удалить ярлык`), or right-click its icon on the secondary desktop. Imported shortcuts are stored in `%LOCALAPPDATA%\HideDesktop\Shortcuts` and survive controller restarts. Shortcuts targeting ordinary EXE applications are supported.

The secondary workspace has its own dark taskbar at the bottom of each monitor. It lists application windows on that monitor, restores or minimizes them when clicked, and includes launcher, settings, clock, and primary-desktop controls. Additional windows are available from the overflow menu. The taskbar hides automatically when a foreground application fills its monitor and returns when it leaves fullscreen. The keyboard-language button displays the active layout and offers available languages; supported floating language indicators are suppressed on the secondary desktop.

Use Alt + Tab or Alt + Shift + Tab to open the window switcher and cycle through application windows in the secondary workspace. Hold Alt to view the window previews, then release it to activate the selected window. Esc cancels the selection. The secondary control panel is always available in the switcher, even when no apps are open. HideDesktop remembers the foreground application when leaving the workspace and attempts to restore its focus on return. For games that support borderless fullscreen, including recent Minecraft Java Edition versions, use borderless fullscreen to avoid display mode changes when switching Win32 desktops.

### Screenshots

Press Print Screen or Ctrl + Alt + Shift + F11, or select **Screenshot** (`Снимок`) on the taskbar. HideDesktop captures the foreground application's monitor, saves a PNG in `Pictures\HideDesktop\Screenshots`, and copies the image to the clipboard. It uses DXGI Desktop Duplication with a GDI fallback. Protected content, exclusive fullscreen modes, and Windows keyboard access restrictions can affect capture and shortcut availability.

### RTSS and hardware monitoring

Start MSI Afterburner and RivaTuner Statistics Server normally on the primary desktop. When the secondary workspace is created, HideDesktop automatically reads published monitoring data from the RTSS `RTSSSharedMemoryV2` and Afterburner `MAHMSharedMemory` interfaces. Other monitoring programs that publish readable OSD text to RTSS, such as HWiNFO, can use the same integration.

The secondary workspace displays a click-through OSD with the available readings. It follows the foreground application's monitor and includes FPS when RTSS provides recent frame statistics for an application in that workspace. If RTSS does not have readable OSD text, it uses the available Afterburner hardware-monitoring values instead. Toggle the display using the **OSD** button in the secondary taskbar.

This implementation reads monitoring data and renders its own plain-text overlay. Exclusive fullscreen applications may obscure it, and native RTSS rendering, complex OverlayEditor graphs, and frame limiting continue to depend on RTSS and its compatibility with the application's Win32 Desktop. If RTSS has no FPS statistics for the foreground fullscreen application, the overlay reports that FPS is unavailable. HideDesktop cannot apply the RTSS frame limiter through the read-only monitoring interface. Use an in-game or graphics-driver FPS limit if RTSS does not detect the game. HideDesktop does not change RTSS settings or inject a DLL.

Right-click an application button and select **Move to primary desktop** (`Перенести на основной стол`). HideDesktop asks for confirmation, requests a normal close for the selected application instance, and reopens it on the primary desktop. Save your work before confirming. HideDesktop reuses known launch arguments, including its separate browser profile, when available. Chromium-based browsers are asked to restore their previous session; restoration of application state depends on the application.

Win32 Desktop objects cannot transfer existing application windows between desks. The move command therefore restarts the application. If normal shutdown remains incomplete, HideDesktop leaves the application running and asks you to close it manually. Applications already transferred to the primary desktop can also be reopened in the secondary workspace using the usual launch control.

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
  "key": 120,
  "showTrayIcon": true
}
```

The `modifiers` field is a Win32 modifier bitmask (Alt = 1, Ctrl = 2, Shift = 4). The `key` field is the decimal virtual-key code (F9 = 120). The `showTrayIcon` field controls the notification-area icon.

Use the application interface to edit settings. The configuration is written to a temporary file and then replaced.

## Architecture and limitations

- The main thread runs on `Default`, holds the desktop handles, and manages configuration, the system tray, and the controller.
- A dedicated GUI thread opens the existing secondary desktop with `OpenDesktopW` or creates it with `CreateDesktopW`. It calls `SetThreadDesktop` before creating windows.
- `SwitchDesktop` switches the interactive desktop while processes remain running. Win32 Desktop objects exist independently of Explorer's virtual desktops managed through Win + Tab.
- `RegisterHotKey` registers the switching shortcut. Windows may return `ERROR_HOTKEY_ALREADY_REGISTERED` when the same combination is registered on the secondary Desktop. HideDesktop then uses the controller registration together with a local keyboard-state check every 50 ms in the secondary workspace. A 250 ms debounce prevents repeated switching.
- Microsoft reserves F12 for debuggers. For Ctrl + Alt + F12, HideDesktop uses `GetAsyncKeyState` in a dedicated secondary-desktop thread with a high-resolution 5 ms timer. Emergency return operates independently of the panel's message queue, subject to UIPI and Win32 Desktop API keyboard-access limitations.
- A separate copy of the EXE monitors the controller process. If the controller crashes while the secondary Desktop is active, the recovery process calls `SwitchDesktop(Default)`. If the input Desktop is unavailable, it waits until a Desktop becomes available.
- The launcher sets `STARTUPINFOW.lpDesktop = WinSta0\HideDesktop.Workspace` when starting applications on the secondary desktop.
- The recovery process monitors the active Desktop and WASAPI audio sessions on all active playback devices. When the secondary workspace is hidden, it mutes associated audio sessions, saves their original mute state, and restores it on return or exit. Shared cross-process sessions, system sounds, and applications with visible windows on the primary desktop are skipped because a shared audio session cannot be controlled separately for each workspace.
- HideDesktop requests administrator privileges through `requireAdministrator`. Shortcuts launch applications with ordinary permissions. If Windows requires elevation for the built-in **Process-Hider** shortcut, HideDesktop asks for confirmation before starting it as administrator on the secondary desktop. Standard Windows monitoring tools can see all processes.
- When the controller is elevated, Windows Explorer starts `HideDesktopLauncher.exe` with the signed-in user's permissions. The helper launches applications on the selected desktop, opens a new console for console applications and returns the process handle to the controller. This requires an active Explorer session.
- The secondary Desktop has its own background, control panel, and taskbar. The taskbar overlays the bottom of each monitor. Explorer, the native Start menu, the system tray, and certain Windows integrations belong to the primary desktop. Universal apps, single-instance applications, Windows Terminal, and applications that use launch brokers may redirect their windows to the primary desktop or fail to launch.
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

The workspace UI test creates isolated Win32 Desktops, checks a taskbar for every monitor, lists a test application, and transfers that application between the test desktops. It checks the live RTSS mapping without modifying it and exercises the overlay using private fixture mappings with synthetic FPS and sensor values. If the primary desktop is active, it briefly previews the test workspace, saves a screenshot, and restores the original desktop.

```powershell
$p = Start-Process .\HideDesktop.exe -ArgumentList "--workspace-ui-self-test" -Wait -PassThru
$p.ExitCode
Get-Content .\HideDesktop-workspace-ui-test.log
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
    ├── workspace_taskbar.h
    ├── workspace_taskbar.cpp # Secondary taskbar and window controls
    ├── workspace_overlay.h
    ├── workspace_overlay.cpp # Read-only RTSS / Afterburner OSD integration
    ├── workspace_screenshot.h
    ├── workspace_screenshot.cpp # Monitor capture and PNG encoding
    ├── app.manifest        # PerMonitorV2 DPI, requireAdministrator, common controls
    └── app.rc              # Application resources
```
