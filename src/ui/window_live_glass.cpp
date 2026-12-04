#include "window_live_glass.h"
#include "window_glass_pointer.h"
#include "window_glass_queue.h"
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

// WUC graphs are UI-apartment-bound. Only active native pointer lenses are
// linked here; dispatch needs neither a USER32 call nor a heap allocation.
struct PointerBinding {
    static inline thread_local PointerBinding* first = nullptr;
    HWND hwnd{};
    WindowLiveGlass* lens{};
    PointerBinding* next{};
    static PointerBinding* Find(HWND window) noexcept {
        for (auto* b = first; b; b = b->next) if (b->hwnd == window) return b;
        return nullptr;
    }
    void Clear() noexcept {
        if (!hwnd) return;
        auto** pos = &first;
        while (*pos && *pos != this) pos = &(*pos)->next;
        if (*pos == this) *pos = next;
        hwnd = nullptr; lens = nullptr; next = nullptr;
    }
    void Bind(HWND window, WindowLiveGlass* owner) noexcept {
        if (hwnd == window && lens == owner) return;
        Clear();
        if (auto* old = Find(window)) old->Clear();
        hwnd = window; lens = owner; next = first; first = this;
    }
    ~PointerBinding() { Clear(); }
};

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

thread_local winrt::Windows::System::DispatcherQueueController owned_queue{nullptr};

