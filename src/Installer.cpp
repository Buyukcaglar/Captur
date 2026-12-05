#include "pch.h"
#include "Installer.h"
#include "Service.h"
#include "Util.h"
#include "version.h"
#include <commctrl.h>
#include <tlhelp32.h>
#include <cmath>

namespace installer {

constexpr wchar_t kUninstallKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Captur";
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValue[] = L"Captur";

// ---------------------------------------------------------------------------------------------
// Paths and shared helpers

static std::wstring KnownFolder(REFKNOWNFOLDERID id, const wchar_t* fallback)
{
    PWSTR p = nullptr;
    std::wstring dir = fallback;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p)) && p) dir = p;
    CoTaskMemFree(p);
    return dir;
}

std::wstring ExePath()
{
    wchar_t buf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, buf, ARRAYSIZE(buf));
    return buf;
}

std::wstring PerUserDir() { return KnownFolder(FOLDERID_UserProgramFiles, L"") + L"\\Captur"; }
std::wstring ServiceDir() { return KnownFolder(FOLDERID_ProgramFiles, L"C:\\Program Files") + L"\\Captur"; }
static std::wstring UserShortcut() { return KnownFolder(FOLDERID_Programs, L"") + L"\\Captur.lnk"; }

static bool SamePath(const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) == 0; }
static bool FileExists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

bool IsSetupLaunch()
{
    std::wstring name = ExePath();
    name = name.substr(name.find_last_of(L'\\') + 1);
    std::transform(name.begin(), name.end(), name.begin(), ::towlower);
    return name.find(L"setup") != std::wstring::npos;
}

int Report(bool quiet, bool ok, const std::wstring& text)
{
    if (!quiet) MessageBoxW(nullptr, text.c_str(), L"Captur", ok ? MB_ICONINFORMATION : MB_ICONERROR);
    return ok ? 0 : 1;
}

int RelaunchElevated(const wchar_t* args)
{
    const std::wstring exe = ExePath();
    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = args;
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) return 1; // UAC declined
    WaitForSingleObject(sei.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    return static_cast<int>(code);
}

void CloseRunningInstances()
{
    for (int i = 0; i < 50; ++i) {
        HWND w = FindWindowW(kAppClass, nullptr);
        if (!w) break;
        PostMessageW(w, WM_CLOSE, 0, 0); // graceful: a recording in progress is saved
        Sleep(100);
    }
    // Anything still alive (hung, older build, or unreachable) is terminated so its exe can be replaced.
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe{sizeof(pe)};
    DWORD parent = 0; // e.g. the non-elevated installer waiting for this elevated copy: keep it
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (pe.th32ProcessID == GetCurrentProcessId()) parent = pe.th32ParentProcessID;
    pe = {sizeof(pe)};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (_wcsicmp(pe.szExeFile, L"Captur.exe") || pe.th32ProcessID == GetCurrentProcessId() || pe.th32ProcessID == parent) continue;
        if (HANDLE p = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID)) {
            // Never kill the service process (it is stopped through the SCM).
            bool isService = false;
            if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
                if (SC_HANDLE svc = OpenServiceW(scm, service::kName, SERVICE_QUERY_STATUS)) {
                    SERVICE_STATUS_PROCESS ssp{};
                    DWORD needed = 0;
                    if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&ssp), sizeof(ssp), &needed))
                        isService = ssp.dwProcessId == pe.th32ProcessID;
                    CloseServiceHandle(svc);
                }
                CloseServiceHandle(scm);
            }
            if (!isService) {
                TerminateProcess(p, 1);
                WaitForSingleObject(p, 3000);
            }
            CloseHandle(p);
        }
    }
    CloseHandle(snap);
}

bool CopyWithRetry(const std::wstring& src, const std::wstring& dst)
{
    for (int i = 0; i < 50; ++i) {
        if (CopyFileW(src.c_str(), dst.c_str(), FALSE)) return true;
        Sleep(100); // a previous instance may still be exiting
    }
    return false;
}

