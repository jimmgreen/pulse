#include "pulse_glass_style.h"

#ifdef PULSE_NATIVE_GLASS_UI
#include "ui_view_model.h"
#include "pulse_glass_controls.h"
#include "fluent_components.h"
#include "FluentTokens.h"
#include <d2d1_3.h>
#include <wrl/client.h>
#include <lg/GlassHost.h>
#include <lg/GlassPaint.h>
#include <lg/Draw.h>
#include <lg/Shader.h>
#include <lg/Kit.h>
#include <lg/Material.h>
#include <algorithm>
#include <vector>
#include <cmath>
#include <string_view>

namespace pulse::ui {
namespace {

enum class Finish { Clear, Regular, Frosted };

// A process-local option for the experimental build. Never persist a theme change.
Finish SelectedFinish() {
    static const Finish value = [] {
        wchar_t buffer[24]{};
        const auto n = GetEnvironmentVariableW(L"PULSE_GLASS_UI", buffer, ARRAYSIZE(buffer));
        if (!n || n >= ARRAYSIZE(buffer)) return Finish::Regular;
        const std::wstring_view name(buffer, n);
        if (name == L"clear") return Finish::Clear;
        if (name == L"frosted") return Finish::Frosted;
        return Finish::Regular;
    }();
    return value;
}

struct Host final : lg::GlassHost {
    void Paint(lg::Painter& painter, const lg::Rect& bounds, const lg::Theme& theme) {
        Arrange(bounds);
        Prepare(painter, theme);
        Draw(painter, theme);
    }
};

// lg uses DIP transforms and grayscale text. The next Pulse draw may be inside
// an animated or clipped element and must see exactly the incoming D2D state.
class PaintScope {
public:
    PaintScope(lg::Painter& painter, ID2D1DeviceContext2* dc, float scale)
        : painter_(painter), dc_(dc), text_mode_(dc->GetTextAntialiasMode()) {
        dc_->GetTransform(&transform_);
        dc_->GetDpi(&dpi_x_, &dpi_y_);
        // Kit shaders sample target pixels from the transform. Search instead
        // stores its scale in the device DPI. Move that scale into the matrix
        // for this draw, including the caller's translated origin.
        const float sx = dpi_x_ / 96.0f, sy = dpi_y_ / 96.0f;
        if (dpi_x_ != 96 || dpi_y_ != 96) dc_->SetDpi(96, 96);
        painter_.BeginFrame(dc_, scale * sx);
        dc_->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale) * transform_ *
                          D2D1::Matrix3x2F::Scale(sx, sy));
    }
    ~PaintScope() {
        painter_.EndFrame();
        if (dpi_x_ != 96 || dpi_y_ != 96) dc_->SetDpi(dpi_x_, dpi_y_);
        dc_->SetTransform(transform_);
        dc_->SetTextAntialiasMode(text_mode_);
    }
private:
    lg::Painter& painter_;
    ID2D1DeviceContext2* dc_;
    D2D1_TEXT_ANTIALIAS_MODE text_mode_;
    D2D1_MATRIX_3X2_F transform_{};
    float dpi_x_ = 96, dpi_y_ = 96;
};

lg::Rect ToDip(D2D1_RECT_F rect, float scale) {
    return {rect.left / scale, rect.top / scale,
            (rect.right - rect.left) / scale, (rect.bottom - rect.top) / scale};
}

