#include "pch.h"
#include "Overlay.h"
#include <cmath>

namespace {
constexpr wchar_t kClass[] = L"Captur.SelectionOverlay";
constexpr uint32_t kDim = 0x78000000;   // black, ~47% opacity (premultiplied)
constexpr uint32_t kHole = 0x01000000;  // alpha 1: visually clear but still hit-testable
SelectionOverlay* s_instance = nullptr;

int Px(float scale, float dip) { return static_cast<int>(std::lround(dip * scale)); }

bool IsCloaked(HWND h)
{
    DWORD cloaked = 0;
    return SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked;
}

struct GdiObj {
    HGDIOBJ h;
    explicit GdiObj(HGDIOBJ o) : h(o) {}
    ~GdiObj() { if (h) DeleteObject(h); }
    operator HGDIOBJ() const { return h; }
};

void RoundFill(HDC dc, const RECT& r, COLORREF fill, int radius, COLORREF border = CLR_INVALID)
{
    GdiObj brush(CreateSolidBrush(fill));
    GdiObj pen(border == CLR_INVALID ? CreatePen(PS_NULL, 0, 0) : CreatePen(PS_SOLID, 1, border));
    HGDIOBJ ob = SelectObject(dc, brush), op = SelectObject(dc, pen);
    RoundRect(dc, r.left, r.top, r.right + (border == CLR_INVALID ? 1 : 0), r.bottom + (border == CLR_INVALID ? 1 : 0), radius, radius);
    SelectObject(dc, ob);
    SelectObject(dc, op);
}

SIZE MeasureText(HFONT font, const std::wstring& s)
{
    HDC dc = CreateCompatibleDC(nullptr);
    HGDIOBJ of = SelectObject(dc, font);
    SIZE sz{};
    GetTextExtentPoint32W(dc, s.c_str(), static_cast<int>(s.size()), &sz);
    SelectObject(dc, of);
    DeleteDC(dc);
    return sz;
}
} // namespace

// ---------------------------------------------------------------------------------------------

void SelectionOverlay::Show(HWND notify, Mode mode)
{
    if (m_active) return;
    s_instance = this;
    m_notify = notify;
    m_mode = mode;
    m_active = true;
    m_target = {};
    m_targetTitle.clear();
    m_hoverBtn = m_pressedBtn = BtnNone;

    static const bool registered = [] {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kClass;
        return RegisterClassExW(&wc) != 0;
    }();
    (void)registered;

    DWORD color = 0;
    BOOL opaque = FALSE;
    if (SUCCEEDED(DwmGetColorizationColor(&color, &opaque))) m_accent = 0xFF000000 | (color & 0x00FFFFFF);

    EnumerateWindows();

    POINT cur;
    GetCursorPos(&cur);
    const HMONITOR curMon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);

    m_monitors.clear();
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR h, HDC, LPRECT, LPARAM p) -> BOOL {
        auto self = reinterpret_cast<SelectionOverlay*>(p);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(h, &mi);
        auto m = std::make_unique<Monitor>();
        m->mon = h;
        m->rc = mi.rcMonitor;
        m->scale = util::ScaleForMonitor(h);
        self->m_monitors.push_back(std::move(m));
        return TRUE;
    }, reinterpret_cast<LPARAM>(this));

    // Number displays left-to-right, top-to-bottom.
    std::sort(m_monitors.begin(), m_monitors.end(), [](const auto& a, const auto& b) {
        return a->rc.left != b->rc.left ? a->rc.left < b->rc.left : a->rc.top < b->rc.top;
    });

    m_home = 0;
    for (size_t i = 0; i < m_monitors.size(); ++i) {
        Monitor& m = *m_monitors[i];
        if (m.mon == curMon) m_home = i;
        const int w = m.rc.right - m.rc.left, h = m.rc.bottom - m.rc.top;
        m.dib.Create(w, h);
        m.hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kClass, L"Captur", WS_POPUP,
                                 m.rc.left, m.rc.top, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), &m);
        // Keep the overlay out of any capture (including the first frames of our own recording).
        util::ExcludeFromCapture(m.hwnd);
    }

    UpdateHover(cur, true);
    for (auto& m : m_monitors) ShowWindow(m->hwnd, SW_SHOWNA);
    SetForegroundWindow(m_monitors[m_home]->hwnd);
}

void SelectionOverlay::Cancel() { Finish(false); }

