#pragma once
#include "pch.h"
#include "Util.h"

// Small always-on-top pill shown while recording: blinking dot, elapsed time, stop button.
// It is excluded from screen capture, so it never appears in the video. Drag to move.
class RecordingBar {
public:
    void Show(HWND notify, const RECT& targetRect, std::function<double()> elapsed);
    void Hide();

private:
    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT HandleMessage(UINT msg, WPARAM wp, LPARAM lp);
    void Paint(HDC dc);
    RECT StopRect() const;

    HWND m_hwnd = nullptr;
    HWND m_notify = nullptr;
    std::function<double()> m_elapsed;
    float m_scale = 1;
    bool m_hoverStop = false;
    bool m_tracking = false;
};