void CreateShortcut(const std::wstring& lnkPath, const std::wstring& target, const std::wstring& workDir)
{
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    winrt::com_ptr<IShellLinkW> link;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(link.put())))) {
        link->SetPath(target.c_str());
        link->SetArguments(L"--run");
        link->SetDescription(L"Captur screen recorder (Win+Shift+V / Win+Shift+X)");
        link->SetWorkingDirectory(workDir.c_str());
        link->SetIconLocation(target.c_str(), 0);
        if (auto file = link.try_as<IPersistFile>()) file->Save(lnkPath.c_str(), TRUE);
    }
    link = nullptr;
    if (SUCCEEDED(init)) CoUninitialize();
}

void WriteUninstallEntry(HKEY root, const std::wstring& exe, const std::wstring& dir)
{
    HKEY key;
    if (RegCreateKeyExW(root, kUninstallKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return;
    auto str = [&](const wchar_t* name, const std::wstring& v) {
        RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()), static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t)));
    };
    auto dword = [&](const wchar_t* name, DWORD v) { RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v)); };
    str(L"DisplayName", L"Captur");
    str(L"DisplayVersion", CAPTUR_VERSION_WSTR);
    str(L"Publisher", L"Captur");
    str(L"DisplayIcon", exe + L",0");
    str(L"InstallLocation", dir);
    str(L"URLInfoAbout", CAPTUR_URL);
    str(L"UninstallString", L"\"" + exe + L"\" --uninstall");
    str(L"QuietUninstallString", L"\"" + exe + L"\" --uninstall --quiet");
    dword(L"NoModify", 1);
    dword(L"NoRepair", 1);
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (GetFileAttributesExW(exe.c_str(), GetFileExInfoStandard, &fa)) dword(L"EstimatedSize", (fa.nFileSizeLow + 1023) / 1024);
    RegCloseKey(key);
}

void DeleteUninstallEntry(HKEY root) { RegDeleteTreeW(root, kUninstallKey); }

void DeleteFilesAfterExit(const std::wstring& exe, const std::wstring& dir)
{
    // A running exe can't delete itself: a hidden cmd waits for us to exit, then removes the files.
    if (DeleteFileW(exe.c_str())) { RemoveDirectoryW(dir.c_str()); return; }
    wchar_t sys[MAX_PATH]{};
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring cmd = std::wstring(sys) + L"\\cmd.exe /c ping 127.0.0.1 -n 4 >nul & del /f /q \"" + exe + L"\" & rmdir \"" + dir + L"\"";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, sys, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

bool AutostartEnabled()
{
    wchar_t buf[MAX_PATH * 2]{};
    DWORD size = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return false;
    return _wcsicmp(buf, (L"\"" + ExePath() + L"\" --run").c_str()) == 0;
}

void SetAutostart(bool on, const std::wstring& exe)
{
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) return;
    if (on) {
        const std::wstring v = L"\"" + exe + L"\" --run";
        RegSetValueExW(key, kRunValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()), static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(key, kRunValue);
    }
    RegCloseKey(key);
}

// ---------------------------------------------------------------------------------------------
// Install / uninstall

static bool PerUserInstalled()
{
    HKEY key;
    const bool reg = RegOpenKeyExW(HKEY_CURRENT_USER, kUninstallKey, 0, KEY_READ, &key) == ERROR_SUCCESS;
    if (reg) RegCloseKey(key);
    return reg || FileExists(PerUserDir() + L"\\Captur.exe");
}

static void RemovePerUserInstall()
{
    if (!PerUserInstalled()) return;
    const std::wstring dir = PerUserDir(), exe = dir + L"\\Captur.exe";
    CloseRunningInstances();
    SetAutostart(false, L"");
    DeleteFileW(UserShortcut().c_str());
    DeleteUninstallEntry(HKEY_CURRENT_USER);
    DeleteFilesAfterExit(exe, dir);
}