void SelectionOverlay::OnKey(UINT vk)
{
    if (!m_active) return;
    switch (vk) {
    case VK_ESCAPE: Finish(false); break;
    case 'W': SetMode(Mode::Window); break;
    case 'S': SetMode(Mode::Screen); break;
    case VK_TAB: SetMode(m_mode == Mode::Window ? Mode::Screen : Mode::Window); break;
    case VK_RETURN:
    case VK_SPACE:
        if (m_target.hwnd || m_target.monitor) Finish(true);
        break;
    }
}

void SelectionOverlay::EnumerateWindows()
{
    m_windows.clear();
    EnumWindows([](HWND h, LPARAM p) -> BOOL {
        auto self = reinterpret_cast<SelectionOverlay*>(p);
        if (!IsWindowVisible(h) || IsIconic(h)) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid == GetCurrentProcessId()) return TRUE;

        const LONG ex = GetWindowLongW(h, GWL_EXSTYLE);
        if ((ex & WS_EX_TOOLWINDOW) && !(ex & WS_EX_APPWINDOW)) return TRUE;
        if (ex & WS_EX_TRANSPARENT) return TRUE; // click-through overlays (game bars, GPU overlays...)
        if (ex & WS_EX_LAYERED) {
            BYTE alpha = 255;
            DWORD flags = 0;
            if (GetLayeredWindowAttributes(h, nullptr, &alpha, &flags) && (flags & LWA_ALPHA) && alpha == 0) return TRUE;
        }
        if (IsCloaked(h)) return TRUE;

        wchar_t cls[64]{};
        GetClassNameW(h, cls, 64);
        for (auto skip : {L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd"})
            if (!wcscmp(cls, skip)) return TRUE;

        wchar_t title[256]{};
        if (GetWindowTextW(h, title, 256) == 0) return TRUE;

        RECT rc{};
        if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) GetWindowRect(h, &rc);
        if (rc.right - rc.left < 16 || rc.bottom - rc.top < 16) return TRUE;

        self->m_windows.push_back({h, rc, title});
        return TRUE;
    }, reinterpret_cast<LPARAM>(this));
}

void SelectionOverlay::SetMode(Mode mode)
{
    if (!m_active) return;
    m_mode = mode;
    POINT p;
    GetCursorPos(&p);
    UpdateHover(p, true);
}

// ---------------------------------------------------------------------------------------------
// Geometry (client coordinates of the home monitor)

RECT SelectionOverlay::ToolbarRect(const Monitor& m) const
{
    const float s = m.scale;
    const int w = Px(s, 6) * 2 + Px(s, 108) * 2 + Px(s, 4) + Px(s, 17) + Px(s, 36);
    const int h = Px(s, 36) + Px(s, 6) * 2;
    const int left = (m.rc.right - m.rc.left - w) / 2, top = Px(s, 20);
    return {left, top, left + w, top + h};
}

RECT SelectionOverlay::ButtonRect(const Monitor& m, Button b) const
{
    const float s = m.scale;
    const RECT tb = ToolbarRect(m);
    const int pad = Px(s, 6), bw = Px(s, 108), bh = Px(s, 36), gap = Px(s, 4), cw = Px(s, 36);
    switch (b) {
    case BtnWindow: return {tb.left + pad, tb.top + pad, tb.left + pad + bw, tb.top + pad + bh};
    case BtnScreen: return {tb.left + pad + bw + gap, tb.top + pad, tb.left + pad + 2 * bw + gap, tb.top + pad + bh};
    case BtnClose: return {tb.right - pad - cw, tb.top + pad, tb.right - pad, tb.top + pad + bh};
    default: return {};
    }
}

SelectionOverlay::Button SelectionOverlay::HitButton(POINT pt) const
{
    if (m_monitors.empty()) return BtnNone;
    const Monitor& m = *m_monitors[m_home];
    pt.x -= m.rc.left;
    pt.y -= m.rc.top;
    for (Button b : {BtnWindow, BtnScreen, BtnClose}) {
        RECT r = ButtonRect(m, b);
        if (PtInRect(&r, pt)) return b;
    }
    return BtnNone;
}

// ---------------------------------------------------------------------------------------------
// Hover + rendering

