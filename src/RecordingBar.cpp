#include "pch.h"
#include "RecordingBar.h"
#include <cmath>

namespace {
constexpr wchar_t kClass[] = L"Captur.RecordingBar";
constexpr UINT_PTR kTimer = 1;
int Px(float s, float dip) { return static_cast<int>(std::lround(dip * s)); }
} // namespace

void RecordingBar::Show(HWND notify, const RECT& targetRect, std::function<double()> elapsed)
{
    Hide();
    m_notify = notify;
    m_elapsed = std::move(elapsed);

    static const bool registered = [] {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kClass;
        return RegisterClassExW(&wc) != 0;
    }();
    (void)registered;

    const HMONITOR mon = MonitorFromRect(&targetRect, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    m_scale = util::ScaleForMonitor(mon);
    const int w = Px(m_scale, 148), h = Px(m_scale, 40);
    const int x = (mi.rcWork.left + mi.rcWork.right - w) / 2, y = mi.rcWork.top + Px(m_scale, 10);

    m_hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kClass, L"Captur recording",
                             WS_POPUP, x, y, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), this);
    if (!m_hwnd) return;
    util::ExcludeFromCapture(m_hwnd);
    const DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    SetTimer(m_hwnd, kTimer, 250, nullptr);
    ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
}

void RecordingBar::Hide()
{
    if (m_hwnd) {
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
}

RECT RecordingBar::StopRect() const
{
    RECT rc;
    GetClientRect(m_hwnd, &rc);
    const int sz = Px(m_scale, 28), m = (rc.bottom - sz) / 2;
    return {rc.right - m - sz, m, rc.right - m, m + sz};
}

void RecordingBar::Paint(HDC target)
{
    RECT rc;
    GetClientRect(m_hwnd, &rc);
    HDC dc = CreateCompatibleDC(target);
    HBITMAP bmp = CreateCompatibleBitmap(target, rc.right, rc.bottom);
    HGDIOBJ ob = SelectObject(dc, bmp);

    HBRUSH bg = CreateSolidBrush(RGB(32, 32, 32));
    FillRect(dc, &rc, bg);
    DeleteObject(bg);

    const double secs = m_elapsed ? m_elapsed() : 0;
    // Blinking red dot.
    const bool on = static_cast<int>(secs * 2) % 2 == 0;
    const int d = Px(m_scale, 12), cy = rc.bottom / 2, dx = Px(m_scale, 14);
    HBRUSH red = CreateSolidBrush(on ? RGB(232, 40, 50) : RGB(120, 30, 36));
    HGDIOBJ obr = SelectObject(dc, red);
    HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
    Ellipse(dc, dx, cy - d / 2, dx + d, cy + d / 2);
    SelectObject(dc, obr);
    DeleteObject(red);

    // Elapsed time.
    HFONT font = util::CreateUiFont(Px(m_scale, 15), FW_SEMIBOLD);
    HGDIOBJ of = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(240, 240, 240));
    const RECT sr = StopRect();
    RECT tr{dx + d + Px(m_scale, 10), 0, sr.left, rc.bottom};
    const std::wstring t = util::FormatDuration(secs);
    DrawTextW(dc, t.c_str(), -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX);
    SelectObject(dc, of);
    DeleteObject(font);

    // Stop button.
    HBRUSH sb = CreateSolidBrush(m_hoverStop ? RGB(70, 70, 70) : RGB(50, 50, 50));
    obr = SelectObject(dc, sb);
    RoundRect(dc, sr.left, sr.top, sr.right, sr.bottom, Px(m_scale, 8), Px(m_scale, 8));
    SelectObject(dc, obr);
    DeleteObject(sb);
    const int q = Px(m_scale, 5);
    const int cx = (sr.left + sr.right) / 2, scy = (sr.top + sr.bottom) / 2;
    RECT sq{cx - q, scy - q, cx + q, scy + q};
    HBRUSH white = CreateSolidBrush(RGB(232, 40, 50));
    FillRect(dc, &sq, white);
    DeleteObject(white);
    SelectObject(dc, op);

    BitBlt(target, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, ob);
    DeleteObject(bmp);
    DeleteDC(dc);
}

LRESULT CALLBACK RecordingBar::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NCCREATE) {
        auto self = static_cast<RecordingBar*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        self->m_hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    auto self = reinterpret_cast<RecordingBar*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    if (self && self->m_hwnd == hwnd) return self->HandleMessage(msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT RecordingBar::HandleMessage(UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_TIMER:
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(m_hwnd, &ps);
        Paint(dc);
        EndPaint(m_hwnd, &ps);
        return 0;
    }
    case WM_NCHITTEST: {
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(m_hwnd, &pt);
        const RECT sr = StopRect();
        return PtInRect(&sr, pt) ? HTCLIENT : HTCAPTION; // drag anywhere except the stop button
    }
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_MOUSEMOVE: {
        if (!m_tracking) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, m_hwnd, 0};
            m_tracking = TrackMouseEvent(&tme) != FALSE;
        }
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        const RECT sr = StopRect();
        const bool hover = PtInRect(&sr, pt) != FALSE;
        if (hover != m_hoverStop) { m_hoverStop = hover; InvalidateRect(m_hwnd, nullptr, FALSE); }
        return 0;
    }
    case WM_MOUSELEAVE:
        m_tracking = false;
        if (m_hoverStop) { m_hoverStop = false; InvalidateRect(m_hwnd, nullptr, FALSE); }
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; }
        break;
    case WM_LBUTTONUP: {
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        const RECT sr = StopRect();
        if (PtInRect(&sr, pt)) PostMessageW(m_notify, WM_APP_STOP_CLICKED, 0, 0);
        return 0;
    }
    case WM_DPICHANGED: {
        m_scale = HIWORD(wp) / 96.0f;
        auto r = reinterpret_cast<const RECT*>(lp);
        SetWindowPos(m_hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_DESTROY:
        KillTimer(m_hwnd, kTimer);
        return 0;
    }
    return DefWindowProcW(m_hwnd, msg, wp, lp);
}