// 文字、分隔线和平面填充取 LiquidGlassUI 的页面色（kLightPage / kDarkPage）：中性灰阶，
// 不带蓝调。玻璃上的次级文字用正文色降透明度（List：暗 0.62、亮 0.58），而不是另一种灰。
void StyleTheme(Theme& theme, bool dark) {
    const auto rgb = [dark](UINT32 light, UINT32 night, float a = 1.0f) {
        return D2D1::ColorF(dark ? night : light, a);
    };
    const auto ink = [dark](float light_a, float dark_a) {
        return dark ? D2D1::ColorF(0xf4f4f5, dark_a) : D2D1::ColorF(0x0b0b0c, light_a);
    };
    const auto veil = [dark](float light_a, float dark_a) {   // 亮页压黑、暗页提白
        return dark ? D2D1::ColorF(0xffffff, dark_a) : D2D1::ColorF(0x000000, light_a);
    };
    theme.bg = rgb(0xececee, 0x121315);
    theme.surface_sheet = rgb(0xf6f6f7, 0x161719);
    theme.surface_card = rgb(0xffffff, 0x232325);
    theme.surface_title = rgb(0xececee, 0x121315);
    theme.surface_flyout = rgb(0xfbfbfc, 0x1c1c1e);
    theme.text = ink(1.0f, 1.0f);
    theme.text_secondary = ink(0.58f, 0.62f);
    theme.text_disabled = ink(0.42f, 0.44f);
    theme.fill_hover = veil(0.045f, 0.06f);
    theme.fill_pressed = veil(0.08f, 0.10f);
    // 选中：List 静止胶囊的实色（亮白 / 暗 #3c3c3e），不是强调色的一片蓝。
    theme.fill_selected = rgb(0xffffff, 0x3c3c3e);
    theme.list_selected_start = theme.fill_selected;
    theme.list_selected_end = theme.fill_selected;
    theme.list_selected_outline = veil(0.05f, 0.10f);
    theme.stroke_card = veil(0.14f, 0.14f);
    theme.stroke_divider = veil(0.08f, 0.075f);
    theme.header_bg = veil(0.0f, 0.0f);
    theme.header_sep = theme.stroke_divider;
    theme.tab_bg = theme.surface_sheet;
    theme.tab_active_bg = theme.surface_card;
    theme.hover_bg = theme.fill_hover;
    theme.selection_bg = theme.fill_selected;
    theme.fill_input = veil(0.045f, 0.06f);
    theme.fill_input_hover = veil(0.07f, 0.09f);
    theme.address_bg = theme.fill_input;
    theme.radius_control = 12.0f;
    theme.radius_flyout = 22.0f;
}
} // namespace

void ApplyGlassWindowTheme(Theme& theme, bool dark) { StyleTheme(theme, dark); }

struct PulseGlassStyle::State {
    Microsoft::WRL::ComPtr<ID2D1DeviceContext2> dc;
    lg::Painter painter;
    Host host;
    lg::StackPanel& owner = host.Add<lg::StackPanel>();
    std::unique_ptr<PulseGlassControls> controls;
    lg::Theme theme{};
    float scale = 1.0f;
    bool dark = false;
    bool configured = false;
    bool host_backdrop = false;
    bool painted = false;
    bool refracting = false;
    bool existing_glass = false;
    bool controls_ready = false;
    lg::Material material;
    lg::Color accent = lg::Color::Hex(0x237ff4);
    // 本帧已经画下的大玻璃板（内容板、详情板）。落在板里的控件不再叠一层玻璃。
    std::vector<lg::Rect> slabs;
    // 本帧的整块玻璃对话框底（合成好的 Menu 面板）：里面的 Sheet / Card 画成柔和凹槽，不再叠玻璃。
    std::vector<lg::Rect> panels;
};

namespace {
bool InsideSlab(const std::vector<lg::Rect>& slabs, const lg::Rect& r) {
    const float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    for (const auto& slab : slabs) {
        if (cx > slab.x && cx < slab.x + slab.w && cy > slab.y && cy < slab.y + slab.h &&
            r.w < slab.w && r.h < slab.h) return true;
    }
    return false;
}
} // namespace

