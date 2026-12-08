#include "../ui/window_live_glass.h"
#include <windows.h>
#include <dwmapi.h>
#include <roapi.h>
#include <cstdio>
#include <cstring>
#include <dxgi1_2.h>
#include <d3d11.h>
#include <wrl/client.h>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#include <cstdarg>
#include <algorithm>
#include <cstdlib>
namespace pulse::ui {
void LogWindowMaterial(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    fputc('\n', stderr);
    va_end(args);
}
}
namespace {
COLORREF pattern_color = RGB(240,25,25);
HWND pattern_window{};
bool uniform_pattern = false;
LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) {
        PAINTSTRUCT p{};
        HDC dc = BeginPaint(h,&p);
        if (h==pattern_window && uniform_pattern) {
            HBRUSH b = CreateSolidBrush(pattern_color);
            FillRect(dc,&p.rcPaint,b); DeleteObject(b);
        } else if (h==pattern_window) {
            HBRUSH b = CreateSolidBrush(pattern_color);
            FillRect(dc,&p.rcPaint,b); DeleteObject(b);
            RECT right{}; GetClientRect(h,&right); right.left=96;
            HBRUSH other=CreateSolidBrush(RGB(GetBValue(pattern_color),25,GetRValue(pattern_color)));
            FillRect(dc,&right,other); DeleteObject(other);
        }
        EndPaint(h,&p); return 0;
    }
    return DefWindowProc(h,m,w,l);
}
void Settle() {
    auto start = GetTickCount64();
    do {
        MSG msg{};
        while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) DispatchMessageW(&msg);
        Sleep(10);
    } while (GetTickCount64()-start < 600);
    DwmFlush();
}
COLORREF Sample(int x, int y) {
    auto screen = GetDC(nullptr);
    auto c = GetPixel(screen,x,y);
    ReleaseDC(nullptr,screen);
    return c;
}
}
#include "window_live_glass_private_probe.h"
int main(int argc,char** argv) {
    if (argc == 2 && !strcmp(argv[1], "--private-eligibility")) return PrivateEligibility();
    if (argc == 2 && !strcmp(argv[1], "--private-cadence")) return PrivateCadence(false);
    if (argc == 2 && !strcmp(argv[1], "--offscreen-owned")) return PrivateCadence(true);
    if (argc == 2 && !strcmp(argv[1], "--private-visual")) return PrivateCadence(false,true);
    if (argc == 2 && !strcmp(argv[1], "--offscreen-visual")) return PrivateCadence(true,true);
    if (argc == 2 && !strcmp(argv[1], "--private-pipeline-no-pump")) return PrivateCadence(false,true,true,false,false);
    if (argc == 2 && !strcmp(argv[1], "--private-pipeline")) return PrivateCadence(false,true,true);
    if (argc == 2 && !strcmp(argv[1], "--private-raw")) return PrivateCadence(false,true,true,true);
    if (FAILED(RoInitialize(RO_INIT_SINGLETHREADED))) return 2;
    SetProcessDPIAware();
    WNDCLASSW cls{};
    cls.lpfnWndProc=Proc; cls.lpszClassName=L"PulseLiveGlassProbe"; cls.hInstance=GetModuleHandleW(nullptr);
    RegisterClassW(&cls);
    if (argc==1 || (argc==2 && strcmp(argv[1],"--hidden-graph")==0)) {
        HWND target=CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP,cls.lpszClassName,L"",WS_POPUP,0,0,168,120,nullptr,nullptr,cls.hInstance,nullptr);
        pulse::ui::WindowLiveGlass graph;
        pulse::ui::WindowLiveGlassOptions options;
        DWORD mica=DWMSBT_MAINWINDOW;
        DwmSetWindowAttribute(target,DWMWA_SYSTEMBACKDROP_TYPE,&mica,sizeof(mica));
        bool rejects_mica=!graph.Apply(target,options,false);
        DWORD none=DWMSBT_NONE;
        DwmSetWindowAttribute(target,DWMWA_SYSTEMBACKDROP_TYPE,&none,sizeof(none));
        MARGINS empty{};
        DwmExtendFrameIntoClientArea(target,&empty);
        bool basic=graph.Apply(target,options,false) && graph.Active() && !graph.HasAnyBackdropSample() &&
            !graph.CenterSamplesBackdrop() && !graph.Refracting();
        bool clear_presets=true;
        for (int preset : {5, 2}) {
            pulse::ui::WindowGlassSettings s{};
            s.ApplyPreset(preset);
            s.opacity=100;
            auto po=pulse::ui::LiveGlassOptions(s, 1.5f);
            po.corner_radius_px=12;
            clear_presets=clear_presets && graph.Apply(target,po,false) && graph.Active() &&
                !graph.HasAnyBackdropSample() && !graph.CenterSamplesBackdrop() && !graph.Refracting();
        }
        HWND redirected=CreateWindowExW(0,cls.lpszClassName,L"",WS_POPUP,0,0,168,120,nullptr,nullptr,cls.hInstance,nullptr);
        pulse::ui::WindowLiveGlass second;
        DwmSetWindowAttribute(redirected,DWMWA_SYSTEMBACKDROP_TYPE,&none,sizeof(none));
        bool rejects_redirected=!second.Apply(redirected,options,false);
        DestroyWindow(redirected);
        printf("rejects_mica=%d rejects_redirected=%d clear_any_backdrop=%d clear_center_samples_backdrop=%d\n",
            rejects_mica,rejects_redirected,graph.HasAnyBackdropSample(),graph.CenterSamplesBackdrop());
        printf("basic_clear=%d clear_presets_zero_backdrop=%d\n", basic, clear_presets);
        options.frost_px=3; options.pointer=true;
        bool frosted=graph.Apply(target,options,false) && graph.Active() && graph.Refracting() &&
            graph.HasAnyBackdropSample() && graph.CenterSamplesBackdrop();
        printf("frosted_affine=%d\n", frosted);
        options.frost_px=0; options.dispersion_px=1;
        using Microsoft::WRL::ComPtr;
        ComPtr<ID3D11Device> dev;
        HRESULT hr=D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,D3D11_SDK_VERSION,&dev,nullptr,nullptr);
        ComPtr<IDXGIDevice> dx;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        ComPtr<IDXGISwapChain1> swap;
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width=168; desc.Height=120; desc.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count=1; desc.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount=2; desc.SwapEffect=DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; desc.AlphaMode=DXGI_ALPHA_MODE_PREMULTIPLIED;
        if (SUCCEEDED(hr)) hr=dev.As(&dx);
        if (SUCCEEDED(hr)) hr=dx->GetAdapter(&adapter);
        if (SUCCEEDED(hr)) hr=adapter->GetParent(IID_PPV_ARGS(&factory));
        if (SUCCEEDED(hr)) hr=factory->CreateSwapChainForComposition(dev.Get(),&desc,nullptr,&swap);
        bool applied=SUCCEEDED(hr) && graph.Apply(target,options,false,swap.Get());
        printf("swapchain_hr=%08lx dispersing_graph=%d\n",hr,graph.Dispersing());
        graph.SetPointer(0,0);
        printf("hidden=%d applied=%d active=%d any_backdrop=%d center_backdrop=%d refracting=%d (no pixel verification)\n",
            !IsWindowVisible(target),applied,graph.Active(),graph.HasAnyBackdropSample(),graph.CenterSamplesBackdrop(),graph.Refracting());
        bool clear_swap=applied && graph.Active() && !graph.HasAnyBackdropSample() && !graph.CenterSamplesBackdrop() && !graph.Refracting();
        printf("clear_swap_zero_backdrop=%d\n",clear_swap);
        graph.Reset(); DestroyWindow(target); RoUninitialize();
        return rejects_mica && rejects_redirected && basic && clear_presets && frosted && clear_swap ? 0 : 1;
    }
    if (argc==2 && strcmp(argv[1],"--visible-edge-uniform")==0) {
        // Over one flat colour the bevel bends nothing, so every band must
        // match the centre: same blur, same vibrancy, no stretched edge pixels.
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA,0,&work,0);
        const int x=work.right-380, y=work.top+35, fw=320, fh=240;
        pattern_color=RGB(40,150,220);
        uniform_pattern=true;
        auto bg=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE|WS_EX_TOPMOST,cls.lpszClassName,L"",WS_POPUP,x,y,fw+24,fh+24,nullptr,nullptr,cls.hInstance,nullptr);
        auto fg=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE|WS_EX_TOPMOST|WS_EX_NOREDIRECTIONBITMAP,cls.lpszClassName,L"",WS_POPUP,x+12,y+12,fw,fh,bg,nullptr,cls.hInstance,nullptr);
        pattern_window=bg;
        DWORD none=DWMSBT_NONE;
        DwmSetWindowAttribute(fg,DWMWA_SYSTEMBACKDROP_TYPE,&none,sizeof(none));
        MARGINS margins{};
        DwmExtendFrameIntoClientArea(fg,&margins);
        ShowWindow(bg,SW_SHOWNOACTIVATE); ShowWindow(fg,SW_SHOWNOACTIVATE);
        // The Prism preset at 150%: bands narrower than their displacement.
        pulse::ui::WindowLiveGlassOptions options;
        options.frost_px=10.5f; options.saturation=1.65f; options.edge_px=30; options.displacement_px=12;
        options.dispersion_px=4; options.glare=0; options.tint_opacity=0; options.pointer=false;
        pulse::ui::WindowLiveGlass glass;
        const bool active=glass.Apply(fg,options,false), refracted=glass.Refracting();
        Settle();
        const int cy=y+12+fh/2;
        const auto at=[&](int dx) { return WindowFromPoint({x+12+dx,cy})==fg ? Sample(x+12+dx,cy) : CLR_INVALID; };
        const COLORREF center=at(fw/2);
        int worst=0;
        bool owned=center!=CLR_INVALID;
        for (int dx : {2, 6, 11, 15, 19, 23, 27, fw-3, fw-12, fw-24}) {
            const COLORREF c=at(dx);
            if (c==CLR_INVALID) { owned=false; continue; }
            const int diff=(std::max)({std::abs(int(GetRValue(c))-int(GetRValue(center))),
                std::abs(int(GetGValue(c))-int(GetGValue(center))),
                std::abs(int(GetBValue(c))-int(GetBValue(center)))});
            worst=(std::max)(worst,diff);
            printf("edge dx=%d %06lx diff=%d\n",dx,c,diff);
        }
        printf("active=%d refracting_graph=%d center=%06lx worst_edge_diff=%d\n",active,refracted,center,worst);
        glass.Reset(); DestroyWindow(fg); DestroyWindow(bg); RoUninitialize();
        return active && refracted && owned && worst<=12 ? 0 : 1;
    }
    if (argc>=2 && strcmp(argv[1],"--visible-glare-profile")==0) {
        // A menu-sized lens with the user's Prism preset over one flat colour:
        // the glare must fall off smoothly, with no 1px lines inside the rim.
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA,0,&work,0);
        const int fw=240, fh=245, x=work.right-fw-60, y=work.top+35;
        pattern_color=RGB(128,128,128);
        uniform_pattern=true;
        auto bg=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE|WS_EX_TOPMOST,cls.lpszClassName,L"",WS_POPUP,x-12,y-12,fw+24,fh+24,nullptr,nullptr,cls.hInstance,nullptr);
        auto fg=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE|WS_EX_TOPMOST|WS_EX_NOREDIRECTIONBITMAP,cls.lpszClassName,L"",WS_POPUP,x,y,fw,fh,bg,nullptr,cls.hInstance,nullptr);
        pattern_window=bg;
        DWORD none=DWMSBT_NONE;
        DwmSetWindowAttribute(fg,DWMWA_SYSTEMBACKDROP_TYPE,&none,sizeof(none));
        MARGINS margins{};
        DwmExtendFrameIntoClientArea(fg,&margins);
        ShowWindow(bg,SW_SHOWNOACTIVATE); ShowWindow(fg,SW_SHOWNOACTIVATE);
        pulse::ui::WindowGlassSettings settings;
        settings.ApplyPreset(2);
        settings.opacity=100;
        settings.pointer=argc>3;
        auto options=pulse::ui::LiveGlassOptions(settings,argc>2 ? static_cast<float>(atof(argv[2])) : 1.5f);
        options.corner_radius_px=12;
        printf("edge=%.2f disp=%.2f dispersion=%.2f frost=%.2f glare=%.2f tint=%.2f pointer=%d\n",options.edge_px,
            options.displacement_px,options.dispersion_px,options.frost_px,options.glare,options.tint_opacity,options.pointer);
        pulse::ui::WindowLiveGlass glass;
        const bool active=glass.Apply(fg,options,false);
        Settle();
        auto luma=[&](int px,int py) { const COLORREF c=Sample(x+px,y+py); return (int(GetRValue(c))+GetGValue(c)+GetBValue(c))/3; };
        // A line is a pixel brighter than both neighbours by more than the
        // gradient's own step: the bands rise at most a few levels per pixel.
        int lines=0;
        auto scan=[&](const char* name,bool horizontal,int fixed) {
            printf("%s:",name);
            const int n=horizontal?fw:fh;
            int prev2=-1,prev=-1;
            for (int i=0;i<n;++i) {
                const int v=horizontal?luma(i,fixed):luma(fixed,i);
                printf(" %d",v);
                if (prev2>=0 && i-1>1 && i-1<n-2 && prev-prev2>8 && prev-v>8) { ++lines; printf("[line@%d]",i-1); }
                prev2=prev; prev=v;
            }
            printf("\n");
        };
        scan("row_mid",true,fh/2); scan("row_q",true,fh/4);
        scan("col_mid",false,fw/2); scan("col_q",false,fw/4);
        const bool zero_backdrop=!glass.HasAnyBackdropSample() && !glass.CenterSamplesBackdrop();
        printf("active=%d graph_active=%d zero_backdrop=%d refracting=%d dispersing=%d inner_lines=%d\n",
            active,glass.Active(),zero_backdrop,glass.Refracting(),glass.Dispersing(),lines);
        glass.Reset(); DestroyWindow(fg); DestroyWindow(bg); RoUninitialize();
        return active && glass.Active() && zero_backdrop && lines==0 ? 0 : 1;
    }
    if (argc>=2 && strcmp(argv[1],"--perf-stress")==0) {
        // Load for an external DWM GPU sampler: three Prism lenses over a
        // backdrop repainted every frame, so DWM re-evaluates every effect.
        const int seconds=argc>2 ? atoi(argv[2]) : 15;
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA,0,&work,0);
        const int bw=1500, bh=950, bx=work.left+40, by=work.top+40;
        static int phase=0;
        WNDCLASSW anim{};
        anim.lpszClassName=L"PulseLiveGlassStressBg"; anim.hInstance=cls.hInstance;
        anim.lpfnWndProc=[](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
            if (m==WM_PAINT) {
                PAINTSTRUCT ps{}; HDC dc=BeginPaint(h,&ps);
                RECT r{}; GetClientRect(h,&r);
                for (int x=-120; x<r.right; x+=40) {
                    RECT band{x+phase%80,0,x+phase%80+40,r.bottom};
                    HBRUSH b=CreateSolidBrush((x/40)&1 ? RGB(230,60,50) : RGB(40,120,230));
                    FillRect(dc,&band,b); DeleteObject(b);
                }
                EndPaint(h,&ps); return 0;
            }
            if (m==WM_TIMER) { phase+=3; InvalidateRect(h,nullptr,FALSE); return 0; }
            return DefWindowProcW(h,m,w,l);
        };
        RegisterClassW(&anim);
        auto bg=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE,anim.lpszClassName,L"",WS_POPUP,bx,by,bw,bh,nullptr,nullptr,cls.hInstance,nullptr);
        ShowWindow(bg,SW_SHOWNOACTIVATE);
        SetTimer(bg,1,10,nullptr);
        pulse::ui::WindowGlassSettings settings;
        settings.ApplyPreset(3);
        settings.opacity=100;
        settings.pointer=false;
        auto options=pulse::ui::LiveGlassOptions(settings,1.5f);
        options.corner_radius_px=12;
        HWND lenses[3]{};
        pulse::ui::WindowLiveGlass glass[3];
        bool all=true;
        for (int i=0;i<3;++i) {
            lenses[i]=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE|WS_EX_NOREDIRECTIONBITMAP,cls.lpszClassName,L"",WS_POPUP,
                bx+60+i*460,by+120+i*60,700,520,bg,nullptr,cls.hInstance,nullptr);
            DWORD none=DWMSBT_NONE;
            DwmSetWindowAttribute(lenses[i],DWMWA_SYSTEMBACKDROP_TYPE,&none,sizeof(none));
            MARGINS margins{};
            DwmExtendFrameIntoClientArea(lenses[i],&margins);
            ShowWindow(lenses[i],SW_SHOWNOACTIVATE);
            all=glass[i].Apply(lenses[i],options,false) && glass[i].Active() && glass[i].Refracting() && glass[i].CenterSamplesBackdrop() && all;
        }
        printf("stress lenses=%d refracting=%d seconds=%d\n",3,all,seconds);
        fflush(stdout);
        const auto start=GetTickCount64();
        while (GetTickCount64()-start < static_cast<ULONGLONG>(seconds)*1000) {
            MSG msg{};
            while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) DispatchMessageW(&msg);
            Sleep(1);
        }
        for (int i=0;i<3;++i) { glass[i].Reset(); DestroyWindow(lenses[i]); }
        DestroyWindow(bg); RoUninitialize();
        return all ? 0 : 1;
    }
    if (argc!=2 || strcmp(argv[1],"--visible-owned-pattern")!=0) return 2;
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA,0,&work,0);
    const int x=work.right-210, y=work.top+35;
    auto bg=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE|WS_EX_TOPMOST,cls.lpszClassName,L"",WS_POPUP,x,y,192,144,nullptr,nullptr,cls.hInstance,nullptr);
    auto fg=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE|WS_EX_TOPMOST|WS_EX_NOREDIRECTIONBITMAP,cls.lpszClassName,L"",WS_POPUP,x+12,y+12,168,120,bg,nullptr,cls.hInstance,nullptr);
    pattern_window=bg;
    DWORD none=DWMSBT_NONE;
    DwmSetWindowAttribute(fg,DWMWA_SYSTEMBACKDROP_TYPE,&none,sizeof(none));
    MARGINS margins{};
    DwmExtendFrameIntoClientArea(fg,&margins);
    ShowWindow(bg,SW_SHOWNOACTIVATE); ShowWindow(fg,SW_SHOWNOACTIVATE);
    pulse::ui::WindowLiveGlass glass;
    const bool active=glass.Apply(fg,{},false);
    const bool clear_graph=glass.Active() && !glass.HasAnyBackdropSample() && !glass.CenterSamplesBackdrop();
    Settle();
    auto owned=[&](int at,HWND expected) { return WindowFromPoint({x+at,y+72})==expected ? Sample(x+at,y+72) : CLR_INVALID; };
    auto red=owned(95,fg), blue1=owned(96,fg), control1=owned(3,bg);
    pattern_color=RGB(25,25,240); InvalidateRect(bg,nullptr,FALSE); UpdateWindow(bg);
    Settle(); auto blue=owned(95,fg), red2=owned(96,fg), control2=owned(3,bg);
    printf("active=%d clear_graph=%d control=%06lx/%06lx center=%06lx/%06lx\n",active,clear_graph,control1,control2,red,blue);
    glass.Reset(); DestroyWindow(fg); DestroyWindow(bg); RoUninitialize();
    return active && clear_graph && control1!=CLR_INVALID && control2!=CLR_INVALID && control1!=control2 &&
        GetRValue(red)>GetBValue(red)+100 && GetBValue(blue1)>GetRValue(blue1)+100 &&
        GetBValue(blue)>GetRValue(blue)+100 && GetRValue(red2)>GetBValue(red2)+100 ? 0 : 1;
}