bool EnsureQueue() {
    if (winrt::Windows::System::DispatcherQueue::GetForCurrentThread()) return true;
    static HMODULE module = LoadLibraryW(L"CoreMessaging.dll");
    if (!module) return false;
    using CreateQueue = HRESULT(WINAPI*)(DispatcherQueueOptions, ABI::Windows::System::IDispatcherQueueController**);
    static auto create = reinterpret_cast<CreateQueue>(GetProcAddress(module, "CreateDispatcherQueueController"));
    DispatcherQueueOptions opts{sizeof(opts), DQTYPE_THREAD_CURRENT, DQTAT_COM_STA};
    return create && SUCCEEDED(create(opts, reinterpret_cast<ABI::Windows::System::IDispatcherQueueController**>(put_abi(owned_queue))));
}
}
HRESULT ShutdownOwnedWindowGlassQueue() noexcept {
    auto owner = std::move(owned_queue);
    if (!owner) return S_FALSE;
    // The Win32 queue created on a caller's STA must finish shutdown while
    // that apartment can still service posted messages. In particular, do
    // not leave its final Release to the DLL/thread-local destructor.
    bool quit = false;
    int exit_code = 0;
    HRESULT result = S_OK;
    try {
        const auto shutdown = owner.ShutdownQueueAsync();
        using winrt::Windows::Foundation::AsyncStatus;
        while (shutdown.Status() == AsyncStatus::Started) {
            MSG msg{};
            if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) { quit = true; exit_code = static_cast<int>(msg.wParam); }
                else { TranslateMessage(&msg); DispatchMessageW(&msg); }
            } else MsgWaitForMultipleObjectsEx(0, nullptr, 10, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
        shutdown.GetResults();
    } catch (...) { result = winrt::to_hresult(); }
    if (quit) PostQuitMessage(exit_code);
    return result;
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
    ContainerVisual lens{nullptr}, overlay_host{nullptr};
    std::vector<WindowGlassOverlay> overlays;
    std::vector<SpriteVisual> optical_sprites;
    IDXGISwapChain* foreground{};
    CompositionSurfaceBrush foreground_brush{nullptr};
    struct Highlight { SpriteVisual visual; float nx, ny, strength; };
    std::vector<Highlight> highlights;
    CompositionPropertySet pointer_properties{nullptr};
    PointerBinding pointer_binding;
    float last_x{}, last_y{};
    bool has_pointer{};
    ~Impl() {
        pointer_binding.Clear();
        if (target) { try { target.Root(nullptr); target.Close(); } catch (...) {} }
        // Each lens owns this compositor. Release its desktop transport
        // before a foreign STA returns to its own message loop.
        if (compositor) { try { compositor.Close(); } catch (...) {} }
        if (changed && IsWindow(hwnd))
            DwmSetWindowAttribute(hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &previous, sizeof(previous));
    }
};
WindowLiveGlass::WindowLiveGlass() = default;
WindowLiveGlass::~WindowLiveGlass() = default;
void WindowLiveGlass::Reset() noexcept { impl_.reset(); }
bool WindowLiveGlass::Refracting() const noexcept { return impl_ && impl_->refracting; }
bool WindowLiveGlass::Dispersing() const noexcept { return impl_ && impl_->chromatic; }
#ifdef PULSE_WUC_CAPTURE_PROBE
HRESULT WindowLiveGlass::QuerySceneForProbe(void** scene, void** left, void** right) const noexcept {
    if (!scene) return E_POINTER;
    *scene = nullptr;
    if (!impl_ || !impl_->target) return E_UNEXPECTED;
    try {
        auto root = impl_->target.Root();
        root.Size({static_cast<float>(impl_->width), static_cast<float>(impl_->height)});
        if (left && right && isolated_backdrop_) {
            auto group = impl_->compositor.CreateContainerVisual();
            const float split = root.Size().x * .5f;
            group.Size(root.Size());
            for (int i = 0; i != 2; ++i) {
                auto sprite = impl_->compositor.CreateSpriteVisual();
                auto brush = impl_->compositor.CreateColorBrush({255,0,0,0});
                sprite.Brush(brush);
                sprite.Size({split,group.Size().y});
                sprite.Offset({i*split,0,0});
                group.Children().InsertAtTop(sprite);
                winrt::check_hresult(winrt::get_unknown(brush)->QueryInterface(IID_IUnknown, i ? right : left));
            }
            root.as<ContainerVisual>().Children().InsertAtBottom(group);
        }
        return winrt::get_unknown(root)->QueryInterface(IID_IUnknown,scene);
    } catch (...) { return winrt::to_hresult(); }
}
#endif
bool WindowLiveGlass::CenterSamplesBackdrop() const noexcept {
    if (!impl_) return false;
    try {
        if (!impl_->lens) return false;
        const auto bounds=impl_->lens.Size();
        const float x=bounds.x*.5f, y=bounds.y*.5f;
        for (const auto& v: impl_->lens.Children()) {
            if (v.Comment()!=L"BackdropSample") continue;
            const auto o=v.Offset(); const auto size=v.Size();
            if (x>=o.x && x<o.x+size.x && y>=o.y && y<o.y+size.y) return true;
        }
    } catch (...) { return true; }
    return false;
}
bool WindowLiveGlass::SetOverlays(std::span<const WindowGlassOverlay> cards) noexcept {
    if (!impl_ || !impl_->overlay_host || !impl_->lens) return false;
    auto& p = *impl_;
    if (std::equal(cards.begin(), cards.end(), p.overlays.begin(), p.overlays.end())) return true;
    try {
        auto group = p.compositor.CreateContainerVisual();
        const auto extent = p.lens.Size();
        for (const auto& card : cards) {
            const float w = card.right - card.left, h = card.bottom - card.top;
            if (w < 1 || h < 1 || card.opacity <= 0) continue;
            auto lens = p.compositor.CreateContainerVisual();
            lens.Offset({card.left, card.top, 0});
            lens.Size({w, h});
            lens.Opacity(std::clamp(card.opacity, 0.f, 1.f));
            auto shape = p.compositor.CreateRoundedRectangleGeometry();
            shape.Size({w, h});
            const float radius = std::clamp(card.radius, 0.f, std::min(w, h) * .5f);
            shape.CornerRadius({radius, radius});
            lens.Clip(p.compositor.CreateGeometricClip(shape));
            // Reuse the compiled HostBackdrop + blur + shifted spectral brushes.
            // Preserve their thickness in pixels, including right/bottom anchoring.
            for (const auto& model : p.optical_sprites) {
                auto pos = model.Offset();
                auto size = model.Size();
                if (size.x > extent.x * .5f) size.x += w - extent.x;
                else if (pos.x >= extent.x * .5f) pos.x += w - extent.x;
                if (size.y > extent.y * .5f) size.y += h - extent.y;
                else if (pos.y >= extent.y * .5f) pos.y += h - extent.y;
                if (size.x <= 0 || size.y <= 0) continue;
                auto sprite = p.compositor.CreateSpriteVisual();
                sprite.Size(size); sprite.Offset(pos);
                sprite.Brush(model.Brush()); sprite.Opacity(model.Opacity());
                lens.Children().InsertAtTop(sprite);
            }
            group.Children().InsertAtTop(lens);
        }
        p.overlay_host.Children().RemoveAll();
        p.overlay_host.Children().InsertAtTop(group);
        p.overlays.assign(cards.begin(), cards.end());
        return true;
    } catch (...) {
        p.overlays.clear();
        try { p.overlay_host.Children().RemoveAll(); } catch (...) {}
        return false;
    }
}
bool UpdateWindowGlassPointer(HWND hwnd, POINT client) noexcept {
    const auto* binding = PointerBinding::Find(hwnd);
    return binding && binding->lens->SubmitPointer(static_cast<float>(client.x), static_cast<float>(client.y));
}
void WindowLiveGlass::SetPointer(float x, float y) noexcept { (void)SubmitPointer(x, y); }
bool WindowLiveGlass::SubmitPointer(float x, float y) noexcept {
    if (!impl_ || impl_->highlights.empty()) return false;
    auto& p = *impl_;
    if (p.has_pointer && x == p.last_x && y == p.last_y) return false;
    try {
        const float dx = x - (p.width + p.options.inset_left - p.options.inset_right) * .5f;
        const float dy = y - (p.height + p.options.inset_top - p.options.inset_bottom) * .5f;
        const float length = std::max(std::hypot(dx, dy), 1.f);
        if (p.pointer_properties) {
            const float nx = dx / length, ny = dy / length;
            p.pointer_properties.InsertVector4(L"Edges", {std::max(-nx, 0.f), std::max(nx, 0.f),
                                                        std::max(-ny, 0.f), std::max(ny, 0.f)});
        } else {
            for (const auto& h : p.highlights)
                h.visual.Opacity(std::clamp((h.nx * dx + h.ny * dy) / length, 0.f, 1.f));
        }
        p.last_x = x;
        p.last_y = y;
        p.has_pointer = true;
        return true;
    } catch (...) { return false; }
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
#ifdef PULSE_WUC_CAPTURE_PROBE
            if (isolated_backdrop_) p->behind = p->compositor.CreateBackdropBrush();
            else
#endif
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
        const float w = r.right - options.inset_left - options.inset_right;
        const float h = r.bottom - options.inset_top - options.inset_bottom;
        if (w <= 0 || h <= 0) return false;
        auto scene = p.compositor.CreateContainerVisual();
        auto root = p.compositor.CreateContainerVisual();
        root.Offset({options.inset_left, options.inset_top, 0});
        root.Size({w, h});
        const float radius = std::clamp(options.corner_radius_px, 0.f, std::min(w, h) * .5f);
        if (radius > 0) {
            auto geometry = p.compositor.CreateRoundedRectangleGeometry();
            geometry.Size({w, h});
            geometry.CornerRadius({radius, radius});
            root.Clip(p.compositor.CreateGeometricClip(geometry));
        }
        scene.Children().InsertAtTop(root);
        std::vector<SpriteVisual> optical_sprites;
        bool collecting_optics = true;
        auto rect = [&](float x, float y, float width, float height, const CompositionBrush& brush) {
            if (width <= 0 || height <= 0) return SpriteVisual{nullptr};
            auto v = p.compositor.CreateSpriteVisual();
            v.Offset({x,y,0}); v.Size({width,height}); v.Brush(brush);
            root.Children().InsertAtTop(v);
            if (collecting_optics) optical_sprites.push_back(v);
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
            optical_sprites.clear();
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
        // The lens is clipped, not the foreground's text, shadow or child controls.
        collecting_optics = false;
        p.optical_sprites = std::move(optical_sprites);
        p.lens = root;
        p.overlay_host = p.compositor.CreateContainerVisual();
        scene.Children().InsertAtTop(p.overlay_host);
        p.overlays.clear();
        if (p.foreground_brush) {
            root = scene;
            rect(0, 0, static_cast<float>(r.right), static_cast<float>(r.bottom), p.foreground_brush);
        }
        // All four bezel directions share one live composition property. Moving
        // a pointer thus costs one property write, not a foreground Present or
        // a cross-API opacity write for every strip of every band.
        CompositionPropertySet pointer_properties{nullptr};
        if (!highlights.empty()) {
            try {
                pointer_properties = p.compositor.CreatePropertySet();
                const float nx = std::cos(angle), ny = std::sin(angle);
                pointer_properties.InsertVector4(L"Edges", {std::max(-nx, 0.f), std::max(nx, 0.f),
                                                            std::max(-ny, 0.f), std::max(ny, 0.f)});
                for (const auto& highlight : highlights) {
                    const wchar_t* edge = highlight.nx < 0 ? L"material.Edges.X" : highlight.nx > 0 ? L"material.Edges.Y" :
                                          highlight.ny < 0 ? L"material.Edges.Z" : L"material.Edges.W";
                    auto expr = p.compositor.CreateExpressionAnimation(edge);
                    expr.SetReferenceParameter(L"material", pointer_properties);
                    highlight.visual.StartAnimation(L"Opacity", expr);
                }
            } catch (const hresult_error&) {
                for (const auto& highlight : highlights) highlight.visual.StopAnimation(L"Opacity");
                pointer_properties = nullptr;
            }
        }
        p.target.Root(scene);
        p.highlights = std::move(highlights);
        p.pointer_properties = std::move(pointer_properties);
        p.has_pointer = false;
        if (p.highlights.empty()) p.pointer_binding.Clear();
        else p.pointer_binding.Bind(hwnd, this);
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
