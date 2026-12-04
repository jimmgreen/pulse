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
LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) {
        PAINTSTRUCT p{};
        HDC dc = BeginPaint(h,&p);
        if (h==pattern_window) {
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
        bool basic=graph.Apply(target,options,false) && graph.Refracting() && !graph.CenterSamplesBackdrop();
        HWND redirected=CreateWindowExW(0,cls.lpszClassName,L"",WS_POPUP,0,0,168,120,nullptr,nullptr,cls.hInstance,nullptr);
        pulse::ui::WindowLiveGlass second;
        DwmSetWindowAttribute(redirected,DWMWA_SYSTEMBACKDROP_TYPE,&none,sizeof(none));
        bool rejects_redirected=!second.Apply(redirected,options,false);
        DestroyWindow(redirected);
        printf("rejects_mica=%d rejects_redirected=%d clear_center_samples_backdrop=%d\n",
            rejects_mica,rejects_redirected,graph.CenterSamplesBackdrop());
        printf("basic_affine=%d\n", basic);
        options.frost_px=3; options.pointer=true;
        bool frosted=graph.Apply(target,options,false) && graph.Refracting() && graph.CenterSamplesBackdrop();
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
        bool applied=SUCCEEDED(hr) && graph.Apply(target,options,false,swap.Get()), refracting=graph.Refracting();
        printf("swapchain_hr=%08lx dispersing_graph=%d\n",hr,graph.Dispersing());
        graph.SetPointer(0,0);
        printf("hidden=%d applied=%d refraction_graph=%d (no pixel verification)\n",!IsWindowVisible(target),applied,refracting);
        bool clear_swap=applied && !graph.CenterSamplesBackdrop();
        printf("clear_swap_no_center_sample=%d\n",clear_swap);
        graph.Reset(); DestroyWindow(target); RoUninitialize();
        return rejects_mica && rejects_redirected && basic && frosted && clear_swap && refracting ? 0 : 1;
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
    const bool active=glass.Apply(fg,{},false), refracted=glass.Refracting();
    Settle();
    auto owned=[&](int at,HWND expected) { return WindowFromPoint({x+at,y+72})==expected ? Sample(x+at,y+72) : CLR_INVALID; };
    auto red=owned(95,fg), blue1=owned(96,fg), control1=owned(3,bg);
    pattern_color=RGB(25,25,240); InvalidateRect(bg,nullptr,FALSE); UpdateWindow(bg);
    Settle(); auto blue=owned(95,fg), red2=owned(96,fg), control2=owned(3,bg);
    printf("active=%d refracting_graph=%d control=%06lx/%06lx center=%06lx/%06lx\n",active,refracted,control1,control2,red,blue);
    glass.Reset(); DestroyWindow(fg); DestroyWindow(bg); RoUninitialize();
    return active && refracted && control1!=CLR_INVALID && control2!=CLR_INVALID && control1!=control2 &&
        GetRValue(red)>GetBValue(red)+100 && GetBValue(blue1)>GetRValue(blue1)+100 &&
        GetBValue(blue)>GetRValue(blue)+100 && GetRValue(red2)>GetBValue(red2)+100 ? 0 : 1;
}
