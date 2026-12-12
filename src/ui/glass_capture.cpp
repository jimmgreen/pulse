// glass_capture.cpp — see glass_capture.h. Windows.Graphics.Capture per monitor;
// the window removes itself with the session's exclusion list, so it never
// appears in its own backdrop and stays visible to every screenshot.
#include "glass_capture.h"
#include "ui_compositor.h"
#include "../common/os_version.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>
#include <winrt/Windows.UI.h>
#include <Windows.Graphics.Capture.Interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <d2d1effects.h>
#include <d3d11.h>

#pragma comment(lib, "runtimeobject.lib")
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace pulse::ui {
namespace {

using namespace winrt::Windows::Graphics::Capture;
using winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice;
using winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface;

constexpr GUID kGaussianBlurClsid = { 0x1feb6d69, 0x2fe6, 0x4ac9,
    { 0x8c, 0x58, 0x1d, 0x7f, 0x93, 0xe7, 0xa6, 0xa5 } };

// Windows.Graphics.Capture.IDisplayGraphicsCaptureSession (24H2): the capture
// session's own exclusion list. Unlike WDA_EXCLUDEFROMCAPTURE it only hides the
// window from THIS capture; screenshots and recordings keep seeing it.
struct __declspec(uuid("bb91f61b-218a-587d-8580-2701a74c0525"))
IDisplayGraphicsCaptureSessionEx : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE SetWindowExclusionList(IInspectable* windows, UINT64* iteration) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetWindowExclusionList(IInspectable** windows) = 0;
};

// Windows.Graphics.Capture.IDirect3D11CaptureFrame3: a frame rendered after the
// exclusion list took effect carries that list's iteration; older frames still
// contain this window and are dropped.
struct __declspec(uuid("71616dc8-fea5-5741-a3d8-591acc39a9ee"))
IDirect3D11CaptureFrame3Ex : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_ConfigurationIteration(UINT64* iteration) = 0;
};

uint32_t NowMs() noexcept { return static_cast<uint32_t>(GetTickCount64() & 0xFFFFFFFFu); }

// The WinRT surface/dxgi bridge (the C++/WinRT build has no __cplusplus_winrt
// helper): QI for IDirect3DDxgiInterfaceAccess, then ask it for the DXGI object.
template <typename T>
HRESULT GetDxgiInterface(IInspectable* object, T** out) {
    using namespace Windows::Graphics::DirectX::Direct3D11;
    if (!object || !out) return E_POINTER;
    winrt::com_ptr<IDirect3DDxgiInterfaceAccess> access;
    HRESULT hr = object->QueryInterface(__uuidof(IDirect3DDxgiInterfaceAccess), access.put_void());
    if (FAILED(hr)) return hr;
    return access->GetInterface(__uuidof(T), reinterpret_cast<void**>(out));
}

// Temporary diagnostics: writes beside the app's other logs.
void GlassLog(const char* fmt, ...) noexcept {
    wchar_t dir[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH) == 0) return;
    std::wstring path = std::wstring(dir) + L"\\Pulse\\glass.log";
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"a") != 0 || !f) return;
    va_list args;
    va_start(args, fmt);
    vfprintf(f, fmt, args);
    va_end(args);
    fputc('\n', f);
    fclose(f);
}

struct TargetGuard {
    ID2D1DeviceContext* dc = nullptr;
    ComPtr<ID2D1Image> previous;
    D2D1_MATRIX_3X2_F transform{};
    bool active = false;
    explicit TargetGuard(ID2D1DeviceContext* d) : dc(d) {
        if (!dc) return;
        dc->GetTarget(&previous);
        dc->GetTransform(&transform);
        active = true;
    }
    ~TargetGuard() { Restore(); }
    TargetGuard(const TargetGuard&) = delete;
    TargetGuard& operator=(const TargetGuard&) = delete;
    void Restore() {
        if (!active || !dc) return;
        dc->SetTarget(previous.get());
        dc->SetTransform(transform);
        active = false;
    }
};

bool CreateBakeBitmap(ID2D1DeviceContext* dc, UINT w, UINT h, ID2D1Bitmap1** out) {
    D2D1_BITMAP_PROPERTIES1 props{};
    props.pixelFormat = { DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED };
    props.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET;
    props.dpiX = 96.0f;
    props.dpiY = 96.0f;
    return SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0, props, out));
}

}  // namespace

