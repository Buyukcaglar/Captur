#pragma once
#include "pch.h"

// Installation modes:
//   portable : run the exe from wherever it is (nothing written except optional autostart)
//   per-user : %LOCALAPPDATA%\Programs\Captur, Start menu, autostart, Apps & features entry (no admin)
//   service  : %ProgramFiles%\Captur + CapturLauncher service that starts Captur elevated (admin)
namespace installer {

enum class Choice { Cancel, Run, Install, InstallService };

// The setup dialog shown when the exe is named "*setup*.exe" or started with --setup.
Choice ShowSetupDialog(HINSTANCE inst);
bool IsSetupLaunch();                       // exe file name contains "setup"

int InstallPerUser(bool quiet);             // --install
int InstallAsService(bool quiet);           // --install-service (removes a per-user install first)
int UninstallAll(bool quiet);               // --uninstall (whichever modes are present)

// Shared helpers (also used by the service installer).
std::wstring ExePath();
std::wstring PerUserDir();
std::wstring ServiceDir();
void CloseRunningInstances();
bool CopyWithRetry(const std::wstring& src, const std::wstring& dst);
void CreateShortcut(const std::wstring& lnkPath, const std::wstring& target, const std::wstring& workDir);
void WriteUninstallEntry(HKEY root, const std::wstring& exe, const std::wstring& dir);
void DeleteUninstallEntry(HKEY root);
void DeleteFilesAfterExit(const std::wstring& exe, const std::wstring& dir);
int RelaunchElevated(const wchar_t* args);
int Report(bool quiet, bool ok, const std::wstring& text);

// Autostart (HKCU Run). The value always carries --run so a setup-named exe starts the app directly.
bool AutostartEnabled();
void SetAutostart(bool on, const std::wstring& exe);

} // namespace installer
