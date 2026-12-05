#include "pch.h"
#include "Recorder.h"
#include <cmath>

using namespace winrt;
using namespace winrt::Windows::Graphics;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;

namespace {
constexpr int kSlotCount = 6;               // encoder input surfaces in flight
constexpr UINT kMaxDim = 4096;              // H.264 hardware encoder limits
constexpr double kMaxArea = 4096.0 * 2304.0;
constexpr auto kCaptureFormat = DirectXPixelFormat::B8G8R8A8UIntNormalized;

void Check(HRESULT hr, const wchar_t* what)
{
    if (FAILED(hr)) throw hresult_error(hr, hstring(std::wstring(what) + L": " + util::HResultMessage(hr)));
}
} // namespace

// Invoked by Media Foundation when the encoder releases the last reference to a sample,
// which tells us the slot's texture can be reused.
struct Recorder::SlotCallback final : IMFAsyncCallback {
    std::atomic<bool>* busy = nullptr;
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFAsyncCallback)) { *ppv = this; return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }   // owned by Recorder::Slot
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(IMFAsyncResult*) override { busy->store(false, std::memory_order_release); return S_OK; }
};

struct Recorder::Slot {
    com_ptr<ID3D11Texture2D> tex;
    com_ptr<ID3D11VideoProcessorOutputView> view;
    std::atomic<bool> busy{false};
    SlotCallback cb;
};

Recorder::Recorder() = default;

Recorder::~Recorder()
{
    try { StopCapture(); } catch (...) {}
    m_writer = nullptr;      // releases every outstanding sample before the slots go away
    m_inputViews.clear();
    m_slots.clear();
    if (m_ctx) m_ctx->Flush(); // the device is shared: never ClearState() here
}

// One Direct3D device shared by all recordings: creating it costs ~150 ms, so it is created once
// (pre-warmed at app start) and only re-created if the GPU was reset or removed.
static std::mutex g_deviceLock;
static com_ptr<ID3D11Device> g_device;

static com_ptr<ID3D11Device> SharedDevice()
{
    std::lock_guard lk(g_deviceLock);
    if (g_device && g_device->GetDeviceRemovedReason() == S_OK) return g_device;
    g_device = nullptr;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    com_ptr<ID3D11Device> dev;
    Check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, ARRAYSIZE(levels),
                            D3D11_SDK_VERSION, dev.put(), nullptr, nullptr),
          L"Creating the Direct3D device");
    // Capture threads and encoders all use this device.
    dev.as<ID3D11Multithread>()->SetMultithreadProtected(TRUE);
    g_device = dev;
    return dev;
}

static bool CaptureSupported()
{
    static const bool supported = [] {
        try { return GraphicsCaptureSession::IsSupported(); } catch (...) { return false; }
    }();
    return supported;
}

void Recorder::WarmUp()
{
    try { SharedDevice(); } catch (...) {}
    CaptureSupported();
    // Load the hardware H.264 encoder once so its driver DLLs are resident for the first recording.
    MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, MFVideoFormat_NV12}, out{MFMediaType_Video, MFVideoFormat_H264};
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &in, &out, &acts, &count))) {
        if (count > 0) {
            com_ptr<IMFTransform> mft;
            if (SUCCEEDED(acts[0]->ActivateObject(IID_PPV_ARGS(mft.put())))) acts[0]->ShutdownObject();
        }
        for (UINT32 i = 0; i < count; ++i) acts[i]->Release();
        CoTaskMemFree(acts);
    }
}

void Recorder::CreateDevice()
{
    m_d3d = SharedDevice();
    m_d3d->GetImmediateContext(m_ctx.put());
    m_videoDevice = m_d3d.as<ID3D11VideoDevice>();
    m_videoCtx = m_ctx.as<ID3D11VideoContext>();

    com_ptr<::IInspectable> insp;
    Check(CreateDirect3D11DeviceFromDXGIDevice(m_d3d.as<IDXGIDevice>().get(), insp.put()), L"Wrapping the Direct3D device");
    m_winrtDevice = insp.as<IDirect3DDevice>();

    Check(MFCreateDXGIDeviceManager(&m_resetToken, m_dxgiManager.put()), L"Creating the DXGI device manager");
    Check(m_dxgiManager->ResetDevice(m_d3d.get(), m_resetToken), L"Binding the DXGI device manager");
}

