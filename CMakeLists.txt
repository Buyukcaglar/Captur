cmake_minimum_required(VERSION 3.21)
project(Captur VERSION 1.0.0 LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT: the exe runs on any Windows 10/11 machine without VC++ redistributables.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(Captur WIN32
    src/main.cpp
    src/Overlay.cpp
    src/Recorder.cpp
    src/RecordingBar.cpp
    src/Util.cpp
    src/Service.cpp
    src/Installer.cpp
    src/Captur.rc
    src/Captur.manifest
)

target_precompile_headers(Captur PRIVATE src/pch.h)
target_compile_definitions(Captur PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
target_compile_options(Captur PRIVATE /W4 /permissive- /EHsc /utf-8 /Zc:__cplusplus /MP)
target_link_options(Captur PRIVATE $<$<CONFIG:Release>:/OPT:REF /OPT:ICF>)

target_link_libraries(Captur PRIVATE
    d3d11 dxgi dwmapi shcore windowsapp
    mfplat mfreadwrite mfuuid
    user32 gdi32 shell32 ole32 advapi32 wtsapi32 userenv comctl32)
