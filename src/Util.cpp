#include "pch.h"
#include "Util.h"
#include <cmath>
#include <cwchar>

namespace util {

int64_t QpcNow100ns()
{
    static const int64_t freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return (c.QuadPart / freq) * 10'000'000 + (c.QuadPart % freq) * 10'000'000 / freq;
}

std::wstring VideosFolder()
{
    PWSTR p = nullptr;
    std::wstring result;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, KF_FLAG_CREATE, nullptr, &p)) && p)
        result = p;
    CoTaskMemFree(p);
    if (result.empty()) {
        wchar_t buf[MAX_PATH]{};
        GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH);
        result = std::wstring(buf) + L"\\Videos";
        CreateDirectoryW(result.c_str(), nullptr);
    }
    return result;
}

std::wstring NewRecordingPath()
{
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t name[128];
    swprintf_s(name, L"Captur %04u-%02u-%02u %02u-%02u-%02u",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::wstring base = VideosFolder() + L"\\" + name;
    std::wstring path = base + L".mp4";
    for (int i = 2; GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; ++i)
        path = base + L" (" + std::to_wstring(i) + L").mp4";
    return path;
}

std::wstring HResultMessage(HRESULT hr)
{
    wchar_t* msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, hr, 0, reinterpret_cast<wchar_t*>(&msg), 0, nullptr);
    wchar_t code[32]; swprintf_s(code, L"0x%08X", static_cast<unsigned>(hr));
    std::wstring s = msg ? msg : L"";
    LocalFree(msg);
    while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' ')) s.pop_back();
    return s.empty() ? std::wstring(L"Error ") + code : s + L" (" + code + L")";
}

float ScaleForMonitor(HMONITOR mon)
{
    UINT dx = 96, dy = 96;
    if (FAILED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy))) dx = 96;
    return dx / 96.0f;
}

float ScaleForWindow(HWND hwnd) { return GetDpiForWindow(hwnd) / 96.0f; }

bool Dib::Create(int width, int height)
{
    Destroy();
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = width;
    bi.bmiHeader.biHeight = -height; // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* p = nullptr;
    bmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
    if (!bmp) return false;
    dc = CreateCompatibleDC(nullptr);
    old = SelectObject(dc, bmp);
    bits = static_cast<uint32_t*>(p);
    w = width; h = height;
    return true;
}

void Dib::Destroy()
{
    if (dc) { SelectObject(dc, old); DeleteDC(dc); dc = nullptr; }
    if (bmp) { DeleteObject(bmp); bmp = nullptr; }
    bits = nullptr; w = h = 0;
}

static bool Clip(const Dib& d, RECT& r)
{
    RECT b{0, 0, d.w, d.h};
    return IntersectRect(&r, &r, &b) != FALSE;
}

void FillRectArgb(Dib& d, RECT r, uint32_t argb)
{
    if (!Clip(d, r)) return;
    for (int y = r.top; y < r.bottom; ++y)
        std::fill(d.bits + static_cast<size_t>(y) * d.w + r.left, d.bits + static_cast<size_t>(y) * d.w + r.right, argb);
}

void FrameRectArgb(Dib& d, RECT r, int t, uint32_t argb)
{
    FillRectArgb(d, {r.left, r.top, r.right, r.top + t}, argb);
    FillRectArgb(d, {r.left, r.bottom - t, r.right, r.bottom}, argb);
    FillRectArgb(d, {r.left, r.top + t, r.left + t, r.bottom - t}, argb);
    FillRectArgb(d, {r.right - t, r.top + t, r.right, r.bottom - t}, argb);
}

void ComposeOpaque(Dib& target, const RECT& area, const std::function<void(HDC, const RECT&)>& draw)
{
    RECT r = area;
    if (!Clip(target, r)) return;
    const int w = area.right - area.left, h = area.bottom - area.top;
    Dib tmp;
    if (!tmp.Create(w, h)) return;
    constexpr uint32_t kKey = 0x00FF00FF; // magenta; GDI leaves alpha at 0
    std::fill(tmp.bits, tmp.bits + static_cast<size_t>(w) * h, kKey);
    GdiFlush();
    draw(tmp.dc, RECT{0, 0, w, h});
    GdiFlush();
    for (int y = r.top; y < r.bottom; ++y) {
        const uint32_t* src = tmp.bits + static_cast<size_t>(y - area.top) * w + (r.left - area.left);
        uint32_t* dst = target.bits + static_cast<size_t>(y) * target.w + r.left;
        for (int x = r.left; x < r.right; ++x, ++src, ++dst) {
            const uint32_t c = *src & 0x00FFFFFF;
            if (c != kKey) *dst = 0xFF000000 | c;
        }
    }
}

