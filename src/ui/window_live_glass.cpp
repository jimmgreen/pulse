#include "window_live_glass.h"
#include "window_material.h"
#include "window_glass_tint.h"
#include "../common/os_version.h"
#include <DispatcherQueue.h>
#include <dwmapi.h>
#include <d2d1effects.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Composition.Desktop.h>
#include <winrt/Windows.Graphics.Effects.h>
#include <windows.ui.composition.interop.h>
#include <windows.graphics.effects.interop.h>
#include <algorithm>
#include <cmath>
#include <array>
#include <vector>
#include <dxgi1_2.h>

namespace pulse::ui {
namespace {
using namespace winrt;
using namespace winrt::Windows::UI::Composition;
using namespace winrt::Windows::Graphics::Effects;
namespace abi = ABI::Windows::Graphics::Effects;

// Each narrow edge band samples its own offset from the live DWM input.
// Unlike D2D DisplacementMap, GaussianBlur / Saturation / AffineTransform2D are
// supported by Composition (with automatic graceful fallback when a Windows build
// blocks AffineTransform2D on HostBackdropBrush).
struct Shift : implements<Shift, IGraphicsEffect, IGraphicsEffectSource, abi::IGraphicsEffectD2D1Interop> {
    enum class Op { Shift, Blur, Saturation, Channel, Add };
    Op op;
    float dx, dy;
    IGraphicsEffectSource first{nullptr}, second{nullptr};
    hstring name;
    Shift(Op type, float x, float y, IGraphicsEffectSource a, IGraphicsEffectSource b = nullptr)
        : op(type), dx(x), dy(y), first(a), second(b) {}
    hstring Name() const { return name; }
    void Name(hstring const& n) { name = n; }
    HRESULT __stdcall GetEffectId(GUID* id) noexcept override {
        if (!id) return E_POINTER;
        switch (op) {
        case Op::Shift: *id = CLSID_D2D12DAffineTransform; break;
        case Op::Blur: *id = CLSID_D2D1GaussianBlur; break;
        case Op::Saturation: *id = CLSID_D2D1Saturation; break;
        case Op::Channel: *id = CLSID_D2D1ColorMatrix; break;
        case Op::Add: *id = CLSID_D2D1Composite; break;
        }
        return S_OK;
    }
    HRESULT __stdcall GetNamedPropertyMapping(LPCWSTR, UINT*, abi::GRAPHICS_EFFECT_PROPERTY_MAPPING*) noexcept override { return E_INVALIDARG; }
    HRESULT __stdcall GetPropertyCount(UINT* n) noexcept override {
        if (!n) return E_POINTER;
        if (op == Op::Shift) *n = 4;
        else if (op == Op::Add || op == Op::Saturation) *n = 1;
        else *n = 3;
        return S_OK;
    }
    HRESULT __stdcall GetProperty(UINT i, ABI::Windows::Foundation::IPropertyValue** p) noexcept override {
        if (!p) return E_POINTER;
        *p = nullptr;
        try {
            using PV = winrt::Windows::Foundation::PropertyValue;
            winrt::Windows::Foundation::IInspectable value{nullptr};
            const float matrix[]{1, 0, 0, 1, dx, dy};
            if (op == Op::Blur) {
                if (i == 0) value = PV::CreateSingle(dx);
                else if (i == 1) value = PV::CreateUInt32(D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED);
                else if (i == 2) value = PV::CreateUInt32(D2D1_BORDER_MODE_HARD);
                else return E_INVALIDARG;
            } else if (op == Op::Saturation) {
                if (i != 0) return E_INVALIDARG;
                value = PV::CreateSingle(dx);
            } else if (op == Op::Channel) {
                float channel[20]{};
                channel[static_cast<int>(dx)*5] = 1;
                channel[15] = 1;
                if (i == 0) value = PV::CreateSingleArray(channel);
                else if (i == 1) value = PV::CreateUInt32(D2D1_COLORMATRIX_ALPHA_MODE_PREMULTIPLIED);
                else if (i == 2) value = PV::CreateBoolean(true);
                else return E_INVALIDARG;
            } else if (op == Op::Add) {
                if (i) return E_INVALIDARG;
                value = PV::CreateUInt32(D2D1_COMPOSITE_MODE_PLUS);
            } else switch (i) {
            case D2D1_2DAFFINETRANSFORM_PROP_INTERPOLATION_MODE: value = PV::CreateUInt32(D2D1_INTERPOLATION_MODE_LINEAR); break;
            case D2D1_2DAFFINETRANSFORM_PROP_BORDER_MODE: value = PV::CreateUInt32(D2D1_BORDER_MODE_HARD); break;
            case D2D1_2DAFFINETRANSFORM_PROP_TRANSFORM_MATRIX: value = PV::CreateSingleArray(matrix); break;
            case D2D1_2DAFFINETRANSFORM_PROP_SHARPNESS: value = PV::CreateSingle(0.f); break;
            default: return E_INVALIDARG;
            }
            return winrt::get_unknown(value)->QueryInterface(IID_PPV_ARGS(p));
        } catch (...) { return to_hresult(); }
    }
    HRESULT __stdcall GetSourceCount(UINT* n) noexcept override {
        if (!n) return E_POINTER;
        *n = second ? 2 : 1;
        return S_OK;
    }
    HRESULT __stdcall GetSource(UINT i, abi::IGraphicsEffectSource** s) noexcept override {
        if (!s) return E_POINTER;
        *s = nullptr;
        if (i > 1 || (i == 1 && !second)) return E_INVALIDARG;
        return winrt::get_unknown(i == 0 ? first : second)->QueryInterface(IID_PPV_ARGS(s));
    }
};

bool EnsureQueue() {
    if (winrt::Windows::System::DispatcherQueue::GetForCurrentThread()) return true;
    static HMODULE module = LoadLibraryW(L"CoreMessaging.dll");
    if (!module) return false;
    using CreateQueue = HRESULT(WINAPI*)(DispatcherQueueOptions, ABI::Windows::System::IDispatcherQueueController**);
    static auto create = reinterpret_cast<CreateQueue>(GetProcAddress(module, "CreateDispatcherQueueController"));
    static thread_local winrt::Windows::System::DispatcherQueueController owner{nullptr};
    DispatcherQueueOptions opts{sizeof(opts), DQTYPE_THREAD_CURRENT, DQTAT_COM_STA};
    return create && SUCCEEDED(create(opts, reinterpret_cast<ABI::Windows::System::IDispatcherQueueController**>(put_abi(owner))));
}
}
struct WindowLiveGlass::Impl {
    HWND hwnd{};
    BOOL previous{};
    bool changed{}, dark{}, refracting{}, chromatic{};
    int width{}, height{};
    WindowLiveGlassOptions options;
    winrt::Windows::UI::Composition::Compositor compositor{nullptr};
    Desktop::DesktopWindowTarget target{nullptr};
    CompositionBrush behind{nullptr};
    IDXGISwapChain* foreground{};
    CompositionSurfaceBrush foreground_brush{nullptr};
    struct Highlight { SpriteVisual visual; float nx, ny, strength; };
    std::vector<Highlight> highlights;
    ~Impl() {
        if (target) { try { target.Root(nullptr); } catch (...) {} }
        if (changed && IsWindow(hwnd))
            DwmSetWindowAttribute(hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &previous, sizeof(previous));
    }
};
WindowLiveGlass::WindowLiveGlass() = default;
WindowLiveGlass::~WindowLiveGlass() = default;
void WindowLiveGlass::Reset() noexcept { impl_.reset(); }
bool WindowLiveGlass::Refracting() const noexcept { return impl_ && impl_->refracting; }
bool WindowLiveGlass::Dispersing() const noexcept { return impl_ && impl_->chromatic; }
bool WindowLiveGlass::CenterSamplesBackdrop() const noexcept {
    if (!impl_) return false;
    try {
        const float x=impl_->width*.5f, y=impl_->height*.5f;
        for (const auto& v: impl_->target.Root().as<ContainerVisual>().Children()) {
            if (v.Comment()!=L"BackdropSample") continue;
            const auto o=v.Offset(); const auto size=v.Size();
            if (x>=o.x && x<o.x+size.x && y>=o.y && y<o.y+size.y) return true;
        }
    } catch (...) { return true; }
    return false;
}
void WindowLiveGlass::SetPointer(float x, float y) noexcept {
    if (!impl_ || impl_->highlights.empty()) return;
    try {
        x -= impl_->width*.5f; y -= impl_->height*.5f;
        const float length = std::max(std::hypot(x,y),1.f);
        for (const auto& h : impl_->highlights) h.visual.Opacity(std::clamp((h.nx*x+h.ny*y)/length,0.f,1.f));
    } catch (...) {}
}
bool WindowLiveGlass::Apply(HWND hwnd, const WindowLiveGlassOptions& options, bool dark, IDXGISwapChain* foreground) noexcept {
    try {
        if (impl_ && (impl_->hwnd != hwnd || impl_->foreground != foreground)) Reset();
        RECT r{};
        if (!GetClientRect(hwnd, &r) || r.right <= 0 || r.bottom <= 0 || os::TrueWindowsBuild() < 22000) return false;
        const bool clear_center = options.frost_px <= 0.0f;
        if (clear_center) {
            DWORD backdrop{};
            const bool no_redirection=(GetWindowLongPtrW(hwnd,GWL_EXSTYLE)&WS_EX_NOREDIRECTIONBITMAP)!=0;
            if (!no_redirection || FAILED(DwmGetWindowAttribute(hwnd,DWMWA_SYSTEMBACKDROP_TYPE,&backdrop,sizeof(backdrop))) ||
                    backdrop!=DWMSBT_NONE) { Reset(); return false; }
            if (foreground && (!impl_ || impl_->options.frost_px>0.0f)) {
                winrt::com_ptr<IDXGISwapChain1> chain;
                DXGI_SWAP_CHAIN_DESC1 desc{};
                if (FAILED(foreground->QueryInterface(IID_PPV_ARGS(chain.put()))) ||
                    FAILED(chain->GetDesc1(&desc)) || desc.AlphaMode!=DXGI_ALPHA_MODE_PREMULTIPLIED) {
                    Reset(); return false;
                }
            }
        }
        if (!impl_) {
            if (!EnsureQueue()) return false;
            auto p = std::make_unique<Impl>();
            p->hwnd = hwnd;
            DwmGetWindowAttribute(hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &p->previous, sizeof(p->previous));
            BOOL yes = TRUE;
            check_hresult(DwmSetWindowAttribute(hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &yes, sizeof(yes)));
            p->changed = true;
            p->compositor = winrt::Windows::UI::Composition::Compositor();
            auto interop = p->compositor.as<ABI::Windows::UI::Composition::Desktop::ICompositorDesktopInterop>();
            check_hresult(interop->CreateDesktopWindowTarget(hwnd, FALSE,
                reinterpret_cast<ABI::Windows::UI::Composition::Desktop::IDesktopWindowTarget**>(put_abi(p->target))));
            p->behind = p->compositor.CreateHostBackdropBrush();
            if (foreground) {
                auto surface_interop = p->compositor.as<ABI::Windows::UI::Composition::ICompositorInterop>();
                ICompositionSurface surface{nullptr};
                check_hresult(surface_interop->CreateCompositionSurfaceForSwapChain(foreground,
                    reinterpret_cast<ABI::Windows::UI::Composition::ICompositionSurface**>(put_abi(surface))));
                p->foreground_brush = p->compositor.CreateSurfaceBrush(surface);
                p->foreground_brush.Stretch(CompositionStretch::Fill);
                p->foreground = foreground;
            }
            impl_ = std::move(p);
        }
        auto& p = *impl_;
        if (p.width == r.right && p.height == r.bottom && p.options == options && p.dark == dark) return true;
        auto root = p.compositor.CreateContainerVisual();
        const float w = static_cast<float>(r.right), h = static_cast<float>(r.bottom);
        auto rect = [&](float x, float y, float width, float height, const CompositionBrush& brush) {
            if (width <= 0 || height <= 0) return SpriteVisual{nullptr};
            auto v = p.compositor.CreateSpriteVisual();
            v.Offset({x,y,0}); v.Size({width,height}); v.Brush(brush);
            root.Children().InsertAtTop(v);
            return v;
        };
        std::vector<Impl::Highlight> highlights;
        IGraphicsEffectSource input = CompositionEffectSourceParameter(L"Behind");

        auto effect = [&](const IGraphicsEffect& node) {
            auto brush = p.compositor.CreateEffectFactory(node).CreateBrush();
            brush.SetSourceParameter(L"Behind",p.behind);
            return brush;
        };
        CompositionBrush center_brush{nullptr};
        if (!clear_center) {
            // WacOS Path B fallback chain: Blur+Saturation -> Blur -> raw HostBackdropBrush.
            const float sigma = std::clamp(options.frost_px, .5f, 30.f);
            const float sat = std::clamp(options.saturation, 0.0f, 2.5f);
            auto blur = make<Shift>(Shift::Op::Blur, sigma, 0.f, input);
            if (std::fabs(sat - 1.0f) > 0.01f) {
                try {
                    auto vibrant = make<Shift>(Shift::Op::Saturation, sat, 0.f, blur.as<IGraphicsEffectSource>());
                    center_brush = effect(vibrant);
                } catch (const hresult_error&) {
                    center_brush = nullptr;
                }
            }
            if (!center_brush) {
                try { center_brush = effect(blur); }
                catch (const hresult_error&) { center_brush = p.behind; }
            }
            rect(0, 0, w, h, center_brush).Comment(L"BackdropSample");
        }
        const float bevel = std::clamp(options.edge_px, 0.f, std::max(0.f,std::min(w,h)*.5f-1.f));
        const float angle = options.angle_degrees * .0174532925f;
        const D2D1_COLOR_F tint = TintGlass(dark ? D2D1::ColorF(20 / 255.f, 23 / 255.f, 31 / 255.f)
                                                 : D2D1::ColorF(251 / 255.f, 253 / 255.f, 1.f), dark);
        const auto channel = [](float v) { return static_cast<uint8_t>(std::clamp(v, 0.f, 1.f) * 255.f + .5f); };
        const uint8_t tr = channel(tint.r), tg = channel(tint.g), tb = channel(tint.b);
        auto alpha = [](float f) { return static_cast<uint8_t>(std::clamp(f, 0.f, 1.f)*255.f+.5f); };
        bool shifted = false, chromatic = options.dispersion_px > .01f;
        try {
            const int bands = std::clamp(static_cast<int>(std::ceil(bevel)), 1, 4);
            for (int band=0; band<bands && bevel>=.5f && options.displacement_px>0; ++band) {
                const float a = std::round(bevel*band/bands), b = std::round(bevel*(band+1)/bands), t = b-a;
                const float strength = 1.f - (band+.5f)/bands;
                auto strip = [&](float x,float y,float width,float height,float nx,float ny) {
                    float d = options.displacement_px*strength*strength;
                    auto shift = [&](float distance) {
                        auto blurred = make<Shift>(Shift::Op::Blur,std::clamp(options.frost_px,.5f,30.f),0.f,input);
                        return make<Shift>(Shift::Op::Shift, distance*nx, distance*ny,blurred.as<IGraphicsEffectSource>());
                    };
                    IGraphicsEffect node = shift(d);
                    if (chromatic) {
                        IGraphicsEffectSource result{nullptr};
                        for (int i=0; i<3; ++i) {
                            auto channel = make<Shift>(Shift::Op::Channel,static_cast<float>(i),0.f,
                                shift(d+(i-1)*strength*options.dispersion_px).as<IGraphicsEffectSource>()).as<IGraphicsEffectSource>();
                            result = result ? make<Shift>(Shift::Op::Add,0.f,0.f,result,channel).as<IGraphicsEffectSource>() : channel;
                        }
                        node = result.as<IGraphicsEffect>();
                    }
                    CompositionEffectBrush brush{nullptr};
                    try { brush = effect(node); }
                    catch (const hresult_error&) {
                        if (!chromatic) throw;
                        chromatic = false;
                        brush = effect(shift(d));
                    }
                    if (auto sample=rect(x,y,width,height,brush)) sample.Comment(L"BackdropSample");
                    float shine = std::max(0.f, nx*std::cos(angle)+ny*std::sin(angle));
                    if ((shine>0 || options.pointer) && options.glare>0) {
                        auto v = rect(x,y,width,height,p.compositor.CreateColorBrush({alpha(strength*options.glare),255,255,255}));
                        if (v) {
                            v.Opacity(shine);
                            if (options.pointer) highlights.push_back({v,nx,ny,strength});
                        }
                    }
                };
                strip(a,a,w-2*a,t,0,-1); strip(a,h-b,w-2*a,t,0,1);
                strip(a,b,t,h-2*b,-1,0); strip(w-b,b,t,h-2*b,1,0);
                shifted = true;
            }
        } catch (const hresult_error& e) {
            LogWindowMaterial("window glass affine effect unavailable hr=%08lX",static_cast<unsigned long>(e.code().value));
            root.Children().RemoveAll();
            if (center_brush) rect(0,0,w,h,center_brush).Comment(L"BackdropSample");
            shifted = false; highlights.clear();
        }
        if (alpha(options.tint_opacity)>0)
            rect(0,0,w,h,p.compositor.CreateColorBrush({alpha(options.tint_opacity),tr,tg,tb}));
        // Crisp 1px directional Fresnel specular rim around the window perimeter when blurred fallback is active.
        if (!clear_center && options.glare > 0.01f && w > 4.f && h > 4.f) {
            const uint8_t rim_a = alpha(std::clamp(options.glare * (dark ? 1.15f : 1.50f), 0.10f, 0.44f));
            auto rim_brush = p.compositor.CreateColorBrush({rim_a, 255, 255, 255});
            rect(0, 0, w, 1.f, rim_brush);
            rect(0, 1.f, 1.f, h - 2.f, rim_brush);
            const uint8_t sub_a = alpha(std::clamp(options.glare * (dark ? 0.55f : 0.72f), 0.05f, 0.22f));
            auto sub_brush = p.compositor.CreateColorBrush({sub_a, 255, 255, 255});
            rect(0, h - 1.f, w, 1.f, sub_brush);
            rect(w - 1.f, 1.f, 1.f, h - 2.f, sub_brush);
        }
        if (p.foreground_brush) rect(0,0,w,h,p.foreground_brush);
        p.target.Root(root);
        p.highlights = std::move(highlights);
        p.width=r.right; p.height=r.bottom; p.dark=dark; p.options=options; p.refracting=shifted;
        p.chromatic=shifted && chromatic;
        return true;
    } catch (const hresult_error& e) {
        LogWindowMaterial("window live glass unavailable hr=%08lX",static_cast<unsigned long>(e.code().value));
    } catch (...) {}
    Reset();
    return false;
}
}
