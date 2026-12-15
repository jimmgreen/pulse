#include "window_live_glass.h"
#include "window_glass_pointer.h"
#include "window_glass_queue.h"
#include "window_material.h"
#include "window_glass_tint.h"
#include "../common/os_version.h"
#include <DispatcherQueue.h>
#include <commctrl.h>
#include <dwmapi.h>
#pragma comment(lib, "comctl32.lib")
#include <d2d1effects.h>
#include <dxgi1_2.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Composition.Desktop.h>
#include <winrt/Windows.Graphics.Effects.h>
#include <windows.ui.composition.interop.h>
#include <windows.graphics.effects.interop.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

namespace pulse::ui {
namespace {
using namespace winrt;
using namespace winrt::Windows::UI::Composition;
using namespace winrt::Windows::Graphics::Effects;
using WucCompositor = winrt::Windows::UI::Composition::Compositor;
namespace abi = ABI::Windows::Graphics::Effects;

inline float Fin(float v, float fb = 0.0f) noexcept { return std::isfinite(v) ? v : fb; }
inline uint8_t Byte(float v) noexcept { return static_cast<uint8_t>(std::clamp(Fin(v), 0.0f, 1.0f) * 255.0f + 0.5f); }

struct PointerBinding {
    static inline thread_local PointerBinding* first = nullptr;
    HWND hwnd{}; WindowLiveGlass* lens{}; PointerBinding* next{};
    static PointerBinding* Find(HWND w) noexcept {
        for (auto* b = first; b; b = b->next) if (b->hwnd == w) return b;
        return nullptr;
    }
    void Clear() noexcept {
        if (!hwnd) return;
        for (auto** p = &first; *p; p = &(*p)->next) if (*p == this) { *p = next; break; }
        hwnd = nullptr; lens = nullptr; next = nullptr;
    }
    void Bind(HWND w, WindowLiveGlass* owner) noexcept {
        if (hwnd == w && lens == owner) return;
        Clear();
        if (auto* old = Find(w)) old->Clear();
        hwnd = w; lens = owner; next = first; first = this;
    }
    ~PointerBinding() { Clear(); }
};

struct EffectNode : implements<EffectNode, IGraphicsEffect, IGraphicsEffectSource, abi::IGraphicsEffectD2D1Interop> {
    enum class Op { Shift, Blur, Saturation, VibrancyMatrix };
    Op op; float p0, p1, sx, sy;
    IGraphicsEffectSource src{nullptr}; hstring name;
    EffectNode(Op t, float a, IGraphicsEffectSource in, float b = 0, float sx_ = 1, float sy_ = 1)
        : op(t), p0(a), p1(b), sx(sx_), sy(sy_), src(std::move(in)) {}
    hstring Name() const { return name; }
    void Name(hstring const& n) { name = n; }
    HRESULT __stdcall GetNamedPropertyMapping(LPCWSTR, UINT*, abi::GRAPHICS_EFFECT_PROPERTY_MAPPING*) noexcept override { return E_INVALIDARG; }
    HRESULT __stdcall GetSourceCount(UINT* n) noexcept override { return n ? (*n = 1, S_OK) : E_POINTER; }
    HRESULT __stdcall GetPropertyCount(UINT* n) noexcept override {
        return n ? (*n = (op == Op::Shift ? 4u : op == Op::Saturation ? 1u : 3u), S_OK) : E_POINTER;
    }
    HRESULT __stdcall GetEffectId(GUID* id) noexcept override {
        if (!id) return E_POINTER;
        static const GUID kIds[] = {
            CLSID_D2D12DAffineTransform, CLSID_D2D1GaussianBlur, CLSID_D2D1Saturation, CLSID_D2D1ColorMatrix};
        *id = kIds[static_cast<size_t>(op)];
        return S_OK;
    }
    HRESULT __stdcall GetSource(UINT i, abi::IGraphicsEffectSource** s) noexcept override {
        return !s ? E_POINTER : (*s = nullptr, (i == 0 && src) ? winrt::get_unknown(src)->QueryInterface(IID_PPV_ARGS(s)) : E_INVALIDARG);
    }
    HRESULT __stdcall GetProperty(UINT i, ABI::Windows::Foundation::IPropertyValue** p) noexcept override {
        if (!p) return E_POINTER;
        *p = nullptr;
        try {
            using PV = winrt::Windows::Foundation::PropertyValue;
            winrt::Windows::Foundation::IInspectable v{nullptr};
            if (op == Op::Blur) {
                v = (i == 0) ? PV::CreateSingle(p0) : (i == 1) ? PV::CreateUInt32(D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED)
                  : (i == 2) ? PV::CreateUInt32(D2D1_BORDER_MODE_HARD) : nullptr;
            } else if (op == Op::Saturation) {
                if (i == 0) v = PV::CreateSingle(p0);
            } else if (op == Op::VibrancyMatrix) {
                constexpr float w[3]{0.213f, 0.715f, 0.072f};
                float m[20]{};
                for (int o = 0; o < 3; ++o)
                    for (int k = 0; k < 3; ++k) m[k * 4 + o] = (k == o) ? (w[k] + (1.f - w[k]) * p0) : (w[k] * (1.f - p0));
                m[15] = 1.0f;
                v = (i == 0) ? PV::CreateSingleArray(m) : (i == 1) ? PV::CreateUInt32(D2D1_COLORMATRIX_ALPHA_MODE_PREMULTIPLIED)
                  : (i == 2) ? PV::CreateBoolean(true) : nullptr;
            } else {
                const float mat[]{sx, 0, 0, sy, p0, p1};
                v = (i == D2D1_2DAFFINETRANSFORM_PROP_INTERPOLATION_MODE) ? PV::CreateUInt32(D2D1_INTERPOLATION_MODE_LINEAR)
                  : (i == D2D1_2DAFFINETRANSFORM_PROP_BORDER_MODE) ? PV::CreateUInt32(D2D1_BORDER_MODE_HARD)
                  : (i == D2D1_2DAFFINETRANSFORM_PROP_TRANSFORM_MATRIX) ? PV::CreateSingleArray(mat)
                  : (i == D2D1_2DAFFINETRANSFORM_PROP_SHARPNESS) ? PV::CreateSingle(0.0f) : nullptr;
            }
            return v ? winrt::get_unknown(v)->QueryInterface(IID_PPV_ARGS(p)) : E_INVALIDARG;
        } catch (...) { return to_hresult(); }
    }
};

thread_local winrt::Windows::System::DispatcherQueueController owned_queue{nullptr};

bool EnsureQueue() {
    if (winrt::Windows::System::DispatcherQueue::GetForCurrentThread()) return true;
    static HMODULE mod = LoadLibraryW(L"CoreMessaging.dll");
    using Fn = HRESULT(WINAPI*)(DispatcherQueueOptions, ABI::Windows::System::IDispatcherQueueController**);
    static auto fn = mod ? reinterpret_cast<Fn>(GetProcAddress(mod, "CreateDispatcherQueueController")) : nullptr;
    DispatcherQueueOptions opts{sizeof(opts), DQTYPE_THREAD_CURRENT, DQTAT_COM_STA};
    return fn && SUCCEEDED(fn(opts, reinterpret_cast<ABI::Windows::System::IDispatcherQueueController**>(put_abi(owned_queue))));
}

CompositionLinearGradientBrush MakeGradient(const WucCompositor& c, float x0, float y0, float x1, float y1, uint8_t a0, uint8_t a1) {
    auto b = c.CreateLinearGradientBrush();
    b.StartPoint({x0, y0}); b.EndPoint({x1, y1});
    b.ColorStops().Append(c.CreateColorGradientStop(0.f, {a0, 255, 255, 255}));
    b.ColorStops().Append(c.CreateColorGradientStop(1.f, {a1, 255, 255, 255}));
    return b;
}

struct PieceDir { int8_t ex, ey; };
struct WarpGeom { float l, t, pw, ph, il, it, ir, ib; };

// Explicit anchor metadata so WM_SIZE and SetOverlays place every sprite/InsetClip without inversion.
struct OpticalSprite {
    enum class Kind : uint8_t { Full, EdgeBand, Warp };
    SpriteVisual visual{nullptr}; InsetClip clip{nullptr};
    Kind kind = Kind::Full; int8_t ex = 0, ey = 0; float thickness = 0, margin = 0;

