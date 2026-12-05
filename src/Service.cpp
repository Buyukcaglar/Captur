#include "pch.h"
#include "Service.h"
#include "Util.h"
#include "Installer.h"
#include <wtsapi32.h>
#include <userenv.h>
#include <sddl.h>
#include <tlhelp32.h>
#include <map>

namespace service {
using namespace installer;
namespace {

// SYSTEM + Administrators: full; Authenticated Users: wait + signal (to request a launch / see shutdown).
constexpr wchar_t kEventSddl[] = L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x00100002;;;AU)";
constexpr int kMaxRestarts = 5;

SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
SERVICE_STATUS g_status{};
HANDLE g_stopEvent = nullptr, g_wakeEvent = nullptr, g_launchEvent = nullptr, g_shutdownEvent = nullptr;
std::mutex g_lock;
std::vector<DWORD> g_pendingSessions;

std::wstring ShortcutPath()
{
    PWSTR p = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_CommonPrograms, 0, nullptr, &p))) dir = p;
    CoTaskMemFree(p);
    return dir.empty() ? std::wstring() : dir + L"\\Captur.lnk";
}

HANDLE CreateSharedEvent(const wchar_t* name, bool manualReset)
{
    PSECURITY_DESCRIPTOR sd = nullptr;
    ConvertStringSecurityDescriptorToSecurityDescriptorW(kEventSddl, SDDL_REVISION_1, &sd, nullptr);
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    HANDLE h = CreateEventW(sd ? &sa : nullptr, manualReset, FALSE, name);
    LocalFree(sd);
    return h;
}

void ReportStatus(DWORD state, DWORD waitHint = 0)
{
    g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status.dwCurrentState = state;
    g_status.dwControlsAccepted = state == SERVICE_RUNNING
        ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE : 0;
    g_status.dwWin32ExitCode = NO_ERROR;
    g_status.dwWaitHint = waitHint;
    if (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING) ++g_status.dwCheckPoint;
    else g_status.dwCheckPoint = 0;
    SetServiceStatus(g_statusHandle, &g_status);
}

bool SessionIsActive(DWORD session)
{
    WTS_CONNECTSTATE_CLASS* state = nullptr;
    DWORD bytes = 0;
    bool active = false;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSConnectState, reinterpret_cast<LPWSTR*>(&state), &bytes) && state)
        active = *state == WTSActive;
    WTSFreeMemory(state);
    return active;
}

std::vector<DWORD> ActiveSessions()
{
    std::vector<DWORD> result;
    WTS_SESSION_INFOW* sessions = nullptr;
    DWORD count = 0;
    if (WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions, &count)) {
        for (DWORD i = 0; i < count; ++i)
            if (sessions[i].State == WTSActive && sessions[i].SessionId != 0) result.push_back(sessions[i].SessionId);
        WTSFreeMemory(sessions);
    }
    return result;
}