int InstallPerUser(bool quiet)
{
    if (service::IsInstalled()) {
        if (!quiet && MessageBoxW(nullptr, L"Captur is currently installed as a Windows service.\n\nRemove the service and install for your account only?",
                                  L"Captur", MB_YESNO | MB_ICONQUESTION) != IDYES)
            return 1;
        if (service::Uninstall(true) != 0) return Report(quiet, false, L"The Windows service could not be removed.");
    }

    CloseRunningInstances();
    const std::wstring dir = PerUserDir(), target = dir + L"\\Captur.exe", self = ExePath();
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    if (!SamePath(self, target) && !CopyWithRetry(self, target))
        return Report(quiet, false, L"Cannot copy Captur to " + dir + L":\n" + util::HResultMessage(HRESULT_FROM_WIN32(GetLastError())));

    CreateShortcut(UserShortcut(), target, dir);
    SetAutostart(true, target);
    WriteUninstallEntry(HKEY_CURRENT_USER, target, dir);
    ShellExecuteW(nullptr, L"open", target.c_str(), L"--run", dir.c_str(), SW_SHOWNORMAL);

    return Report(quiet, true,
                  L"Captur is installed in " + dir + L" and starts with Windows.\n\n"
                  L"Win+Shift+V  record a window or screen\nWin+Shift+X  stop and save to Videos\n\n"
                  L"Uninstall from Settings \u2192 Apps \u2192 Installed apps.");
}

int InstallAsService(bool quiet)
{
    RemovePerUserInstall(); // one installation at a time
    return service::Install(quiet);
}

int UninstallAll(bool quiet)
{
    bool any = false, ok = true;
    if (PerUserInstalled()) {
        RemovePerUserInstall();
        any = true;
    }
    if (service::IsInstalled()) {
        ok = service::Uninstall(true) == 0;
        any = true;
    }
    if (AutostartEnabled()) SetAutostart(false, L""); // portable autostart
    if (!ok) return Report(quiet, false, L"The Captur service could not be removed (administrator approval is required).");
    return Report(quiet, true, any ? L"Captur has been uninstalled. Your recordings in the Videos folder were kept."
                                   : L"Captur is not installed.");
}

// ---------------------------------------------------------------------------------------------
// Setup dialog

namespace {

enum : int { IdRun = 101, IdInstall, IdService, IdTitle = 150, IdSubtitle, IdDescFirst = 200 };

struct SetupUi {
    HINSTANCE inst = nullptr;
    HWND wnd = nullptr, run = nullptr, install = nullptr, service = nullptr, ok = nullptr, cancel = nullptr;
    HWND title = nullptr, subtitle = nullptr, descRun = nullptr, descInstall = nullptr, descService = nullptr;
    HFONT font = nullptr, bold = nullptr, big = nullptr, note = nullptr;
    HICON icon = nullptr;
    HBRUSH bg = nullptr;
    float s = 1;
    Choice result = Choice::Cancel;
    bool done = false;
};
SetupUi* g_ui = nullptr;

constexpr int kClientW = 480, kClientH = 384;

int Px(float dip) { return static_cast<int>(std::lround(dip * g_ui->s)); }

void Place(HWND h, float x, float y, float w, float hgt) { SetWindowPos(h, nullptr, Px(x), Px(y), Px(w), Px(hgt), SWP_NOZORDER | SWP_NOACTIVATE); }

void ApplyDpi()
{
    SetupUi& u = *g_ui;
    u.s = GetDpiForWindow(u.wnd) / 96.0f;
    for (HFONT f : {u.font, u.bold, u.big, u.note}) if (f) DeleteObject(f);
    if (u.icon) DestroyIcon(u.icon);
    u.font = util::CreateUiFont(Px(14));
    u.bold = util::CreateUiFont(Px(14), FW_SEMIBOLD);
    u.big = util::CreateUiFont(Px(22), FW_SEMIBOLD);
    u.note = util::CreateUiFont(Px(12.5f));
    LoadIconWithScaleDown(u.inst, MAKEINTRESOURCEW(IDI_APP), Px(48), Px(48), &u.icon);

    Place(u.title, 88, 24, 368, 30);
    Place(u.subtitle, 88, 56, 380, 42);
    Place(u.run, 24, 112, 432, 24);
    Place(u.descRun, 46, 136, 410, 20);
    Place(u.install, 24, 170, 432, 24);
    Place(u.descInstall, 46, 194, 410, 36);
    Place(u.service, 46, 236, 410, 24);
    Place(u.descService, 66, 260, 390, 56);
    Place(u.ok, 252, 336, 112, 32);
    Place(u.cancel, 372, 336, 84, 32);

    auto setFont = [](HWND h, HFONT f) { SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE); };
    setFont(u.title, u.big);
    setFont(u.subtitle, u.font);
    for (HWND h : {u.run, u.install, u.service}) setFont(h, u.bold);
    for (HWND h : {u.descRun, u.descInstall, u.descService}) setFont(h, u.note);
    setFont(u.ok, u.font);
    setFont(u.cancel, u.font);
    InvalidateRect(u.wnd, nullptr, TRUE);
}

