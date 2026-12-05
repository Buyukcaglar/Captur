#pragma once
#include "pch.h"
#include "Util.h"

// GPU-only recording pipeline:
//   Windows.Graphics.Capture (BGRA texture)
//     -> D3D11 video processor (scale/letterbox + BGRA->NV12, BT.709)
//     -> Media Foundation sink writer with hardware H.264 encoder (DXGI surfaces, no CPU copies)
//     -> .mp4
class Recorder {
public:
    // Creates the shared GPU device ahead of time so the first recording starts fast.
    static void WarmUp();

    Recorder();
    ~Recorder();
    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;

    // Starts capturing. Throws winrt::hresult_error on failure.
    void Start(const CaptureTarget& target, const std::wstring& path, HWND notifyWnd);

    // Stops capture immediately (fast, call from the UI thread).
    void StopCapture();
    // Flushes the encoder and closes the file (may take a moment; call off the UI thread).
    SaveResult Finalize();

    double ElapsedSeconds() const;
    const std::wstring& Path() const { return m_path; }
    bool UsingHardwareEncoder() const { return m_hwEncoder; }

private:
    struct Slot;
    struct SlotCallback;

    void CreateDevice();
    void CreateItem(const CaptureTarget& target);
    void CreateVideoProcessor();
    void CreateSlots();
    void CreateWriter(bool hardware);
    void OnFrameArrived(winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool const& pool,
                        winrt::Windows::Foundation::IInspectable const&);
    int AcquireSlot();
    bool BlitToSlot(ID3D11Texture2D* src, UINT srcW, UINT srcH, int slot);
    void WriteSlot(int slot, int64_t time100ns);
    ID3D11VideoProcessorInputView* InputViewFor(ID3D11Texture2D* tex);

    // D3D
    winrt::com_ptr<ID3D11Device> m_d3d;
    winrt::com_ptr<ID3D11DeviceContext> m_ctx;
    winrt::com_ptr<ID3D11VideoDevice> m_videoDevice;
    winrt::com_ptr<ID3D11VideoContext> m_videoCtx;
    winrt::com_ptr<ID3D11VideoProcessorEnumerator> m_vpEnum;
    winrt::com_ptr<ID3D11VideoProcessor> m_vp;
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice m_winrtDevice{nullptr};
    DXGI_FORMAT m_outFormat = DXGI_FORMAT_NV12;
    std::vector<std::pair<ID3D11Texture2D*, winrt::com_ptr<ID3D11VideoProcessorInputView>>> m_inputViews;
    winrt::com_ptr<ID3D11Texture2D> m_staging; // used only if the GPU can't read WGC textures directly
    bool m_useStaging = false;

    // Capture
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem m_item{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool m_pool{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession m_session{nullptr};
    winrt::Windows::Graphics::SizeInt32 m_poolSize{};
    winrt::event_token m_frameToken{}, m_closedToken{};

    // Encoder
    winrt::com_ptr<IMFDXGIDeviceManager> m_dxgiManager;
    UINT m_resetToken = 0;
    winrt::com_ptr<IMFSinkWriter> m_writer;
    DWORD m_stream = 0;
    bool m_hwEncoder = false;

    std::vector<std::unique_ptr<Slot>> m_slots;
    UINT m_outW = 0, m_outH = 0;
    UINT m_fps = 60;
    int64_t m_frameInterval = 10'000'000 / 60;

    std::mutex m_lock;           // guards everything touched by the frame thread
    bool m_running = false;
    int64_t m_firstTime = -1;    // QPC 100ns of first frame
    int64_t m_lastWritten = -1;  // relative time of last written frame
    int m_lastSlot = -1;
    uint64_t m_frames = 0;
    int64_t m_startQpc = 0;
    std::atomic<int64_t> m_stopQpc{0};
    std::wstring m_path;
    HWND m_notify = nullptr;
};