void PulseGlassStyle::Begin(ID2D1DeviceContext* dc, const WindowViewModel& vm, Theme& theme,
                            float scale, bool embedded, bool high_contrast) {
    // Pulse 只有液态玻璃一套外观：嵌入宿主、高对比度、安全模式、主题包都走 LiquidGlassUI，
    // 不再退回 Fluent 手绘控件。
    (void)embedded;
    (void)high_contrast;
    BeginControls(dc, vm.dark, scale, false);
    if (!state_) return;
    auto& s = *state_;
    s.slabs.clear();
    s.accent = {theme.accent.r, theme.accent.g, theme.accent.b, theme.accent.a};
    s.existing_glass = vm.window_effect == WindowEffect::LiquidGlass;
    // A custom wallpaper or live window owns the pixels under our controls.
    // The choice of backdrop must never select a different layout.
    // 系统材质（Mica / 亚克力）不给像素，玻璃折射不到东西：玻璃分支里统一换成 LiquidGlassUI
    // 的工作台背景。只有壁纸和实时桌面玻璃保留 Pulse 自己的底。
    s.host_backdrop = vm.background_image.empty() && vm.window_effect != WindowEffect::LiquidGlass;
    if (s.host_backdrop) StyleTheme(theme, vm.dark);
    // 液态玻璃是大圆角：板里那些走平面样式的按钮、输入框和菜单也跟着放大圆角。
    theme.radius_control = std::max(theme.radius_control, 12.0f);
    theme.radius_flyout = std::max(theme.radius_flyout, 18.0f);
}

void PulseGlassStyle::BeginControls(ID2D1DeviceContext* dc, bool dark, float scale, bool disable) {
    // 控件一律由 LiquidGlassUI 画（不再有 Classic / 主题包 / 高对比度的 Fluent 退路）。
    // 参数 disable 只给确实自己画整块玻璃的宿主（例如浮动架的实时玻璃）关掉这一层。
    if (!dc || scale <= 0 || disable) {
        Reset();
        return;
    }
    if (!state_ || state_->dc.Get() != dc) {
        Microsoft::WRL::ComPtr<ID2D1DeviceContext2> context;
        if (FAILED(dc->QueryInterface(IID_PPV_ARGS(&context)))) {
            Reset();
            return;
        }
        state_ = std::make_shared<State>();
        state_->dc = std::move(context);
    }
    auto& s = *state_;
    s.scale = scale;
    s.panels.clear();
    s.slabs.clear();   // 每一帧（含独立弹出窗口）重新记录玻璃
    s.painted = false;
    s.refracting = false;
    s.controls_ready = false;
    s.existing_glass = false;
    // Standalone control hosts can draw their own backdrop.
    s.host_backdrop = true;
    if (!s.configured || s.dark != dark) {
        s.configured = true;
        s.dark = dark;
        s.theme = lg::rt::MakeGlassTheme(dark);
        // Static, defocused daylight and moonlight from the desktop kit. Its
        // glass host samples the same scene for all lenses in the window.
        // 与画廊默认的 Mesh 背景相同：淡蓝、淡紫的柔和渐变，镜片边缘的折射看得见。
        auto shader = lg::WorkspaceBackdrop(dark);
        s.host.BackdropColor(s.theme.bg).BackdropShader(shader);
        const auto finish = SelectedFinish();
        s.material = finish == Finish::Clear ? lg::Material::Clear()
                   : finish == Finish::Frosted ? lg::Material::Frosted() : lg::Material::Regular();
    }
}