void SelectionOverlay::UpdateHover(POINT pt, bool redraw)
{
    if (!m_active || m_monitors.empty()) return;
    const Button hb = HitButton(pt);

    const Monitor& home = *m_monitors[m_home];
    RECT tb = ToolbarRect(home);
    OffsetRect(&tb, home.rc.left, home.rc.top);
    const bool onToolbar = PtInRect(&tb, pt) != FALSE;

    CaptureTarget t = m_target;
    std::wstring title = m_targetTitle;
    if (!onToolbar) {
        t = {};
        title.clear();
        if (m_mode == Mode::Window) {
            for (auto& w : m_windows)
                if (PtInRect(&w.rc, pt)) { t.hwnd = w.hwnd; t.rect = w.rc; title = w.title; break; }
        } else {
            for (size_t i = 0; i < m_monitors.size(); ++i)
                if (PtInRect(&m_monitors[i]->rc, pt)) {
                    t.monitor = m_monitors[i]->mon;
                    t.rect = m_monitors[i]->rc;
                    title = L"Display " + std::to_wstring(i + 1);
                    break;
                }
        }
    }

    const bool changed = t.hwnd != m_target.hwnd || t.monitor != m_target.monitor ||
                         !EqualRect(&t.rect, &m_target.rect) || hb != m_hoverBtn;
    m_target = t;
    m_targetTitle = title;
    m_hoverBtn = hb;
    if (changed || redraw) RenderAll(false);
}

void SelectionOverlay::RenderAll(bool full)
{
    for (auto& m : m_monitors) Render(*m, full);
}

void SelectionOverlay::Render(Monitor& m, bool full)
{
    util::Dib& d = m.dib;
    if (!d.bits) return;
    full = full || !m.rendered;

    RECT dirty{};
    if (full) {
        std::fill(d.bits, d.bits + static_cast<size_t>(d.w) * d.h, kDim);
        dirty = {0, 0, d.w, d.h};
    } else {
        util::FillRectArgb(d, m.lastDirty, kDim); // erase previous decorations only
        dirty = m.lastDirty;
    }

    RECT decor{};
    RECT hole;
    if ((m_target.hwnd || m_target.monitor) && IntersectRect(&hole, &m_target.rect, &m.rc)) {
        OffsetRect(&hole, -m.rc.left, -m.rc.top);
        util::FillRectArgb(d, hole, kHole);
        util::FrameRectArgb(d, hole, std::max(2, Px(m.scale, 2)), m_accent);
        UnionRect(&decor, &decor, &hole);
    }
    DrawLabel(m, decor);
    if (&m == m_monitors[m_home].get()) DrawToolbar(m, decor);

    UnionRect(&dirty, &dirty, &decor);
    m.lastDirty = decor;
    m.rendered = true;
    if (IsRectEmpty(&dirty)) return;

    GdiFlush();
    POINT dst{m.rc.left, m.rc.top}, src{0, 0};
    SIZE size{d.w, d.h};
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UPDATELAYEREDWINDOWINFO info{sizeof(info)};
    info.hdcSrc = d.dc;
    info.pptDst = &dst;
    info.psize = &size;
    info.pptSrc = &src;
    info.pblend = &bf;
    info.dwFlags = ULW_ALPHA;
    info.prcDirty = full ? nullptr : &dirty; // upload only what changed
    UpdateLayeredWindowIndirect(m.hwnd, &info);
}

void SelectionOverlay::DrawLabel(Monitor& m, RECT& dirty)
{
    if (!(m_target.hwnd || m_target.monitor)) return;
    // The label sits just inside the top-left corner of the target; draw it on the monitor that owns that point.
    const POINT anchor{m_target.rect.left, m_target.rect.top};
    const HMONITOR owner = MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
    if (owner != m.mon) return;

    const float s = m.scale;
    std::wstring title = m_targetTitle;
    if (title.size() > 60) title = title.substr(0, 57) + L"...";
    wchar_t dims[64];
    swprintf_s(dims, L"%ld × %ld", m_target.rect.right - m_target.rect.left, m_target.rect.bottom - m_target.rect.top);
    const std::wstring text = title + L"   " + dims;

    GdiObj font(util::CreateUiFont(Px(s, 13)));
    const SIZE ts = MeasureText(static_cast<HFONT>(font.h), text);
    const int padX = Px(s, 10), h = Px(s, 26), off = Px(s, 10);

    RECT r{std::max(anchor.x, m.rc.left) - m.rc.left + off, std::max(anchor.y, m.rc.top) - m.rc.top + off, 0, 0};
    r.right = r.left + ts.cx + padX * 2;
    r.bottom = r.top + h;
    // Keep clear of the toolbar on the home monitor.
    if (&m == m_monitors[m_home].get()) {
        RECT tb = ToolbarRect(m), tmp;
        if (IntersectRect(&tmp, &tb, &r)) OffsetRect(&r, 0, tb.bottom + Px(s, 44) - r.top);
    }

    util::ComposeOpaque(m.dib, r, [&](HDC dc, const RECT& rc) {
        RoundFill(dc, rc, RGB(24, 24, 24), Px(s, 8));
        HGDIOBJ of = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(240, 240, 240));
        RECT tr = rc;
        DrawTextW(dc, text.c_str(), -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX);
        SelectObject(dc, of);
    });
    UnionRect(&dirty, &dirty, &r);
}