// Starts "Captur.exe --agent" on the user's desktop in the given session, elevated when the
// user is an administrator (UAC linked token). Returns the process handle or nullptr.
HANDLE LaunchInSession(DWORD session)
{
    HANDLE userToken = nullptr;
    if (!WTSQueryUserToken(session, &userToken)) return nullptr; // nobody logged on yet

    HANDLE token = userToken, linked = nullptr;
    TOKEN_ELEVATION_TYPE type{};
    DWORD len = 0;
    if (GetTokenInformation(userToken, TokenElevationType, &type, sizeof(type), &len) && type == TokenElevationTypeLimited) {
        TOKEN_LINKED_TOKEN lt{};
        // As LocalSystem (SeTcbPrivilege) this returns a primary token usable with CreateProcessAsUser.
        if (GetTokenInformation(userToken, TokenLinkedToken, &lt, sizeof(lt), &len)) token = linked = lt.LinkedToken;
    }

    void* env = nullptr;
    CreateEnvironmentBlock(&env, token, FALSE);
    const std::wstring exe = ExePath();
    std::wstring cmd = L"\"" + exe + L"\" --agent";
    const std::wstring dir = exe.substr(0, exe.find_last_of(L'\\'));
    STARTUPINFOW si{sizeof(si)};
    si.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessAsUserW(token, exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                                         CREATE_UNICODE_ENVIRONMENT | NORMAL_PRIORITY_CLASS, env, dir.c_str(), &si, &pi);
    if (env) DestroyEnvironmentBlock(env);
    if (linked) CloseHandle(linked);
    CloseHandle(userToken);
    if (!ok) return nullptr;
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

DWORD WINAPI ControlHandler(DWORD control, DWORD eventType, LPVOID eventData, LPVOID)
{
    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        ReportStatus(SERVICE_STOP_PENDING, 10000);
        SetEvent(g_stopEvent);
        return NO_ERROR;
    case SERVICE_CONTROL_SESSIONCHANGE:
        if (eventType == WTS_SESSION_LOGON || eventType == WTS_CONSOLE_CONNECT || eventType == WTS_REMOTE_CONNECT) {
            std::lock_guard lk(g_lock);
            g_pendingSessions.push_back(static_cast<WTSSESSION_NOTIFICATION*>(eventData)->dwSessionId);
            SetEvent(g_wakeEvent);
        }
        return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE:
        return NO_ERROR;
    }
    return ERROR_CALL_NOT_IMPLEMENTED;
}

void ServiceLoop()
{
    struct Agent { HANDLE process; int restarts; };
    std::map<DWORD, Agent> agents;
    std::map<DWORD, int> restartCount;

    auto launch = [&](DWORD session) {
        if (auto it = agents.find(session); it != agents.end()) {
            if (WaitForSingleObject(it->second.process, 0) == WAIT_TIMEOUT) return; // already running
            CloseHandle(it->second.process);
            agents.erase(it);
        }
        // The user's shell may still be starting right after logon; retry briefly.
        for (int attempt = 0; attempt < 10; ++attempt) {
            if (HANDLE p = LaunchInSession(session)) { agents[session] = {p, restartCount[session]}; return; }
            if (WaitForSingleObject(g_stopEvent, 1000) == WAIT_OBJECT_0) return;
        }
    };

    for (DWORD s : ActiveSessions()) launch(s);

    for (;;) {
        std::vector<HANDLE> handles{g_stopEvent, g_wakeEvent, g_launchEvent};
        std::vector<DWORD> sessions;
        for (auto& [s, a] : agents) { handles.push_back(a.process); sessions.push_back(s); }
        const DWORD r = WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), FALSE, INFINITE);
        if (r == WAIT_OBJECT_0) break;
        if (r == WAIT_OBJECT_0 + 1) {
            std::vector<DWORD> pending;
            { std::lock_guard lk(g_lock); pending.swap(g_pendingSessions); }
            for (DWORD s : pending) { restartCount[s] = 0; launch(s); }
        } else if (r == WAIT_OBJECT_0 + 2) {
            // Someone started Captur manually: make sure the elevated instance runs in every active session.
            for (DWORD s : ActiveSessions()) launch(s);
        } else if (r >= WAIT_OBJECT_0 + 3 && r < WAIT_OBJECT_0 + handles.size()) {
            const DWORD session = sessions[r - WAIT_OBJECT_0 - 3];
            DWORD code = 0;
            GetExitCodeProcess(agents[session].process, &code);
            CloseHandle(agents[session].process);
            agents.erase(session);
            // Exit code 0 = the user chose Exit; anything else = crash -> restart (bounded).
            if (code != 0 && SessionIsActive(session) && ++restartCount[session] <= kMaxRestarts) {
                if (WaitForSingleObject(g_stopEvent, 2000) == WAIT_OBJECT_0) break;
                launch(session);
            }
        } else {
            break; // WAIT_FAILED
        }
    }

    // Graceful shutdown: agents save any recording in progress and exit.
    SetEvent(g_shutdownEvent);
    std::vector<HANDLE> procs;
    for (auto& [s, a] : agents) procs.push_back(a.process);
    for (size_t i = 0; i < procs.size(); i += MAXIMUM_WAIT_OBJECTS)
        WaitForMultipleObjects(static_cast<DWORD>(std::min<size_t>(MAXIMUM_WAIT_OBJECTS, procs.size() - i)), procs.data() + i, TRUE, 8000);
    for (HANDLE p : procs) {
        if (WaitForSingleObject(p, 0) == WAIT_TIMEOUT) TerminateProcess(p, 1);
        CloseHandle(p);
    }
}