void Recorder::CreateVideoProcessor()
{
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputFrameRate = {m_fps, 1};
    cd.InputWidth = std::max<UINT>(m_outW, static_cast<UINT>(m_poolSize.Width));
    cd.InputHeight = std::max<UINT>(m_outH, static_cast<UINT>(m_poolSize.Height));
    cd.OutputFrameRate = {m_fps, 1};
    cd.OutputWidth = m_outW;
    cd.OutputHeight = m_outH;
    cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    Check(m_videoDevice->CreateVideoProcessorEnumerator(&cd, m_vpEnum.put()), L"Creating the video processor");

    UINT support = 0;
    if (FAILED(m_vpEnum->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &support)) ||
        !(support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT))
        m_outFormat = DXGI_FORMAT_B8G8R8A8_UNORM; // let Media Foundation convert instead

    Check(m_videoDevice->CreateVideoProcessor(m_vpEnum.get(), 0, m_vp.put()), L"Creating the video processor");

    const bool yuv = m_outFormat == DXGI_FORMAT_NV12;
    if (auto vc1 = m_videoCtx.try_as<ID3D11VideoContext1>()) {
        vc1->VideoProcessorSetStreamColorSpace1(m_vp.get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        vc1->VideoProcessorSetOutputColorSpace1(m_vp.get(), yuv ? DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709
                                                                : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    } else {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE in{};
        in.YCbCr_Matrix = 1;
        in.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE out{};
        out.YCbCr_Matrix = 1;
        out.Nominal_Range = yuv ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235 : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        m_videoCtx->VideoProcessorSetStreamColorSpace(m_vp.get(), 0, &in);
        m_videoCtx->VideoProcessorSetOutputColorSpace(m_vp.get(), &out);
    }
    m_videoCtx->VideoProcessorSetStreamFrameFormat(m_vp.get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    m_videoCtx->VideoProcessorSetStreamAutoProcessingMode(m_vp.get(), 0, FALSE);
    D3D11_VIDEO_COLOR black{};
    black.RGBA = {0.0f, 0.0f, 0.0f, 1.0f};
    m_videoCtx->VideoProcessorSetOutputBackgroundColor(m_vp.get(), FALSE, &black);
}

void Recorder::CreateSlots()
{
    D3D11_TEXTURE2D_DESC d{};
    d.Width = m_outW;
    d.Height = m_outH;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = m_outFormat;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET;

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov{};
    ov.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;

    for (int i = 0; i < kSlotCount; ++i) {
        auto s = std::make_unique<Slot>();
        s->cb.busy = &s->busy;
        Check(m_d3d->CreateTexture2D(&d, nullptr, s->tex.put()), L"Allocating encoder surfaces");
        Check(m_videoDevice->CreateVideoProcessorOutputView(s->tex.get(), m_vpEnum.get(), &ov, s->view.put()),
              L"Creating video processor output view");
        m_slots.push_back(std::move(s));
    }
}

void Recorder::CreateWriter(bool hardware)
{
    m_writer = nullptr;
    com_ptr<IMFAttributes> attrs;
    Check(MFCreateAttributes(attrs.put(), 4), L"MFCreateAttributes");
    attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
    attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE); // never block the capture thread; slots bound memory
    if (hardware) {
        attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        attrs->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, m_dxgiManager.get());
    }
    Check(MFCreateSinkWriterFromURL(m_path.c_str(), nullptr, attrs.get(), m_writer.put()), L"Creating the MP4 file");

    const bool yuv = m_outFormat == DXGI_FORMAT_NV12;
    const UINT32 bitrate = static_cast<UINT32>(std::clamp(m_outW * double(m_outH) * m_fps * 0.10, 2e6, 60e6));

    auto common = [&](IMFMediaType* t) {
        t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(t, MF_MT_FRAME_SIZE, m_outW, m_outH);
        MFSetAttributeRatio(t, MF_MT_FRAME_RATE, m_fps, 1);
        MFSetAttributeRatio(t, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    };
    auto bt709 = [](IMFMediaType* t) {
        t->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        t->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        t->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    };

    com_ptr<IMFMediaType> out;
    Check(MFCreateMediaType(out.put()), L"MFCreateMediaType");
    common(out.get());
    bt709(out.get());
    out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    out->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
    out->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    Check(m_writer->AddStream(out.get(), &m_stream), L"Configuring the H.264 stream");

    com_ptr<IMFMediaType> in;
    Check(MFCreateMediaType(in.put()), L"MFCreateMediaType");
    common(in.get());
    if (yuv) bt709(in.get());
    in->SetGUID(MF_MT_SUBTYPE, yuv ? MFVideoFormat_NV12 : MFVideoFormat_RGB32);
    Check(m_writer->SetInputMediaType(m_stream, in.get(), nullptr), L"Configuring the encoder input");

    // Best-effort encoder tuning: VBR suits screen content, 2 s GOP keeps files seekable.
    com_ptr<ICodecAPI> codec;
    if (SUCCEEDED(m_writer->GetServiceForStream(m_stream, GUID_NULL, IID_PPV_ARGS(codec.put()))) && codec) {
        VARIANT v{};
        v.vt = VT_UI4;
        v.ulVal = eAVEncCommonRateControlMode_UnconstrainedVBR;
        codec->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
        v.ulVal = bitrate;
        codec->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
        v.ulVal = m_fps * 2;
        codec->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);
    }

    Check(m_writer->BeginWriting(), L"Starting the encoder");
}