struct GlassCapture::Impl {
    std::mutex mu;
    HWND hwnd = nullptr;
    HMONITOR monitor = nullptr;
    ID3D11Device* device = nullptr;
    Direct3D11CaptureFramePool pool{ nullptr };
    GraphicsCaptureSession session{ nullptr };
    winrt::event_token frameToken{};
    UINT64 exclusionIteration = 0;
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame pending{ nullptr };
    bool hasPending = false;
    uint32_t lastInvalidateMs = 0;
    uint32_t nextStartAttemptMs = 0;

    // Mirror of the newest frame, and the D2D view of it.
    ComPtr<ID3D11Texture2D> mirror;
    ComPtr<ID2D1Bitmap1> mirrorBitmap;
    ID2D1DeviceContext* mirrorDc = nullptr;
    UINT mirrorW = 0;
    UINT mirrorH = 0;

    // Blurred + tinted result, kept until frame/size/theme change.
    ComPtr<ID2D1Bitmap1> baked;
    ID2D1DeviceContext* bakedDc = nullptr;
    UINT bakedW = 0;
    UINT bakedH = 0;
    uint64_t bakedSerial = 0;
    bool bakedDark = false;
    bool hasContent = false;
    bool loggedPullFailure = false;
    uint64_t serial = 0;
};

GlassCapture::GlassCapture() : impl_(std::make_unique<Impl>()) {}
GlassCapture::~GlassCapture() { Shutdown(); }

bool GlassCapture::Available() {
    static const bool available = [] {
        if (pulse::os::TrueWindowsBuild() < 26100) return false;
        try {
            const auto capability =
                winrt::Windows::Security::Authorization::AppCapabilityAccess::AppCapability::Create(
                    L"graphicsCaptureWithoutBorder");
            return capability.CheckAccess() ==
                winrt::Windows::Security::Authorization::AppCapabilityAccess::AppCapabilityAccessStatus::Allowed;
        } catch (...) {
            return false;
        }
    }();
    return available;
}

void GlassCapture::Shutdown() {
    if (!impl_) return;
    Impl& s = *impl_;
    std::lock_guard lock(s.mu);
    StopSession(s);
    s.mirror.reset();
    s.mirrorBitmap.reset();
    s.baked.reset();
    s.hasContent = false;
    s.hwnd = nullptr;
    s.monitor = nullptr;
    s.device = nullptr;
}

