#pragma once
#include "pch.h"
#include "Util.h"

// Full-screen, per-monitor dimmed overlay. The hovered window (Window mode) or monitor
// (Screen mode) is "cut out" and outlined; a toolbar switches mode. Click = record.
// Result is posted to the notify window as WM_APP_OVERLAY_DONE (lParam = new CaptureTarget or nullptr).
class SelectionOverlay {
public:
    enum class Mode { Window, Screen };

    void Show(HWND notify, Mode mode);
    void Cancel();
    bool IsActive() const { return m_active; }
    Mode CurrentMode() const { return m_mode; }
    void OnKey(UINT vk);   // keys forwarded from the keyboard hook

private:
    struct Monitor {
        HWND hwnd = nullptr;
        HMONITOR mon = nullptr;
        RECT rc{};          // screen coordinates (physical px)
        float scale = 1;
        util::Dib dib;
        RECT lastDirty{};   // client coords of decorations drawn last time
        bool rendered = false;
    };
    struct WindowInfo {
        HWND hwnd;
        RECT rc;
        std::wstring title;
    };
    enum Button { BtnNone = -1, BtnWindow, BtnScreen, BtnClose };

    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT HandleMessage(Monitor& m, UINT msg, WPARAM wp, LPARAM lp);

    void EnumerateWindows();
    void SetMode(Mode mode);
    void UpdateHover(POINT screenPt, bool redraw = false);
    void Render(Monitor& m, bool full);
    void RenderAll(bool full);
    void Finish(bool ok);

    RECT ToolbarRect(const Monitor& m) const;   // client coords on the home monitor
    RECT ButtonRect(const Monitor& m, Button b) const;
    Button HitButton(POINT screenPt) const;
    void DrawToolbar(Monitor& m, RECT& dirty);
    void DrawLabel(Monitor& m, RECT& dirty);

    HWND m_notify = nullptr;
    bool m_active = false;
    Mode m_mode = Mode::Window;
    std::vector<std::unique_ptr<Monitor>> m_monitors;
    size_t m_home = 0;                  // monitor that shows the toolbar
    std::vector<WindowInfo> m_windows;  // top-level windows, front to back
    CaptureTarget m_target{};
    std::wstring m_targetTitle;
    Button m_hoverBtn = BtnNone;
    Button m_pressedBtn = BtnNone;
    uint32_t m_accent = 0xFF3B82F6;
};