void Recorder::CreateItem(const CaptureTarget& target)
{
    auto interop = get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
    GraphicsCaptureItem item{nullptr};
    if (target.hwnd)
        Check(interop->CreateForWindow(target.hwnd, guid_of<IGraphicsCaptureItem>(), put_abi(item)), L"Capturing the window");
    else
        Check(interop->CreateForMonitor(target.monitor, guid_of<IGraphicsCaptureItem>(), put_abi(item)), L"Capturing the display");
    m_item = item;
}

void Recorder::Start(const CaptureTarget& target, const std::wstring& path, HWND notifyWnd)
{
    m_path = path;
    m_notify = notifyWnd;

    if (!CaptureSupported())
        throw hresult_error(E_NOTIMPL, L"Screen capture is not supported on this version of Windows.");

    // Size the output from the selected rectangle so the encoder can be set up while the capture
    // item is being created (both take ~70-100 ms). The video processor absorbs any small mismatch.
    SizeInt32 initial{target.rect.right - target.rect.left, target.rect.bottom - target.rect.top};
    if (initial.Width <= 0 || initial.Height <= 0) {
        CreateItem(target);
        initial = m_item.Size();
    }
    if (initial.Width <= 0 || initial.Height <= 0)
        throw hresult_error(E_INVALIDARG, L"The selected window has no visible content.");
    m_poolSize = initial;

    // Output size: native resolution, scaled down only if the encoder can't handle it. Even dimensions for NV12.
    const double w = initial.Width, h = initial.Height;
    const double scale = std::min({1.0, kMaxDim / w, kMaxDim / h, std::sqrt(kMaxArea / (w * h))});
    m_outW = std::max<UINT>(64, static_cast<UINT>(w * scale) & ~1u);
    m_outH = std::max<UINT>(64, static_cast<UINT>(h * scale) & ~1u);

    CreateDevice();
    CreateVideoProcessor();
    CreateSlots();

    std::exception_ptr writerError;
    std::thread writerThread([&] {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        try {
            try {
                CreateWriter(true);
                m_hwEncoder = true;
            } catch (...) {
                m_writer = nullptr;
                DeleteFileW(m_path.c_str());
                CreateWriter(false); // software encoder fallback
                m_hwEncoder = false;
            }
        } catch (...) {
            writerError = std::current_exception();
        }
        winrt::uninit_apartment();
    });
    try {
        if (!m_item) CreateItem(target);
    } catch (...) {
        writerThread.join();
        throw;
    }
    writerThread.join();
    if (writerError) std::rethrow_exception(writerError);

    const SizeInt32 itemSize = m_item.Size();
    if (itemSize.Width > 0 && itemSize.Height > 0) m_poolSize = itemSize;

    m_pool = Direct3D11CaptureFramePool::CreateFreeThreaded(m_winrtDevice, kCaptureFormat, 2, m_poolSize);
    m_session = m_pool.CreateCaptureSession(m_item);
    m_session.IsCursorCaptureEnabled(true);
    using winrt::Windows::Foundation::Metadata::ApiInformation;
    if (target.hwnd && ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IncludeSecondaryWindows"))
        m_session.IncludeSecondaryWindows(true); // menus, dialogs and popups owned by the window

    m_frameToken = m_pool.FrameArrived({this, &Recorder::OnFrameArrived});
    m_closedToken = m_item.Closed([hwnd = m_notify](auto&&, auto&&) { PostMessageW(hwnd, WM_APP_CAPTURE_LOST, 0, 0); });

    {
        std::lock_guard lk(m_lock);
        m_running = true;
    }
    m_startQpc = util::QpcNow100ns();
    m_session.StartCapture();
}

ID3D11VideoProcessorInputView* Recorder::InputViewFor(ID3D11Texture2D* tex)
{
    for (auto& [t, v] : m_inputViews)
        if (t == tex) return v.get();
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv{};
    iv.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    com_ptr<ID3D11VideoProcessorInputView> view;
    if (FAILED(m_videoDevice->CreateVideoProcessorInputView(tex, m_vpEnum.get(), &iv, view.put())))
        return nullptr;
    if (m_inputViews.size() >= 8) m_inputViews.erase(m_inputViews.begin());
    m_inputViews.emplace_back(tex, view); // the view keeps the texture alive, so the raw key stays valid
    return view.get();
}

bool Recorder::BlitToSlot(ID3D11Texture2D* src, UINT cw, UINT ch, int slot)
{
    D3D11_TEXTURE2D_DESC sd;
    src->GetDesc(&sd);
    cw = std::min(cw, sd.Width);
    ch = std::min(ch, sd.Height);
    if (!cw || !ch) return false;

    ID3D11Texture2D* input = src;
    if (m_useStaging) {
        // Fallback for drivers that can't use capture textures as video processor input.
        D3D11_TEXTURE2D_DESC cur{};
        if (m_staging) m_staging->GetDesc(&cur);
        if (!m_staging || cur.Width < sd.Width || cur.Height < sd.Height) {
            m_inputViews.clear();
            m_staging = nullptr;
            D3D11_TEXTURE2D_DESC d = sd;
            d.Width = std::max(sd.Width, cur.Width);
            d.Height = std::max(sd.Height, cur.Height);
            d.MipLevels = 1; d.ArraySize = 1; d.SampleDesc = {1, 0};
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            d.CPUAccessFlags = 0; d.MiscFlags = 0;
            if (FAILED(m_d3d->CreateTexture2D(&d, nullptr, m_staging.put()))) return false;
        }
        const D3D11_BOX box{0, 0, 0, cw, ch, 1};
        m_ctx->CopySubresourceRegion(m_staging.get(), 0, 0, 0, 0, src, 0, &box);
        input = m_staging.get();
    }

    auto view = InputViewFor(input);
    if (!view) {
        if (m_useStaging) return false;
        m_useStaging = true;
        return BlitToSlot(src, cw, ch, slot);
    }

    // Native size, centered; scaled down (aspect preserved) only if larger than the output.
    const double s = std::min({1.0, double(m_outW) / cw, double(m_outH) / ch});
    const LONG dw = std::max<LONG>(2, static_cast<LONG>(std::lround(cw * s)));
    const LONG dh = std::max<LONG>(2, static_cast<LONG>(std::lround(ch * s)));
    const LONG dx = ((static_cast<LONG>(m_outW) - dw) / 2) & ~1L;
    const LONG dy = ((static_cast<LONG>(m_outH) - dh) / 2) & ~1L;
    const RECT srcRect{0, 0, static_cast<LONG>(cw), static_cast<LONG>(ch)};
    const RECT dstRect{dx, dy, dx + dw, dy + dh};
    m_videoCtx->VideoProcessorSetStreamSourceRect(m_vp.get(), 0, TRUE, &srcRect);
    m_videoCtx->VideoProcessorSetStreamDestRect(m_vp.get(), 0, TRUE, &dstRect);

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = view;
    return SUCCEEDED(m_videoCtx->VideoProcessorBlt(m_vp.get(), m_slots[slot]->view.get(), 0, 1, &stream));
}

int Recorder::AcquireSlot()
{
    for (int i = 0; i < static_cast<int>(m_slots.size()); ++i) {
        bool expected = false;
        if (i != m_lastSlot && m_slots[i]->busy.compare_exchange_strong(expected, true)) return i;
    }
    return -1; // encoder is behind: drop this frame rather than stall
}

void Recorder::WriteSlot(int slot, int64_t time)
{
    Slot& s = *m_slots[slot];
    com_ptr<IMFMediaBuffer> buffer;
    com_ptr<IMFTrackedSample> tracked;
    HRESULT hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), s.tex.get(), 0, FALSE, buffer.put());
    if (SUCCEEDED(hr)) {
        DWORD len = 0;
        if (auto b2 = buffer.try_as<IMF2DBuffer>(); b2 && SUCCEEDED(b2->GetContiguousLength(&len)))
            buffer->SetCurrentLength(len);
        hr = MFCreateTrackedSample(tracked.put());
    }
    if (FAILED(hr)) { s.busy = false; return; }

    auto sample = tracked.as<IMFSample>();
    sample->AddBuffer(buffer.get());
    sample->SetSampleTime(time);
    sample->SetSampleDuration(m_frameInterval);
    tracked->SetAllocator(&s.cb, nullptr); // from here on, s.busy is cleared when MF releases the sample
    buffer = nullptr;
    if (SUCCEEDED(m_writer->WriteSample(m_stream, sample.get()))) {
        m_lastSlot = slot;
        m_lastWritten = time;
        ++m_frames;
    }
}