void SelectionOverlay::DrawToolbar(Monitor& m, RECT& dirty)
{
    const float s = m.scale;
    const RECT tb = ToolbarRect(m);
    GdiObj font(util::CreateUiFont(Px(s, 14)));
    GdiObj hintFont(util::CreateUiFont(Px(s, 12)));
    const int lineW = std::max(1, Px(s, 1.5f));

    util::ComposeOpaque(m.dib, tb, [&](HDC dc, const RECT& rc) {
        RoundFill(dc, rc, RGB(32, 32, 32), Px(s, 14), RGB(70, 70, 70));
        SetBkMode(dc, TRANSPARENT);
        HGDIOBJ of = SelectObject(dc, font);
        GdiObj pen(CreatePen(PS_SOLID, lineW, RGB(240, 240, 240)));
        HGDIOBJ op = SelectObject(dc, pen);
        HGDIOBJ obr = SelectObject(dc, GetStockObject(NULL_BRUSH));

        for (Button b : {BtnWindow, BtnScreen, BtnClose}) {
            RECT br = ButtonRect(m, b);
            OffsetRect(&br, -tb.left, -tb.top);
            const bool selected = (b == BtnWindow && m_mode == Mode::Window) || (b == BtnScreen && m_mode == Mode::Screen);
            if (selected || b == m_hoverBtn) {
                SelectObject(dc, obr);
                RoundFill(dc, br, selected ? RGB(64, 64, 64) : RGB(48, 48, 48), Px(s, 8));
                SelectObject(dc, GetStockObject(NULL_BRUSH));
            }
            SelectObject(dc, pen);
            const int cy = (br.top + br.bottom) / 2;
            if (b == BtnClose) {
                const int cx = (br.left + br.right) / 2, k = Px(s, 5);
                MoveToEx(dc, cx - k, cy - k, nullptr); LineTo(dc, cx + k + 1, cy + k + 1);
                MoveToEx(dc, cx + k, cy - k, nullptr); LineTo(dc, cx - k - 1, cy + k + 1);
                continue;
            }
            const int ix = br.left + Px(s, 12), iw = Px(s, 16);
            if (b == BtnWindow) {
                const int ih = Px(s, 12);
                Rectangle(dc, ix, cy - ih / 2, ix + iw, cy + ih / 2);
                RECT bar{ix, cy - ih / 2, ix + iw, cy - ih / 2 + Px(s, 3)};
                FillRect(dc, &bar, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
            } else {
                const int ih = Px(s, 11), top = cy - Px(s, 7);
                Rectangle(dc, ix, top, ix + iw, top + ih);
                MoveToEx(dc, ix + iw / 2, top + ih, nullptr); LineTo(dc, ix + iw / 2, top + ih + Px(s, 3));
                MoveToEx(dc, ix + iw / 2 - Px(s, 4), top + ih + Px(s, 3), nullptr); LineTo(dc, ix + iw / 2 + Px(s, 5), top + ih + Px(s, 3));
            }
            RECT tr{ix + iw + Px(s, 10), br.top, br.right, br.bottom};
            SetTextColor(dc, RGB(240, 240, 240));
            DrawTextW(dc, b == BtnWindow ? L"Window" : L"Screen", -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_NOPREFIX);
        }

        // Separator before the close button.
        RECT cr = ButtonRect(m, BtnClose);
        OffsetRect(&cr, -tb.left, -tb.top);
        GdiObj sep(CreatePen(PS_SOLID, 1, RGB(80, 80, 80)));
        SelectObject(dc, sep);
        const int sx = cr.left - Px(s, 8);
        MoveToEx(dc, sx, cr.top + Px(s, 8), nullptr);
        LineTo(dc, sx, cr.bottom - Px(s, 8));

        SelectObject(dc, obr);
        SelectObject(dc, op);
        SelectObject(dc, of);
    });
    UnionRect(&dirty, &dirty, &tb);

    // Hint pill below the toolbar.
    const std::wstring hint = m_mode == Mode::Window
        ? L"Click a window to start recording  ·  W / S switch  ·  Esc cancel"
        : L"Click a screen to start recording  ·  W / S switch  ·  Esc cancel";
    const SIZE hs = MeasureText(static_cast<HFONT>(hintFont.h), hint);
    const int hw = hs.cx + Px(s, 24), hh = Px(s, 26);
    const int cx = (tb.left + tb.right) / 2;
    RECT hr{cx - hw / 2, tb.bottom + Px(s, 8), cx - hw / 2 + hw, tb.bottom + Px(s, 8) + hh};
    util::ComposeOpaque(m.dib, hr, [&](HDC dc, const RECT& rc) {
        RoundFill(dc, rc, RGB(32, 32, 32), Px(s, 12));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(200, 200, 200));
        HGDIOBJ of = SelectObject(dc, hintFont);
        RECT tr = rc;
        DrawTextW(dc, hint.c_str(), -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX);
        SelectObject(dc, of);
    });
    UnionRect(&dirty, &dirty, &hr);
}

