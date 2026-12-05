#pragma once
#include "pch.h"

inline constexpr wchar_t kAppClass[] = L"Captur.App"; // the app's hidden main window class

// Private window messages posted to the app's hidden window.
enum : UINT {
    WM_APP_TRAY = WM_APP + 1,      // tray icon callback
    WM_APP_HOTKEY_START,           // Win+Shift+V via low-level hook fallback
    WM_APP_HOTKEY_STOP,            // Win+Shift+X via low-level hook fallback
    WM_APP_OVERLAY_KEY,            // wParam = virtual key pressed while the overlay is open
    WM_APP_OVERLAY_DONE,           // selection finished; lParam = CaptureTarget* (nullptr = cancelled)
    WM_APP_CAPTURE_LOST,           // captured window/monitor went away
    WM_APP_SAVED,                  // lParam = SaveResult* (finalization finished)
    WM_APP_STOP_CLICKED,           // stop button on the recording bar
    WM_APP_STARTED,                // lParam = StartResult* (recorder initialised on a worker thread)
};

struct CaptureTarget {
    HWND hwnd = nullptr;           // set for window capture
    HMONITOR monitor = nullptr;    // set for monitor capture
    RECT rect{};                   // screen rect (physical px) of the target when selected
};

struct SaveResult {
    bool ok = false;
    std::wstring path;
    std::wstring error;
    double seconds = 0;
};

namespace util {

// Current QPC time in 100 ns units (same clock as Direct3D11CaptureFrame::SystemRelativeTime).
int64_t QpcNow100ns();

std::wstring VideosFolder();
std::wstring NewRecordingPath();
std::wstring HResultMessage(HRESULT hr);

float ScaleForMonitor(HMONITOR mon);
float ScaleForWindow(HWND hwnd);

// Top-down 32bpp premultiplied DIB used for layered windows and icons.
struct Dib {
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ old = nullptr;
    uint32_t* bits = nullptr;
    int w = 0, h = 0;
    bool Create(int width, int height);
    void Destroy();
    ~Dib() { Destroy(); }
};

// Draws GDI content on an opaque area and blends it into a premultiplied buffer.
// `draw` paints into a temporary DIB pre-filled with a key color; key pixels stay untouched.
void ComposeOpaque(Dib& target, const RECT& area, const std::function<void(HDC, const RECT&)>& draw);

void FillRectArgb(Dib& d, RECT r, uint32_t argb);   // argb must be premultiplied
void FrameRectArgb(Dib& d, RECT r, int thickness, uint32_t argb);

HFONT CreateUiFont(int pixelHeight, int weight = FW_NORMAL);
HICON CreateRecordingIcon(HICON base, int size);

std::wstring FormatDuration(double seconds);

// Hides our UI from screen capture (overlay, recording bar). CAPTUR_DEBUG_VISIBLE=1 disables it for testing.
void ExcludeFromCapture(HWND hwnd);

} // namespace util
