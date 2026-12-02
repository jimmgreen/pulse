#include "../ui/window_refracted_underlay.h"
#include <d3d11.h>
#include <cstdio>
#include <vector>

using Microsoft::WRL::ComPtr;

int main() {
    ComPtr<ID3D11Device> gpu;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr, 0, D3D11_SDK_VERSION, &gpu, nullptr, nullptr))) return 2;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<ID2D1Factory1> factory;
    ComPtr<ID2D1Device> device;
    ComPtr<ID2D1DeviceContext> dc;
    if (FAILED(gpu.As(&dxgi)) || FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf())) ||
        FAILED(factory->CreateDevice(dxgi.Get(), &device)) ||
        FAILED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc))) return 3;

    constexpr UINT w = 192, h = 128;
    std::vector<UINT32> stripes(w*h);
    for (UINT y=0;y<h;++y) for (UINT x=0;x<w;++x) stripes[y*w+x]=(x%2)?0xffd0d0d0:0xff303030;
    auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1Bitmap1> source, target, staging;
    if (FAILED(dc->CreateBitmap({w,h},stripes.data(),4*w,props,&source))) return 4;
    props.bitmapOptions=D2D1_BITMAP_OPTIONS_TARGET;
    if (FAILED(dc->CreateBitmap({w,h},nullptr,0,props,&target))) return 5;
    props.bitmapOptions=D2D1_BITMAP_OPTIONS_CPU_READ|D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
    if (FAILED(dc->CreateBitmap({w,h},nullptr,0,props,&staging))) return 6;
    pulse::ui::WindowRefractedUnderlay underlay;
    pulse::ui::WindowGlassSettings s;
    s.pointer=false;
    auto draw=[&](int opacity, int shift, int& center0, int& center1, int& edge_changes) {
        s.opacity=opacity;
        dc->SetTarget(target.Get()); dc->BeginDraw(); dc->Clear(D2D1::ColorF(0,0.f));
        bool ok=underlay.Draw(dc.Get(),source.Get(),{-100,0,-100+int(w),int(h)},{-100+shift,0},
            {8,8,184,120},1,false,s);
        HRESULT hr=dc->EndDraw(); dc->SetTarget(nullptr);
        if (!ok || FAILED(hr) || FAILED(staging->CopyFromBitmap(nullptr,target.Get(),nullptr))) return false;
        D2D1_MAPPED_RECT map{};
        if (FAILED(staging->Map(D2D1_MAP_OPTIONS_READ,&map))) return false;
        auto pixel=[&](int x){return map.bits[64*map.pitch+4*x];};
        center0=pixel(96);center1=pixel(97);edge_changes=0;
        for(int x=10;x<30;++x) if(std::abs(int(pixel(x))-int(stripes[64*w+x+shift]&255))>24) ++edge_changes;
        staging->Unmap(); return true;
    };
    int a,b,e,c,d,unused,f,g;
    if(!draw(0,0,a,b,e)||!draw(0,1,c,d,unused)||!draw(100,0,f,g,unused)) return 7;
    std::printf("WARP native stripes: src=48,208 clear=%d,%d shifted=%d,%d opaque=%d,%d edge_changed=%d/20\n",a,b,c,d,f,g,e);
    return (b-a>145 && c-d>145 && std::abs(g-f)<8 && f-a>120 && e>=4)?0:1;
}
