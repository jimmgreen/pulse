#include "host/render/host_backdrop_layer.h"
#include "../../../../src/common/os_version.h"
#include "../../../../src/ui/window_material.h"
#include <dwmapi.h>
#include <DispatcherQueue.h>
#include <roapi.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Composition.h>
#include <winrt/Windows.UI.Composition.Desktop.h>
#include <windows.ui.composition.interop.h>
#include <windows.graphics.effects.interop.h>
#include <winrt/Windows.Graphics.Effects.h>
#include <d2d1effects.h>
#include <algorithm>
#include <cmath>
#include <vector>

namespace pulse::desktop::render {
namespace {
using namespace winrt;
using namespace winrt::Windows::UI::Composition;
namespace effects_abi = ABI::Windows::Graphics::Effects;
using winrt::Windows::Graphics::Effects::IGraphicsEffect;
using winrt::Windows::Graphics::Effects::IGraphicsEffectSource;

// Only the graph description is custom: Composition executes the built-in D2D
// blend effect. Brush inputs keep material updates independent of geometry.
struct MaterialBlend : winrt::implements<MaterialBlend, IGraphicsEffect,
        IGraphicsEffectSource, effects_abi::IGraphicsEffectD2D1Interop> {
    MaterialBlend(D2D1_BLEND_MODE mode, IGraphicsEffectSource background,
                  IGraphicsEffectSource foreground)
        : mode_(mode), background_(background), foreground_(foreground) {}
    winrt::hstring Name() const { return name_; }
    void Name(winrt::hstring const& value) { name_ = value; }
    HRESULT __stdcall GetEffectId(GUID* id) noexcept override {
        if (!id) return E_POINTER;
        *id = CLSID_D2D1Blend;
        return S_OK;
    }
    HRESULT __stdcall GetNamedPropertyMapping(LPCWSTR name, UINT* index,
            effects_abi::GRAPHICS_EFFECT_PROPERTY_MAPPING* mapping) noexcept override {
        if (!name || !index || !mapping) return E_POINTER;
        if (wcscmp(name, L"Mode") != 0) return E_INVALIDARG;
        *index = D2D1_BLEND_PROP_MODE;
        *mapping = effects_abi::GRAPHICS_EFFECT_PROPERTY_MAPPING_DIRECT;
        return S_OK;
    }
    HRESULT __stdcall GetPropertyCount(UINT* count) noexcept override {
        if (!count) return E_POINTER;
        *count = 1;
        return S_OK;
    }
    HRESULT __stdcall GetProperty(UINT index,
            ABI::Windows::Foundation::IPropertyValue** value) noexcept override {
        if (!value) return E_POINTER;
        *value = nullptr;
        if (index != D2D1_BLEND_PROP_MODE) return E_INVALIDARG;
        try {
            auto property = winrt::Windows::Foundation::PropertyValue::CreateUInt32(mode_);
            return winrt::get_unknown(property)->QueryInterface(IID_PPV_ARGS(value));
        } catch (...) { return winrt::to_hresult(); }
    }
    HRESULT __stdcall GetSource(UINT index,
            effects_abi::IGraphicsEffectSource** source) noexcept override {
        if (!source) return E_POINTER;
        *source = nullptr;
        if (index > 1) return E_INVALIDARG;
        return winrt::get_unknown(index == 0 ? background_ : foreground_)
            ->QueryInterface(IID_PPV_ARGS(source));
    }
    HRESULT __stdcall GetSourceCount(UINT* count) noexcept override {
        if (!count) return E_POINTER;
        *count = 2;
        return S_OK;
    }
private:
    D2D1_BLEND_MODE mode_;
    IGraphicsEffectSource background_, foreground_;
    winrt::hstring name_;
};
bool EnsureDispatcherQueue() {
    struct Apartment {
        HRESULT hr = RoInitialize(RO_INIT_SINGLETHREADED);
        ~Apartment() { if (SUCCEEDED(hr)) RoUninitialize(); }
    };
    static thread_local Apartment apartment;
    if (FAILED(apartment.hr)) return false;
    // The host still starts on older Windows; CoreMessaging is an optional,
    // lazily loaded dependency and no Explorer window attributes are changed.
    static HMODULE module = LoadLibraryW(L"CoreMessaging.dll");
    if (!module) return false;
    using CreateQueue = HRESULT(WINAPI*)(DispatcherQueueOptions, ABI::Windows::System::IDispatcherQueueController**);
    const auto create = reinterpret_cast<CreateQueue>(GetProcAddress(module, "CreateDispatcherQueueController"));
    if (!create) return false;
    if (winrt::Windows::System::DispatcherQueue::GetForCurrentThread()) return true;
    static thread_local winrt::Windows::System::DispatcherQueueController owner{nullptr};
    DispatcherQueueOptions opts{sizeof(opts), DQTYPE_THREAD_CURRENT, DQTAT_COM_STA};
    return SUCCEEDED(create(opts, reinterpret_cast<ABI::Windows::System::IDispatcherQueueController**>(put_abi(owner))));
}
struct Card {
    float x, y, width, height, radius, opacity;
    bool has_material = false;
    winrt::Windows::UI::Color tint{};
    winrt::Windows::UI::Color luminosity{};
    bool dock = false;
    bool operator==(const Card&) const = default;
};
struct MaterialSlot {
    winrt::Windows::UI::Color tint{};
    winrt::Windows::UI::Color luminosity{};
    CompositionBrush brush{nullptr};
    CompositionColorBrush tint_brush{nullptr};
    CompositionColorBrush luminosity_brush{nullptr};
};
}
struct HostBackdropLayer::Impl {
    struct VisualEntry {
        SpriteVisual sprite{nullptr};
        CompositionRoundedRectangleGeometry shape{nullptr};
        Card state{};
    };

