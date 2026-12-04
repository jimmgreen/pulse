// Private desktop only. WGC binds two particular HWNDs; no monitor capture and no screen DC.
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

namespace {
namespace cap = winrt::Windows::Graphics::Capture;
namespace dirx = winrt::Windows::Graphics::DirectX;
using Microsoft::WRL::ComPtr;
struct OwnedCamera {
    cap::Direct3D11CaptureFramePool pool{nullptr};
    cap::GraphicsCaptureSession session{nullptr};
    ComPtr<ID3D11Texture2D> staging;
    unsigned arrivals = 0, changes = 0;
    int previous = -1;
    void Open(HWND w, const dirx::Direct3D11::IDirect3DDevice& device) {
        cap::GraphicsCaptureItem item{nullptr};
        auto interop = winrt::get_activation_factory<cap::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        winrt::check_hresult(interop->CreateForWindow(w, winrt::guid_of<cap::GraphicsCaptureItem>(), winrt::put_abi(item)));
        pool = cap::Direct3D11CaptureFramePool::CreateFreeThreaded(device,dirx::DirectXPixelFormat::B8G8R8A8UIntNormalized,2,item.Size());
        session = pool.CreateCaptureSession(item);
        session.IsCursorCaptureEnabled(false);
        session.StartCapture();
    }
    void Sample(ID3D11Device* dev, ID3D11DeviceContext* context) {
        auto f = pool.TryGetNextFrame();
        if (!f) return;
        ++arrivals;
        auto reader = f.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        ComPtr<ID3D11Texture2D> image;
        winrt::check_hresult(reader->GetInterface(IID_PPV_ARGS(&image)));
        if (!staging) {
            D3D11_TEXTURE2D_DESC desc{}; image->GetDesc(&desc);
            desc.Width = desc.Height = 1; desc.MipLevels = desc.ArraySize = 1;
            desc.BindFlags = desc.MiscFlags = 0; desc.Usage = D3D11_USAGE_STAGING;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            winrt::check_hresult(dev->CreateTexture2D(&desc,nullptr,&staging));
        }
        const D3D11_BOX point{42,46,0,43,47,1};
        context->CopySubresourceRegion(staging.Get(),0,0,0,0,image.Get(),0,&point);
        D3D11_MAPPED_SUBRESOURCE map{};
        winrt::check_hresult(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&map));
        auto pixel = static_cast<const unsigned char*>(map.pData);
        const int rgb = pixel[0] | (pixel[1]<<8) | (pixel[2]<<16);
        context->Unmap(staging.Get(),0);
        if (previous != -1 && previous != rgb) ++changes;
        previous = rgb;
    }
    ~OwnedCamera() { if (session) session.Close(); if (pool) pool.Close(); }
};

int PrivateCadence() {
    const auto old = GetThreadDesktop(GetCurrentThreadId());
    wchar_t name[64]{}; swprintf_s(name,L"PulseGlassCadence-%lu",GetCurrentProcessId());
    auto isolated = CreateDesktopW(name,nullptr,nullptr,0,GENERIC_ALL,nullptr);
    if (!isolated || !SetThreadDesktop(isolated)) {
        printf("private_desktop_error=%lu\n",GetLastError()); return 3;
    }
    int result = 3;
    HWND bg{}, fg{};
    try {
        winrt::init_apartment(winrt::apartment_type::single_threaded);
        SetProcessDPIAware();
        WNDCLASSW wc{}; wc.lpfnWndProc = Proc; wc.lpszClassName = L"PulsePrivateCadence"; wc.hInstance=GetModuleHandleW(nullptr);
        RegisterClassW(&wc);
        bg=CreateWindowExW(WS_EX_NOACTIVATE,wc.lpszClassName,L"",WS_POPUP,80,80,192,144,nullptr,nullptr,wc.hInstance,nullptr);
        fg=CreateWindowExW(WS_EX_NOACTIVATE|WS_EX_NOREDIRECTIONBITMAP,wc.lpszClassName,L"",WS_POPUP,92,92,168,120,bg,nullptr,wc.hInstance,nullptr);
        if (!bg || !fg) winrt::throw_last_error();
        pattern_window=bg; DWORD none=DWMSBT_NONE;
        DwmSetWindowAttribute(fg,DWMWA_SYSTEMBACKDROP_TYPE,&none,sizeof(none));
        ShowWindow(bg,SW_SHOWNOACTIVATE); ShowWindow(fg,SW_SHOWNOACTIVATE);
        pulse::ui::WindowLiveGlass glass; pulse::ui::WindowLiveGlassOptions options;
        options.frost_px = 7; options.corner_radius_px = 10;
        const bool optics=glass.Apply(fg, options, false);
        const pulse::ui::WindowGlassOverlay panel{8,8,102,90,8,1};
        const bool overlay = glass.SetOverlays({&panel,1});
        DEVMODEW mode{}; mode.dmSize=sizeof(mode);
        EnumDisplaySettingsW(nullptr,ENUM_CURRENT_SETTINGS,&mode);
        printf("private=1 switch_desktop=0 monitor_capture=0 input_mode_hz=%lu graph=%d affine=%d live_overlay=%d\n",mode.dmDisplayFrequency,optics,glass.Refracting(),overlay);
        if (!optics || !overlay) return 1;
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        winrt::check_hresult(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                            nullptr,0,D3D11_SDK_VERSION,&dev,nullptr,&ctx));
        ComPtr<IDXGIDevice> dx; winrt::check_hresult(dev.As(&dx));
        winrt::com_ptr<IInspectable> inspect;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dx.Get(),inspect.put()));
        auto runtime=inspect.as<dirx::Direct3D11::IDirect3DDevice>();
        OwnedCamera control,output;
        printf("opening_private_source_wgc\n"); control.Open(bg,runtime);
        printf("opening_private_popup_wgc\n"); output.Open(fg,runtime);
        LARGE_INTEGER freq{},start{},now{}; QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&start);
        int painted=0;
        for (;;) {
            QueryPerformanceCounter(&now);
            const double elapsed=static_cast<double>(now.QuadPart-start.QuadPart)/freq.QuadPart;
            if (elapsed>3.0) break;
            if (elapsed*60.0>=painted) {
                color=RGB((painted*7)%225+15,36,(painted*29)%225+15);
                InvalidateRect(bg,nullptr,FALSE); UpdateWindow(bg); ++painted;
            }
            MSG msg{}; while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) DispatchMessageW(&msg);
            control.Sample(dev.Get(),ctx.Get()); output.Sample(dev.Get(),ctx.Get());
            Sleep(1);
        }
        printf("target_hz=60 duration_s=3 source_paints=%d control_wgc_frames=%u control_changes=%u popup_wgc_frames=%u popup_changes=%u\n",
               painted,control.arrivals,control.changes,output.arrivals,output.changes);
        result = control.changes < 150 ? 3 : output.changes < 150 ? 1 : 0;
    } catch (const winrt::hresult_error& e) {
        printf("private_wgc_or_graph_hresult=%08lX final_output_unmeasured=1\n",static_cast<unsigned long>(e.code().value));
    }
    if (fg) DestroyWindow(fg); if (bg) DestroyWindow(bg);
    SetThreadDesktop(old); CloseDesktop(isolated);
    return result;
}
}