    static bool WarpRect(float W, float H, float B, float mg, int8_t dx, int8_t dy, WarpGeom& g) noexcept {
        const float vx = dx < 0 ? 0.f : (dx > 0 ? W - B : B), vy = dy < 0 ? 0.f : (dy > 0 ? H - B : B);
        const float vw = dx == 0 ? (W - 2.f * B) : B, vh = dy == 0 ? (H - 2.f * B) : B;
        if (vw <= 0.f || vh <= 0.f) return false;
        g.l = std::floor(std::max(0.f, vx - mg)); g.t = std::floor(std::max(0.f, vy - mg));
        const float r = std::ceil(std::min(W, vx + vw + mg)), b = std::ceil(std::min(H, vy + vh + mg));
        g.pw = r - g.l; g.ph = b - g.t;
        g.il = vx - g.l; g.it = vy - g.t; g.ir = r - (vx + vw); g.ib = b - (vy + vh);
        return g.pw > 0 && g.ph > 0 && g.il >= 0 && g.it >= 0 && g.ir >= 0 && g.ib >= 0 &&
               (g.il + g.ir) < g.pw && (g.it + g.ib) < g.ph;
    }
    void Place(float W, float H) const {
        if (!visual) return;
        if (kind == Kind::Full) { visual.Offset({0, 0, 0}); visual.Size({W, H}); }
        else if (kind == Kind::EdgeBand) {
            const float gb = std::min(thickness, ex ? W : H);
            visual.Offset({ex > 0 ? W - gb : 0.f, ey > 0 ? H - gb : 0.f, 0.f});
            visual.Size({std::max(0.f, ex ? gb : W), std::max(0.f, ey ? gb : H)});
        } else if (WarpGeom g{}; WarpRect(W, H, thickness, margin, ex, ey, g)) {
            visual.Offset({g.l, g.t, 0.f}); visual.Size({g.pw, g.ph});
            if (clip) { clip.LeftInset(g.il); clip.TopInset(g.it); clip.RightInset(g.ir); clip.BottomInset(g.ib); }
        } else { visual.Size({0, 0}); }
    }
};

void UpdateRim(const CompositionRoundedRectangleGeometry& geo, const ShapeVisual& shape, float w, float h, float rad) {
    if (!geo || !shape) return;
    const float r = std::max(0.f, std::min(rad, std::min(w, h) * 0.5f) - 0.5f);
    geo.Offset({0.5f, 0.5f}); geo.Size({std::max(0.f, w - 1.f), std::max(0.f, h - 1.f)});
    geo.CornerRadius({r, r}); shape.Size({w, h});
}

void AddRim(const WucCompositor& c, const ContainerVisual& parent, float w, float h, float rad,
            const CompositionBrush& brush, CompositionRoundedRectangleGeometry* out_g = nullptr, ShapeVisual* out_s = nullptr) {
    if (!brush || w <= 4.f || h <= 4.f) return;
    auto geo = c.CreateRoundedRectangleGeometry();
    auto stroke = c.CreateSpriteShape(geo);
    stroke.StrokeBrush(brush); stroke.StrokeThickness(1.f);
    auto shape = c.CreateShapeVisual();
    shape.Shapes().Append(stroke);
    UpdateRim(geo, shape, w, h, rad);
    parent.Children().InsertAtTop(shape);
    if (out_g) *out_g = std::move(geo);
    if (out_s) *out_s = std::move(shape);
}

WindowLiveGlassOptions Sanitize(WindowLiveGlassOptions o) noexcept {
    o.edge_px = std::max(0.f, Fin(o.edge_px)); o.displacement_px = std::max(0.f, Fin(o.displacement_px));
    o.tint_opacity = std::clamp(Fin(o.tint_opacity), 0.f, 1.f); o.glare = std::clamp(Fin(o.glare), 0.f, 1.f);
    o.angle_degrees = Fin(o.angle_degrees, -45.f); o.frost_px = std::max(0.f, Fin(o.frost_px));
    o.dispersion_px = std::max(0.f, Fin(o.dispersion_px)); o.saturation = std::clamp(Fin(o.saturation, 1.f), 0.f, 2.5f);
    o.corner_radius_px = std::max(0.f, Fin(o.corner_radius_px));
    o.inset_left = std::round(std::max(0.f, Fin(o.inset_left))); o.inset_top = std::round(std::max(0.f, Fin(o.inset_top)));
    o.inset_right = std::round(std::max(0.f, Fin(o.inset_right))); o.inset_bottom = std::round(std::max(0.f, Fin(o.inset_bottom)));
    return o;
}

bool LensSamplesBackdrop(const ContainerVisual& lens, bool center_only) noexcept {
    try {
        if (!lens) return false;
        const float cx = lens.Size().x * 0.5f, cy = lens.Size().y * 0.5f;
        for (const auto& v : lens.Children()) {
            if (v.Comment() != L"BackdropSample") continue;
            const auto o = v.Offset(); const auto sz = v.Size();
            float l = o.x, t = o.y, r = o.x + sz.x, b = o.y + sz.y;
            if (const auto in = v.Clip().try_as<InsetClip>()) {
                l += in.LeftInset(); t += in.TopInset(); r -= in.RightInset(); b -= in.BottomInset();
            }
            if (l < r && t < b && (!center_only || (cx >= l && cx < r && cy >= t && cy < b))) return true;
        }
    } catch (...) {}
    return false;
}

struct FrameGeom {
    int cw{}, ch{}; float in_l{}, in_t{}, in_r{}, in_b{}, radius{};
    bool operator==(const FrameGeom&) const = default;
};

struct OpticalKey {
    bool clear_center = true, dark = false, pointer = false, has_rim = false;
    float sigma = 0, sat = 1, bevel = 0, reach = 0, margin = 0, glare = 0, angle = 0;
    int clamped_w = -1, clamped_h = -1;
    uint32_t tint_argb = 0;
    bool operator==(const OpticalKey&) const = default;
};

struct SceneState {
    ContainerVisual root{nullptr}, lens{nullptr}, overlay_host{nullptr};
    CompositionRoundedRectangleGeometry clip_geo{nullptr}, rim_geo{nullptr};
    CompositionGeometricClip clip{nullptr};
    CompositionBrush rim{nullptr}; ShapeVisual rim_shape{nullptr}; SpriteVisual fg_sprite{nullptr};
    std::vector<OpticalSprite> sprites;
    std::vector<WindowGlassOverlay> overlays;
    struct Highlight { SpriteVisual visual; float nx, ny; };
    std::vector<Highlight> highlights;
    CompositionPropertySet pointer_props{nullptr};