bool GlassCapture::StartSession(Impl& s, ID3D11Device* device, HMONITOR monitor) {
    // Caller holds s.mu.
    try {
        IDirect3DDevice rtDevice{ nullptr };
        {
            ComPtr<IDXGIDevice> dxgi;
            HRESULT dxgi_hr = device->QueryInterface(__uuidof(IDXGIDevice),
                                              reinterpret_cast<void**>(&dxgi.p));
            if (FAILED(dxgi_hr)) { GlassLog("dxgi QI hr=0x%08X", (unsigned)dxgi_hr); return false; }
            HRESULT dev_hr = CreateDirect3D11DeviceFromDXGIDevice(
                    dxgi.get(), reinterpret_cast<IInspectable**>(winrt::put_abi(rtDevice)));
            if (FAILED(dev_hr)) { GlassLog("CreateDirect3D11Device hr=0x%08X", (unsigned)dev_hr); return false; }
        }
        auto interop = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        GraphicsCaptureItem item{ nullptr };
        HRESULT item_hr = interop->CreateForMonitor(monitor, winrt::guid_of<GraphicsCaptureItem>(),
                                                    winrt::put_abi(item));
        if (FAILED(item_hr)) { GlassLog("CreateForMonitor hr=0x%08X", (unsigned)item_hr); return false; }
        const auto size = item.Size();
        if (size.Width <= 0 || size.Height <= 0) { GlassLog("bad item size %dx%d", size.Width, size.Height); return false; }

        s.pool = Direct3D11CaptureFramePool::CreateFreeThreaded(
            rtDevice, winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            2, size);
        s.session = s.pool.CreateCaptureSession(item);
        try { s.session.IsCursorCaptureEnabled(false); } catch (...) { GlassLog("cursor capture threw"); }
        try { s.session.IsBorderRequired(false); } catch (winrt::hresult_error const& e) { GlassLog("borderless hr=0x%08X", (unsigned)e.code().value); }  // graphicsCaptureWithoutBorder: Available() checked it

        {
            winrt::com_ptr<IDisplayGraphicsCaptureSessionEx> displaySession;
            if (FAILED(reinterpret_cast<IInspectable*>(winrt::get_abi(s.session))->QueryInterface(
                    __uuidof(IDisplayGraphicsCaptureSessionEx), displaySession.put_void()))) {
                GlassLog("no exclusion-list interface");
                StopSession(s);
                return false;
            }
            std::vector<winrt::Windows::UI::WindowId> ids{
                winrt::Windows::UI::WindowId{ static_cast<uint64_t>(
                    reinterpret_cast<uintptr_t>(s.hwnd)) } };
            auto vector = winrt::single_threaded_vector<winrt::Windows::UI::WindowId>(std::move(ids));
            auto iterable = vector.as<winrt::Windows::Foundation::Collections::IIterable<
                winrt::Windows::UI::WindowId>>();
            UINT64 iteration = 0;
            if (FAILED(displaySession->SetWindowExclusionList(
                    reinterpret_cast<IInspectable*>(winrt::get_abi(iterable)), &iteration)) || iteration == 0) {
                GlassLog("SetWindowExclusionList failed");
                StopSession(s);
                return false;
            }
            s.exclusionIteration = iteration;
        }

        Impl* state = &s;
        s.frameToken = s.pool.FrameArrived(
            [state](Direct3D11CaptureFramePool const& sender,
                    winrt::Windows::Foundation::IInspectable const&) {
                std::lock_guard lock(state->mu);
                if (!state->session) return;  // stopped from the UI thread meanwhile
                Direct3D11CaptureFrame frame{ nullptr };
                try { frame = sender.TryGetNextFrame(); } catch (...) { return; }
                if (!frame) return;
                winrt::com_ptr<IDirect3D11CaptureFrame3Ex> frame3;
                if (SUCCEEDED(reinterpret_cast<IInspectable*>(winrt::get_abi(frame))->QueryInterface(
                        __uuidof(IDirect3D11CaptureFrame3Ex), frame3.put_void()))) {
                    UINT64 iteration = 0;
                    if (SUCCEEDED(frame3->get_ConfigurationIteration(&iteration)) &&
                        iteration < state->exclusionIteration) {
                        try { frame.Close(); } catch (...) {}
                        return;
                    }
                }
                if (state->hwnd && (!IsWindowVisible(state->hwnd) || IsIconic(state->hwnd))) {
                    try { frame.Close(); } catch (...) {}
                    return;
                }
                if (state->pending) {
                    try { state->pending.Close(); } catch (...) {}
                }
                state->pending = frame;
                state->hasPending = true;
                const uint32_t now = NowMs();
                if (state->hwnd && now - state->lastInvalidateMs >= 33) {
                    state->lastInvalidateMs = now;
                    InvalidateRect(state->hwnd, nullptr, FALSE);
                }
            });
        s.session.StartCapture();
        GlassLog("session started %dx%d iteration=%llu", size.Width, size.Height, (unsigned long long)s.exclusionIteration);
        return true;
    } catch (winrt::hresult_error const& e) {
        GlassLog("start threw hr=0x%08X", (unsigned)e.code().value);
        StopSession(s);
        return false;
    } catch (...) {
        GlassLog("start threw unknown");
        StopSession(s);
        return false;
    }
}

void GlassCapture::StopSession(Impl& s) {
    // Caller holds s.mu.
    if (s.pending) {
        try { s.pending.Close(); } catch (...) {}
        s.pending = nullptr;
        s.hasPending = false;
    }
    if (s.pool) {
        try { s.pool.FrameArrived(s.frameToken); } catch (...) {}
    }
    if (s.session) {
        try { s.session.Close(); } catch (...) {}
    }
    s.session = nullptr;
    s.pool = nullptr;
}

