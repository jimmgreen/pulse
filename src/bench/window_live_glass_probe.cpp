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
COLORREF color = RGB(240,25,25);
LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) {
        PAINTSTRUCT p{};
        HDC dc = BeginPaint(h,&p);
        HBRUSH b = CreateSolidBrush(color);
        FillRect(dc,&p.rcPaint,b); DeleteObject(b);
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
int main(int argc,char** argv) {
    if (FAILED(RoInitialize(RO_INIT_SINGLETHREADED))) return 2;
    SetProcessDPIAware();
    WNDCLASSW cls{};
    cls.lpfnWndProc=Proc; cls.lpszClassName=L"PulseLiveGlassProbe"; cls.hInstance=GetModuleHandleW(nullptr);
    RegisterClassW(&cls);
    if (argc==2 && strcmp(argv[1],"--hidden-graph")==0) {
        HWND target=CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP,cls.lpszClassName,L"",WS_POPUP,0,0,168,120,nullptr,nullptr,cls.hInstance,nullptr);
        pulse::ui::WindowLiveGlass graph;
        pulse::ui::WindowLiveGlassOptions options;
        bool basic=graph.Apply(target,options,false) && graph.Refracting();
        printf("basic_affine=%d\n", basic);
        options.frost_px=3; options.pointer=true;
        bool frosted=graph.Apply(target,options,false) && graph.Refracting();
        printf("frosted_affine=%d\n", frosted);
        options.dispersion_px=1;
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
        graph.Reset(); DestroyWindow(target); RoUninitialize();
        return applied && refracting ? 0 : 1;
    }
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA,0,&work,0);
    const int x=work.right-210, y=work.top+35;
    auto bg=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE|WS_EX_TOPMOST,cls.lpszClassName,L"",WS_POPUP,x,y,192,144,nullptr,nullptr,cls.hInstance,nullptr);
    auto fg=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE|WS_EX_TOPMOST|WS_EX_NOREDIRECTIONBITMAP,cls.lpszClassName,L"",WS_POPUP,x+12,y+12,168,120,bg,nullptr,cls.hInstance,nullptr);
    MARGINS margins{-1,-1,-1,-1};
    DwmExtendFrameIntoClientArea(fg,&margins);
    ShowWindow(bg,SW_SHOWNOACTIVATE); ShowWindow(fg,SW_SHOWNOACTIVATE);
    pulse::ui::WindowLiveGlass glass;
    const bool active=glass.Apply(fg,{},false), refracted=glass.Refracting();
    Settle(); auto red=Sample(x+96,y+72), control1=Sample(x+3,y+72);
    color=RGB(25,25,240); InvalidateRect(bg,nullptr,FALSE); UpdateWindow(bg);
    Settle(); auto blue=Sample(x+96,y+72), control2=Sample(x+3,y+72);
    printf("active=%d refracting_graph=%d control=%06lx/%06lx center=%06lx/%06lx\n",active,refracted,control1,control2,red,blue);
    glass.Reset(); DestroyWindow(fg); DestroyWindow(bg); RoUninitialize();
    return active && control1!=control2 && GetRValue(red)>GetBValue(red)+30 && GetBValue(blue)>GetRValue(blue)+30 ? 0 : 1;
}