bool PulseGlassStyle::Widget(GlassWidget kind, D2D1_RECT_F rect, const fluent::ControlState& state,
                             D2D1_COLOR_F color, float position, int stops, std::wstring_view label) {
    if (!state_ || rect.right <= rect.left || rect.bottom <= rect.top) return false;
    auto& s = *state_;
    const bool in_panel = (kind == GlassWidget::Card || kind == GlassWidget::Sheet) &&
        InsideSlab(s.panels, ToDip(rect, s.scale));
    if (in_panel || (kind == GlassWidget::Card && InsideSlab(s.slabs, ToDip(rect, s.scale)))) {
        // 玻璃面板里的卡片（预览框、标签框）：画成柔和的浅色凹槽，不再叠一层玻璃。
        PaintScope well_scope(s.painter, s.dc.Get(), s.scale);
        const lg::Rect box = ToDip(rect, s.scale);
        const float r = std::min(18.0f, 0.5f * std::min(box.w, box.h));
        const float hot = state.hovered ? 1.0f : 0.0f;
        s.painter.FillRoundedRect(box, r, lg::Color::Hex(0xffffff, s.dark ? 0.045f + 0.04f * hot : 0.46f + 0.24f * hot));
        const float line = 1.0f / s.scale;
        const lg::Rect in{box.x + line * 0.5f, box.y + line * 0.5f, box.w - line, box.h - line};
        s.painter.StrokeRoundedRect(in, std::max(0.0f, r - line * 0.5f),
                                    lg::Color::Hex(s.dark ? 0xffffff : 0x1d3c6e, s.dark ? 0.08f : 0.07f), line);
        return true;
    }
    switch (kind) {
    // InfoBar: its own frosted panel, so controls on it (chips) are glass again.
    case GlassWidget::Menu: case GlassWidget::Tooltip: case GlassWidget::Sheet: case GlassWidget::InfoBar:
        s.slabs.clear();   // 浮层盖在板上，浮层里的东西归浮层自己管
        if (kind == GlassWidget::Menu && state.selected) s.panels.push_back(ToDip(rect, s.scale));
        break;
    case GlassWidget::MenuItem: case GlassWidget::Card: case GlassWidget::Track:
    case GlassWidget::ScrollThumb: case GlassWidget::Progress: case GlassWidget::Activity:
    case GlassWidget::Spinner: case GlassWidget::Divider:
    case GlassWidget::Count:   // 计数徽标是实色小珠，可以落在玻璃胶囊里
        break;             // 本来就是平面的着色
    default:
        if (InsideSlab(s.slabs, ToDip(rect, s.scale))) {
            // 已经落在一块玻璃控件上（例如工具栏胶囊里的搜索框）：不叠第二层玻璃，也不退回
            // Fluent 手绘。输入框 / 搜索框的框就是外面那块玻璃；普通按钮按库的安静钮画
            // （静止时没有玻璃，悬停时凝出一滴）；其余小控件照常由库来画。
            if (kind == GlassWidget::Field || kind == GlassWidget::Search) return true;
            if (kind == GlassWidget::Button) kind = GlassWidget::Quiet;
        }
        break;
    }
    if ((kind == GlassWidget::Search || kind == GlassWidget::Field) && rect.right - rect.left < 1.5f * (rect.bottom - rect.top)) {
        if (!state.hovered && !state.focused && !state.pressed) return true;
        const float d = rect.bottom - rect.top, cx = (rect.left + rect.right) * 0.5f;
        rect = {cx - d * 0.5f, rect.top, cx + d * 0.5f, rect.bottom};
        kind = GlassWidget::Quiet;
    }
    if (!s.controls) s.controls = std::make_unique<PulseGlassControls>(s.owner);
    float scale = s.scale;
    const float h = rect.bottom - rect.top;
    // Layout and hit tests stay in Pulse pixels. Scale uniformly so the
    // library's circular caps and optical normals survive fractional DPI.
    if (kind == GlassWidget::Check || kind == GlassWidget::Radio) scale = h / 18.0f;
    if (kind == GlassWidget::Tag) scale = h / 36.0f;
    if (kind == GlassWidget::Field) scale = h / 32.0f;
    if (kind == GlassWidget::Search) scale = h / 48.0f;
    if (kind == GlassWidget::Chip) scale = h / 24.0f;
    if (kind == GlassWidget::Count) scale = h / 22.0f;
    if (kind == GlassWidget::Segmented) scale = h / 36.0f;
    if (kind == GlassWidget::Segment) scale = h / 26.0f;
    if (kind == GlassWidget::Switch) scale = (rect.right - rect.left) / (137.0f * 22.0f / 60.0f);
    if (kind == GlassWidget::Slider) scale = std::min(scale, h / 25.0f);
    if (kind == GlassWidget::Progress || kind == GlassWidget::Activity) scale = std::min(scale, h / 6.0f);
    if (kind == GlassWidget::Spinner) scale = h / 34.0f;
    if (kind == GlassWidget::Split) scale = h / 36.0f;
    if (kind == GlassWidget::Key) scale = h / 20.0f;
    // Pulse strips are 32 DIP; taller two-line bars keep a 34 DIP bead row.
    if (kind == GlassWidget::InfoBar) scale = std::min(h, 34.0f * s.scale) / 44.0f;
    if (scale <= 0.0f) return false;
    const bool use_host = kind != GlassWidget::Menu || !state.selected;
    const bool prepare_host = use_host && !s.painted && !s.controls_ready;
    const auto target_size = prepare_host ? s.dc->GetSize() : D2D1_SIZE_F{};
    if (kind == GlassWidget::Menu) {
        // lg::Popup 的投影：落在弹出窗口留出的透明边里（fluent_menu 的 20 px），
        // 挖掉卡片本身，免得压暗已经画好的磨砂底。
        Microsoft::WRL::ComPtr<ID2D1Factory> factory;
        s.dc->GetFactory(&factory);
        const float margin = 20.0f;
        const float r_px = std::min(position > 0.0f ? position : 14.0f * s.scale,
                                    0.5f * std::min(rect.right - rect.left, rect.bottom - rect.top));
        Microsoft::WRL::ComPtr<ID2D1RectangleGeometry> outer;
        Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> inner;
        Microsoft::WRL::ComPtr<ID2D1PathGeometry> mask;
        Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
        const auto around = D2D1::RectF(rect.left - 4.0f * margin, rect.top - 4.0f * margin,
                                        rect.right + 4.0f * margin, rect.bottom + 4.0f * margin);
        if (factory && SUCCEEDED(factory->CreateRectangleGeometry(around, &outer)) &&
            SUCCEEDED(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(rect, r_px, r_px), &inner)) &&
            SUCCEEDED(factory->CreatePathGeometry(&mask)) && SUCCEEDED(mask->Open(&sink)) &&
            SUCCEEDED(outer->CombineWithGeometry(inner.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink.Get())) &&
            SUCCEEDED(sink->Close())) {
            s.dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), mask.Get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
                            nullptr);
            {
                PaintScope shadow_scope(s.painter, s.dc.Get(), s.scale);
                const lg::Rect card = ToDip(rect, s.scale);
                const float room = margin / s.scale;
                const float blur = std::min(14.0f, room * 0.7f), dy = std::min(5.0f, room * 0.3f);
                const float rr = r_px / s.scale;
                if (s.dark) {
                    lg::DrawBoxShadow(s.painter, card, rr, dy, blur, lg::Color{0, 0, 0, 0.36f});
                } else {
                    lg::DrawBoxShadow(s.painter, card, rr, dy, blur, lg::Color{0, 0, 0, 0.11f});
                    lg::DrawBoxShadow(s.painter, card, rr, 1.0f, 3.0f, lg::Color{0, 0, 0, 0.05f});
                }
            }
            s.dc->PopLayer();
        }
    }
    PaintScope scope(s.painter, s.dc.Get(), scale);
    if (prepare_host) {
        // Detached popup and live desktop targets already have their own
        // pixels. Initialise the host's sampling source without covering them.
        const auto size = target_size;
        if (size.width <= 0 || size.height <= 0) return false;
        s.dc->PushAxisAlignedClip(D2D1::RectF(0, 0, 0, 0), D2D1_ANTIALIAS_MODE_ALIASED);
        s.host.Paint(s.painter, {0, 0, size.width / scale, size.height / scale}, s.theme);
        s.dc->PopAxisAlignedClip();
        s.controls_ready = true;
    }
    if (kind == GlassWidget::Menu || kind == GlassWidget::Tooltip) position /= scale;
    const bool drawn = s.controls->Paint(s.painter, s.theme, s.material, kind, ToDip(rect, scale), state,
                                         {color.r, color.g, color.b, color.a}, position, stops, label);
    switch (kind) {
    case GlassWidget::Button: case GlassWidget::Quiet: case GlassWidget::Accent: case GlassWidget::Field:
    case GlassWidget::Search: case GlassWidget::Segment: case GlassWidget::Segmented: case GlassWidget::Chip:
    case GlassWidget::Split:
        if (drawn) s.slabs.push_back(ToDip(rect, s.scale));   // 它上面不再叠玻璃
        break;
    default:
        break;
    }
    return drawn;
}