bool GlassCapture::Draw(ID2D1DeviceContext* dc, const D2D1_RECT_F& dest, HWND hwnd,
                        ID3D11Device* device, bool dark, float scale) {
    if (!dc || !hwnd || !device || failed_ || !Available()) return false;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;
    Impl& s = *impl_;
    s.hwnd = hwnd;
    s.device = device;
    const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    const UINT destW = static_cast<UINT>(std::max(2.0f, dest.right - dest.left));
    const UINT destH = static_cast<UINT>(std::max(2.0f, dest.bottom - dest.top));

    try {
        {
            std::lock_guard lock(s.mu);
            if (!s.session && !s.monitor && static_cast<int32_t>(NowMs() - s.nextStartAttemptMs) < 0) return false;
            if (!s.session || s.monitor != monitor) {
                StopSession(s);
                s.monitor = monitor;
                if (!StartSession(s, device, monitor)) {
                    // One failure is not permanent; retry after a pause rather
                    // than creating a session on every frame.
                    s.monitor = nullptr;
                    s.nextStartAttemptMs = NowMs() + 5000;
                    return false;
                }
            }
            // Pull the newest frame into the mirror on this thread: the D3D
            // immediate context must not be used from the pool's callback.
            if (s.hasPending && s.pending) {
                IDirect3DSurface surface{ nullptr };
                try { surface = s.pending.Surface(); } catch (...) { surface = nullptr; }
                ComPtr<ID3D11Texture2D> frameTexture;
                HRESULT qi_hr = E_POINTER;
                if (surface) {
                    qi_hr = GetDxgiInterface(
                        reinterpret_cast<IInspectable*>(winrt::get_abi(surface)), &frameTexture.p);
                }
                if (FAILED(qi_hr) && !s.loggedPullFailure) {
                    s.loggedPullFailure = true;
                    GlassLog("pull failed hr=0x%08X", (unsigned)qi_hr);
                }
                if (surface && SUCCEEDED(qi_hr) && frameTexture.get()) {
                    D3D11_TEXTURE2D_DESC surfaceDesc{};
                    frameTexture->GetDesc(&surfaceDesc);
                    if (surfaceDesc.Width > 0) {
                        if (!s.mirror.get() || s.mirrorW != surfaceDesc.Width ||
                            s.mirrorH != surfaceDesc.Height) {
                            D3D11_TEXTURE2D_DESC desc{};
                            desc.Width = surfaceDesc.Width;
                            desc.Height = surfaceDesc.Height;
                            desc.MipLevels = 1;
                            desc.ArraySize = 1;
                            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                            desc.SampleDesc.Count = 1;
                            desc.Usage = D3D11_USAGE_DEFAULT;
                            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                            ComPtr<ID3D11Texture2D> created;
                            if (SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &created.p))) {
                                s.mirror = std::move(created);
                                s.mirrorW = desc.Width;
                                s.mirrorH = desc.Height;
                                s.mirrorBitmap.reset();
                                s.baked.reset();
                            }
                        }
                        {
                            ComPtr<ID3D11DeviceContext> context;
                            device->GetImmediateContext(&context.p);
                            if (context.get() && s.mirror.get()) {
                                context->CopyResource(s.mirror.get(), frameTexture.get());
                                ++s.serial;
                                s.hasContent = true;
                            }
                        }
                    }
                }
                try { s.pending.Close(); } catch (...) {}
                s.pending = nullptr;
                s.hasPending = false;
            }
            if (!s.hasContent || !s.mirror.get()) { static int once = 0; if (once++ == 0) GlassLog("no frame yet"); return false; }

            if (!s.mirrorBitmap.get() || s.mirrorDc != dc) {
                winrt::com_ptr<IDXGISurface> mirrorSurface;
                if (FAILED(s.mirror->QueryInterface(__uuidof(IDXGISurface),
                                                    mirrorSurface.put_void()))) {
                    static int mf = 0; if (mf++ == 0) GlassLog("mirror QI failed");
                    return false;
                }
                D2D1_BITMAP_PROPERTIES1 props{};
                // A captured desktop has no alpha: its BGRA alpha channel is 0.
                // Reading it as premultiplied would make the whole backdrop
                // see-through (a dark tint over the real desktop), so the channel
                // is ignored and the picture is opaque.
                props.pixelFormat = { DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE };
                props.bitmapOptions = D2D1_BITMAP_OPTIONS_NONE;
                props.dpiX = 96.0f;
                props.dpiY = 96.0f;
                ComPtr<ID2D1Bitmap1> bitmap;
                if (FAILED(dc->CreateBitmapFromDxgiSurface(mirrorSurface.get(), &props, &bitmap.p))) {
                    static int mf2 = 0; if (mf2++ == 0) GlassLog("mirror bitmap failed");
                    return false;
                }
                s.mirrorBitmap = std::move(bitmap);
                s.mirrorDc = dc;
                s.baked.reset();
            }
        }

        // The window's client area in the display's pixels.
        RECT client{};
        POINT origin{ 0, 0 };
        if (!GetClientRect(hwnd, &client) || !ClientToScreen(hwnd, &origin)) return false;
        MONITORINFO monitorInfo{ sizeof(monitorInfo) };
        if (!GetMonitorInfoW(monitor, &monitorInfo)) return false;
        const float mw = static_cast<float>(monitorInfo.rcMonitor.right - monitorInfo.rcMonitor.left);
        const float mh = static_cast<float>(monitorInfo.rcMonitor.bottom - monitorInfo.rcMonitor.top);
        if (mw <= 0.0f || mh <= 0.0f) return false;
        const float scaleX = static_cast<float>(s.mirrorW) / mw;
        const float scaleY = static_cast<float>(s.mirrorH) / mh;
        D2D1_RECT_F src = D2D1::RectF(
            (static_cast<float>(origin.x) - static_cast<float>(monitorInfo.rcMonitor.left)) * scaleX,
            (static_cast<float>(origin.y) - static_cast<float>(monitorInfo.rcMonitor.top)) * scaleY,
            (static_cast<float>(origin.x) + static_cast<float>(client.right) -
             static_cast<float>(monitorInfo.rcMonitor.left)) * scaleX,
            (static_cast<float>(origin.y) + static_cast<float>(client.bottom) -
             static_cast<float>(monitorInfo.rcMonitor.top)) * scaleY);
        src.left = std::clamp(src.left, 0.0f, static_cast<float>(s.mirrorW));
        src.top = std::clamp(src.top, 0.0f, static_cast<float>(s.mirrorH));
        src.right = std::clamp(src.right, 0.0f, static_cast<float>(s.mirrorW));
        src.bottom = std::clamp(src.bottom, 0.0f, static_cast<float>(s.mirrorH));
        if (src.right - src.left < 1.0f || src.bottom - src.top < 1.0f) {
            static int badOnce = 0;
            if (badOnce++ == 0) GlassLog("src empty %.1f,%.1f,%.1f,%.1f mirror=%ux%u", src.left, src.top, src.right, src.bottom, s.mirrorW, s.mirrorH);
            return false;
        }

        std::lock_guard lock(s.mu);
        if (!s.baked.get() || s.bakedDc != dc || s.bakedW != destW || s.bakedH != destH ||
            s.bakedSerial != s.serial || s.bakedDark != dark) {
            ComPtr<ID2D1CommandList> crop;
            if (FAILED(dc->CreateCommandList(&crop.p))) return false;
            {
                TargetGuard guard(dc);
                dc->SetTarget(crop.get());
                dc->SetTransform(D2D1::Matrix3x2F::Identity());
                dc->Clear(D2D1::ColorF(0, 0.0f));
                dc->DrawBitmap(s.mirrorBitmap.get(),
                               D2D1::RectF(0.0f, 0.0f, static_cast<float>(destW),
                                           static_cast<float>(destH)),
                               1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &src);
            }
            if (FAILED(crop->Close())) return false;

            ComPtr<ID2D1Effect> blur;
            if (FAILED(dc->CreateEffect(kGaussianBlurClsid, &blur.p))) return false;
            blur->SetInput(0, crop.get());
            blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 42.0f * scale);
            blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);

            ComPtr<ID2D1Bitmap1> baked;
            if (!CreateBakeBitmap(dc, destW, destH, &baked.p)) {
                static int bf = 0; if (bf++ == 0) GlassLog("bake alloc failed %ux%u", destW, destH);
                return false;
            }
            {
                TargetGuard guard(dc);
                dc->SetTarget(baked.get());
                dc->SetTransform(D2D1::Matrix3x2F::Identity());
                dc->Clear(D2D1::ColorF(0, 0.0f));
                ComPtr<ID2D1Image> blurred;
                blur->GetOutput(&blurred.p);
                if (blurred.get()) {
                    dc->DrawImage(blurred.get(), D2D1::Point2F(0.0f, 0.0f));
                }
                ComPtr<ID2D1SolidColorBrush> tint;
                const D2D1_COLOR_F color =
                    dark ? D2D1::ColorF(0x121212, 0.42f) : D2D1::ColorF(0xF2F2F2, 0.42f);
                if (SUCCEEDED(dc->CreateSolidColorBrush(color, &tint.p))) {
                    dc->FillRectangle(
                        D2D1::RectF(0.0f, 0.0f, static_cast<float>(destW),
                                    static_cast<float>(destH)),
                        tint.get());
                }
            }
            s.baked = std::move(baked);
            s.bakedDc = dc;
            s.bakedW = destW;
            s.bakedH = destH;
            s.bakedSerial = s.serial;
            s.bakedDark = dark;
        }
        if (!s.baked.get()) return false;
        static int drewOnce = 0;
        if (drewOnce++ == 0) GlassLog("drew glass %ux%u serial=%llu", destW, destH, (unsigned long long)s.serial);
        dc->DrawBitmap(s.baked.get(), dest, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        return true;
    } catch (winrt::hresult_error const& e) {
        GlassLog("draw threw hr=0x%08X", (unsigned)e.code().value);
        return false;
    } catch (...) {
        return false;
    }
}

}  // namespace pulse::ui
