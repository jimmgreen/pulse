#include "../ui/window_refracted_underlay.h"
#include "../ui/layer_alphas.h"
#include <d3d11.h>
#include <cstdio>
#include <cstring>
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
    for (UINT y=40;y<56;++y) for (UINT x=0;x<w;++x) stripes[y*w+x]=x<96?0xff000000:0xffffffff;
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
    int step_width=0,step_contrast=0;
    bool legacy=false;
    const auto base_layers=pulse::ui::ComputeLayerAlphas(false,true,true,false,14,14,10);
    const auto clear_layers=pulse::ui::ClearGlassFrameLayers(base_layers);
    const float old_card=1.f-(1.f-base_layers.title)*(1.f-base_layers.sheet)*(1.f-base_layers.card);
    if(std::abs(clear_layers.card-old_card)>.0001f || clear_layers.title!=0 || clear_layers.sheet!=0) return 8;
    for (bool dark : {false,true}) for (int frame : {0,10,100}) {
        const auto old=pulse::ui::ComputeLayerAlphas(false,true,true,dark,60,14,frame);
        const auto clear=pulse::ui::ClearGlassFrameLayers(old);
        const float coverage=1.f-(1.f-old.title)*(1.f-old.sheet)*(1.f-old.card);
        if(std::abs(clear.card-coverage)>.0001f || clear.pane!=old.pane) return 8;
    }
    ComPtr<ID2D1SolidColorBrush> brush;
    if(FAILED(dc->CreateSolidColorBrush(D2D1::ColorF(.85f,.85f,.85f),&brush))) return 9;
    auto draw=[&](int opacity, int shift, int& center0, int& center1, int& edge_changes) {
        s.opacity=opacity;
        dc->SetTarget(target.Get()); dc->BeginDraw(); dc->Clear(D2D1::ColorF(0,0.f));
        bool ok=underlay.DrawPanels(dc.Get(),source.Get(),{-100,0,-100+int(w),int(h)},{-100+shift,0},
            {0,0,192,128}, {{{8,8,184,120},{}}},1,false,s);
        const auto layers=legacy?base_layers:clear_layers;
        brush->SetOpacity(layers.title); dc->FillRectangle({8,8,184,120},brush.Get());
        brush->SetOpacity(layers.sheet); dc->FillRectangle({8,32,184,120},brush.Get());
        HRESULT hr=dc->EndDraw(); dc->SetTarget(nullptr);
        if (!ok || FAILED(hr) || FAILED(staging->CopyFromBitmap(nullptr,target.Get(),nullptr))) return false;
        D2D1_MAPPED_RECT map{};
        if (FAILED(staging->Map(D2D1_MAP_OPTIONS_READ,&map))) return false;
        auto pixel=[&](int x){return map.bits[64*map.pitch+4*x];};
        center0=pixel(96);center1=pixel(97);edge_changes=0;
        for(int x=8;x<12;++x) if(std::abs(int(pixel(x))-int(stripes[64*w+x+shift]&255))>24) ++edge_changes;
        if (!legacy && opacity==0) for (UINT y=0;y<h;++y) for (UINT x=0;x<w-shift;++x) {
            if (x>=8 && x<184 && y>=8 && y<120) continue;
            const auto* actual=map.bits+y*map.pitch+4*x;
            if (std::memcmp(actual,&stripes[y*w+x+shift],4)!=0) { staging->Unmap(); return false; }
        }
        auto step=[&](int x){return map.bits[48*map.pitch+4*x];};
        step_contrast=step(118)-step(76);
        step_width=0;
        for(int x=76;x<=118;++x) if (step(x)>step(76)+step_contrast*.1f &&
            step(x)<step(118)-step_contrast*.1f) ++step_width;
        staging->Unmap(); return true;
    };
    int a,b,e,c,d,unused,f,g;
    legacy=true;
    if(!draw(0,0,a,b,e)) return 7;
    const int before_contrast=step_contrast,before_width=step_width;
    legacy=false;
    if(!draw(0,0,a,b,e)) return 7;
    const int after_contrast=step_contrast,after_width=step_width;
    if(!draw(15,0,c,d,unused)) return 7;
    std::printf("black/white step old=%d/%dpx new=%d/%dpx opacity15=%d/%dpx card=%.4f=>%.4f\n",
        before_contrast,before_width,after_contrast,after_width,step_contrast,step_width,old_card,clear_layers.card);
    if(after_contrast<245 || after_width>1 || step_contrast<235 || after_contrast<before_contrast+80) return 10;
    if(!draw(0,1,c,d,unused)||!draw(100,0,f,g,unused)) return 7;
    std::printf("WARP native stripes: src=48,208 clear=%d,%d shifted=%d,%d opaque=%d,%d rim_changed=%d/4\n",a,b,c,d,f,g,e);
    // A narrow external window covers only this physical-pixel rectangle. Exact
    // pixels in the magenta base must survive everywhere else, including its four edges.
    constexpr UINT cw=79,ch=52;
    constexpr int left=45,top=33;
    std::vector<UINT32> crop(cw*ch);
    for(UINT y=0;y<ch;++y) for(UINT x=0;x<cw;++x)
        crop[y*cw+x]=((x+y)%2) ? 0xffd0d0d0 : 0xff303030;
    props.bitmapOptions=D2D1_BITMAP_OPTIONS_NONE;
    ComPtr<ID2D1Bitmap1> part;
    if(FAILED(dc->CreateBitmap({cw,ch},crop.data(),4*cw,props,&part))) return 11;
    dc->SetTarget(target.Get()); dc->BeginDraw(); dc->Clear(D2D1::ColorF(1.f,0.f,1.f,1.f));
    s.opacity=0;
    const RECT sample{-700+left,-150+top,-700+left+static_cast<int>(cw),-150+top+static_cast<int>(ch)};
    const bool partial=underlay.Draw(dc.Get(),part.Get(),sample,{-700,-150},{8,8,184,120},1,false,s);
    const HRESULT partial_hr=dc->EndDraw(); dc->SetTarget(nullptr);
    if(!partial || FAILED(partial_hr) || FAILED(staging->CopyFromBitmap(nullptr,target.Get(),nullptr))) return 11;
    D2D1_MAPPED_RECT map{};
    if(FAILED(staging->Map(D2D1_MAP_OPTIONS_READ,&map))) return 11;
    unsigned untouched=0, changed_outside=0, aligned=0, wrong_inside=0;
    for(int y=0;y<static_cast<int>(h);++y) for(int x=0;x<static_cast<int>(w);++x) {
        const BYTE* p=map.bits+map.pitch*y+4*x;
        if(x<left || x>=left+static_cast<int>(cw) || y<top || y>=top+static_cast<int>(ch)) {
            if(p[0]!=255 || p[1]!=0 || p[2]!=255 || p[3]!=255) ++changed_outside;
            else ++untouched;
        } else if(x>=55 && x<115 && y>=40 && y<80) {
            int expected=((x-left+y-top)%2) ? 208 : 48;
            if(std::abs(int(p[1])-expected)>8) ++wrong_inside;
            else ++aligned;
        }
    }
    staging->Unmap();
    std::printf("partial GPU readback: preserved=%u changed_outside=%u aligned=%u wrong_inside=%u\n",
                untouched,changed_outside,aligned,wrong_inside);
    if(changed_outside || wrong_inside || !untouched || !aligned) return 12;
    return (b-a>145 && c-d>145 && std::abs(g-f)<8 && f-a>120 && e>=1)?0:1;
}