void WINAPI ServiceMain(DWORD, LPWSTR*)
{
    g_statusHandle = RegisterServiceCtrlHandlerExW(kName, ControlHandler, nullptr);
    if (!g_statusHandle) return;
    ReportStatus(SERVICE_START_PENDING, 3000);

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_launchEvent = CreateSharedEvent(kLaunchEvent, false);
    g_shutdownEvent = CreateSharedEvent(kShutdownEvent, true);
    if (g_shutdownEvent) ResetEvent(g_shutdownEvent);

    ReportStatus(SERVICE_RUNNING);
    ServiceLoop();

    CloseHandle(g_stopEvent);
    CloseHandle(g_wakeEvent);
    if (g_launchEvent) CloseHandle(g_launchEvent);
    if (g_shutdownEvent) CloseHandle(g_shutdownEvent);
    ReportStatus(SERVICE_STOPPED);
}

// --- install helpers --------------------------------------------------------------------------

bool StopService(SC_HANDLE svc)
{
    SERVICE_STATUS st{};
    if (!QueryServiceStatus(svc, &st)) return false;
    if (st.dwCurrentState != SERVICE_STOPPED && st.dwCurrentState != SERVICE_STOP_PENDING) ControlService(svc, SERVICE_CONTROL_STOP, &st);
    for (int i = 0; i < 150 && QueryServiceStatus(svc, &st) && st.dwCurrentState != SERVICE_STOPPED; ++i) Sleep(100);
    return st.dwCurrentState == SERVICE_STOPPED;
}

} // namespace

// --- public -----------------------------------------------------------------------------------

int RunService()
{
    SERVICE_TABLE_ENTRYW table[] = {{const_cast<LPWSTR>(kName), ServiceMain}, {nullptr, nullptr}};
    return StartServiceCtrlDispatcherW(table) ? 0 : static_cast<int>(GetLastError());
}

bool IsElevated()
{
    HANDLE token = nullptr;
    TOKEN_ELEVATION e{};
    DWORD len = 0;
    bool elevated = false;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        elevated = GetTokenInformation(token, TokenElevation, &e, sizeof(e), &len) && e.TokenIsElevated;
        CloseHandle(token);
    }
    return elevated;
}

bool IsInstalled()
{
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, kName, SERVICE_QUERY_STATUS);
    const bool found = svc != nullptr;
    if (svc) CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return found;
}

bool IsRunning()
{
    bool running = false;
    if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
        if (SC_HANDLE svc = OpenServiceW(scm, kName, SERVICE_QUERY_STATUS)) {
            SERVICE_STATUS st{};
            running = QueryServiceStatus(svc, &st) && st.dwCurrentState == SERVICE_RUNNING;
            CloseServiceHandle(svc);
        }
        CloseServiceHandle(scm);
    }
    return running;
}

bool RequestLaunch()
{
    HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, kLaunchEvent);
    if (!e) return false;
    const bool ok = SetEvent(e) != FALSE;
    CloseHandle(e);
    return ok;
}

void WatchForShutdown(HWND appWnd)
{
    HANDLE e = OpenEventW(SYNCHRONIZE, FALSE, kShutdownEvent);
    if (!e) return;
    std::thread([e, appWnd] {
        if (WaitForSingleObject(e, INFINITE) == WAIT_OBJECT_0) PostMessageW(appWnd, WM_CLOSE, 0, 0);
        CloseHandle(e);
    }).detach();
}