    HWND hwnd = nullptr;
    Compositor compositor{nullptr};
    winrt::Windows::UI::Composition::Desktop::DesktopWindowTarget target{nullptr};
    ContainerVisual root{nullptr};
    CompositionBrush backdrop_brush{nullptr};
    CompositionEffectFactory effect_factory{nullptr};
    std::vector<MaterialSlot> material_slots;
    bool has_active_material = false;
    winrt::Windows::UI::Color active_tint{}, active_luminosity{};
    std::vector<VisualEntry> visuals;
    std::vector<Card> pending, current;
    bool recording = false;
    uint64_t updates = 0;
    uint64_t rebuilds = 0;
    uint64_t visual_creates = 0;

    bool EnsureEffectFactory() {
        if (effect_factory) return true;
        // Match WinUI's Acrylic graph: the historical Color/Luminosity
        // effect names are reversed; the ABI passes these numeric modes on.
        auto luminosity = winrt::make<MaterialBlend>(D2D1_BLEND_MODE_COLOR,
            CompositionEffectSourceParameter(L"Backdrop"), CompositionEffectSourceParameter(L"Luminosity"));
        auto tint = winrt::make<MaterialBlend>(D2D1_BLEND_MODE_LUMINOSITY,
            luminosity.as<IGraphicsEffectSource>(), CompositionEffectSourceParameter(L"Tint"));
        effect_factory = compositor.CreateEffectFactory(tint);
        return effect_factory != nullptr;
    }

