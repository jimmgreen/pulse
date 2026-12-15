// Private desktop only. WGC binds two particular HWNDs; no monitor capture and no screen DC.
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.System.h>
#include <atomic>
#include <winrt/Windows.UI.Composition.h>
#include <winrt/Windows.UI.Composition.Desktop.h>
#include <windows.ui.composition.interop.h>
#include <winrt/Windows.UI.h>
#include <algorithm>
#include <array>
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
    std::array<unsigned, 5> pixels{};
    int previous = -1;
    void Open(HWND w, const dirx::Direct3D11::IDirect3DDevice& device) {
        cap::GraphicsCaptureItem item{nullptr};
        auto interop = winrt::get_activation_factory<cap::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        printf("stage=CreateForWindow ");
        winrt::check_hresult(interop->CreateForWindow(w, winrt::guid_of<cap::GraphicsCaptureItem>(), winrt::put_abi(item)));
        OpenItem(item, device);
    }
    void OpenItem(const cap::GraphicsCaptureItem& item, const dirx::Direct3D11::IDirect3DDevice& device) {
        printf("size=%dx%d stage=CreateFreeThreaded ", item.Size().Width, item.Size().Height);
        pool = cap::Direct3D11CaptureFramePool::CreateFreeThreaded(device,dirx::DirectXPixelFormat::B8G8R8A8UIntNormalized,2,item.Size());
        printf("stage=CreateCaptureSession "); session = pool.CreateCaptureSession(item);
        printf("stage=cursor "); session.IsCursorCaptureEnabled(false);
        try { session.MinUpdateInterval(std::chrono::microseconds(13500)); } catch (...) {}
        printf("stage=StartCapture "); session.StartCapture(); printf("started=1\n");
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
            desc.Width = 160; desc.Height = 1; desc.MipLevels = desc.ArraySize = 1;
            desc.BindFlags = desc.MiscFlags = 0; desc.Usage = D3D11_USAGE_STAGING;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            winrt::check_hresult(dev->CreateTexture2D(&desc,nullptr,&staging));
        }
        const D3D11_BOX point{0,46,0,160,47,1};
        context->CopySubresourceRegion(staging.Get(),0,0,0,0,image.Get(),0,&point);
        D3D11_MAPPED_SUBRESOURCE map{};
        winrt::check_hresult(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&map));
        auto pixel = static_cast<const unsigned char*>(map.pData);
        const int positions[] = {42,80,84,88,138};
        for (size_t i=0; i<pixels.size(); ++i) {
            const auto* v = pixel + 4*positions[i];
            pixels[i] = v[0] | (v[1]<<8) | (v[2]<<16) | (static_cast<unsigned>(v[3])<<24);
        }
        const int rgb = pixels[0] & 0xffffff;
        context->Unmap(staging.Get(),0);
        if (previous != -1 && previous != rgb) ++changes;
        previous = rgb;
    }
    ~OwnedCamera() { if (session) session.Close(); if (pool) pool.Close(); }
};