// ---------------------------------------------------------------------------------------------

void SelectionOverlay::Finish(bool ok)
{
    if (!m_active) return;
    m_active = false;
    CaptureTarget* result = (ok && (m_target.hwnd || m_target.monitor)) ? new CaptureTarget(m_target) : nullptr;
    if (GetCapture()) ReleaseCapture();
    for (auto& m : m_monitors)
        if (m->hwnd) DestroyWindow(m->hwnd);
    m_monitors.clear();
    m_windows.clear();
    DwmFlush(); // make sure the overlay is gone from the screen before capture starts
    PostMessageW(m_notify, WM_APP_OVERLAY_DONE, 0, reinterpret_cast<LPARAM>(result));
}

LRESULT CALLBACK SelectionOverlay::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NCCREATE) {
        auto cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    }
    if (msg == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    auto m = reinterpret_cast<Monitor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    if (m && m->hwnd == hwnd && s_instance && s_instance->m_active) return s_instance->HandleMessage(*m, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT SelectionOverlay::HandleMessage(Monitor& m, UINT msg, WPARAM wp, LPARAM lp)
{
    POINT pt;
    switch (msg) {
    case WM_MOUSEMOVE:
        GetCursorPos(&pt);
        UpdateHover(pt);
        return 0;
    case WM_LBUTTONDOWN:
        SetCapture(m.hwnd);
        GetCursorPos(&pt);
        m_pressedBtn = HitButton(pt);
        return 0;
    case WM_LBUTTONUP: {
        // Act on release so the button-up doesn't leak to the window underneath.
        if (GetCapture() == m.hwnd) ReleaseCapture();
        GetCursorPos(&pt);
        const Button pressed = m_pressedBtn, now = HitButton(pt);
        m_pressedBtn = BtnNone;
        if (pressed != BtnNone) {
            if (pressed == now) {
                if (now == BtnWindow) SetMode(Mode::Window);
                else if (now == BtnScreen) SetMode(Mode::Screen);
                else Finish(false);
            }
            return 0;
        }
        UpdateHover(pt);
        const Monitor& home = *m_monitors[m_home];
        RECT tb = ToolbarRect(home);
        OffsetRect(&tb, home.rc.left, home.rc.top);
        if (!PtInRect(&tb, pt) && (m_target.hwnd || m_target.monitor)) Finish(true);
        return 0;
    }
    case WM_RBUTTONUP:
        Finish(false);
        return 0;
    case WM_KEYDOWN:
        OnKey(static_cast<UINT>(wp));
        return 0;
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, m_hoverBtn != BtnNone ? IDC_HAND : IDC_ARROW));
        return TRUE;
    case WM_DPICHANGED:
        return 0; // geometry is fixed to the monitor in physical pixels
    case WM_DISPLAYCHANGE:
        Finish(false);
        return 0;
    }
    return DefWindowProcW(m.hwnd, msg, wp, lp);
}