void UpdateState()
{
    SetupUi& u = *g_ui;
    const bool install = SendMessageW(u.install, BM_GETCHECK, 0, 0) == BST_CHECKED;
    const bool svc = install && SendMessageW(u.service, BM_GETCHECK, 0, 0) == BST_CHECKED;
    EnableWindow(u.service, install);
    EnableWindow(u.descService, install);
    SetWindowTextW(u.ok, install ? L"Install" : L"Run");
    SendMessageW(u.ok, BCM_SETSHIELD, 0, svc); // UAC shield: admin approval follows
}

LRESULT CALLBACK SetupProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    SetupUi* u = g_ui;
    switch (msg) {
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IdRun: case IdInstall: case IdService: UpdateState(); return 0;
        case IDOK: {
            const bool install = SendMessageW(u->install, BM_GETCHECK, 0, 0) == BST_CHECKED;
            const bool svc = SendMessageW(u->service, BM_GETCHECK, 0, 0) == BST_CHECKED;
            u->result = !install ? Choice::Run : svc ? Choice::InstallService : Choice::Install;
            u->done = true;
            return 0;
        }
        case IDCANCEL: u->done = true; return 0;
        }
        break;
    case WM_CLOSE:
        u->done = true;
        return 0;
    case WM_CTLCOLORSTATIC: {
        HDC dc = reinterpret_cast<HDC>(wp);
        const int id = GetDlgCtrlID(reinterpret_cast<HWND>(lp));
        SetBkColor(dc, GetSysColor(COLOR_WINDOW));
        SetTextColor(dc, id >= IdDescFirst || id == IdSubtitle ? RGB(96, 96, 96) : GetSysColor(COLOR_WINDOWTEXT));
        if (id >= IdDescFirst && !IsWindowEnabled(reinterpret_cast<HWND>(lp))) SetTextColor(dc, RGB(170, 170, 170));
        return reinterpret_cast<LRESULT>(u->bg);
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        if (u->icon) DrawIconEx(dc, Px(24), Px(24), u->icon, Px(48), Px(48), 0, nullptr, DI_NORMAL);
        RECT line{Px(24), Px(100), Px(456), Px(100) + 1};
        HBRUSH sep = CreateSolidBrush(RGB(225, 225, 225));
        FillRect(dc, &line, sep);
        line = {Px(24), Px(322), Px(456), Px(322) + 1};
        FillRect(dc, &line, sep);
        DeleteObject(sep);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_DPICHANGED: {
        auto r = reinterpret_cast<const RECT*>(lp);
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        ApplyDpi();
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

Choice ShowSetupDialog(HINSTANCE inst)
{
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    SetupUi ui;
    ui.inst = inst;
    ui.bg = GetSysColorBrush(COLOR_WINDOW);
    g_ui = &ui;

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = SetupProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = ui.bg;
    wc.lpszClassName = L"Captur.Setup";
    LoadIconMetric(inst, MAKEINTRESOURCEW(IDI_APP), LIM_LARGE, &wc.hIcon);
    LoadIconMetric(inst, MAKEINTRESOURCEW(IDI_APP), LIM_SMALL, &wc.hIconSm);
    RegisterClassExW(&wc);

    // Size for the DPI of the monitor under the cursor, centered in its work area.
    POINT cur;
    GetCursorPos(&cur);
    const HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    UINT dpi = 96, dummy;
    GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dpi, &dummy);
    const DWORD style = WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN, exStyle = WS_EX_CONTROLPARENT;
    RECT r{0, 0, MulDiv(kClientW, dpi, 96), MulDiv(kClientH, dpi, 96)};
    AdjustWindowRectExForDpi(&r, style, FALSE, exStyle, dpi);
    const int w = r.right - r.left, h = r.bottom - r.top;
    const int x = (mi.rcWork.left + mi.rcWork.right - w) / 2, y = (mi.rcWork.top + mi.rcWork.bottom - h) / 2;

    ui.wnd = CreateWindowExW(exStyle, wc.lpszClassName, L"Captur " CAPTUR_VERSION_WSTR L" Setup", style, x, y, w, h,
                             nullptr, nullptr, inst, nullptr);
    const BOOL dark = FALSE;
    DwmSetWindowAttribute(ui.wnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));

    auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD st, int id) {
        return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | st, 0, 0, 0, 0, ui.wnd,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), inst, nullptr);
    };
    ui.title = make(L"STATIC", L"Captur " CAPTUR_VERSION_WSTR, SS_LEFT | SS_NOPREFIX, IdTitle);
    ui.subtitle = make(L"STATIC", L"Record any window or screen to MP4.\nWin+Shift+V to start · Win+Shift+X to stop and save.", SS_LEFT | SS_NOPREFIX, IdSubtitle);
    ui.run = make(L"BUTTON", L"Run now (portable)", BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP, IdRun);
    ui.descRun = make(L"STATIC", L"Runs this file directly \u2014 nothing is extracted, copied or installed.", SS_LEFT | SS_NOPREFIX, IdDescFirst);
    ui.install = make(L"BUTTON", L"Install", BS_AUTORADIOBUTTON, IdInstall);
    ui.descInstall = make(L"STATIC", L"Installs for your account (no administrator rights needed), adds a Start menu shortcut and starts with Windows.", SS_LEFT | SS_NOPREFIX, IdDescFirst + 1);
    ui.service = make(L"BUTTON", L"Install as Windows service (runs as administrator)", BS_AUTOCHECKBOX | WS_GROUP | WS_TABSTOP, IdService);
    ui.descService = make(L"STATIC", L"Installs to Program Files. A service starts Captur with administrator rights at every sign-in, so the hotkeys also work over admin windows. Requires administrator approval.", SS_LEFT | SS_NOPREFIX, IdDescFirst + 2);
    ui.ok = make(L"BUTTON", L"Install", BS_DEFPUSHBUTTON | WS_GROUP | WS_TABSTOP, IDOK);
    ui.cancel = make(L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, IDCANCEL);

    SendMessageW(ui.install, BM_SETCHECK, BST_CHECKED, 0);
    ApplyDpi();
    UpdateState();
    ShowWindow(ui.wnd, SW_SHOWNORMAL);
    SetForegroundWindow(ui.wnd);
    SetFocus(ui.ok);

    MSG msg;
    while (!ui.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(ui.wnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    DestroyWindow(ui.wnd);
    for (HFONT f : {ui.font, ui.bold, ui.big, ui.note}) if (f) DeleteObject(f);
    if (ui.icon) DestroyIcon(ui.icon);
    g_ui = nullptr;
    return ui.result;
}

} // namespace installer