int PrivateEligibility() {
    wchar_t name[64]{}; swprintf_s(name,L"PulseGlassMatrix-%lu",GetCurrentProcessId());
    auto desk=CreateDesktopW(name,nullptr,nullptr,0,GENERIC_ALL,nullptr);
    if (!desk || !SetThreadDesktop(desk)) return 3;
    winrt::init_apartment(winrt::apartment_type::single_threaded);
    WNDCLASSW cls{}; cls.lpfnWndProc=Proc; cls.lpszClassName=L"PulseMatrixOwned"; cls.hInstance=GetModuleHandleW(nullptr);
    RegisterClassW(&cls);
    const struct Case { const char* label; DWORD style, ex; } cases[] = {
        {"app",WS_OVERLAPPEDWINDOW,WS_EX_APPWINDOW}, {"plain",WS_OVERLAPPEDWINDOW,0},
        {"popup",WS_POPUP,0}, {"nonactivating",WS_POPUP,WS_EX_NOACTIVATE},
        {"tool",WS_POPUP,WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW},
        {"noredirect",WS_POPUP,WS_EX_NOREDIRECTIONBITMAP},
    };
    auto interop=winrt::get_activation_factory<cap::GraphicsCaptureItem,IGraphicsCaptureItemInterop>();
    unsigned ready=0;
    for (const auto& c: cases) {
        auto w=CreateWindowExW(c.ex,cls.lpszClassName,L"Controlled private test",c.style,40,40,260,220,nullptr,nullptr,cls.hInstance,nullptr);
        if (!w) return 2;
        ShowWindow(w,SW_SHOWNOACTIVATE); UpdateWindow(w);
        for (int i=0; i<2; ++i) {
            if (i) Settle();
            DWORD cloaked=0, affinity=0; GetWindowDisplayAffinity(w,&affinity);
            const auto dwm = DwmGetWindowAttribute(w,DWMWA_CLOAKED,&cloaked,sizeof(cloaked));
            cap::GraphicsCaptureItem item{nullptr};
            auto hr=interop->CreateForWindow(w,winrt::guid_of<cap::GraphicsCaptureItem>(),winrt::put_abi(item));
            printf("own_hwnd_style=%s settled=%d visible=%d dwm_attr=%08lX cloaked=%lu affinity=%lu create_for_window=%08lX\n",
                c.label,i,!!IsWindowVisible(w),static_cast<unsigned long>(dwm),cloaked,affinity,static_cast<unsigned long>(hr));
            if (SUCCEEDED(hr)) ++ready;
        }
        DestroyWindow(w);
    }
    printf("private_window_items_ok=%u/12\n",ready);
    return ready ? 0 : 3;
}
int PrivateCadence(bool offscreen, bool visual = false, bool fixture = false, bool raw = false, bool pump = true) {
    const auto old = GetThreadDesktop(GetCurrentThreadId());
    wchar_t name[64]{}; swprintf_s(name,L"PulseGlassCadence-%lu",GetCurrentProcessId());
    auto isolated = offscreen ? nullptr : CreateDesktopW(name,nullptr,nullptr,0,GENERIC_ALL,nullptr);
    if (!offscreen && (!isolated || !SetThreadDesktop(isolated))) {
        printf("private_desktop_error=%lu\n",GetLastError()); return 3;
    }
    int result = 3;
    HWND bg{}, fg{};
    try {
        winrt::init_apartment(winrt::apartment_type::single_threaded);
        SetProcessDPIAware();
        WNDCLASSW wc{}; wc.lpfnWndProc = Proc; wc.lpszClassName = L"PulsePrivateCadence"; wc.hInstance=GetModuleHandleW(nullptr);
        RegisterClassW(&wc);
        const int x = offscreen ? GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) + 4096 : 80;
        const int y = offscreen ? GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN) + 4096 : 80;
        bg=CreateWindowExW(WS_EX_NOACTIVATE,wc.lpszClassName,L"",WS_POPUP,x,y,192,144,nullptr,nullptr,wc.hInstance,nullptr);
        fg=CreateWindowExW(WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW|WS_EX_NOREDIRECTIONBITMAP,wc.lpszClassName,L"",WS_POPUP,x+12,y+12,168,120,bg,nullptr,wc.hInstance,nullptr);
        if (!bg || !fg) winrt::throw_last_error();
        pattern_window=bg; DWORD none=DWMSBT_NONE;
        DwmSetWindowAttribute(fg,DWMWA_SYSTEMBACKDROP_TYPE,&none,sizeof(none));
        auto invisible_on_monitors = [](HWND w) {
            RECT r{}; return GetWindowRect(w,&r) && !MonitorFromRect(&r,MONITOR_DEFAULTTONULL);
        };
        if (offscreen && (!invisible_on_monitors(bg) || !invisible_on_monitors(fg))) return 3;
        ShowWindow(bg,SW_SHOWNOACTIVATE); ShowWindow(fg,SW_SHOWNOACTIVATE);
        if (offscreen && (!invisible_on_monitors(bg) || !invisible_on_monitors(fg))) return 3;
        pulse::ui::WindowLiveGlass glass; pulse::ui::WindowLiveGlassOptions options;
        options.frost_px = 7; options.corner_radius_px = 10;
#ifdef PULSE_WUC_CAPTURE_PROBE
        if (fixture) glass.UseIsolatedCompositionBackdropForProbe();