void Recorder::OnFrameArrived(Direct3D11CaptureFramePool const& pool, winrt::Windows::Foundation::IInspectable const&)
{
    try {
        auto frame = pool.TryGetNextFrame();
        if (!frame) return;

        std::lock_guard lk(m_lock);
        if (!m_running) return;

        const int64_t t = frame.SystemRelativeTime().count();
        if (m_firstTime < 0) m_firstTime = t;
        const int64_t rel = t - m_firstTime;
        const SizeInt32 size = frame.ContentSize();

        // Cap at m_fps: at most one frame per 1/fps bucket (handles 120/144 Hz displays).
        const bool due = m_lastWritten < 0 ||
                         (rel - m_lastWritten >= m_frameInterval / 2 && rel / m_frameInterval != m_lastWritten / m_frameInterval);
        if (due && size.Width > 0 && size.Height > 0) {
            const int slot = AcquireSlot();
            if (slot >= 0) {
                com_ptr<ID3D11Texture2D> tex;
                frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>()
                    ->GetInterface(__uuidof(ID3D11Texture2D), tex.put_void());
                if (tex && BlitToSlot(tex.get(), size.Width, size.Height, slot))
                    WriteSlot(slot, rel);
                else
                    m_slots[slot]->busy = false;
            }
        }

        frame.Close();
        if (size.Width > 0 && size.Height > 0 && (size.Width != m_poolSize.Width || size.Height != m_poolSize.Height)) {
            m_poolSize = size;
            m_inputViews.clear();
            m_pool.Recreate(m_winrtDevice, kCaptureFormat, 2, size);
        }
    } catch (...) {
        // Never let an exception escape into the capture thread.
    }
}

