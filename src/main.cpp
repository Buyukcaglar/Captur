// Captur — quick window/screen recorder for Windows.
//   Win+Shift+V  pick a window or screen and start recording
//   Win+Shift+X  stop and save the MP4 to the user's Videos folder
#include "pch.h"
#include "Util.h"
#include "Overlay.h"
#include "Recorder.h"
#include "RecordingBar.h"
#include "Service.h"
#include "Installer.h"
#include "version.h"

namespace {

constexpr wchar_t kMutexName[] = L"Local\\Captur.SingleInstance.5b1e9c2a";
constexpr int kHotkeyStart = 1, kHotkeyStop = 2;
constexpr UINT kTrayId = 1;

enum MenuId : UINT { IdRecord = 100, IdStop, IdOpenLast, IdOpenFolder, IdAutostart, IdExit };
enum class State { Idle, Selecting, Starting, Recording };

struct StartResult {
    std::unique_ptr<Recorder> recorder;
    CaptureTarget target;
    std::wstring error;
};

HWND g_wnd = nullptr;
UINT g_taskbarCreated = 0;
State g_state = State::Idle;
bool g_stopRequested = false;          // stop pressed while the recorder was still starting
SelectionOverlay g_overlay;
SelectionOverlay::Mode g_mode = SelectionOverlay::Mode::Window;
RecordingBar g_bar;
std::unique_ptr<Recorder> g_recorder;
struct Worker {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
};
std::vector<Worker> g_workers;         // starter / finalizer threads
std::wstring g_lastPath;
HICON g_iconIdle = nullptr, g_iconRec = nullptr;

// Keyboard hook state (hook runs on its own thread so the UI thread can never delay keystrokes).
std::atomic<bool> g_hookNeedsStart{false}, g_hookNeedsStop{false}, g_overlayKeys{false};
std::thread g_hookThread;
DWORD g_hookThreadId = 0;

// ---------------------------------------------------------------------------------------------
// Tray

void TrayUpdate(DWORD flags, const wchar_t* infoTitle = nullptr, const wchar_t* info = nullptr, DWORD infoFlags = NIIF_INFO)
{
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = g_wnd;
    nid.uID = kTrayId;
    nid.uFlags = flags | NIF_ICON | NIF_TIP | NIF_SHOWTIP | NIF_MESSAGE;
    nid.uCallbackMessage = WM_APP_TRAY;
    const bool rec = g_state == State::Recording || g_state == State::Starting;
    nid.hIcon = rec ? g_iconRec : g_iconIdle;
    wcscpy_s(nid.szTip, rec ? L"Captur — recording (Win+Shift+X to stop)" : L"Captur — Win+Shift+V to record");
    if (infoTitle) {
        nid.uFlags |= NIF_INFO;
        wcsncpy_s(nid.szInfoTitle, infoTitle, _TRUNCATE);
        wcsncpy_s(nid.szInfo, info ? info : L"", _TRUNCATE);
        nid.dwInfoFlags = infoFlags | NIIF_RESPECT_QUIET_TIME;
    }
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void TrayAdd()
{
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = g_wnd;
    nid.uID = kTrayId;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP | NIF_MESSAGE;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = g_iconIdle;
    wcscpy_s(nid.szTip, L"Captur — Win+Shift+V to record");
    Shell_NotifyIconW(NIM_ADD, &nid);
    nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &nid);
    TrayUpdate(0);
}

void TrayRemove()
{
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = g_wnd;
    nid.uID = kTrayId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

void Notify(const wchar_t* title, const std::wstring& text, DWORD flags = NIIF_INFO) { TrayUpdate(0, title, text.c_str(), flags); }

// ---------------------------------------------------------------------------------------------
// Recording flow

template <class Fn>
void RunWorker(Fn&& fn)
{
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread t([fn = std::forward<Fn>(fn), done]() mutable {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        fn();
        winrt::uninit_apartment();
        done->store(true);
    });
    g_workers.push_back({std::move(t), std::move(done)});
}

// Joins only threads that are already finished, so the UI thread never waits on an encoder flush.
void ReapWorkers()
{
    std::erase_if(g_workers, [](Worker& w) {
        if (!w.done->load()) return false;
        w.thread.join();
        return true;
    });
}

void JoinAllWorkers()
{
    for (auto& w : g_workers) w.thread.join();
    g_workers.clear();
}

void OpenInExplorer(const std::wstring& file)
{
    if (PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(file.c_str())) {
        SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
        ILFree(pidl);
    } else {
        ShellExecuteW(nullptr, L"open", util::VideosFolder().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

void BeginSelection()
{
    if (g_state != State::Idle) {
        if (g_state == State::Recording) Notify(L"Already recording", L"Press Win+Shift+X to stop the current recording.");
        return;
    }
    g_state = State::Selecting;
    g_overlayKeys = true;
    g_overlay.Show(g_wnd, g_mode);
}

void StartRecording(const CaptureTarget& target)
{
    g_state = State::Starting;
    g_stopRequested = false;
    TrayUpdate(0);
    // Device/encoder setup can take a few hundred ms the first time: keep it off the UI thread.
    RunWorker([target, hwnd = g_wnd] {
        auto result = std::make_unique<StartResult>();
        result->target = target;
        const std::wstring path = util::NewRecordingPath();
        try {
            auto rec = std::make_unique<Recorder>();
            rec->Start(target, path, hwnd);
            result->recorder = std::move(rec);
        } catch (winrt::hresult_error const& e) {
            result->error = e.message().c_str();
        } catch (...) {
            result->error = L"Unexpected error while starting the recording.";
        }
        if (!result->recorder) DeleteFileW(path.c_str());
        PostMessageW(hwnd, WM_APP_STARTED, 0, reinterpret_cast<LPARAM>(result.release()));
    });
}

void StopRecording()
{
    if (g_state == State::Starting) { g_stopRequested = true; return; }
    if (g_state != State::Recording || !g_recorder) return;
    g_recorder->StopCapture(); // instant: no more frames from here on
    g_bar.Hide();
    g_state = State::Idle;
    TrayUpdate(0);

    RunWorker([rec = std::move(g_recorder), hwnd = g_wnd]() mutable {
        auto result = std::make_unique<SaveResult>(rec->Finalize());
        rec.reset();
        PostMessageW(hwnd, WM_APP_SAVED, 0, reinterpret_cast<LPARAM>(result.release()));
    });
}

void OnStarted(std::unique_ptr<StartResult> r)
{
    if (!r->recorder) {
        g_state = State::Idle;
        TrayUpdate(0);
        Notify(L"Couldn't start recording", r->error, NIIF_ERROR);
        return;
    }
    g_recorder = std::move(r->recorder);
    g_state = State::Recording;
    TrayUpdate(0);
    g_bar.Show(g_wnd, r->target.rect, [] { return g_recorder ? g_recorder->ElapsedSeconds() : 0.0; });
    if (g_stopRequested) StopRecording();
}

void OnSaved(std::unique_ptr<SaveResult> r)
{
    if (r->ok) {
        g_lastPath = r->path;
        const wchar_t* name = wcsrchr(r->path.c_str(), L'\\');
        Notify(L"Recording saved", std::wstring(name ? name + 1 : r->path.c_str()) + L"  (" +
                                       util::FormatDuration(r->seconds) + L")\nClick to show in folder.");
    } else {
        Notify(L"Recording failed", r->error, NIIF_ERROR);
    }
}

void ShowMenu(POINT pt)
{
    HMENU menu = CreatePopupMenu();
    const bool rec = g_state == State::Recording || g_state == State::Starting;
    AppendMenuW(menu, MF_STRING | (g_state == State::Idle ? 0 : MF_GRAYED), IdRecord, L"Record window or screen\tWin+Shift+V");
    AppendMenuW(menu, MF_STRING | (rec ? 0 : MF_GRAYED), IdStop, L"Stop recording\tWin+Shift+X");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_lastPath.empty() ? MF_GRAYED : 0), IdOpenLast, L"Show last recording");
    AppendMenuW(menu, MF_STRING, IdOpenFolder, L"Open Videos folder");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    if (service::IsInstalled())
        AppendMenuW(menu, MF_STRING | MF_CHECKED | MF_GRAYED, IdAutostart, L"Start with Windows (as administrator, via service)");
    else
        AppendMenuW(menu, MF_STRING | (installer::AutostartEnabled() ? MF_CHECKED : 0), IdAutostart, L"Start with Windows");
    AppendMenuW(menu, MF_STRING, IdExit, L"Exit");
    SetMenuDefaultItem(menu, rec ? IdStop : IdRecord, FALSE);

    SetForegroundWindow(g_wnd);
    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, g_wnd, nullptr);
    PostMessageW(g_wnd, WM_NULL, 0, 0);
    DestroyMenu(menu);

    switch (cmd) {
    case IdRecord: BeginSelection(); break;
    case IdStop: StopRecording(); break;
    case IdOpenLast: OpenInExplorer(g_lastPath); break;
    case IdOpenFolder: ShellExecuteW(nullptr, L"open", util::VideosFolder().c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
    case IdAutostart: installer::SetAutostart(!installer::AutostartEnabled(), installer::ExePath()); break;
    case IdExit: PostQuitMessage(0); break; // window stays alive until pending recordings are saved
    }
}

// ---------------------------------------------------------------------------------------------
// Low-level keyboard hook (fallback for hotkeys the shell has reserved, and overlay keys)

LRESULT CALLBACK KeyboardHook(int code, WPARAM wp, LPARAM lp)
{
    static bool swallowUp[256]{};
    if (code == HC_ACTION) {
        const auto* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        const UINT vk = k->vkCode & 0xFF;
        const bool down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
        if (!(k->flags & LLKHF_INJECTED)) {
            if (!down && swallowUp[vk]) { swallowUp[vk] = false; return 1; }
            if (down) {
                auto held = [](int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; };
                const bool win = held(VK_LWIN) || held(VK_RWIN), shift = held(VK_SHIFT);
                const bool ctrl = held(VK_CONTROL), alt = held(VK_MENU);
                if (win && shift && !ctrl && !alt &&
                    ((vk == 'V' && g_hookNeedsStart) || (vk == 'X' && g_hookNeedsStop))) {
                    PostMessageW(g_wnd, vk == 'V' ? WM_APP_HOTKEY_START : WM_APP_HOTKEY_STOP, 0, 0);
                    // Inject an unassigned key so releasing Win doesn't open the Start menu.
                    INPUT in[2]{};
                    in[0].type = in[1].type = INPUT_KEYBOARD;
                    in[0].ki.wVk = in[1].ki.wVk = 0xE8;
                    in[1].ki.dwFlags = KEYEVENTF_KEYUP;
                    SendInput(2, in, sizeof(INPUT));
                    swallowUp[vk] = true;
                    return 1;
                }
                if (g_overlayKeys && !win && !ctrl && !alt &&
                    (vk == VK_ESCAPE || vk == 'W' || vk == 'S' || vk == VK_TAB || vk == VK_RETURN || vk == VK_SPACE)) {
                    PostMessageW(g_wnd, WM_APP_OVERLAY_KEY, vk, 0);
                    swallowUp[vk] = true;
                    return 1;
                }
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

void StartHookThread()
{
    std::atomic<bool> ready{false};
    g_hookThread = std::thread([&ready] {
        g_hookThreadId = GetCurrentThreadId();
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardHook, GetModuleHandleW(nullptr), 0);
        MSG msg;
        PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE); // create the message queue
        ready = true;
        ready.notify_one();
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
        if (hook) UnhookWindowsHookEx(hook);
    });
    ready.wait(false);
}

void StopHookThread()
{
    if (g_hookThread.joinable()) {
        PostThreadMessageW(g_hookThreadId, WM_QUIT, 0, 0);
        g_hookThread.join();
    }
}

// ---------------------------------------------------------------------------------------------

LRESULT CALLBACK AppWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == g_taskbarCreated && g_taskbarCreated) { TrayAdd(); return 0; }

    switch (msg) {
    case WM_HOTKEY:
        if (wp == kHotkeyStart) BeginSelection();
        else if (wp == kHotkeyStop) { if (g_state == State::Selecting) g_overlay.Cancel(); else StopRecording(); }
        return 0;
    case WM_APP_HOTKEY_START: BeginSelection(); return 0;
    case WM_APP_HOTKEY_STOP:
        if (g_state == State::Selecting) g_overlay.Cancel(); else StopRecording();
        return 0;
    case WM_APP_OVERLAY_KEY: g_overlay.OnKey(static_cast<UINT>(wp)); return 0;
    case WM_APP_OVERLAY_DONE: {
        std::unique_ptr<CaptureTarget> target(reinterpret_cast<CaptureTarget*>(lp));
        g_overlayKeys = false;
        g_mode = g_overlay.CurrentMode();
        if (target) StartRecording(*target);
        else g_state = State::Idle;
        return 0;
    }
    case WM_APP_STARTED:
        ReapWorkers();
        OnStarted(std::unique_ptr<StartResult>(reinterpret_cast<StartResult*>(lp)));
        return 0;
    case WM_APP_SAVED:
        ReapWorkers();
        OnSaved(std::unique_ptr<SaveResult>(reinterpret_cast<SaveResult*>(lp)));
        return 0;
    case WM_APP_CAPTURE_LOST:
    case WM_APP_STOP_CLICKED:
        StopRecording();
        return 0;
    case WM_APP_TRAY:
        switch (LOWORD(lp)) {
        case NIN_SELECT:
        case NIN_KEYSELECT:
            if (g_state == State::Recording || g_state == State::Starting) StopRecording();
            else BeginSelection();
            break;
        case WM_CONTEXTMENU:
            ShowMenu({GET_X_LPARAM(wp), GET_Y_LPARAM(wp)});
            break;
        case NIN_BALLOONUSERCLICK:
            if (!g_lastPath.empty()) OpenInExplorer(g_lastPath);
            break;
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

// Captur.exe --selftest <out.mp4> <seconds> [hwnd-hex|-] [repeat]
// Records the primary monitor (or a window) headlessly and writes a report to <out.mp4>.txt.
static int SelfTest(int argc, wchar_t** argv)
{
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    std::wstring report;
    const std::wstring out = argv[2];
    const double secs = _wtof(argv[3]);
    CaptureTarget t{};
    if (argc > 4 && wcscmp(argv[4], L"-")) t.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(wcstoull(argv[4], nullptr, 16)));
    else t.monitor = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (t.hwnd) DwmGetWindowAttribute(t.hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &t.rect, sizeof(t.rect));
    else { MONITORINFO mi{sizeof(mi)}; GetMonitorInfoW(t.monitor, &mi); t.rect = mi.rcMonitor; }
    Recorder::WarmUp();

    const HWND probe = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    report += L"RegisterHotKey Win+Shift+V: " + std::to_wstring(RegisterHotKey(probe, 1, MOD_WIN | MOD_SHIFT, 'V')) + L"\n";
    report += L"RegisterHotKey Win+Shift+X: " + std::to_wstring(RegisterHotKey(probe, 2, MOD_WIN | MOD_SHIFT, 'X')) + L"\n";
    int rc = 1;
    const int repeat = argc > 5 ? _wtoi(argv[5]) : 1;
    for (int i = 0; i < repeat; ++i) try {
        const int64_t t0 = util::QpcNow100ns();
        Recorder rec;
        rec.Start(t, i ? out + L"." + std::to_wstring(i) + L".mp4" : out, probe);
        report += L"start ms: " + std::to_wstring((util::QpcNow100ns() - t0) / 10000) + L"\n";
        report += L"hardware encoder: " + std::to_wstring(rec.UsingHardwareEncoder()) + L"\n";
        Sleep(static_cast<DWORD>(secs * 1000));
        const int64_t t1 = util::QpcNow100ns();
        rec.StopCapture();
        report += L"stop ms: " + std::to_wstring((util::QpcNow100ns() - t1) / 10000) + L"\n";
        const int64_t t2 = util::QpcNow100ns();
        SaveResult r = rec.Finalize();
        report += L"finalize ms: " + std::to_wstring((util::QpcNow100ns() - t2) / 10000) + L"\n";
        report += L"ok: " + std::to_wstring(r.ok) + L" seconds: " + std::to_wstring(r.seconds) + L" error: " + r.error + L"\n";
        rc = r.ok ? 0 : 2;
    } catch (winrt::hresult_error const& e) {
        report += L"exception: " + std::wstring(e.message().c_str()) + L"\n";
    }
    FILE* f = nullptr;
    if (_wfopen_s(&f, (out + L".txt").c_str(), L"w, ccs=UTF-8") == 0 && f) { fputws(report.c_str(), f); fclose(f); }
    MFShutdown();
    return rc;
}

// Captur.exe --icon-test <out.bmp>: renders the idle and recording tray icons at common sizes.
static int IconTest(HINSTANCE inst, const wchar_t* out)
{
    const int sizes[] = {16, 20, 24, 32, 48, 64};
    util::Dib d;
    d.Create(6 * 72, 2 * 72);
    std::fill(d.bits, d.bits + static_cast<size_t>(d.w) * d.h, 0xFFFFFFFF);
    for (int i = 0; i < 6; ++i) {
        HICON idle = nullptr;
        LoadIconWithScaleDown(inst, MAKEINTRESOURCEW(IDI_APP), sizes[i], sizes[i], &idle);
        HICON rec = util::CreateRecordingIcon(idle, sizes[i]);
        DrawIconEx(d.dc, i * 72 + 4, 4, idle, sizes[i], sizes[i], 0, nullptr, DI_NORMAL);
        DrawIconEx(d.dc, i * 72 + 4, 76, rec, sizes[i], sizes[i], 0, nullptr, DI_NORMAL);
        DestroyIcon(idle);
        if (rec) DestroyIcon(rec);
    }
    GdiFlush();
    BITMAPFILEHEADER fh{0x4D42};
    BITMAPINFOHEADER ih{sizeof(ih), d.w, -d.h, 1, 32, BI_RGB};
    const DWORD bytes = d.w * d.h * 4;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + bytes;
    FILE* f = nullptr;
    if (_wfopen_s(&f, out, L"wb") || !f) return 1;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    fwrite(d.bits, bytes, 1, f);
    fclose(f);
    return 0;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    auto hasArg = [&](const wchar_t* a) {
        for (int i = 1; i < argc; ++i) if (!_wcsicmp(argv[i], a)) return true;
        return false;
    };
    if (argc >= 4 && !wcscmp(argv[1], L"--selftest")) return SelfTest(argc, argv);
    if (argc >= 3 && !wcscmp(argv[1], L"--icon-test")) return IconTest(inst, argv[2]);
    if (hasArg(L"--service")) return service::RunService();
    const bool quiet = hasArg(L"--quiet");
    if (hasArg(L"--install")) return installer::InstallPerUser(quiet);
    if (hasArg(L"--install-service")) return installer::InstallAsService(quiet);
    if (hasArg(L"--uninstall")) return installer::UninstallAll(quiet);
    if (hasArg(L"--uninstall-service")) return service::Uninstall(quiet);
    const bool isAgent = hasArg(L"--agent"); // started by the service

    // Self-installer: "Captur-x.y-Setup.exe" (or --setup) asks how to proceed. "Run" continues
    // below in this same process: portable, nothing extracted or installed.
    if (hasArg(L"--setup") || (installer::IsSetupLaunch() && !hasArg(L"--run") && !isAgent)) {
        switch (installer::ShowSetupDialog(inst)) {
        case installer::Choice::Cancel: return 0;
        case installer::Choice::Install: return installer::InstallPerUser(false);
        case installer::Choice::InstallService: return installer::InstallAsService(false);
        case installer::Choice::Run: break;
        }
    }

    HANDLE mutex = CreateMutexW(nullptr, TRUE, kMutexName);
    const DWORD mutexError = GetLastError();
    // ACCESS_DENIED: an elevated instance owns the mutex and we are not elevated.
    if (mutexError == ERROR_ALREADY_EXISTS || mutexError == ERROR_ACCESS_DENIED) {
        // Launching again opens the picker in the running instance.
        if (HWND other = FindWindowW(kAppClass, nullptr)) PostMessageW(other, WM_APP_HOTKEY_START, 0, 0);
        if (mutex) CloseHandle(mutex);
        return 0;
    }

    // Started manually (Start menu, Explorer) while the service is installed: let the service start
    // the elevated instance instead, so Captur always runs with administrator rights, without UAC.
    if (!isAgent && !service::IsElevated() && service::IsRunning()) {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
        if (service::RequestLaunch()) {
            for (int i = 0; i < 50 && !FindWindowW(kAppClass, nullptr); ++i) Sleep(100);
            return 0;
        }
        mutex = CreateMutexW(nullptr, TRUE, kMutexName); // service unreachable: just run normally
    }

    winrt::init_apartment(winrt::apartment_type::single_threaded);
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        MessageBoxW(nullptr, L"Media Foundation is not available on this system.", L"Captur", MB_ICONERROR);
        return 1;
    }

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = AppWndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP));
    wc.lpszClassName = kAppClass;
    RegisterClassExW(&wc);
    g_wnd = CreateWindowExW(WS_EX_TOOLWINDOW, kAppClass, L"Captur", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    // When elevated, let the (non-elevated) shell and launcher reach us through UIPI.
    for (UINT allowed : {g_taskbarCreated, static_cast<UINT>(WM_APP_TRAY), static_cast<UINT>(WM_APP_HOTKEY_START), static_cast<UINT>(WM_COMMAND)})
        ChangeWindowMessageFilterEx(g_wnd, allowed, MSGFLT_ALLOW, nullptr);
    if (isAgent) service::WatchForShutdown(g_wnd);

    const int iconSize = GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem());
    LoadIconWithScaleDown(inst, MAKEINTRESOURCEW(IDI_APP), iconSize, iconSize, &g_iconIdle);
    g_iconRec = util::CreateRecordingIcon(g_iconIdle, iconSize);
    if (!g_iconRec) g_iconRec = CopyIcon(g_iconIdle);
    TrayAdd();

    // Prefer real hotkeys; fall back to the keyboard hook if the shell already owns a combination
    // (Win+Shift+V is used by Windows 11 for notification focus on some builds).
    const bool hkStart = RegisterHotKey(g_wnd, kHotkeyStart, MOD_WIN | MOD_SHIFT | MOD_NOREPEAT, 'V') != FALSE;
    const bool hkStop = RegisterHotKey(g_wnd, kHotkeyStop, MOD_WIN | MOD_SHIFT | MOD_NOREPEAT, 'X') != FALSE;
    g_hookNeedsStart = !hkStart;
    g_hookNeedsStop = !hkStop;
    StartHookThread();
    RunWorker([] { Recorder::WarmUp(); }); // pre-create the GPU device off the UI thread

    // Welcome notification on first run only (no toast on every login when autostarted).
    DWORD shown = 0, size = sizeof(shown);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Captur", L"WelcomeShown", RRF_RT_REG_DWORD, nullptr, &shown, &size) != ERROR_SUCCESS || !shown) {
        Notify(L"Captur is running", L"Win+Shift+V to record a window or screen.\nWin+Shift+X to stop and save to Videos.");
        shown = 1;
        RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Captur", L"WelcomeShown", REG_DWORD, &shown, sizeof(shown));
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // Shutdown: make sure an in-progress recording is saved properly.
    if (g_overlay.IsActive()) g_overlay.Cancel();
    JoinAllWorkers(); // a pending start finishes first; its result is still queued below
    MSG pending;
    while (PeekMessageW(&pending, nullptr, WM_APP_STARTED, WM_APP_STARTED, PM_REMOVE)) {
        std::unique_ptr<StartResult> r(reinterpret_cast<StartResult*>(pending.lParam));
        if (r->recorder) { g_recorder = std::move(r->recorder); g_state = State::Recording; }
    }
    if (g_recorder) {
        g_recorder->StopCapture();
        g_recorder->Finalize();
        g_recorder.reset();
    }
    JoinAllWorkers();
    while (PeekMessageW(&pending, nullptr, WM_APP_SAVED, WM_APP_SAVED, PM_REMOVE))
        delete reinterpret_cast<SaveResult*>(pending.lParam);

    StopHookThread();
    UnregisterHotKey(g_wnd, kHotkeyStart);
    UnregisterHotKey(g_wnd, kHotkeyStop);
    TrayRemove();
    g_bar.Hide();
    DestroyWindow(g_wnd);
    DestroyIcon(g_iconIdle);
    DestroyIcon(g_iconRec);
    MFShutdown();
    if (mutex) { ReleaseMutex(mutex); CloseHandle(mutex); }
    return 0;
}