#endif
        if (raw) { options.frost_px=options.edge_px=options.displacement_px=options.tint_opacity=options.glare=0; }
        const bool optics=glass.Apply(fg, options, false);
        const pulse::ui::WindowGlassOverlay panel{8,8,102,90,8,1};
        const bool overlay = raw || glass.SetOverlays({&panel,1});
        DEVMODEW mode{}; mode.dmSize=sizeof(mode);
        EnumDisplaySettingsW(nullptr,ENUM_CURRENT_SETTINGS,&mode);
        printf("private=%d offscreen=%d switch_desktop=0 monitor_capture=0 input_mode_hz=%lu graph=%d affine=%d live_overlay=%d\n",!offscreen,offscreen,mode.dmDisplayFrequency,optics,glass.Refracting(),overlay);
        EnumDisplayMonitors(nullptr,nullptr,[](HMONITOR m,HDC,LPRECT,LPARAM)->BOOL {
            MONITORINFOEXW mi{}; mi.cbSize=sizeof(mi); if (!GetMonitorInfoW(m,&mi)) return TRUE;
            DEVMODEW dm{}; dm.dmSize=sizeof(dm);
            if (EnumDisplaySettingsW(mi.szDevice,ENUM_CURRENT_SETTINGS,&dm))
                printf("active_monitor=%ls primary=%d resolution=%lux%lu hz=%lu\n",mi.szDevice,
                    !!(mi.dwFlags&MONITORINFOF_PRIMARY),dm.dmPelsWidth,dm.dmPelsHeight,dm.dmDisplayFrequency);
            return TRUE;
        },0);
        if (!optics || !overlay) return 1;
        if (!visual) Settle();
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        winrt::check_hresult(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                            nullptr,0,D3D11_SDK_VERSION,&dev,nullptr,&ctx));
        ComPtr<IDXGIDevice> dx; winrt::check_hresult(dev.As(&dx));
        winrt::com_ptr<IInspectable> inspect;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dx.Get(),inspect.put()));
        auto runtime=inspect.as<dirx::Direct3D11::IDirect3DDevice>();
        OwnedCamera control,output;
        winrt::Windows::UI::Composition::CompositionColorBrush moving{nullptr}, inverse{nullptr}, left_ink{nullptr},right_ink{nullptr};
        winrt::Windows::UI::Composition::Desktop::DesktopWindowTarget target{nullptr};
        if (visual) {
#ifdef PULSE_WUC_CAPTURE_PROBE
            using namespace winrt::Windows::UI::Composition;
            auto comp = Compositor();
            auto api = comp.as<ABI::Windows::UI::Composition::Desktop::ICompositorDesktopInterop>();
            winrt::check_hresult(api->CreateDesktopWindowTarget(bg,FALSE,
                reinterpret_cast<ABI::Windows::UI::Composition::Desktop::IDesktopWindowTarget**>(winrt::put_abi(target))));
            auto root=comp.CreateContainerVisual(); root.Size({192,144});
            auto left=comp.CreateSpriteVisual(),right=comp.CreateSpriteVisual();
            moving=comp.CreateColorBrush({255,238,24,24}); inverse=comp.CreateColorBrush({255,24,24,238});
            left.Brush(moving); right.Brush(inverse); left.Size({96,144}); right.Size({96,144}); right.Offset({96,0,0});
            root.Children().InsertAtTop(left); root.Children().InsertAtTop(right); target.Root(root);
            printf("stage=CreateFromVisual(control) ");
            control.OpenItem(cap::GraphicsCaptureItem::CreateFromVisual(root), runtime);
            winrt::com_ptr<IUnknown> scene, l, r;
            winrt::check_hresult(glass.QuerySceneForProbe(scene.put_void(),fixture?l.put_void():nullptr,fixture?r.put_void():nullptr));
            if (fixture) { left_ink=l.as<CompositionColorBrush>(); right_ink=r.as<CompositionColorBrush>(); }
            printf("probe_input=%s raw=%d\n",fixture?"owned_composition_backdrop":"production_host_backdrop",raw);
            printf("stage=CreateFromVisual(production_popup) ");
            output.OpenItem(cap::GraphicsCaptureItem::CreateFromVisual(scene.as<Visual>()),runtime);
#else
            return 3;
#endif
        } else {
            printf("opening_source_wgc\n"); control.Open(bg,runtime);
            printf("opening_popup_wgc\n"); output.Open(fg,runtime);
        }
        LARGE_INTEGER freq{},start{},now{}; QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&start);
        const auto queue = winrt::Windows::System::DispatcherQueue::GetForCurrentThread();
        auto dispatched = std::make_shared<std::atomic<bool>>(false);
        const bool enqueued = queue && queue.TryEnqueue([dispatched]{dispatched->store(true);});
        int painted=0;
        unsigned matched=0, checked=0, colored=0, mixed=0;
        for (;;) {
            QueryPerformanceCounter(&now);
            const double elapsed=static_cast<double>(now.QuadPart-start.QuadPart)/freq.QuadPart;
            if (elapsed>3.0) break;
            if (offscreen && (!invisible_on_monitors(bg) || !invisible_on_monitors(fg))) break;
            if (elapsed*60.0>=painted) {
                const bool blue = (painted / 12) & 1;
                const BYTE a = static_cast<BYTE>(115 + (painted % 4)*42);
                const BYTE r = blue ? 22 : a, b = blue ? a : 22;
                pattern_color=RGB(r,36,b);
                if (left_ink) {
                    left_ink.Color({255,r,36,b});
                    right_ink.Color({255,b,36,r});
                }
                if (moving) {
                    moving.Color({255,r,36,b});
                    inverse.Color({255,b,36,r});
                }
                InvalidateRect(bg,nullptr,FALSE); UpdateWindow(bg); ++painted;
            }
            if (pump) {
                MSG msg{}; while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) DispatchMessageW(&msg);
            }
            control.Sample(dev.Get(),ctx.Get());
            const unsigned before = output.arrivals;
            output.Sample(dev.Get(),ctx.Get());
            if (before != output.arrivals && painted > 12 && (painted % 12) >= 5) {
                const auto left = output.pixels[0], right = output.pixels[4];
                const int sign = ((painted-1)/12) & 1 ? -1 : 1;
                const int dl = int((left >> 16)&255)-int(left&255);
                const int dr = int((right >> 16)&255)-int(right&255);
                ++checked;
                if (sign*dl>40 && sign*dr< -40) ++matched;
                if (std::abs(dl)>40 && std::abs(dr)>40) ++colored;
                const auto center = output.pixels[2];
                const int dm = int((center>>16)&255) - int(center&255);
                if (std::abs(dl)>40 && std::abs(dr)>40 && std::abs(dm)*4 < std::min(std::abs(dl),std::abs(dr))*3) ++mixed;
            }
            Sleep(1);
        }
        printf("message_pump=%d queue_marker_posted=%d queue_marker_dispatched=%d\n",pump,enqueued,dispatched->load());
        printf("target_hz=60 duration_s=3 source_paints=%d control_wgc_frames=%u control_changes=%u popup_wgc_frames=%u popup_changes=%u\n",
               painted,control.arrivals,control.changes,output.arrivals,output.changes);
        printf("phase_checked=%u expected_two_sided=%u colored=%u control_left=%08X control_right=%08X output_row=%08X,%08X,%08X,%08X,%08X\n",
            checked,matched,colored,control.pixels[0],control.pixels[4],output.pixels[0],output.pixels[1],output.pixels[2],output.pixels[3],output.pixels[4]);
        const bool measured = control.changes >= 150 && output.changes >= 150 && checked >= 50 && matched*10 >= checked*9;
        const bool optics_pixel = checked >= 15 && matched*10 >= checked*9 &&
            (raw ? mixed*10 <= checked : mixed*10 >= checked*8);
        printf("soft_boundary_frames=%u expected_pixels_pass=%d at_least_50_changed_hz=%d\n",mixed,optics_pixel,measured);
        result = fixture ? (optics_pixel ? 0 : 1) : control.changes < 150 ? 3 : measured ? 0 : 1;
    } catch (const winrt::hresult_error& e) {
        printf("private_wgc_or_graph_hresult=%08lX final_output_unmeasured=1\n",static_cast<unsigned long>(e.code().value));
    }
    if (fg) DestroyWindow(fg); if (bg) DestroyWindow(bg);
    if (isolated) { SetThreadDesktop(old); CloseDesktop(isolated); }
    return result;
}
}
