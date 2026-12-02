#include "window_underlay_source.h"
#include "../common/os_version.h"
#include <d2d1_1.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <atomic>
#include <chrono>
#include "../../extensions/desktop/host/render/text_contrast.h"

namespace pulse::ui {
namespace {
namespace wc = winrt::Windows::Graphics::Capture;
namespace dx = winrt::Windows::Graphics::DirectX;
using Microsoft::WRL::ComPtr;
using ::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;
struct Candidate {
    HWND hwnd{};
    RECT source{}, crop{};
    DWORD pid{};
    bool SameSource(const Candidate& o) const {
        return hwnd == o.hwnd && pid == o.pid &&
            (source.right-source.left) == (o.source.right-o.source.left) &&
            (source.bottom-source.top) == (o.source.bottom-o.source.top);
    }
    bool Same(const Candidate& o) const {
        return hwnd == o.hwnd && pid == o.pid && EqualRect(&source,&o.source) && EqualRect(&crop,&o.crop);
    }
};
bool Contains(const RECT& a,const RECT& b) {
    return a.left <= b.left && a.top <= b.top && a.right >= b.right && a.bottom >= b.bottom;
}
bool Eligible(HWND owner, Candidate& candidate) {
    if (!IsWindowVisible(owner) || IsIconic(owner) || GetAncestor(owner,GA_ROOT) != owner) return false;
    RECT crop{};
    if (!GetClientRect(owner,&crop) || IsRectEmpty(&crop)) return false;
    POINT origin{};
    if (!ClientToScreen(owner,&origin)) return false;
    OffsetRect(&crop,origin.x,origin.y);
    MONITORINFO monitor{sizeof(MONITORINFO)};
    if (!GetMonitorInfoW(MonitorFromRect(&crop,MONITOR_DEFAULTTONULL),&monitor) || !Contains(monitor.rcMonitor,crop))
        return false;
    // Only the first intersecting visible surface can contribute here. Never skip
    // a partial, inaccessible or translucent occluder looking for a clearer HWND.
    bool below = false;
    unsigned guard = 0;
    for (HWND win=GetTopWindow(nullptr);win && ++guard<2048;win=GetWindow(win,GW_HWNDNEXT)) {
        if (win == owner) { below=true; continue; }
        if (!IsWindowVisible(win) || IsIconic(win)) continue;
        RECT bounds{}, intersect{};
        if (!GetWindowRect(win,&bounds)) return false;
        if (!IntersectRect(&intersect,&bounds,&crop)) continue;
        DWORD cloak{};
        if (FAILED(DwmGetWindowAttribute(win,DWMWA_CLOAKED,&cloak,sizeof(cloak)))) return false;
        if (cloak) continue;
        if (!below) return false;
        const LONG_PTR style=GetWindowLongPtrW(win,GWL_STYLE), ex=GetWindowLongPtrW(win,GWL_EXSTYLE);
        if ((style&WS_CHILD) || (ex&(WS_EX_TRANSPARENT|WS_EX_TOOLWINDOW|WS_EX_NOREDIRECTIONBITMAP))
                || GetWindow(win,GW_OWNER) || win==GetShellWindow()) return false;
        if (ex&WS_EX_LAYERED) {
            DWORD flags{}; BYTE opacity{}; COLORREF key{};
            if (!GetLayeredWindowAttributes(win,&key,&opacity,&flags) || flags!=LWA_ALPHA || opacity!=255)
                return false;
        }
        wchar_t cls[128]{};
        if (!GetClassNameW(win,cls,128) || !wcscmp(cls,L"Progman") || !wcscmp(cls,L"WorkerW") ||
            !wcscmp(cls,L"Shell_TrayWnd") || !wcscmp(cls,L"Shell_SecondaryTrayWnd")) return false;
        DWORD pid{}, affinity{};
        if (!GetWindowThreadProcessId(win,&pid) || !pid || pid==GetCurrentProcessId() ||
            !GetWindowDisplayAffinity(win,&affinity) || affinity!=WDA_NONE) return false;
        RECT frame{}, client{};
        POINT src_origin{};
        if (FAILED(DwmGetWindowAttribute(win,DWMWA_EXTENDED_FRAME_BOUNDS,&frame,sizeof(frame))) ||
            !GetClientRect(win,&client) || !ClientToScreen(win,&src_origin)) return false;
        OffsetRect(&client,src_origin.x,src_origin.y);
        // Stay inside the client (not an OS-owned rounded corner, shadow or nonclient border).
        InflateRect(&client,-8,-8);
        RECT in_client{}, safe{};
        if (!IntersectRect(&in_client,&intersect,&client) || !IntersectRect(&safe,&in_client,&frame)) return false;
        HRGN region=CreateRectRgn(0,0,0,0);
        if (!region) return false;
        const int shape=GetWindowRgn(win,region);
        DeleteObject(region);
        if (shape!=ERROR) return false;
        candidate={win,frame,safe,pid};
        return true;
    }
    return false;
}
struct Signal {
    HWND owner{};
    UINT msg{};
    std::atomic<bool> alive{true}, posted{false}, closed{false};
    std::atomic<ULONGLONG> last{}, generation{};
    std::atomic<unsigned> fps{30};
    void Notify(bool force) {
        if (!alive.load()) return;
        ++generation;
        auto prev=last.load();
        auto now=GetTickCount64();
        if (!force && now-prev < 1000u/fps.load()) return;
        if (!last.compare_exchange_strong(prev,now) && !force) return;
        if (!posted.exchange(true) && !PostMessageW(owner,msg,0,0)) posted=false;
    }
};
}
struct WindowUnderlaySource::Impl {
    struct InkProbe {
        ComPtr<ID3D11Texture2D> stage;
        ULONGLONG tick{};
        RECT area{};
        bool pending{}, known{}, light{}, mixed{true};
    } ink[5];
    Candidate candidate{};
    ComPtr<ID3D11Device> gpu;
    ComPtr<ID2D1DeviceContext> dc;
    ComPtr<ID3D11Texture2D> crop_texture;
    ComPtr<ID2D1Bitmap1> bitmap;
    wc::GraphicsCaptureItem item{nullptr};
    wc::Direct3D11CaptureFramePool pool{nullptr};
    wc::GraphicsCaptureSession session{nullptr};
    std::shared_ptr<Signal> signal;
    winrt::event_token arrived{}, closed{};
    ULONGLONG copy_tick{}, consumed{};
    bool valid{};
    ~Impl() {
        if (signal) signal->alive=false;
        try { if (pool && arrived.value) pool.FrameArrived(arrived); } catch (...) {}
        try { if (item && closed.value) item.Closed(closed); } catch (...) {}
        try { if (session) session.Close(); } catch (...) {}
        try { if (pool) pool.Close(); } catch (...) {}
    }
    void Rate(unsigned fps) {
        signal->fps=fps;
        using winrt::Windows::Foundation::Metadata::ApiInformation;
        if (ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession",L"MinUpdateInterval"))
            session.MinUpdateInterval(std::chrono::microseconds((1000000+fps-1)/fps));
    }
    void Start(HWND owner, UINT message, unsigned fps) {
        ComPtr<IDXGIDevice> dxgi;
        winrt::check_hresult(gpu.As(&dxgi));
        winrt::com_ptr<::IInspectable> inspectable;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(),inspectable.put()));
        auto factory=winrt::get_activation_factory<wc::GraphicsCaptureItem,IGraphicsCaptureItemInterop>();
        winrt::check_hresult(factory->CreateForWindow(candidate.hwnd,winrt::guid_of<wc::GraphicsCaptureItem>(),winrt::put_abi(item)));
        const auto size=item.Size();
        if (size.Width!=candidate.source.right-candidate.source.left || size.Height!=candidate.source.bottom-candidate.source.top)
            winrt::throw_hresult(E_INVALIDARG);
        pool=wc::Direct3D11CaptureFramePool::CreateFreeThreaded(inspectable.as<dx::Direct3D11::IDirect3DDevice>(),
            dx::DirectXPixelFormat::B8G8R8A8UIntNormalized,2,size);
        session=pool.CreateCaptureSession(item);
        session.IsCursorCaptureEnabled(false);
        // Keep the OS capture indicator and protected-content handling intact.
        signal=std::make_shared<Signal>();
        signal->owner=owner; signal->msg=message;
        Rate(fps);
        arrived=pool.FrameArrived([s=signal](auto const&,auto const&) { s->Notify(false); });
        closed=item.Closed([s=signal](auto const&,auto const&) { s->closed=true; s->Notify(true); });
        session.StartCapture();
    }
    bool Copy(const wc::Direct3D11CaptureFrame& frame) {
        const auto size=frame.ContentSize();
        const RECT& b=candidate.source; const RECT& c=candidate.crop;
        if (size.Width!=b.right-b.left || size.Height!=b.bottom-b.top) return false;
        auto access=frame.Surface().as<IDirect3DDxgiInterfaceAccess>();
        ComPtr<ID3D11Texture2D> input;
        winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(&input)));
        D3D11_TEXTURE2D_DESC desc{};
        input->GetDesc(&desc);
        if (desc.Width<static_cast<UINT>(size.Width) || desc.Height<static_cast<UINT>(size.Height) ||
            desc.Format!=DXGI_FORMAT_B8G8R8A8_UNORM) return false;
        if (!crop_texture) {
            D3D11_TEXTURE2D_DESC local{};
            local.Width=c.right-c.left; local.Height=c.bottom-c.top; local.MipLevels=local.ArraySize=1;
            local.Format=desc.Format; local.SampleDesc.Count=1; local.BindFlags=D3D11_BIND_SHADER_RESOURCE;
            winrt::check_hresult(gpu->CreateTexture2D(&local,nullptr,&crop_texture));
            ComPtr<IDXGISurface> surface;
            winrt::check_hresult(crop_texture.As(&surface));
            auto props=D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(desc.Format,D2D1_ALPHA_MODE_PREMULTIPLIED),96,96);
            winrt::check_hresult(dc->CreateBitmapFromDxgiSurface(surface.Get(),&props,&bitmap));
        }
        D3D11_BOX box{static_cast<UINT>(c.left-b.left),static_cast<UINT>(c.top-b.top),0,
            static_cast<UINT>(c.right-b.left),static_cast<UINT>(c.bottom-b.top),1};
        ComPtr<ID3D11DeviceContext> context;
        gpu->GetImmediateContext(&context);
        context->CopySubresourceRegion(crop_texture.Get(),0,0,0,0,input.Get(),0,&box);
        return true;
    }
};
WindowUnderlaySource::WindowUnderlaySource()=default;
WindowUnderlaySource::~WindowUnderlaySource()=default;
void WindowUnderlaySource::Reset() noexcept {
    impl_.reset(); failed_window_=nullptr; retry_at_=0;
}
bool WindowUnderlaySource::LightInk(unsigned region, RECT screen, bool theme_dark, bool& mixed) noexcept {
    mixed = true;
    if (!impl_ || !impl_->valid || region >= 5) return theme_dark;
    auto& p = *impl_;
    RECT area{};
    if (!IntersectRect(&area,&screen,&p.candidate.crop) || !EqualRect(&area,&screen)) return theme_dark;
    OffsetRect(&area,-p.candidate.crop.left,-p.candidate.crop.top);
    auto& q = p.ink[region];
    if (!EqualRect(&q.area,&area)) { q = {}; q.area = area; }
    if (!q.stage) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width=16; desc.Height=desc.ArraySize=desc.MipLevels=desc.SampleDesc.Count=1;
        desc.Format=DXGI_FORMAT_B8G8R8A8_UNORM; desc.Usage=D3D11_USAGE_STAGING;
        desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        if (FAILED(p.gpu->CreateTexture2D(&desc,nullptr,&q.stage))) return theme_dark;
    }
    ComPtr<ID3D11DeviceContext> ctx;
    p.gpu->GetImmediateContext(&ctx);
    namespace tc = desktop::render::text_contrast;
    if (q.pending) {
        D3D11_MAPPED_SUBRESOURCE map{};
        if (SUCCEEDED(ctx->Map(q.stage.Get(),0,D3D11_MAP_READ,D3D11_MAP_FLAG_DO_NOT_WAIT,&map))) {
            auto* bytes=static_cast<const BYTE*>(map.pData);
            float sum=0, lo=1, hi=0;
            for (unsigned i=0;i<16;++i) {
                const auto* c=bytes+4*i;
                const float v=tc::PerceivedLuma({c[2]/255.f,c[1]/255.f,c[0]/255.f});
                sum+=v; lo=std::min(lo,v); hi=std::max(hi,v);
            }
            ctx->Unmap(q.stage.Get(),0);
            q.light=tc::ResolveHysteresisLightInk(sum/16,q.known,q.light,theme_dark);
            q.mixed=hi-lo>.32f; q.known=true; q.pending=false;
        }
    }
    if (!q.pending && GetTickCount64()-q.tick>=250) {
        for(unsigned i=0;i<16;++i) {
            const UINT x=area.left+(2*(i%4)+1)*(area.right-area.left)/8;
            const UINT y=area.top+(2*(i/4)+1)*(area.bottom-area.top)/8;
            D3D11_BOX box{x,y,0,x+1,y+1,1};
            ctx->CopySubresourceRegion(q.stage.Get(),0,i,0,0,p.crop_texture.Get(),0,&box);
        }
        q.pending=true; q.tick=GetTickCount64();
    }
    mixed=q.mixed;
    return q.known ? q.light : theme_dark;
}
bool WindowUnderlaySource::PollChanged(HWND owner) noexcept {
    Candidate c{};
    if (!owner || !Eligible(owner,c)) return impl_!=nullptr;
    if (!impl_) return c.hwnd!=failed_window_ || !EqualRect(&c.source,&failed_source_) ||
        !EqualRect(&c.crop,&failed_crop_) || GetTickCount64()>=retry_at_;
    return !impl_->candidate.Same(c) || impl_->signal->closed.load() ||
        impl_->signal->generation.load()!=impl_->consumed;
}
ID2D1Bitmap1* WindowUnderlaySource::Update(HWND owner, ID3D11Device* gpu, ID2D1DeviceContext* dc,
        UINT message, unsigned fps, bool active, RECT& result) noexcept {
    result={};
    Candidate c{};
    try {
        if (!active || !owner || !gpu || !dc || !message || os::TrueWindowsBuild()<22000 ||
            !Eligible(owner,c)) { Reset(); return nullptr; }
        fps=fps>=60 ? 60u : 30u;
        if (impl_ && (!impl_->candidate.SameSource(c) || impl_->gpu.Get()!=gpu || impl_->dc.Get()!=dc ||
                impl_->signal->owner!=owner || impl_->signal->msg!=message || impl_->signal->closed.load())) Reset();
        if (!impl_) {
            if (failed_window_==c.hwnd && EqualRect(&failed_source_,&c.source) &&
                EqualRect(&failed_crop_,&c.crop) && GetTickCount64()<retry_at_) return nullptr;
            if (!wc::GraphicsCaptureSession::IsSupported()) winrt::throw_hresult(E_NOTIMPL);
            auto p=std::make_unique<Impl>();
            p->candidate=c; p->gpu=gpu; p->dc=dc;
            p->Start(owner,message,fps);
            impl_=std::move(p);
        }
        auto& p=*impl_;
        if (!p.candidate.Same(c)) {
            // Same HWND, device and capture dimensions: moving the crop only
            // invalidates local output, not the WGC item/session or frame pool.
            p.valid=false;
            p.bitmap.Reset(); p.crop_texture.Reset();
            p.candidate=c;
            p.copy_tick=0;
        }
        if (p.signal->fps.load()!=fps) p.Rate(fps);
        p.signal->posted=false;
        if (GetTickCount64()-p.copy_tick >= 1000u/fps) {
            p.consumed=p.signal->generation.load();
            auto frame=p.pool.TryGetNextFrame();
            if (frame) {
                auto next=p.pool.TryGetNextFrame();
                if (next) frame=std::move(next);
                if (!p.Copy(frame)) winrt::throw_hresult(E_INVALIDARG);
                // StartCapture and the first device allocation can span a z-order change.
                // Do not publish even a successfully copied texture if its source changed.
                Candidate confirmed{};
                if (!Eligible(owner,confirmed) || !c.Same(confirmed)) { Reset(); return nullptr; }
                p.valid=true; p.copy_tick=GetTickCount64();
            }
        }
        if (p.valid) { result=c.crop; return p.bitmap.Get(); }
    } catch (...) {
        Reset(); failed_window_=c.hwnd; failed_source_=c.source; failed_crop_=c.crop; retry_at_=GetTickCount64()+5000;
    }
    return nullptr;
}
}