    CompositionBrush BrushFor(bool has_mat, winrt::Windows::UI::Color tint,
                              winrt::Windows::UI::Color luminosity) {
        if (!has_mat) return backdrop_brush;
        for (const auto& slot : material_slots) {
            if (slot.tint == tint && slot.luminosity == luminosity) return slot.brush;
        }
        if (!EnsureEffectFactory()) return backdrop_brush;
        MaterialSlot slot{};
        slot.tint = tint;
        slot.luminosity = luminosity;
        auto fx = effect_factory.CreateBrush();
        slot.tint_brush = compositor.CreateColorBrush(tint);
        slot.luminosity_brush = compositor.CreateColorBrush(luminosity);
        fx.SetSourceParameter(L"Backdrop", backdrop_brush);
        fx.SetSourceParameter(L"Luminosity", slot.luminosity_brush);
        fx.SetSourceParameter(L"Tint", slot.tint_brush);
        slot.brush = fx;
        if (material_slots.size() >= 8u) {
            material_slots.erase(material_slots.begin());
        }
        material_slots.push_back(slot);
        return slot.brush;
    }
};
HostBackdropLayer::HostBackdropLayer() = default;
HostBackdropLayer::~HostBackdropLayer() { Reset(); }
bool HostBackdropLayer::Initialize(HWND hwnd) noexcept {
    Reset();
    // DWMWA_USE_HOSTBACKDROPBRUSH is Windows 11 Build 22000+ only; Windows 10 uses the fast
    // sampled blurred-wallpaper Acrylic path instead of full-work-area HostBackdrop blur.
    if (pulse::os::TrueWindowsBuild() < 22000) return false;
    BOOL previous_host_backdrop = FALSE;
    bool attribute_changed = false;
    try {
        if (!hwnd || (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) || !EnsureDispatcherQueue()) return false;
        DwmGetWindowAttribute(hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &previous_host_backdrop, sizeof(previous_host_backdrop));
        BOOL enabled = TRUE;
        winrt::check_hresult(DwmSetWindowAttribute(hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enabled, sizeof(enabled)));
        attribute_changed = true;
        const MARGINS margins{-1, -1, -1, -1};
        winrt::check_hresult(DwmExtendFrameIntoClientArea(hwnd, &margins));
        auto state = std::make_unique<Impl>();
        state->hwnd = hwnd;
        state->compositor = Compositor();
        auto interop = state->compositor.as<ABI::Windows::UI::Composition::Desktop::ICompositorDesktopInterop>();
        winrt::check_hresult(interop->CreateDesktopWindowTarget(hwnd, FALSE,
            reinterpret_cast<ABI::Windows::UI::Composition::Desktop::IDesktopWindowTarget**>(winrt::put_abi(state->target))));
        state->root = state->compositor.CreateContainerVisual();
        state->backdrop_brush = state->compositor.CreateHostBackdropBrush();
        state->target.Root(state->root);
        impl_ = std::move(state);
        ui::LogWindowMaterial("desktop live HostBackdropBrush active hwnd=%p", hwnd);
        return true;
    } catch (const winrt::hresult_error& error) {
        ui::LogWindowMaterial("desktop native acrylic unavailable hr=0x%08lX", static_cast<unsigned long>(error.code().value));
    } catch (...) {
        ui::LogWindowMaterial("desktop native acrylic unavailable unexpected initialization error");
    }
    if (attribute_changed && IsWindow(hwnd)) {
        DwmSetWindowAttribute(hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &previous_host_backdrop, sizeof(previous_host_backdrop));
        const MARGINS margins{};
        DwmExtendFrameIntoClientArea(hwnd, &margins);
    }
    return false;
}
bool HostBackdropLayer::SetMaterial(bool dark, float tint_opacity, float luminosity_opacity,
                                    uint32_t tint_argb) noexcept {
    if (!impl_) return false;
    try {
        if (!impl_->EnsureEffectFactory()) return false;
        const auto alpha = [](float value) {
            if (!std::isfinite(value)) value = 0.0f;
            return static_cast<uint8_t>(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
        };
        (void)dark; // The caller supplies the theme-derived tint RGB.
        const winrt::Windows::UI::Color tint{alpha(tint_opacity * ((tint_argb >> 24) / 255.0f)),
            static_cast<uint8_t>(tint_argb >> 16), static_cast<uint8_t>(tint_argb >> 8),
            static_cast<uint8_t>(tint_argb)};
        const winrt::Windows::UI::Color luminosity{alpha(luminosity_opacity), tint.R, tint.G, tint.B};
        impl_->active_tint = tint;
        impl_->active_luminosity = luminosity;
        impl_->has_active_material = true;
        if (!impl_->recording) {
            // Standalone material update outside BeginFrame/EndFrame (e.g. menu backdrop):
            // create or update the primary slot in place and rebind existing visuals.
            if (impl_->material_slots.empty()) {
                auto brush = impl_->BrushFor(true, tint, luminosity);
                for (auto& entry : impl_->visuals) {
                    entry.sprite.Brush(brush);
                }
            } else {
                auto& primary = impl_->material_slots.front();
                if (primary.tint != tint) {
                    primary.tint_brush.Color(tint);
                    primary.tint = tint;
                }
                if (primary.luminosity != luminosity) {
                    primary.luminosity_brush.Color(luminosity);
                    primary.luminosity = luminosity;
                }
                for (auto& entry : impl_->visuals) {
                    if (!entry.state.has_material) {
                        entry.sprite.Brush(primary.brush);
                    }
                }
            }
            for (auto& card : impl_->current) {
                card.has_material = true;
                card.tint = tint;
                card.luminosity = luminosity;
            }
            for (auto& entry : impl_->visuals) {
                entry.state.has_material = true;
                entry.state.tint = tint;
                entry.state.luminosity = luminosity;
            }
        }
        return true;
    } catch (const winrt::hresult_error& error) {
        ui::LogWindowMaterial("desktop native acrylic material update failed hr=0x%08lX", static_cast<unsigned long>(error.code().value));
    } catch (...) {}
    Reset();
    return false;
}
void HostBackdropLayer::Reset() noexcept {
    if (!impl_) return;
    try { impl_->target.Root(nullptr); impl_->target.Close(); } catch (...) {}
    if (IsWindow(impl_->hwnd)) {
        BOOL enabled = FALSE;
        DwmSetWindowAttribute(impl_->hwnd, DWMWA_USE_HOSTBACKDROPBRUSH, &enabled, sizeof(enabled));
        const MARGINS margins{};
        DwmExtendFrameIntoClientArea(impl_->hwnd, &margins);
    }
    impl_.reset();
}
void HostBackdropLayer::BeginFrame() noexcept {
    if (impl_) { impl_->pending.clear(); impl_->recording = true; }
}
bool HostBackdropLayer::BeginDockFrame() noexcept {
    if (!impl_) return false;
    try {
        impl_->pending.clear();
        for (const auto& card : impl_->current) {
            if (!card.dock) impl_->pending.push_back(card);
        }
        impl_->recording = true;
        return true;
    } catch (...) {
        impl_->pending.clear();
        return false;
    }
}

bool HostBackdropLayer::AddCard(const D2D1_RECT_F& rect, float radius, float scale, float opacity, bool dock) noexcept {
    if (!impl_ || !impl_->recording) return false;
    const float s = (std::isfinite(scale) && scale > 0.01f) ? scale : 1.0f;
    const float l_px = std::round(rect.left * s);
    const float t_px = std::round(rect.top * s);
    const float r_px = std::round(rect.right * s);
    const float b_px = std::round(rect.bottom * s);
    const float w_px = r_px - l_px;
    const float h_px = b_px - t_px;
    if (w_px <= 0.0f || h_px <= 0.0f) return false;
    const float max_rad_px = std::min(w_px, h_px) * 0.5f;
    const float raw_rad_px = std::isfinite(radius) ? (radius * s) : 0.0f;
    const float rad_px = std::clamp(std::round(raw_rad_px * 2.0f) * 0.5f, 0.0f, max_rad_px);
    Card card{l_px, t_px, w_px, h_px, rad_px, opacity,
              impl_->has_active_material, impl_->active_tint, impl_->active_luminosity, dock};
    try {
        if (std::find(impl_->pending.begin(), impl_->pending.end(), card) == impl_->pending.end())
            impl_->pending.push_back(card);
        return true;
    } catch (...) {
        ui::LogWindowMaterial("desktop native acrylic card allocation failed; solid fallback");
        return false;
    }
}
void HostBackdropLayer::EndFrame() noexcept {
    if (!impl_ || !impl_->recording) return;
    impl_->recording = false;
    if (impl_->pending == impl_->current) return;
    try {
        // Fast in-place brush update when every card's geometry is unchanged and all cards share
        // one uniform material (e.g. live Windows Light <-> Dark switch or opacity slider drag).
        auto same_geom = [](const Card& a, const Card& b) noexcept {
            return a.x == b.x && a.y == b.y && a.width == b.width &&
                   a.height == b.height && a.radius == b.radius && a.opacity == b.opacity;
        };
        if (!impl_->pending.empty() && impl_->pending.size() == impl_->current.size() &&
            impl_->material_slots.size() == 1u &&
            std::equal(impl_->pending.begin(), impl_->pending.end(), impl_->current.begin(), same_geom)) {
            const auto& first = impl_->pending.front();
            const bool uniform_mat = first.has_material &&
                std::all_of(impl_->pending.begin(), impl_->pending.end(), [&](const Card& c) noexcept {
                    return c.has_material && c.tint == first.tint && c.luminosity == first.luminosity;
                });
            const bool prev_uniform = std::all_of(impl_->current.begin(), impl_->current.end(),
                [](const Card& c) noexcept { return c.has_material; });
            if (uniform_mat && prev_uniform) {
                auto& slot = impl_->material_slots.front();
                if (slot.tint != first.tint) {
                    slot.tint_brush.Color(first.tint);
                    slot.tint = first.tint;
                }
                if (slot.luminosity != first.luminosity) {
                    slot.luminosity_brush.Color(first.luminosity);
                    slot.luminosity = first.luminosity;
                }
                for (auto& entry : impl_->visuals) {
                    entry.state.has_material = true;
                    entry.state.tint = first.tint;
                    entry.state.luminosity = first.luminosity;
                }
                impl_->current = impl_->pending;
                return;
            }
        }

        // In-place diff against persistent SpriteVisuals (NEVER RemoveAll!):
        // stationary Acrylic widgets retain their exact SpriteVisual COM objects with zero property writes
        // while another card animates (e.g. 60Hz Dock magnification or card drag).
        auto children = impl_->root.Children();
        std::vector<uint8_t> matched_visual(impl_->visuals.size(), 0u);
        std::vector<uint8_t> matched_pending(impl_->pending.size(), 0u);

        // Pass 1: Lock exact-matching stationary cards to their existing SpriteVisuals untouched.
        for (size_t p = 0; p < impl_->pending.size(); ++p) {
            const Card& card = impl_->pending[p];
            if (p < impl_->visuals.size() && !matched_visual[p] && impl_->visuals[p].state == card) {
                matched_visual[p] = 1u;
                matched_pending[p] = 1u;
                continue;
            }
            for (size_t v = 0; v < impl_->visuals.size(); ++v) {
                if (!matched_visual[v] && impl_->visuals[v].state == card) {
                    matched_visual[v] = 1u;
                    matched_pending[p] = 1u;
                    break;
                }
            }
        }

        // Pass 2: Reuse remaining unmatched SpriteVisuals in place for changed cards,
        // pairing each changed card with its nearest unmatched visual so animated cards keep identity.
        for (size_t p = 0; p < impl_->pending.size(); ++p) {
            if (matched_pending[p]) continue;
            const Card& card = impl_->pending[p];
            const float pcx = card.x + card.width * 0.5f;
            const float pcy = card.y + card.height * 0.5f;
            size_t best_v = impl_->visuals.size();
            float best_dist = 0.0f;
            for (size_t v = 0; v < impl_->visuals.size(); ++v) {
                if (matched_visual[v]) continue;
                const Card& old_c = impl_->visuals[v].state;
                const float vcx = old_c.x + old_c.width * 0.5f;
                const float vcy = old_c.y + old_c.height * 0.5f;
                const float dist = std::fabs(pcx - vcx) + std::fabs(pcy - vcy);
                if (best_v == impl_->visuals.size() || dist < best_dist) {
                    best_v = v;
                    best_dist = dist;
                }
            }
            if (best_v == impl_->visuals.size()) continue;

            matched_visual[best_v] = 1u;
            matched_pending[p] = 1u;
            auto& entry = impl_->visuals[best_v];
            if (entry.state.x != card.x || entry.state.y != card.y) {
                entry.sprite.Offset({card.x, card.y, 0.0f});
            }
            if (entry.state.width != card.width || entry.state.height != card.height) {
                entry.sprite.Size({card.width, card.height});
                entry.shape.Size({card.width, card.height});
            }
            if (entry.state.radius != card.radius) {
                entry.shape.CornerRadius({card.radius, card.radius});
            }
            if (entry.state.opacity != card.opacity) {
                entry.sprite.Opacity(card.opacity);
            }
            if (entry.state.has_material != card.has_material ||
                entry.state.tint != card.tint ||
                entry.state.luminosity != card.luminosity) {
                entry.sprite.Brush(impl_->BrushFor(card.has_material, card.tint, card.luminosity));
            }
            entry.state = card;
        }

        // Pass 3: Remove excess unmatched visuals only when shrinking.
        for (size_t v = impl_->visuals.size(); v > 0; --v) {
            const size_t idx = v - 1u;
            if (!matched_visual[idx]) {
                children.Remove(impl_->visuals[idx].sprite);
                impl_->visuals.erase(impl_->visuals.begin() + static_cast<ptrdiff_t>(idx));
            }
        }

        // Pass 4: Append new SpriteVisuals only when growing.
        for (size_t p = 0; p < impl_->pending.size(); ++p) {
            if (matched_pending[p]) continue;
            const Card& card = impl_->pending[p];
            auto sprite = impl_->compositor.CreateSpriteVisual();
            sprite.Offset({card.x, card.y, 0.0f});
            sprite.Size({card.width, card.height});
            sprite.Opacity(card.opacity);
            sprite.Brush(impl_->BrushFor(card.has_material, card.tint, card.luminosity));
            auto shape = impl_->compositor.CreateRoundedRectangleGeometry();
            shape.Size({card.width, card.height});
            shape.CornerRadius({card.radius, card.radius});
            sprite.Clip(impl_->compositor.CreateGeometricClip(shape));
            children.InsertAtTop(sprite);
            impl_->visuals.push_back(Impl::VisualEntry{std::move(sprite), std::move(shape), card});
            ++impl_->visual_creates;
        }

        impl_->current = impl_->pending;
        ++impl_->updates;
    } catch (const winrt::hresult_error& error) {
        ui::LogWindowMaterial("desktop native acrylic geometry update failed hr=0x%08lX", static_cast<unsigned long>(error.code().value));
        Reset();
    } catch (...) { Reset(); }
}
bool HostBackdropLayer::Active() const noexcept { return impl_ != nullptr; }
uint32_t HostBackdropLayer::VisualCount() const noexcept { return impl_ ? static_cast<uint32_t>(impl_->visuals.size()) : 0; }
uint64_t HostBackdropLayer::UpdateCount() const noexcept { return impl_ ? impl_->updates : 0; }
uint64_t HostBackdropLayer::RebuildCount() const noexcept { return impl_ ? impl_->rebuilds : 0; }
uint64_t HostBackdropLayer::VisualCreateCount() const noexcept { return impl_ ? impl_->visual_creates : 0; }
const void* HostBackdropLayer::VisualIdentityPtr(size_t index) const noexcept {
    if (!impl_ || index >= impl_->visuals.size()) return nullptr;
    return winrt::get_abi(impl_->visuals[index].sprite);
}
}