    void Layout(const WucCompositor& comp, const FrameGeom& g) {
        const float w = static_cast<float>(g.cw) - g.in_l - g.in_r, h = static_cast<float>(g.ch) - g.in_t - g.in_b;
        lens.Offset({g.in_l, g.in_t, 0.f}); lens.Size({w, h});
        if (g.radius > 0.f) {
            if (!clip_geo) { clip_geo = comp.CreateRoundedRectangleGeometry(); clip = comp.CreateGeometricClip(clip_geo); }
            clip_geo.Size({w, h}); clip_geo.CornerRadius({g.radius, g.radius});
            if (!lens.Clip()) lens.Clip(clip);
        } else if (lens.Clip()) lens.Clip(nullptr);
        for (const auto& s : sprites) s.Place(w, h);
        if (rim_geo && rim_shape) UpdateRim(rim_geo, rim_shape, w, h, g.radius);
        if (fg_sprite) fg_sprite.Size({static_cast<float>(g.cw), static_cast<float>(g.ch)});
    }
};

} // namespace

HRESULT ShutdownOwnedWindowGlassQueue() noexcept {
    auto owner = std::move(owned_queue);
    if (!owner) return S_FALSE;
    bool quit = false; int code = 0; HRESULT hr = S_OK;
    try {
        const auto shut = owner.ShutdownQueueAsync();
        while (shut.Status() == winrt::Windows::Foundation::AsyncStatus::Started) {
            MSG m{};
            if (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                if (m.message == WM_QUIT) { quit = true; code = static_cast<int>(m.wParam); }
                else { TranslateMessage(&m); DispatchMessageW(&m); }
            } else MsgWaitForMultipleObjectsEx(0, nullptr, 10, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
        shut.GetResults();
    } catch (...) { hr = winrt::to_hresult(); }
    if (quit) PostQuitMessage(code);
    return hr;
}

struct WindowLiveGlass::Impl {
    static constexpr UINT_PTR kResizeSubclassId = 0x574C4752u;
    HWND hwnd{}; BOOL previous{};
    HWND subclassed_hwnd{};
    bool changed{}, active{}, refracting{}, built{}, has_pointer{};
    float last_x{}, last_y{};
    float last_corner_radius_px{};
    FrameGeom geom{}; OpticalKey opt_key{};
    WucCompositor compositor{nullptr}; Desktop::DesktopWindowTarget target{nullptr};
    CompositionBrush behind{nullptr};
    IDXGISwapChain* foreground{}; CompositionSurfaceBrush foreground_brush{nullptr};
    SceneState scene{}; PointerBinding pointer_binding;

    void SyncLayoutFromHwnd() noexcept {
        if (!built || !scene.lens || !hwnd || !compositor) return;
        RECT rc{};
        if (!GetClientRect(hwnd, &rc) || rc.right <= 0 || rc.bottom <= 0) return;
        if (rc.right == geom.cw && rc.bottom == geom.ch) return;
        const float w = static_cast<float>(rc.right) - geom.in_l - geom.in_r;
        const float h = static_cast<float>(rc.bottom) - geom.in_t - geom.in_b;
        if (w <= 0.f || h <= 0.f) return;
        FrameGeom next_g = geom;
        next_g.cw = rc.right;
        next_g.ch = rc.bottom;
        next_g.radius = std::clamp(last_corner_radius_px, 0.f, (std::min)(w, h) * 0.5f);
        try {
            scene.Layout(compositor, next_g);
            geom = next_g;
            has_pointer = false;
        } catch (...) {}
    }

    static LRESULT CALLBACK ResizeSubclassProc(HWND w, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) {
        auto* self = reinterpret_cast<Impl*>(data);
        if (msg == WM_NCDESTROY) {
            RemoveWindowSubclass(w, ResizeSubclassProc, id);
            if (self && self->subclassed_hwnd == w) self->subclassed_hwnd = nullptr;
            return DefSubclassProc(w, msg, wp, lp);
        }
        const LRESULT res = DefSubclassProc(w, msg, wp, lp);
        if (!self) return res;
        if ((msg == WM_SIZE && wp != SIZE_MINIMIZED) ||
            (msg == WM_WINDOWPOSCHANGED && lp && !(reinterpret_cast<const WINDOWPOS*>(lp)->flags & SWP_NOSIZE))) {
            self->SyncLayoutFromHwnd();
        }
        return res;
    }

    void InstallResizeSubclass() noexcept {
        if (subclassed_hwnd == hwnd || !hwnd || !IsWindow(hwnd)) return;
        RemoveResizeSubclass();
        if (SetWindowSubclass(hwnd, ResizeSubclassProc, kResizeSubclassId, reinterpret_cast<DWORD_PTR>(this))) {
            subclassed_hwnd = hwnd;
        }
    }

    void RemoveResizeSubclass() noexcept {
        if (subclassed_hwnd) {
            if (IsWindow(subclassed_hwnd)) RemoveWindowSubclass(subclassed_hwnd, ResizeSubclassProc, kResizeSubclassId);
            subclassed_hwnd = nullptr;
        }
    }

    ~Impl() {
        RemoveResizeSubclass();
        pointer_binding.Clear();
        if (target) { try { target.Root(nullptr); target.Close(); } catch (...) {} }
        if (compositor) { try { compositor.Close(); } catch (...) {} }
        if (changed && IsWindow(hwnd)) DwmSetWindowAttribute(hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &previous, sizeof(previous));
    }
};

WindowLiveGlass::WindowLiveGlass() = default;
WindowLiveGlass::~WindowLiveGlass() = default;
void WindowLiveGlass::Reset() noexcept { impl_.reset(); }
bool WindowLiveGlass::Active() const noexcept { return impl_ && impl_->active; }
bool WindowLiveGlass::Refracting() const noexcept { return impl_ && impl_->refracting; }
bool WindowLiveGlass::Dispersing() const noexcept { return false; }
bool WindowLiveGlass::HasAnyBackdropSample() const noexcept { return impl_ && impl_->active && LensSamplesBackdrop(impl_->scene.lens, false); }
bool WindowLiveGlass::CenterSamplesBackdrop() const noexcept { return impl_ && impl_->active && LensSamplesBackdrop(impl_->scene.lens, true); }

#ifdef PULSE_WUC_CAPTURE_PROBE
HRESULT WindowLiveGlass::QuerySceneForProbe(void** scene, void** left, void** right) const noexcept {
    if (!scene) return E_POINTER;
    *scene = nullptr;
    if (!impl_ || !impl_->target) return E_UNEXPECTED;
    try {
        auto root = impl_->target.Root();
        root.Size({static_cast<float>(impl_->geom.cw), static_cast<float>(impl_->geom.ch)});
        if (left && right && isolated_backdrop_) {
            auto grp = impl_->compositor.CreateContainerVisual();
            const float split = root.Size().x * 0.5f; grp.Size(root.Size());
            for (int i = 0; i != 2; ++i) {
                auto sp = impl_->compositor.CreateSpriteVisual();
                auto br = impl_->compositor.CreateColorBrush({255, 0, 0, 0});
                sp.Brush(br); sp.Size({split, grp.Size().y}); sp.Offset({i * split, 0, 0});
                grp.Children().InsertAtTop(sp);
                winrt::check_hresult(winrt::get_unknown(br)->QueryInterface(IID_IUnknown, i ? right : left));
            }
            root.as<ContainerVisual>().Children().InsertAtBottom(grp);
        }
        return winrt::get_unknown(root)->QueryInterface(IID_IUnknown, scene);
    } catch (...) { return winrt::to_hresult(); }
}
#endif

bool WindowLiveGlass::SetOverlays(std::span<const WindowGlassOverlay> cards) noexcept {
    if (!impl_ || !impl_->scene.overlay_host || !impl_->scene.lens) return false;
    auto& p = *impl_; auto& sc = p.scene;
    if (std::equal(cards.begin(), cards.end(), sc.overlays.begin(), sc.overlays.end())) return true;
    try {
        auto grp = p.compositor.CreateContainerVisual();
        for (const auto& c : cards) {
            const float l = Fin(c.left), t = Fin(c.top), w = Fin(c.right) - l, h = Fin(c.bottom) - t, op = std::clamp(Fin(c.opacity), 0.f, 1.f);
            if (w < 1.f || h < 1.f || op <= 0.f) continue;
            auto root = p.compositor.CreateContainerVisual();
            root.Offset({l, t, 0.f}); root.Size({w, h}); root.Opacity(op);
            auto geo = p.compositor.CreateRoundedRectangleGeometry();
            const float rad = std::clamp(Fin(c.radius), 0.f, std::min(w, h) * 0.5f);
            geo.Size({w, h}); geo.CornerRadius({rad, rad});
            root.Clip(p.compositor.CreateGeometricClip(geo));
            for (const auto& m : sc.sprites) {
                if (!m.visual) continue;
                const float min_ext = std::max(2.f * m.thickness + 1.f, m.thickness + m.margin);
                if (m.kind == OpticalSprite::Kind::Warp && (w < min_ext || h < min_ext)) continue;
                OpticalSprite inst = m;
                inst.visual = p.compositor.CreateSpriteVisual();
                inst.visual.Brush(m.visual.Brush()); inst.visual.Opacity(m.visual.Opacity());
                inst.clip = (m.kind == OpticalSprite::Kind::Warp) ? p.compositor.CreateInsetClip() : nullptr;
                if (inst.clip) inst.visual.Clip(inst.clip);
                inst.Place(w, h);
                if (inst.visual.Size().x > 0.f && inst.visual.Size().y > 0.f) root.Children().InsertAtTop(inst.visual);
            }
            AddRim(p.compositor, root, w, h, rad, sc.rim);
            grp.Children().InsertAtTop(root);
        }
        sc.overlay_host.Children().RemoveAll(); sc.overlay_host.Children().InsertAtTop(grp);
        sc.overlays.assign(cards.begin(), cards.end());
        return true;
    } catch (...) {
        sc.overlays.clear();
        try { sc.overlay_host.Children().RemoveAll(); } catch (...) {}
        return false;
    }
}

bool UpdateWindowGlassPointer(HWND hwnd, POINT pt) noexcept {
    const auto* b = PointerBinding::Find(hwnd);
    return b && b->lens->SubmitPointer(static_cast<float>(pt.x), static_cast<float>(pt.y));
}

void WindowLiveGlass::SetPointer(float x, float y) noexcept { (void)SubmitPointer(x, y); }

bool WindowLiveGlass::SubmitPointer(float x, float y) noexcept {
    if (!impl_ || impl_->scene.highlights.empty() || !std::isfinite(x) || !std::isfinite(y)) return false;
    auto& p = *impl_;
    if (p.has_pointer && x == p.last_x && y == p.last_y) return false;
    try {
        const float dx = x - (static_cast<float>(p.geom.cw) + p.geom.in_l - p.geom.in_r) * 0.5f;
        const float dy = y - (static_cast<float>(p.geom.ch) + p.geom.in_t - p.geom.in_b) * 0.5f;
        const float len = std::max(std::hypot(dx, dy), 1.f);
        if (p.scene.pointer_props) {
            const float nx = dx / len, ny = dy / len;
            p.scene.pointer_props.InsertVector4(L"Edges", {std::max(-nx, 0.f), std::max(nx, 0.f), std::max(-ny, 0.f), std::max(ny, 0.f)});
        } else {
            for (const auto& h : p.scene.highlights) h.visual.Opacity(std::clamp((h.nx * dx + h.ny * dy) / len, 0.f, 1.f));
        }
        p.last_x = x; p.last_y = y; p.has_pointer = true;
        return true;
    } catch (...) { return false; }
}

bool WindowLiveGlass::Apply(HWND hwnd, const WindowLiveGlassOptions& raw_options, bool dark,
                            IDXGISwapChain* foreground) noexcept {
    try {
        if (impl_ && (impl_->hwnd != hwnd || impl_->foreground != foreground)) Reset();
        RECT r{};
        if (!GetClientRect(hwnd, &r) || r.right <= 0 || r.bottom <= 0 || os::TrueWindowsBuild() < 22000) { Reset(); return false; }
        const WindowLiveGlassOptions opt = Sanitize(raw_options);
        const float w = static_cast<float>(r.right) - opt.inset_left - opt.inset_right;
        const float h = static_cast<float>(r.bottom) - opt.inset_top - opt.inset_bottom;
        if (w <= 0.f || h <= 0.f) { Reset(); return false; }

        const bool clear_center = !(opt.frost_px > 0.f);
        if (clear_center) {
            DWORD backdrop{};
            if (!(GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) ||
                FAILED(DwmGetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop))) || backdrop != DWMSBT_NONE) {
                Reset(); return false;
            }
            if (foreground && (!impl_ || !impl_->opt_key.clear_center)) {
                winrt::com_ptr<IDXGISwapChain1> chain; DXGI_SWAP_CHAIN_DESC1 desc{};
                if (FAILED(foreground->QueryInterface(IID_PPV_ARGS(chain.put()))) ||
                    FAILED(chain->GetDesc1(&desc)) || desc.AlphaMode != DXGI_ALPHA_MODE_PREMULTIPLIED) {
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
            p->compositor = WucCompositor();
            check_hresult(p->compositor.as<ABI::Windows::UI::Composition::Desktop::ICompositorDesktopInterop>()
                ->CreateDesktopWindowTarget(hwnd, FALSE,
                    reinterpret_cast<ABI::Windows::UI::Composition::Desktop::IDesktopWindowTarget**>(put_abi(p->target))));
            if (foreground) {
                ICompositionSurface surf{nullptr};
                check_hresult(p->compositor.as<ABI::Windows::UI::Composition::ICompositorInterop>()
                    ->CreateCompositionSurfaceForSwapChain(foreground,
                        reinterpret_cast<ABI::Windows::UI::Composition::ICompositionSurface**>(put_abi(surf))));
                p->foreground_brush = p->compositor.CreateSurfaceBrush(surf);
                p->foreground_brush.Stretch(CompositionStretch::None);
                p->foreground_brush.HorizontalAlignmentRatio(0.0f);
                p->foreground_brush.VerticalAlignmentRatio(0.0f);
                p->foreground = foreground;
            }
            impl_ = std::move(p);
        }

        auto& p = *impl_;
        const FrameGeom g{r.right, r.bottom, opt.inset_left, opt.inset_top, opt.inset_right, opt.inset_bottom,
                          std::clamp(opt.corner_radius_px, 0.f, std::min(w, h) * 0.5f)};
        const float bevel = std::floor(std::clamp(opt.edge_px, 0.f, std::max(0.f, std::min(w, h) * 0.5f - 1.f)));
        const float sigma = clear_center ? 0.f : std::clamp(opt.frost_px, 0.5f, 30.f), sat = clear_center ? 1.f : opt.saturation;
        const float reach = clear_center ? 0.f : std::clamp(opt.displacement_px, 0.f, bevel * 0.8f);
        const float margin = clear_center ? 0.f : (std::ceil(reach + 3.f * sigma) + 2.f);
        const bool want_warp = !clear_center && bevel >= 1.f && reach > 0.f;
        const float min_w = std::max(bevel + margin, 2.f * bevel + 1.f);
        const D2D1_COLOR_F tint = TintGlass(dark ? D2D1::ColorF(20 / 255.f, 23 / 255.f, 31 / 255.f)
                                                 : D2D1::ColorF(251 / 255.f, 253 / 255.f, 1.f), dark);
        const uint8_t ta = Byte(dark ? std::min(0.46f, opt.tint_opacity * 1.45f) : opt.tint_opacity);
        const uint8_t tr = Byte(tint.r), tg = Byte(tint.g), tb = Byte(tint.b);
        const bool has_rim = opt.glare > 0.01f && w > 4.f && h > 4.f;
        const OpticalKey key{
            clear_center, dark, opt.pointer, has_rim, sigma, sat, bevel, want_warp ? reach : 0.f, want_warp ? margin : 0.f,
            opt.glare, opt.angle_degrees, (want_warp && w < min_w) ? static_cast<int>(w) : -1,
            (want_warp && h < min_w) ? static_cast<int>(h) : -1,
            (uint32_t(ta) << 24) | (uint32_t(tr) << 16) | (uint32_t(tg) << 8) | uint32_t(tb)};

        if (p.built && p.opt_key == key) {
            p.last_corner_radius_px = opt.corner_radius_px;
            if (p.geom != g) { p.scene.Layout(p.compositor, g); p.geom = g; p.has_pointer = false; }
            return true;
        }

        SceneState next{};
        next.root = p.compositor.CreateContainerVisual(); next.lens = p.compositor.CreateContainerVisual();
        next.root.Children().InsertAtTop(next.lens);
        auto add = [&](OpticalSprite::Kind k, int8_t ex, int8_t ey, float th, float mg, const CompositionBrush& br, bool samp) {
            OpticalSprite it{p.compositor.CreateSpriteVisual(), nullptr, k, ex, ey, th, mg};
            it.visual.Brush(br);
            if (k == OpticalSprite::Kind::Warp) { it.clip = p.compositor.CreateInsetClip(); it.visual.Clip(it.clip); }
            if (samp) it.visual.Comment(L"BackdropSample");
            next.lens.Children().InsertAtTop(it.visual); next.sprites.push_back(it);
            return it.visual;
        };

        bool shifted = false;
        if (!clear_center) {
            if (!p.behind) {
#ifdef PULSE_WUC_CAPTURE_PROBE
                p.behind = isolated_backdrop_ ? CompositionBrush(p.compositor.CreateBackdropBrush())
                                              : CompositionBrush(p.compositor.CreateHostBackdropBrush());
#else
                p.behind = p.compositor.CreateHostBackdropBrush();
#endif
            }
            IGraphicsEffectSource input = CompositionEffectSourceParameter(L"Behind");
            auto compile = [&](const IGraphicsEffect& node) {
                auto b = p.compositor.CreateEffectFactory(node).CreateBrush();
                b.SetSourceParameter(L"Behind", p.behind);
                return b;
            };
            CompositionBrush center{nullptr}; bool vibrant = false;
            auto blur = make<EffectNode>(EffectNode::Op::Blur, sigma, input);
            if (std::fabs(sat - 1.f) > 0.01f) {
                try { center = compile(make<EffectNode>(EffectNode::Op::Saturation, sat, blur.as<IGraphicsEffectSource>())); vibrant = true; }
                catch (const hresult_error&) {}
            }
            if (!center) { try { center = compile(blur); } catch (const hresult_error&) { center = p.behind; } }
            add(OpticalSprite::Kind::Full, 0, 0, 0, 0, center, true);

            if (want_warp) {
                const float vivid = vibrant ? sat : 1.f;
                try {
                    static constexpr PieceDir kPieces[8] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}, {0, -1}, {0, 1}, {-1, 0}, {1, 0}};
                    for (const auto [ex, ey] : kPieces) {
                        WarpGeom wg{};
                        if (!OpticalSprite::WarpRect(w, h, bevel, margin, ex, ey, wg)) continue;
                        auto axis = [&](int8_t d, float org, float ext) -> std::pair<float, float> {
                            if (!d) return {1.f, 0.f};
                            const float a = 1.f - reach / bevel, e = (d < 0 ? 0.f : ext) - org;
                            const float c = d < 0 ? reach * (1.f + e / bevel) : reach * (e / bevel - 1.f);
                            return {1.f / a, -c / a};
                        };
                        const auto [sx, ox] = axis(ex, wg.l, w); const auto [sy, oy] = axis(ey, wg.t, h);
                        auto bent = make<EffectNode>(EffectNode::Op::Shift, ox,
                            make<EffectNode>(EffectNode::Op::Blur, sigma, input).as<IGraphicsEffectSource>(), oy, sx, sy);
                        CompositionEffectBrush br{nullptr};
                        if (std::fabs(vivid - 1.f) > 0.01f) {
                            try { br = compile(make<EffectNode>(EffectNode::Op::VibrancyMatrix, vivid, bent.as<IGraphicsEffectSource>())); }
                            catch (const hresult_error&) {}
                        }
                        add(OpticalSprite::Kind::Warp, ex, ey, bevel, margin, br ? br : compile(bent), true);
                    }
                    shifted = true;
                } catch (const hresult_error& e) {
                    LogWindowMaterial("window glass affine effect unavailable hr=%08lX", static_cast<unsigned long>(e.code().value));
                    next.lens.Children().RemoveAll(); next.sprites.clear();
                    add(OpticalSprite::Kind::Full, 0, 0, 0, 0, center, true);
                }
            }
        }

        const float angle = opt.angle_degrees * 0.0174532925f;
        if (bevel >= 1.f && opt.glare > 0.f) {
            const float gb = std::min(bevel, std::max(6.f, bevel * 0.36f)); const uint8_t ga = Byte(opt.glare);
            static constexpr PieceDir kEdges[4] = {{0, -1}, {0, 1}, {-1, 0}, {1, 0}};
            for (const auto [ex, ey] : kEdges) {
                const float nx = static_cast<float>(ex), ny = static_cast<float>(ey);
                const float shine = std::max(0.f, nx * std::cos(angle) + ny * std::sin(angle));
                if (shine <= 0.f && !opt.pointer) continue;
                auto v = add(OpticalSprite::Kind::EdgeBand, ex, ey, gb, 0,
                             MakeGradient(p.compositor, ex > 0 ? 1.f : 0.f, ey > 0 ? 1.f : 0.f,
                                          ex < 0 ? 1.f : 0.f, ey < 0 ? 1.f : 0.f, ga, 0), false);
                v.Opacity(shine);
                if (opt.pointer) next.highlights.push_back({v, nx, ny});
            }
        }
        if (ta > 0) add(OpticalSprite::Kind::Full, 0, 0, 0, 0, p.compositor.CreateColorBrush({ta, tr, tg, tb}), false);
        if (has_rim) {
            next.rim = MakeGradient(p.compositor, 0, 0, 1, 1,
                Byte(std::clamp(opt.glare * (dark ? 1.85f : 2.80f), 0.16f, dark ? 0.52f : 0.78f)),
                Byte(std::clamp(opt.glare * (dark ? 0.85f : 1.35f), 0.08f, dark ? 0.26f : 0.40f)));
            AddRim(p.compositor, next.lens, w, h, g.radius, next.rim, &next.rim_geo, &next.rim_shape);
        }

        next.overlay_host = p.compositor.CreateContainerVisual();
        next.root.Children().InsertAtTop(next.overlay_host);
        if (p.foreground_brush) {
            next.fg_sprite = p.compositor.CreateSpriteVisual(); next.fg_sprite.Brush(p.foreground_brush);
            next.root.Children().InsertAtTop(next.fg_sprite);
        }
        if (!next.highlights.empty()) {
            try {
                next.pointer_props = p.compositor.CreatePropertySet();
                const float nx = std::cos(angle), ny = std::sin(angle);
                next.pointer_props.InsertVector4(L"Edges", {std::max(-nx, 0.f), std::max(nx, 0.f), std::max(-ny, 0.f), std::max(ny, 0.f)});
                for (const auto& hl : next.highlights) {
                    const wchar_t* edge = hl.nx < 0 ? L"material.Edges.X" : hl.nx > 0 ? L"material.Edges.Y"
                                        : hl.ny < 0 ? L"material.Edges.Z" : L"material.Edges.W";
                    auto expr = p.compositor.CreateExpressionAnimation(edge);
                    expr.SetReferenceParameter(L"material", next.pointer_props);
                    hl.visual.StartAnimation(L"Opacity", expr);
                }
            } catch (const hresult_error&) {
                for (const auto& hl : next.highlights) hl.visual.StopAnimation(L"Opacity");
                next.pointer_props = nullptr;
            }
        }

        next.Layout(p.compositor, g);
        p.target.Root(next.root);
        p.scene = std::move(next);
        if (p.scene.highlights.empty()) p.pointer_binding.Clear(); else p.pointer_binding.Bind(hwnd, this);
        p.last_corner_radius_px = opt.corner_radius_px;
        p.InstallResizeSubclass();
        p.geom = g; p.opt_key = key; p.has_pointer = false; p.refracting = shifted; p.active = true; p.built = true;
        return true;
    } catch (const hresult_error& e) {
        LogWindowMaterial("window live glass unavailable hr=%08lX", static_cast<unsigned long>(e.code().value));
    } catch (...) {}
    Reset();
    return false;
}

} // namespace pulse::ui