void Recorder::StopCapture()
{
    {
        std::lock_guard lk(m_lock);
        if (!m_running) return;
        m_running = false;
        m_stopQpc = util::QpcNow100ns();
    }
    if (m_pool) { m_pool.FrameArrived(m_frameToken); }
    if (m_item) { m_item.Closed(m_closedToken); }
    if (m_session) { m_session.Close(); m_session = nullptr; }
    if (m_pool) { m_pool.Close(); m_pool = nullptr; }
}

SaveResult Recorder::Finalize()
{
    SaveResult r;
    r.path = m_path;
    StopCapture();
    if (!m_writer) { r.error = L"Recording was not started."; return r; }

    std::lock_guard lk(m_lock);
    if (m_frames == 0) {
        m_writer = nullptr;
        DeleteFileW(m_path.c_str());
        r.error = L"No frames were captured.";
        return r;
    }

    // Repeat the last frame at the stop time so the video lasts as long as the recording,
    // even if the screen was static at the end (capture only delivers frames on change).
    const int64_t stopRel = m_stopQpc - m_firstTime;
    if (m_lastSlot >= 0 && stopRel > m_lastWritten + m_frameInterval) {
        int slot = -1;
        for (int tries = 0; tries < 50 && (slot = AcquireSlot()) < 0; ++tries) Sleep(10);
        if (slot >= 0) {
            m_ctx->CopyResource(m_slots[slot]->tex.get(), m_slots[m_lastSlot]->tex.get());
            WriteSlot(slot, stopRel);
        }
    }

    const HRESULT hr = m_writer->Finalize();
    m_writer = nullptr;
    r.seconds = m_lastWritten / 1e7;
    if (FAILED(hr)) {
        r.error = L"Could not finish writing the video: " + util::HResultMessage(hr);
        return r;
    }
    r.ok = true;
    return r;
}

double Recorder::ElapsedSeconds() const
{
    if (!m_startQpc) return 0;
    const int64_t end = m_stopQpc ? m_stopQpc.load() : util::QpcNow100ns();
    return (end - m_startQpc) / 1e7;
}