int Install(bool quiet)
{
    if (!IsElevated()) return RelaunchElevated(quiet ? L"--install-service --quiet" : L"--install-service");
    const std::wstring dir = ServiceDir(), target = dir + L"\\Captur.exe", self = ExePath();
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!scm) return Report(quiet, false, L"Cannot open the Service Control Manager: " + util::HResultMessage(HRESULT_FROM_WIN32(GetLastError())));

    // Upgrade: stop the existing service (its agents exit gracefully) and any standalone instance.
    SC_HANDLE svc = OpenServiceW(scm, kName, SERVICE_ALL_ACCESS);
    if (svc) StopService(svc);
    CloseRunningInstances();

    CreateDirectoryW(dir.c_str(), nullptr);
    if (_wcsicmp(self.c_str(), target.c_str()) != 0 && !CopyWithRetry(self, target)) {
        const DWORD err = GetLastError();
        if (svc) CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        return Report(quiet, false, L"Cannot copy Captur.exe to " + dir + L":\n" + util::HResultMessage(HRESULT_FROM_WIN32(err)));
    }

    const std::wstring binPath = L"\"" + target + L"\" --service";
    if (svc) {
        ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, binPath.c_str(),
                             nullptr, nullptr, nullptr, nullptr, nullptr, kDisplayName);
    } else {
        svc = CreateServiceW(scm, kName, kDisplayName, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                             SERVICE_ERROR_NORMAL, binPath.c_str(), nullptr, nullptr, nullptr, nullptr /*LocalSystem*/, nullptr);
    }
    if (!svc) {
        const DWORD err = GetLastError();
        CloseServiceHandle(scm);
        return Report(quiet, false, L"Cannot create the service: " + util::HResultMessage(HRESULT_FROM_WIN32(err)));
    }

    SERVICE_DESCRIPTIONW desc{const_cast<LPWSTR>(L"Starts the Captur screen recorder (Win+Shift+V / Win+Shift+X) with administrator rights when a user signs in.")};
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);
    SC_ACTION actions[3] = {{SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 5000}, {SC_ACTION_RESTART, 30000}};
    SERVICE_FAILURE_ACTIONSW fa{86400, nullptr, nullptr, 3, actions};
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);

    // The service now owns autostart; drop the per-user Run entry so Captur doesn't start twice.
    SetAutostart(false, L"");
    CreateShortcut(ShortcutPath(), target, dir);
    WriteUninstallEntry(HKEY_LOCAL_MACHINE, target, dir);

    const bool started = StartServiceW(svc, 0, nullptr) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return Report(quiet, started,
                  started ? L"Captur is installed in " + dir + L" and runs with administrator rights at every sign-in.\n\n"
                            L"Win+Shift+V  record a window or screen\nWin+Shift+X  stop and save to Videos"
                          : L"Installed, but the service failed to start: " + util::HResultMessage(HRESULT_FROM_WIN32(GetLastError())));
}

int Uninstall(bool quiet)
{
    if (!IsElevated()) return RelaunchElevated(quiet ? L"--uninstall-service --quiet" : L"--uninstall-service");

    if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS)) {
        if (SC_HANDLE svc = OpenServiceW(scm, kName, SERVICE_ALL_ACCESS)) {
            StopService(svc);
            DeleteService(svc);
            CloseServiceHandle(svc);
        }
        CloseServiceHandle(scm);
    }
    CloseRunningInstances();

    if (const std::wstring lnk = ShortcutPath(); !lnk.empty()) DeleteFileW(lnk.c_str());
    DeleteUninstallEntry(HKEY_LOCAL_MACHINE);
    const std::wstring dir = ServiceDir();
    DeleteFilesAfterExit(dir + L"\\Captur.exe", dir);
    return Report(quiet, true, L"Captur has been uninstalled. Your recordings in the Videos folder were kept.");
}

} // namespace service
