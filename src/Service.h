#pragma once
#include "pch.h"

// Captur is a desktop app: capture, hotkeys and the tray must run inside the user's session.
// A Windows service lives in the isolated Session 0, so the service here is a launcher/watchdog:
//  - runs as LocalSystem, starts automatically with Windows
//  - on every user logon it starts Captur in that session with the user's *elevated* token
//    (no UAC prompt), restarts it if it crashes, and closes it gracefully when the service stops
namespace service {

constexpr wchar_t kName[] = L"CapturLauncher";
constexpr wchar_t kDisplayName[] = L"Captur Screen Recorder Launcher";
constexpr wchar_t kShutdownEvent[] = L"Global\\Captur.Shutdown"; // service -> agents: exit now
constexpr wchar_t kLaunchEvent[] = L"Global\\Captur.Launch";     // anyone -> service: start agents

int RunService();                    // Captur.exe --service   (called by the SCM)
int Install(bool quiet);             // Captur.exe --install   (self-elevates)
int Uninstall(bool quiet);           // Captur.exe --uninstall (self-elevates)

bool IsInstalled();
bool IsRunning();
bool IsElevated();
bool RequestLaunch();                // ask the running service to start the elevated app
void WatchForShutdown(HWND appWnd);  // agent side: WM_CLOSE the app when the service stops

} // namespace service