HFONT CreateUiFont(int pixelHeight, int weight)
{
    return CreateFontW(-pixelHeight, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
}

// Recording-state tray icon: the app icon with its red record dot replaced by a red stop square,
// so the tray reads "recording, click to stop". Works on the icon's own pixels at any size.
HICON CreateRecordingIcon(HICON base, int size)
{
    ICONINFO ii{};
    if (!base || !GetIconInfo(base, &ii)) return nullptr;
    BITMAP bm{};
    GetObjectW(ii.hbmColor, sizeof(bm), &bm);
    Dib d;
    bool ok = bm.bmWidth == size && bm.bmHeight == size && d.Create(size, size);
    if (ok) {
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), size, -size, 1, 32, BI_RGB};
        HDC dc = GetDC(nullptr);
        ok = GetDIBits(dc, ii.hbmColor, 0, size, d.bits, &bi, DIB_RGB_COLORS) == size;
        ReleaseDC(nullptr, dc);
    }
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    if (!ok) return nullptr;

    // Geometry of the dot in captur-icon-v1 (fractions of the canvas).
    const float cx = 0.498f * size, cy = 0.503f * size, dot = 0.148f * size;
    const float erase = dot + std::max(1.0f, size / 24.0f);   // cover the dot's anti-aliased rim
    const float half = 0.112f * size, radius = 0.03f * size;  // stop square
    auto blend = [](uint32_t px, uint32_t rgb, float a) {
        const auto ch = [&](int shift) {
            const float v = ((px >> shift) & 0xFF) * (1 - a) + ((rgb >> shift) & 0xFF) * a;
            return static_cast<uint32_t>(std::lround(v)) << shift;
        };
        return (px & 0xFF000000) | ch(16) | ch(8) | ch(0);
    };
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            uint32_t& px = d.bits[y * size + x];
            const float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
            const float dist = std::sqrt(dx * dx + dy * dy);
            const float eraseCov = std::clamp(erase - dist + 0.5f, 0.0f, 1.0f);
            if (eraseCov > 0) px = blend(px, 0x1E1E1E, eraseCov); // tile charcoal
            // Rounded-square signed distance for the stop symbol.
            const float qx = std::abs(dx) - (half - radius), qy = std::abs(dy) - (half - radius);
            const float outside = std::sqrt(std::max(qx, 0.0f) * std::max(qx, 0.0f) + std::max(qy, 0.0f) * std::max(qy, 0.0f));
            const float sd = outside + std::min(std::max(qx, qy), 0.0f) - radius;
            const float stopCov = std::clamp(0.5f - sd, 0.0f, 1.0f);
            if (stopCov > 0) px = blend(px, 0xE82832, stopCov);
        }
    }
    std::vector<BYTE> zeros(static_cast<size_t>((size + 15) / 16) * 2 * size, 0);
    HBITMAP mask = CreateBitmap(size, size, 1, 1, zeros.data());
    ICONINFO out{TRUE, 0, 0, mask, d.bmp};
    HICON icon = CreateIconIndirect(&out);
    DeleteObject(mask);
    return icon;
}

std::wstring FormatDuration(double seconds)
{
    const int s = static_cast<int>(seconds);
    wchar_t buf[32];
    if (s >= 3600) swprintf_s(buf, L"%d:%02d:%02d", s / 3600, (s / 60) % 60, s % 60);
    else swprintf_s(buf, L"%02d:%02d", s / 60, s % 60);
    return buf;
}

void ExcludeFromCapture(HWND hwnd)
{
    static const bool visible = GetEnvironmentVariableW(L"CAPTUR_DEBUG_VISIBLE", nullptr, 0) > 0;
    if (!visible) SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
}

} // namespace util
