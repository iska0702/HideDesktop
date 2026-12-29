cmake_minimum_required(VERSION 3.20)
project(HideDesktop VERSION 1.8.0 LANGUAGES CXX RC)
add_executable(HideDesktop WIN32 src/main.cpp src/workspace_audio.cpp src/browser_launch.cpp src/workspace_taskbar.cpp src/workspace_overlay.cpp src/workspace_screenshot.cpp src/app.rc)
target_compile_features(HideDesktop PRIVATE cxx_std_20)
set_target_properties(HideDesktop PROPERTIES CXX_EXTENSIONS OFF)
target_compile_definitions(HideDesktop PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_executable(HideDesktopLauncher WIN32 src/console_launcher.cpp)
target_compile_features(HideDesktopLauncher PRIVATE cxx_std_20)
target_compile_definitions(HideDesktopLauncher PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(HideDesktopLauncher PRIVATE advapi32 shell32)
add_dependencies(HideDesktop HideDesktopLauncher)
target_sources(HideDesktop PRIVATE src/console_launch.cpp)
target_link_libraries(HideDesktop PRIVATE user32 gdi32 dwmapi comctl32 comdlg32 shell32 ole32 uxtheme d3d11 dxgi windowscodecs advapi32 oleaut32)
set(runtime_executable "${CMAKE_CURRENT_SOURCE_DIR}/runtimes/Process-Hider.exe")
if(EXISTS "${runtime_executable}")
  target_compile_definitions(HideDesktop PRIVATE
    "HIDEDESKTOP_RUNTIME_PATH=L\"${runtime_executable}\"")
  add_custom_target(HideDesktopRuntime ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:HideDesktop>/runtime"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${runtime_executable}" "$<TARGET_FILE_DIR:HideDesktop>/runtime/Process-Hider.exe"
    DEPENDS HideDesktop
    VERBATIM)
endif()
if(MSVC)
  target_compile_options(HideDesktopLauncher PRIVATE /W4 /permissive- /utf-8 /EHsc)
  target_link_options(HideDesktopLauncher PRIVATE /MANIFESTUAC:level=asInvoker)
  target_compile_options(HideDesktop PRIVATE /W4 /permissive- /utf-8 /EHsc)
  target_link_options(HideDesktop PRIVATE /MANIFEST:NO)
endif()
