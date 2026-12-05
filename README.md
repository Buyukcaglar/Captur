<p align="center"><img src="assets/icons/captur-icon-v1.png" width="128" alt="Captur icon"></p>

# Captur

A tiny native Windows screen recorder that works like the Snipping Tool or the macOS screenshot toolbar.

| Shortcut | Action |
|---|---|
| **Win + Shift + V** | Opens the picker. Hover over a window or screen and click it to start recording. |
| **Win + Shift + X** | Stops recording and saves an MP4 to your **Videos** folder (`Captur YYYY-MM-DD HH-MM-SS.mp4`). |

In the picker:
- **W** / **S** (or Tab, or the toolbar) switch between *Window* and *Screen* mode.
- **Enter** records the highlighted target.
- **Esc** or right-click cancels.

While recording, a small pill at the top of the screen shows the elapsed time and a stop button. It is excluded from the video. You can drag it anywhere. Windows also draws its standard yellow border around the captured area.

Tray icon:
- Left-click to start or stop a recording.
- Right-click for the menu: open the Videos folder, show the last recording, *Start with Windows*, and Exit.
- Clicking the "Recording saved" notification shows the file in Explorer.

## Download and setup

Download `Captur-1.0-Setup.exe` from [Releases](https://github.com/Buyukcaglar/Captur/releases) and run it. The setup dialog offers three choices:

| Option | What it does | Admin? |
|---|---|---|
| **Run now (portable)** | Runs the downloaded file directly. Nothing is extracted, copied or installed. | No |
| **Install** | Copies Captur to `%LOCALAPPDATA%\Programs\Captur`. Adds a Start menu shortcut, starts with Windows, and registers in *Settings → Apps*. | No |
| **Install → as Windows service** | Copies Captur to `C:\Program Files\Captur` and registers a service that starts Captur **with administrator rights** at every sign-in, without a UAC prompt. | Yes |

The setup dialog appears when the file name contains "setup". The same exe renamed to `Captur.exe` just runs. Uninstall from *Settings → Apps → Installed apps*, or with `Captur.exe --uninstall`.

### Command line

| Argument | Action |
|---|---|
| `--setup` | Show the setup dialog. |
| `--run` | Run the app, skipping setup even if the file name contains "setup". |
| `--install` | Per-user install. |
| `--install-service` | Service install (asks for UAC). |
| `--uninstall` | Remove every installed mode. Recordings are kept. |
| `--quiet` | Add to any of the above to suppress message boxes. |

## Why a service, and what it does

The capture app itself can't run *inside* a service: services live in the isolated Session 0, with no desktop, hotkeys, tray or screen capture. So the service is a launcher and watchdog:
- When a user signs in, it starts `Captur.exe --agent` in that session with the user's **elevated** token, with no UAC prompt. Hotkeys then work even while admin windows have focus.
- It restarts Captur if it crashes (up to 5 times per sign-in). Choosing **Exit** from the tray menu is respected until the next sign-in.
- Starting Captur from the Start menu signals the service to (re)launch the elevated instance.
- Stopping the service closes Captur gracefully, and a recording in progress is saved.

## Design (performance first)

- **Capture**: Windows.Graphics.Capture (the same API the Snipping Tool uses). It captures the cursor and includes a window's popups and menus.
- **Zero-copy GPU path**: the captured BGRA texture goes through the D3D11 video processor (scaling, letterboxing, BGRA to NV12 BT.709). From there it goes to the **hardware H.264 encoder** through Media Foundation DXGI surfaces. Frames never touch the CPU.
- Frames are recycled through a small pool of encoder surfaces using `IMFTrackedSample`. If the encoder falls behind, frames are dropped instead of stalling capture.
- Variable frame rate, capped at 60 fps (a 144 Hz display still gives ≤ 60 fps). The last frame is repeated at stop time, so static endings keep their full length.
- Starting a recording takes ~75–120 ms. The D3D device and the encoder are pre-warmed at launch, and the encoder setup runs in parallel with the capture setup. Stopping takes ~2 ms, and finalizing the MP4 happens on a background thread.
- The UI thread never does heavy work. The keyboard hook runs on its own high-priority thread, so it can never add input lag.
- Hotkeys: `RegisterHotKey` is used where possible. **Windows 11 reserves Win+Shift+V**, so for that key (and any other key the shell owns) a low-level keyboard hook takes over. It swallows the key and suppresses the Start menu.
- Output is native resolution, scaled down only past H.264 hardware limits (4096 px, ~4K area). Bitrate is about 0.1 bit per pixel per frame (1080p60 ≈ 12 Mbps), High profile, with a 2 s GOP.

## Build

Requirements: Visual Studio 2022 or later with C++ tools, Windows SDK 10.0.22621 or later, CMake and Ninja.

```
build.cmd
```

Output: `build\Captur.exe`. It is a single self-contained exe (about 470 KB) with the CRT linked statically and no dependencies. To make the self-installer, copy it as `Captur-1.0-Setup.exe`.

## Notes and limits

- Video only, no audio (system or microphone).
- If you resize the captured window while recording, its content is scaled to fit the original frame size.
- A non-elevated Captur can't hotkey-capture keystrokes while an elevated (admin) window has focus. Use the service install if you need that.
- `Captur.exe --selftest <out.mp4> <seconds> [hwnd-hex|-] [repeat]` records headlessly and writes a timing report to `<out.mp4>.txt`. Setting `CAPTUR_DEBUG_VISIBLE=1` makes the overlay visible to screenshots, for UI testing. `--icon-test <out.bmp>` renders the tray icons.

## License

[MIT](LICENSE) © 2026 Buyukcaglar