bool PulseGlassStyle::DrawBackdrop(D2D1_RECT_F bounds) {
    if (!state_ || !state_->host_backdrop || bounds.right <= bounds.left || bounds.bottom <= bounds.top) return false;
    auto& s = *state_;
    PaintScope scope(s.painter, s.dc.Get(), s.scale);
    s.host.Paint(s.painter, ToDip(bounds, s.scale), s.theme);
    s.painted = true;
    return true;
}

bool PulseGlassStyle::Workspace() const noexcept { return Active(); }

bool PulseGlassStyle::OnGlass(D2D1_RECT_F rect) const {
    if (!state_ || rect.right <= rect.left || rect.bottom <= rect.top) return false;
    return InsideSlab(state_->slabs, ToDip(rect, state_->scale));
}

bool PulseGlassStyle::Refracting() const noexcept {
    return state_ && state_->refracting;
}

// 每一种面都照搬 LiquidGlassUI 控件的参数，不另调一套：
//   Pane / Inspector → lg::Card（径向弯折、白 85% / #282828 62% 着色、两层 8% 投影）
//   Flyout           → 库内 pane 玻璃（Dialog / Toast / 弹出面：60% 色、厚磨砂、0.3px 细线）
//   Tab / Field / Command / Shelf / 板外 Selected → DocTabs 的选中玻璃（宿主材质，暗页白 8%）
//   File / 板内 Selected → List 静止选中胶囊（细投影 + 实色 + 0.5px 边）
//   Hover            → List / DocTabs 的悬停（亮页黑 4.5%、暗页白 6%）
// 工具条、导航组、侧栏、状态栏不是面：控件直接落在背景上（单层玻璃）。
bool PulseGlassStyle::Draw(GlassPart part, D2D1_RECT_F rect, bool hot, float alpha) {
    if (!state_ || alpha <= 0.0f) return false;
    auto& s = *state_;
    if (part == GlassPart::Toolbar || part == GlassPart::Navigation ||
        part == GlassPart::Sidebar || part == GlassPart::Status) return true;
    const lg::Rect box = ToDip(rect, s.scale);
    if (!(box.w >= 4.0f && box.h >= 4.0f)) return false;
    using C = lg::Color;
    const bool dark = s.dark;
    const float amount = std::clamp(alpha, 0.0f, 1.0f);
    const lg::PageColors& page = dark ? lg::kDarkPage : lg::kLightPage;
    const bool panel = part == GlassPart::Pane || part == GlassPart::Inspector;
    if (part == GlassPart::Flyout) s.slabs.clear();
    const bool nested = !panel && part != GlassPart::Flyout && InsideSlab(s.slabs, box);
    PaintScope scope(s.painter, s.dc.Get(), s.scale);

    if (part == GlassPart::Hover) {
        const float r = box.w <= box.h * 1.6f ? box.h * 0.5f : std::min(12.0f, box.h * 0.5f);
        const float a = amount * (hot ? 1.0f : 0.8f);
        s.painter.FillRoundedRect(box, r, dark ? C{1, 1, 1, 0.06f * a} : C{0, 0, 0, 0.045f * a});
        return true;
    }

    if (part == GlassPart::File || (part == GlassPart::Selected && nested)) {
        // List 静止选中胶囊。
        const float r = std::min(12.0f, box.h * 0.5f);
        lg::DrawBoxShadow(s.painter, box, r, 2.0f, 8.0f, C{0, 0, 0, amount * (dark ? 0.35f : 0.10f)});
        const C fill = dark ? C{0.235f, 0.235f, 0.243f, amount} : C{1, 1, 1, amount};
        s.painter.FillRoundedRect(box, r, fill);
        s.painter.StrokeRoundedRect(box, r, dark ? C{1, 1, 1, 0.10f * amount} : C{0, 0, 0, 0.05f * amount}, 0.5f);
        return true;
    }

    if (panel) {
        const float r = std::min(28.0f, 0.5f * std::min(box.w, box.h));
        if (s.existing_glass) {
            // 实时桌面玻璃由 Pulse 的底层通道折射，这里只补 Card 的内描边。
            s.painter.StrokeRoundedRect(box, r, dark ? C{1, 1, 1, 0.45f * 0.3f * amount} : C{0, 0, 0, 0.08f * amount}, 0.5f);
            s.slabs.push_back(box);
            return true;
        }
        // glass-card.tsx SHADOW：两层 8% 黑。
        lg::DrawBoxShadow(s.painter, box, r, 16.5f, 36.0f, C{0, 0, 0, 0.08f * amount});
        lg::DrawBoxShadow(s.painter, box, r, 26.4f, 55.9f, C{0, 0, 0, 0.08f * amount});
        const float coverage = dark ? 0.62f : 0.85f;
        bool glass = false;
        if (s.painted) {
            lg::Material m = s.material;
            m.optics = lg::GlassOptics::Kit;
            m.tinted = false;
            m.tint = coverage;
            m.color = {0, 0, 0, 0};
            if (dark) {
                m.line = {1.0f, 1.0f, 1.0f, 0.45f};
                m.outline = 0.17f;
            }
            lg::GlassPaint g;
            g.shape = {box, r};
            g.dark = dark;
            g.surface = page.stage;
            g.alpha = amount;
            g.mode = lg::KitMode::Radial;
            g.radial = 0.065f * std::max(0.0f, m.refraction);
            lg::kit::LayerLook look;
            look.tint = m.tint;
            look.refraction = m.refraction;
            look.dispersion = 0.0f;
            look.magnify = 0.0f;
            look.light = 0.0f;
            look.shadow = 0.0f;
            look.swell = false;
            g.has_lens = true;
            g.lens = lg::kit::LayerLens(box.h, 0.0f, look);
            g.lens.frost = m.tint;
            g.material = m;
            glass = lg::PaintGlass(s.painter, s.owner, g);
            if (glass) s.refracting = true;
        }
        if (!glass) {
            // 没有可取样的背景（壁纸由 Pulse 自己画）：Card 的着色直接盖上去。
            s.painter.FillRoundedRect(box, r, dark ? C{0.157f, 0.157f, 0.157f, coverage * amount} : C{1, 1, 1, coverage * amount});
            s.painter.StrokeRoundedRect(box, r, dark ? C{1, 1, 1, 0.14f * amount} : C{0, 0, 0, 0.06f * amount}, 0.5f);
        }
        s.slabs.push_back(box);
        return true;
    }

    if (part == GlassPart::Flyout || part == GlassPart::Bar) {
        // Bar：lg::Toolbar 的面玻璃胶囊（3 / 12 的细投影 + pane 玻璃）；Flyout：弹出面。
        const bool bar = part == GlassPart::Bar;
        const float r = bar ? 0.5f * std::min(box.w, box.h) : std::min(22.0f, 0.5f * std::min(box.w, box.h));
        bool glass = false;
        if (s.painted) {
            // pane 玻璃（lg 库内 pane_glass.h 同一组值）。
            lg::Material m = s.material;
            m.optics = lg::GlassOptics::Kit;
            m.tint = 0.6f;
            m.tinted = false;
            m.color = {dark ? 0.0f : 1.0f, dark ? 0.0f : 1.0f, dark ? 0.0f : 1.0f, 0.0f};
            m.saturation = 1.5f;
            m.dispersion = 0.0f;
            m.cursor_light = false;
            m.line = dark ? C{1, 1, 1, 0.79f * 0.3f} : C{0, 0, 0, 0.08f * 0.3f};
            lg::GlassPaint g;
            g.shape = {box, r};
            g.material = m;
            g.dark = dark;
            g.surface = page.stage;
            g.alpha = amount;
            g.has_lens = true;
            lg::kit::LayerLook look;
            look.tint = 0.6f;
            look.refraction = m.refraction;
            look.dispersion = 0.0f;
            look.light = 0.0f;
            look.shadow = 0.0f;
            g.lens = lg::kit::LayerLens(bar ? box.h : 48.0f, 0.0f, look);
            g.lens.blur_center = 0.89f * m.frost_lod;
            g.lens.blur_edge = std::min(1.0f, 0.89f * 1.15f) * m.frost_lod;
            g.lens.bend_curve = 12.0f;
            g.lens.bend_depth = 0.7f;
            g.lens.shadow_opacity = 0.0f;
            if (bar) lg::DrawBoxShadow(s.painter, box, r, 3.0f, 12.0f, C{0, 0, 0, amount * (dark ? 0.34f : 0.10f)});
            else lg::DrawBoxShadow(s.painter, box, r, 12.0f, 32.0f, C{0, 0, 0, amount * (dark ? 0.30f : 0.12f)});
            glass = lg::PaintGlass(s.painter, s.owner, g);
            if (glass) s.refracting = true;
        }
        if (!glass) {
            // 独立弹出窗口没有背景可取样：用不透明的弹出面色，字始终清楚。
            lg::DrawBoxShadow(s.painter, box, r, 8.0f, 24.0f, C{0, 0, 0, amount * (dark ? 0.32f : 0.12f)});
            s.painter.FillRoundedRect(box, r, dark ? C{0.110f, 0.110f, 0.118f, 0.97f * amount} : C{0.984f, 0.984f, 0.988f, 0.97f * amount});
            s.painter.StrokeRoundedRect(box, r, dark ? C{1, 1, 1, 0.14f * amount} : C{0, 0, 0, 0.08f * amount}, 0.5f);
        }
        s.slabs.push_back(box);
        return true;
    }

    // Tab / Field / Command / Shelf / 板外 Selected：DocTabs 选中玻璃。
    const float r = part == GlassPart::Shelf ? std::min(20.0f, 0.5f * std::min(box.w, box.h))
                                             : 0.5f * std::min(box.w, box.h);
    if (nested) {
        // 板里不再叠玻璃：同色的平面胶囊。
        s.painter.FillRoundedRect(box, r, dark ? C{1, 1, 1, (hot ? 0.10f : 0.07f) * amount}
                                               : C{1, 1, 1, (hot ? 0.80f : 0.66f) * amount});
        s.painter.StrokeRoundedRect(box, r, dark ? C{1, 1, 1, 0.10f * amount} : C{0, 0, 0, 0.05f * amount}, 0.5f);
        return true;
    }
    bool glass = false;
    if (s.painted) {
        lg::Material m = s.material;
        if (dark) {
            m.tinted = true;
            m.color = {1.0f, 1.0f, 1.0f, 0.08f};
        }
        lg::GlassPaint g;
        g.shape = {box, r};
        g.material = m;
        g.rest_height = std::min(box.h, 36.0f);
        g.dark = dark;
        g.surface = page.stage;
        g.alpha = amount;
        glass = lg::PaintGlass(s.painter, s.owner, g);
        if (glass) s.refracting = true;
    }
    if (!glass) {
        s.painter.FillRoundedRect(box, r, dark ? C{1, 1, 1, 0.10f * amount} : C{1, 1, 1, 0.70f * amount});
        s.painter.StrokeRoundedRect(box, r, dark ? C{1, 1, 1, 0.12f * amount} : C{0, 0, 0, 0.06f * amount}, 0.5f);
    }
    s.slabs.push_back(box);
    return true;
}

} // namespace pulse::ui
#endif
