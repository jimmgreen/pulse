#include "ui_renderer_internal.h"
#include "glass_segments.h"
#include "window_glass_theme.h"
#include "toolbar_layout.h"
#include "snack_style.h"
#include "pane_header_icons.h"
#include "toolbar_pin_drag.h"
#include "toolbar_picker.h"
#include "command_icons.h"
#include "glide_plate.h"
#include "theme_look.h"
#include <algorithm>
#include <unordered_map>

namespace pulse::ui {
namespace {
// Toolbar motion (pulse_motion_v2, the sidebar's and menus' plate): one hover
// plate per row glides between the buttons under the pointer - the navigation
// buttons, the address bar's breadcrumb segments, and the command row - and
// fades in and out at the ends. The state lives here, per renderer; frames are
// asked for from the renderer's frame pump, so nothing ticks once it settles.
// GlidePlate 与淡入淡出时长在 glide_plate.h（标题栏窗口按钮共用）。

// Pinned tools and apps (toolbar picker T2): a pin that shows up pops in
// from 0.55 on the Pop spring; a toggle that flips turns its glyph in from
// -50 degrees and half size (300 ms, slight overshoot). Keyed by command or
// app name, so a pin keeps its state when it moves along the row. Nothing
// pops on the first paint.
constexpr float kPinPopFrom = 0.55f;
// Toolbar icons (统一绘制): command icons in an 18 DIP box, icons inside a
// field or chip a little smaller, chevrons and x smaller still; every one with
// this line weight.
constexpr float kIconBoxDip = 18.0f;
constexpr float kIconStrokeDip = 1.4f;
constexpr float kIconField = 0.85f;
constexpr float kIconSmall = 0.65f;
constexpr float kToggleTurnMs = 300.0f;
constexpr float kToggleTurnDeg = -50.0f;

struct PinMotion {
    uint64_t born = 0, flipped = 0, seen = 0;
    bool checked = false;
    // Picker T3c: a pin whose place in the row changed (reordered, a neighbour
    // added or removed, or let go after a drag) slides there from where it was
    // drawn (240 ms, ease out). A resize or the selection chip moves pins
    // without changing their index, so they don't slide then.
    bool placed = false, dragged = false;
    int index = -1;
    float visual = 0.0f, slide_from = 0.0f;
    uint64_t slide_at = 0;
};
constexpr float kPinSlideMs = 240.0f;

struct PinMotions {
    std::unordered_map<std::wstring, PinMotion> map;
    bool primed = false;
    bool moving = false;   // set while any pin pops or turns this frame

    PinMotion& Touch(const std::wstring& key, bool checked, uint64_t frame, uint64_t now, bool animate) {
        auto [it, added] = map.try_emplace(key);
        PinMotion& m = it->second;
        if (added) {
            m.checked = checked;
            m.born = primed && animate ? (now ? now : 1) : 0;
        } else if (m.checked != checked) {
            m.checked = checked;
            m.flipped = animate ? (now ? now : 1) : 0;
        }
        m.seen = frame;
        return m;
    }
    // Pins not drawn this frame are forgotten: they pop again when they return.
    void Sweep(uint64_t frame) {
        std::erase_if(map, [frame](const auto& entry) { return entry.second.seen != frame; });
        primed = true;
    }
    // Scale of the whole button while it pops in (1 when settled).
    float Pop(PinMotion& m, uint64_t now) {
        if (!m.born) return 1.0f;
        const float t = static_cast<float>(now - m.born);
        if (t >= static_cast<float>(motion::SpringSettleMs(motion::spring::Pop))) { m.born = 0; return 1.0f; }
        moving = true;
        return kPinPopFrom + (1.0f - kPinPopFrom) * motion::SpringProgress(motion::spring::Pop, t);
    }
    // Where the pin is drawn this frame: its slot, sliding, or under the pointer.
    D2D1_RECT_F Place(PinMotion& m, const D2D1_RECT_F& b, int index, const ToolbarPinDragState& drag, uint64_t now,
                      bool animate) {
        const float w = b.right - b.left;
        if (drag.index == index && drag.index >= 0) {
            m.placed = m.dragged = true;
            m.index = index;
            m.visual = drag.left;
            m.slide_at = 0;
            return D2D1::RectF(drag.left, b.top + drag.dy, drag.left + w, b.bottom + drag.dy);
        }
        if (!m.placed) {
            m.placed = true;
            m.visual = b.left;
        } else if ((index != m.index || m.dragged) && animate && primed && std::fabs(m.visual - b.left) > 0.5f) {
            m.slide_from = m.visual - b.left;
            m.slide_at = now ? now : 1;
        }
        m.index = index;
        m.dragged = false;
        float off = 0.0f;
        if (m.slide_at) {
            const float t = static_cast<float>(now - m.slide_at) / kPinSlideMs;
            if (t >= 1.0f) m.slide_at = 0;
            else { off = m.slide_from * (1.0f - motion::EaseOutCubic(t)); moving = true; }
        }
        m.visual = b.left + off;
        return D2D1::RectF(b.left + off, b.top, b.right + off, b.bottom);
    }
    // Glyph turn and scale while a toggle flips.
    void Turn(PinMotion& m, uint64_t now, float& degrees, float& scale) {
        degrees = 0.0f;
        scale = 1.0f;
        if (!m.flipped) return;
        const float t = static_cast<float>(now - m.flipped) / kToggleTurnMs;
        if (t >= 1.0f) { m.flipped = 0; return; }
        moving = true;
        const float e = motion::EaseOutBack(t);
        degrees = kToggleTurnDeg * (1.0f - e);
        scale = 0.5f + 0.5f * e;
    }
};

// Scales (and turns) what is drawn inside around a centre; no-op at rest.
struct AroundCentre {
    ID2D1DeviceContext* dc;
    D2D1_MATRIX_3X2_F saved{};
    bool on = false;
    AroundCentre(ID2D1DeviceContext* context, D2D1_POINT_2F centre, float scale, float degrees = 0.0f) : dc(context) {
        if (!dc || (scale == 1.0f && degrees == 0.0f)) return;
        dc->GetTransform(&saved);
        dc->SetTransform(D2D1::Matrix3x2F::Rotation(degrees, centre) *
                         D2D1::Matrix3x2F::Scale(scale, scale, centre) * saved);
        on = true;
    }
    ~AroundCentre() { if (on) dc->SetTransform(&saved); }
    AroundCentre(const AroundCentre&) = delete;
    AroundCentre& operator=(const AroundCentre&) = delete;
};

struct ToolbarMotion {
    GlidePlate nav, crumbs, commands;
    GlidePlate view;   // 视图分段的选中镜片：切换视图时滑过去
    PinMotions pins;
    PinMotions favorites;   // 收藏栏 items: the same slide / pop as the pins
    // The More button's count of pins folded into it; pops when it changes.
    int folded = 0;
    uint64_t folded_born = 0;
    bool animations = true;
    uint64_t animations_checked = 0;
};

ToolbarMotion& ToolbarMotionFor(const void* renderer) {
    static std::unordered_map<const void*, ToolbarMotion> motions;
    return motions[renderer];
}

// GulpToolbarApp: the app pin that took a drop, per renderer.
struct ToolbarGulp { int app = -1; uint64_t born = 0; };
std::unordered_map<const void*, ToolbarGulp>& Gulps() {
    static std::unordered_map<const void*, ToolbarGulp> gulps;
    return gulps;
}
std::unordered_map<const void*, ToolbarPinDragState>& PinDrags() {
    static std::unordered_map<const void*, ToolbarPinDragState> drags;
    return drags;
}
const ToolbarPinDragState& PinDragFor(const void* renderer) {
    static const ToolbarPinDragState none;
    const auto it = PinDrags().find(renderer);
    return it == PinDrags().end() ? none : it->second;
}

// Dashed outline of the picker's preview pin; one per D2D factory.
ID2D1StrokeStyle* PreviewDashes(ID2D1DeviceContext* dc) {
    static ComPtr<ID2D1StrokeStyle> style;
    static ID2D1Factory* owner = nullptr;
    ComPtr<ID2D1Factory> factory;
    dc->GetFactory(&factory);
    if (!factory.get()) return nullptr;
    if (owner != factory.get()) {
        style.reset();
        const float dashes[] = { 3.0f, 2.5f };
        factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                   D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_CUSTOM, 0.0f),
                                   dashes, 2, &style);
        owner = factory.get();
    }
    return style.get();
}

int64_t PlateKey(HitTestResult::Region region, int index) {
    return static_cast<int64_t>(region) * 4096 + index;
}

std::wstring SelectionChipLabel(int count) {
    wchar_t buf[64]{};
    swprintf_s(buf,l10n::Get(l10n::StringId::SelectedCountFormat).c_str(),count);
    return buf;
}
// 1.0.63 selection bar: "已选中 %d 项" -> "已选中", "3" (on an accent badge), "项".
struct SelectionChipParts { std::wstring before, number, after; };
SelectionChipParts SplitSelectionChipLabel(int count) {
    const std::wstring format=l10n::Get(l10n::StringId::SelectedCountFormat);
    SelectionChipParts p;
    const size_t at=format.find(L"%d");
    if (at==std::wstring::npos) { p.before=SelectionChipLabel(count); return p; }
    const auto trim=[](std::wstring t) {
        while (!t.empty() && t.back()==L' ') t.pop_back();
        while (!t.empty() && t.front()==L' ') t.erase(t.begin());
        return t;
    };
    p.before=trim(format.substr(0,at));
    p.number=std::to_wstring(count);
    p.after=trim(format.substr(at+2));
    return p;
}
}
float MainRenderer::SelectionChipLabelWidth(float width, int selected) const {
    // Narrow windows show the buttons only, as in the prototype.
    if (selected <= 0 || ToolbarSpan(width) < 700*scale_ || !compositor_ || !compositor_->SmallFormat())
        return 0.0f;
    // 已选中 [3] 项 ⌄: the words, the count on an accent badge, a chevron.
    const SelectionChipParts p=SplitSelectionChipLabel(selected);
    const auto measure=[this](const std::wstring& t) {
        return t.empty() ? 0.0f : typography::MeasureLine(compositor_,compositor_->SmallFormat(),t);
    };
    const float badge=p.number.empty() ? 0.0f : std::max(20.0f*scale_,measure(p.number)+12.0f*scale_);
    return std::ceil((p.before.empty() ? 0.0f : measure(p.before)+5*scale_)+badge+
                     (p.after.empty() ? 0.0f : 5*scale_+measure(p.after))+14*scale_);
}
// Pinned apps: program icons after the pinned
// commands. The dot under an icon says it opens every selected (or dragged)
// item, a ring some of them; an app that opens none is dimmed. In drop mode
// they sit on a faint accent band behind a label, and the app under the
// drag gets an accent outline.
void MainRenderer::DrawToolbarApps(const WindowViewModel& vm, const ToolbarLayout& layout, const Theme& theme) {
    const bool plate_hover=true;  // DrawToolbar's gliding plate shows the hover
    ID2D1DeviceContext* dc=compositor_->Dc();
    ToolbarMotion& tm=ToolbarMotionFor(this);
    const size_t from=vm.toolbar_pins.size();
    D2D1_RECT_F band=layout.pin_label;
    bool any=band.right > band.left;
    for (size_t i=0;i<vm.toolbar_apps.size() && from+i<layout.pins.size();++i) {
        const D2D1_RECT_F b=layout.pins[from+i];
        if (b.right <= b.left) continue;
        if (!any) band=b;
        band.left=std::min(band.left,b.left);
        band.right=std::max(band.right,b.right);
        any=true;
    }
    if (!any) return;
    MakeBrush(dc,theme.stroke_divider,brStrokeDivider_);
    if (vm.toolbar_drop_mode) {
        D2D1_COLOR_F fill=theme.accent;
        fill.a*=0.07f;
        painter_.FillRoundedRect(D2D1::RectF(band.left-3*scale_,band.top-2*scale_,band.right+3*scale_,band.bottom+2*scale_),
            8*scale_,fill);
    }
    FillRect(dc,brStrokeDivider_.get(),band.left-7*scale_,band.top+7*scale_,scale_,18*scale_);
    if (layout.pin_label.right > layout.pin_label.left && !vm.toolbar_drop_label.empty()) {
        const D2D1_RECT_F l=layout.pin_label;
        if (vm.toolbar_drop_pin) {
            D2D1_COLOR_F hot=theme.accent;
            hot.a*=0.18f;
            painter_.FillRoundedRect(l,7*scale_,hot);
        }
        DrawIconText(l.left+8*scale_,l.top,20*scale_,l.bottom-l.top,vm.toolbar_drop_pin ? L"\xE718" : L"\xE8A7",
            L"",theme.accent);
        painter_.DrawText(vm.toolbar_drop_label,D2D1::RectF(l.left+32*scale_,l.top,l.right-6*scale_,l.bottom),
            compositor_->SmallFormat(),theme.accent);
    }
    ComPtr<ID2D1SolidColorBrush> accent;
    dc->CreateSolidColorBrush(theme.accent,&accent);
    // A drop's gulp (prototype .tb.gulp): 0.82 at 35 %, then an overshooting
    // spring back to 1, 340 ms.
    int gulp_app=-1;
    float gulp_scale=1.0f;
    if (auto it=Gulps().find(this); it!=Gulps().end()) {
        ToolbarGulp& g=it->second;
        if (!g.born) g.born=motion_now_ ? motion_now_ : 1;
        const float t=static_cast<float>(motion_now_-g.born)/340.0f;
        if (t>=1.0f || !tm.animations) {
            Gulps().erase(it);
        } else {
            gulp_app=g.app;
            if (t<0.35f) {
                const float v=1.0f-t/0.35f;
                gulp_scale=1.0f-0.18f*(1.0f-v*v*v);
            } else {
                const float u=(t-0.35f)/0.65f, c1=1.70158f*1.4f, c3=c1+1.0f;
                gulp_scale=0.82f+0.18f*(1.0f+c3*(u-1.0f)*(u-1.0f)*(u-1.0f)+c1*(u-1.0f)*(u-1.0f));
            }
            tm.pins.moving=true;
        }
    }
    for (size_t i=0;i<vm.toolbar_apps.size() && from+i<layout.pins.size();++i) {
        const D2D1_RECT_F slot=layout.pins[from+i];
        if (slot.right <= slot.left) continue;
        const WindowViewModel::ToolbarAppPin& app=vm.toolbar_apps[i];
        if ((i==0 && from > 0) || (i > 0 && from+i < 64 && (layout.pin_dividers >> (from+i) & 1))) {
            // Short divider between the commands and the apps, or the user's separator.
            const float x=slot.left-6.5f*scale_;
            FillRect(dc,brStrokeDivider_.get(),x,slot.top+9*scale_,scale_,14*scale_);
        }
        PinMotion& pm=tm.pins.Touch(L"a"+app.name,false,motion_frame_,motion_now_,tm.animations);
        const ToolbarPinDragState& drag=PinDragFor(this);
        const bool dragged=drag.index==static_cast<int>(from+i);
        const D2D1_RECT_F b=tm.pins.Place(pm,slot,static_cast<int>(from+i),drag,motion_now_,tm.animations);
        const AroundCentre pop(dc,D2D1::Point2F((b.left+b.right)*0.5f,(b.top+b.bottom)*0.5f),
                               tm.pins.Pop(pm,motion_now_)*(dragged ? 1.08f : 1.0f));
        const bool target=vm.toolbar_drop_app==static_cast<int>(i);
        if (target) {
            D2D1_COLOR_F hot=theme.accent;
            hot.a*=0.16f;
            painter_.FillRoundedRect(b,6*scale_,hot);
            if (accent.get()) {
                const float h=scale_;
                dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.left+h,b.top+h,b.right-h,b.bottom-h),
                    6*scale_,6*scale_),accent.get(),2*scale_);
            }
        } else if (!plate_hover && IsHovered(vm,HitTestResult::ToolbarPin,static_cast<int>(from+i))) {
            painter_.FillRoundedRect(b,6*scale_,theme.fill_hover);
        }
        const float cx=std::round((b.left+b.right)*0.5f);
        const float cy=std::round((b.top+b.bottom)*0.5f-(app.fit!=0 ? 1.5f*scale_ : 0.0f));
        const float half=std::round(8*scale_);
        float opacity=app.fit==3 && !(target && vm.toolbar_drop_force) ? 0.35f : 1.0f;
        if (dragged && drag.out) opacity*=0.35f;
        const AroundCentre gulp(dc,D2D1::Point2F(cx,cy),gulp_app==static_cast<int>(i) ? gulp_scale : 1.0f);
        if (ID2D1Bitmap* bitmap=AppIconBitmap(app.icon)) {
            dc->DrawBitmap(bitmap,D2D1::RectF(cx-half,cy-half,cx+half,cy+half),opacity,
                D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else {
            D2D1_COLOR_F c=theme.text_secondary;
            c.a*=opacity;
            DrawIconText(b.left,cy-15*scale_,b.right-b.left,30*scale_,L"\xECAA",L"",c);
        }
        if (accent.get() && (app.fit==1 || app.fit==2)) {
            const D2D1_POINT_2F dot=D2D1::Point2F(cx,b.bottom-4.5f*scale_);
            if (app.fit==1) dc->FillEllipse(D2D1::Ellipse(dot,2*scale_,2*scale_),accent.get());
            else dc->DrawEllipse(D2D1::Ellipse(dot,1.75f*scale_,1.75f*scale_),accent.get(),scale_);
        }
    }
}

// ui_modes_mockup .fchip: centred 18 DIP above the list's bottom edge, the
// same label / quick actions / pin / more / clear as the docked chip.
ToolbarSelectionChip MainRenderer::FloatingSelectionChip(float w, float h, int selected, int action_count) const {
    if (selected <= 0 || !SelectionChipFloats()) return {};
    const D2D1_RECT_F content=ContentRect(w,h);
    const float room=content.right-content.left-48*scale_;
    if (room <= 0.0f) return {};
    const float cy=content.bottom-(18+20)*scale_;
    ToolbarLayout l;
    l.create={0.0f,cy-16*scale_,0.0f,cy+16*scale_};
    l.overflow={room+23*scale_,l.create.top,room+23*scale_,l.create.bottom};   // limit: chip right <= 13 + room
    ToolbarSelectionChip out;
    if (InlineCommands()) {
        // Two bands (v7 选中浮条): the count, each action as icon + name (9 + 16 + 6 + name + 9 DIP,
        // 2 DIP apart), a divider, then more and clear; no 固定到 (it is in more). Narrow
        // windows drop names from the end, then actions.
        IDWriteFactory2* factory=compositor_ ? compositor_->DwriteFactory() : nullptr;
        IDWriteTextFormat* format=compositor_ ? compositor_->SmallFormat() : nullptr;
        const float label=SelectionChipLabelWidth(w,selected);
        int count=std::clamp(action_count,0,kSelChipMaxActions);
        std::array<float,kSelChipMaxActions> widths{};
        for (int i=0;i<count;++i) {
            const std::wstring name=static_cast<size_t>(i) < selection_names_.size() ? selection_names_[static_cast<size_t>(i)] : std::wstring();
            const float text=factory && format && !name.empty() ? std::ceil(MeasureTextWidth(factory,format,name)) : 0.0f;
            widths[static_cast<size_t>(i)]=text > 0.0f ? 40.0f*scale_+text : 32.0f*scale_;
        }
        const auto total=[&](int n) {
            float t=8.0f*scale_+label+8.0f*scale_;
            for (int i=0;i<n;++i) t+=widths[static_cast<size_t>(i)]+2.0f*scale_;
            return t+(n > 0 ? 9.0f*scale_ : 0.0f)+2.0f*32.0f*scale_+2.0f*scale_;
        };
        for (int i=count-1;i>=0 && total(count) > room;--i) widths[static_cast<size_t>(i)]=32.0f*scale_;
        while (count > 0 && total(count) > room) --count;
        if (total(count) > room) return out;
        const float chip_w=total(count);
        const float left=std::round((content.left+content.right-chip_w)*0.5f);
        out.chip={left,cy-17*scale_,left+chip_w,cy+17*scale_};
        out.label={left+8*scale_,out.chip.top,left+8*scale_+label,out.chip.bottom};
        float x=out.label.right+8*scale_;
        for (int i=0;i<count;++i) {
            out.buttons[static_cast<size_t>(i)]={x,out.chip.top,x+widths[static_cast<size_t>(i)],out.chip.bottom};
            x+=widths[static_cast<size_t>(i)]+2*scale_;
        }
        if (count > 0) x+=7*scale_;
        out.buttons[static_cast<size_t>(kSelChipMore)]={x,out.chip.top+1*scale_,x+32*scale_,out.chip.bottom-1*scale_};
        x+=34*scale_;
        out.buttons[static_cast<size_t>(kSelChipClear)]={x,out.chip.top+1*scale_,x+32*scale_,out.chip.bottom-1*scale_};
        return out;
    }
    out=MakeToolbarSelectionChip(l,scale_,SelectionChipLabelWidth(w,selected),action_count);
    if (out.chip.right <= out.chip.left) return out;
    const float dx=(content.left+content.right)*0.5f-(out.chip.left+out.chip.right)*0.5f;
    const auto shift=[dx](D2D1_RECT_F& r) { if (r.right > r.left) { r.left+=dx; r.right+=dx; } };
    shift(out.chip);
    shift(out.label);
    for (auto& b : out.buttons) shift(b);
    return out;
}
ToolbarSelectionChip MainRenderer::SelectionChipAt(const ToolbarLayout& layout, float width, int selected,
                                                   int action_count) const {
    if (selected <= 0 || embedded_ || !CommandRowShown()) return {};
    return MakeToolbarSelectionChip(layout,scale_,SelectionChipLabelWidth(width,selected),action_count);
}
D2D1_COLOR_F MainRenderer::PrepareIconTones(const Theme& theme, bool dark) {
    using command_icons::Tone;
    const auto set=[this](Tone tone,D2D1_COLOR_F color) { icon_tone_colors_[static_cast<size_t>(tone)]=color; };
    // A slightly softer ink than body text, and one accent part per icon in
    // its command's colour (pulse_toolbar_icons.html, 分类色). Navigation and
    // the clipboard follow the user's accent, as a foreground: a touch deeper
    // on light, lifted on dark; the other hues are fixed per theme.
    const bool glass = painter_.GlassMode();
    const D2D1_COLOR_F ink = glass
        ? (dark ? D2D1::ColorF(0.965f, 0.973f, 0.988f, 0.92f) : HexColor(0x161D28, 0.92f))
        : (dark ? D2D1::ColorF(1.0f,1.0f,1.0f,0.86f) : HexColor(0x3A465E));
    const D2D1_COLOR_F accent = glass
        ? GlassAccentInk(theme.accent, dark)
        : (dark ? MixColor(theme.accent,HexColor(0xFFFFFF),0.30f)
                : MixColor(theme.accent,HexColor(0x000000),0.14f));
    set(Tone::None,ink);
    set(Tone::Nav,accent);
    set(Tone::Clip,accent);
    set(Tone::New,HexColor(dark ? 0x5ED29B : 0x18874F));
    set(Tone::Edit,HexColor(dark ? 0xFF9B5E : 0xC2560F));
    set(Tone::Danger,HexColor(dark ? 0xFF8B85 : 0xC42B1C));
    set(Tone::View,HexColor(dark ? 0xAE9BFF : 0x6A4FD6));
    set(Tone::Place,HexColor(dark ? 0xF3B744 : 0xC7860A));
    // A theme pack's icons.tones (组合 › 命令图标) replace the categories it names.
    for (size_t tone=static_cast<size_t>(Tone::Nav); tone<static_cast<size_t>(Tone::Count); ++tone)
        if (const int32_t rgb=CurrentLookIconTone(tone); rgb>=0) icon_tone_colors_[tone]=HexColor(static_cast<uint32_t>(rgb));
    return ink;
}

void MainRenderer::DrawToolbar(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& in_theme) {
    auto* dc = compositor_->Dc();
    struct IconScope {
        float* stroke; float* box; bool* tones;
        ~IconScope() { *stroke=0.0f; *box=20.0f; *tones=false; }
    } icon_scope{&icon_stroke_px_,&icon_box_dip_,&icon_tones_};
    icon_stroke_px_=kIconStrokeDip*scale_;
    icon_box_dip_=kIconBoxDip;
    // Buttons at rest: the toolbar ink, with each icon's accent part in its
    // command colour. Pressed, toggled-on, disabled and dragged buttons, and
    // the accent-filled New button, draw the whole icon in one colour.
    const float left = ToolbarLeft(rect.right);
    const bool compact = ToolbarCompact(rect.right);
    auto layout = ToolbarLayoutAt(rect.right,NewButtonWidthPx(compact),vm.pane.filter_expand);
    if (floating_chrome_ && !TitleAddress()) {
        const auto strip = ToolbarRect(rect.right);
        if (InlineCommands() && layout.search.right > layout.search.left && layout.search.right < layout.create.left) {
            glass_style_.Draw(GlassPart::Toolbar, {layout.create.left - 7.0f * scale_, strip.top + 4.0f * scale_,
                                                  layout.commands[6].right + 6.0f * scale_,
                                                  strip.top + (NavigationHeightDip() - 4.0f) * scale_});
        } else {
            const float pad = 3.0f * scale_;
            glass_style_.Draw(GlassPart::Toolbar, {ToolbarLeft(rect.right) + pad, strip.top,
                                                  ToolbarRight(rect.right) - pad,
                                                  strip.top + NavigationHeightDip() * scale_});
        }
    }

    const bool tb_glass = painter_.GlassMode() && frame_rect_.right > frame_rect_.left && frame_rect_.bottom > frame_rect_.top;
    const bool clear_address = tb_glass && !embedded_ &&
        vm.window_glass.preset == 5 && !vm.window_glass.custom;
    // Liquid glass: the address field is a white (smoke in dark) glass field of
    // the app theme, like the New pill beside it, so its crumbs take the app
    // theme's ink instead of following the wallpaper under the bar.
    const bool kit_address = tb_glass && !embedded_ && glass_style_.Active();
    if (toolbar_glass_zones_cache_) toolbar_glass_zones_cache_->address_edit_ink = {};
    const float saved_tb_veil = painter_.GlassVeilAlpha();
    Theme theme = in_theme;
    const ToolbarGlassZonesCache* tb_cache_ptr = nullptr;
    float split_x = (rect.left + rect.right) * 0.5f;
    float cmd_split_x = split_x;
    if (tb_glass) {
        if (!toolbar_glass_zones_cache_) {
            toolbar_glass_zones_cache_ = std::make_unique<ToolbarGlassZonesCache>();
        }
        auto& tb_cache = *toolbar_glass_zones_cache_;
        const D2D1_RECT_F tb_rc = ToolbarRect(rect.right);
        const D2D1_RECT_F cmd_rc = CommandToolbarRect(rect.right);
        const D2D1_RECT_F fb_rc = AddressFavoritesRect(rect.right);
        const D2D1_RECT_F ref_rc = layout.navigation[3];
        uint64_t tb_key = glass_zone_cache_ctx_.sig;
        tb_key = GlassCacheHashRect(tb_key, tb_rc);
        tb_key = GlassCacheHashRect(tb_key, cmd_rc);
        tb_key = GlassCacheHashRect(tb_key, layout.address);
        tb_key = GlassCacheHashRect(tb_key, layout.search);
        tb_key = GlassCacheHashRect(tb_key, layout.sort);
        tb_key = GlassCacheHashRect(tb_key, layout.filter);
        tb_key = GlassCacheHashRect(tb_key, layout.create);
        tb_key = GlassCacheHashRect(tb_key, fb_rc);
        tb_key = GlassCacheHashRect(tb_key, ref_rc);
        const bool cache_hit = tb_cache.valid && glass_zone_cache_ctx_.settled &&
            tb_cache.luma_gen == glass_zone_cache_ctx_.luma_gen &&
            tb_cache.tint_key == glass_zone_cache_ctx_.tint_key &&
            tb_cache.key == tb_key;
        if (!cache_hit) {
            const float addr_top = (layout.address.bottom > layout.address.top) ? layout.address.top : tb_rc.top;
            const float addr_bot = (layout.address.bottom > layout.address.top)
                ? layout.address.bottom
                : (std::min)(tb_rc.bottom, tb_rc.top + NavigationHeightDip() * scale_);
            const float cmd_top = (cmd_rc.bottom > cmd_rc.top)
                ? cmd_rc.top
                : ((layout.create.bottom > layout.create.top) ? layout.create.top : addr_top);
            const float cmd_bot = (cmd_rc.bottom > cmd_rc.top)
                ? cmd_rc.bottom
                : ((layout.create.bottom > layout.create.top) ? layout.create.bottom : tb_rc.bottom);

            tb_cache.split_x = (layout.search.left > tb_rc.left + 8.0f * scale_)
                ? layout.search.left
                : (layout.sort.left > tb_rc.left + 8.0f * scale_ ? layout.sort.left : (tb_rc.left + tb_rc.right) * 0.65f);
            tb_cache.cmd_split_x = (layout.sort.left > tb_rc.left + 8.0f * scale_)
                ? layout.sort.left
                : ((layout.filter.left > tb_rc.left + 8.0f * scale_) ? layout.filter.left : tb_cache.split_x);

            // Separate Address Row (top) from Command Row (bottom) so a dark mountain or
            // title/content horizon under the Command Row never poisons Address Bar & Nav arrows.
            const float nav_r = (layout.address.left > tb_rc.left + 4.0f * scale_)
                ? layout.address.left
                : (std::min)(tb_rc.right, tb_rc.left + 108.0f * scale_);
            tb_cache.nav_m = glass_luma_grid_.SampleZonePx(
                D2D1::RectF(tb_rc.left, addr_top, (std::max)(tb_rc.left + 1.0f, nav_r), addr_bot),
                frame_rect_, vm.dark, static_cast<int>(GlassZoneId::CustomBase) + 44);
            const float addr_l = (layout.address.right > layout.address.left + 8.0f * scale_) ? layout.address.left : tb_rc.left;
            const float addr_r = (layout.address.right > layout.address.left + 8.0f * scale_) ? layout.address.right : tb_cache.split_x;
            const float left_span_r = (std::min)(addr_r, addr_l + 360.0f * scale_);
            tb_cache.left_m = glass_luma_grid_.SampleZonePx(
                D2D1::RectF(addr_l, addr_top, (std::max)(addr_l + 1.0f, left_span_r), addr_bot),
                frame_rect_, vm.dark, static_cast<int>(GlassZoneId::CustomBase) + 11);
            const D2D1_RECT_F search_rc = (layout.search.right > layout.search.left + 8.0f * scale_)
                ? layout.search
                : D2D1::RectF(tb_cache.split_x, addr_top, tb_rc.right, addr_bot);
            tb_cache.right_m = glass_luma_grid_.SampleZonePx(
                search_rc, frame_rect_, vm.dark, static_cast<int>(GlassZoneId::CustomBase) + 12);

            const float cmd_left_r = (std::min)(tb_cache.cmd_split_x, tb_rc.left + 380.0f * scale_);
            tb_cache.cmd_left_m = glass_luma_grid_.SampleZonePx(
                D2D1::RectF(tb_rc.left, cmd_top, (std::max)(tb_rc.left + 1.0f, cmd_left_r), cmd_bot),
                frame_rect_, vm.dark, static_cast<int>(GlassZoneId::CustomBase) + 45);
            tb_cache.cmd_right_m = glass_luma_grid_.SampleZonePx(
                D2D1::RectF((std::min)(tb_cache.cmd_split_x, tb_rc.right - 1.0f), cmd_top, tb_rc.right, cmd_bot),
                frame_rect_, vm.dark, static_cast<int>(GlassZoneId::CustomBase) + 46);

            // Sample the exact trailing end of the address bar (favorites star ☆v)
            // and the standalone refresh button ↻ independently so asymmetric splits
            // adapt them to the true pixels directly underneath each control.
            const D2D1_RECT_F addr_tail_rc = (fb_rc.right > fb_rc.left)
                ? D2D1::RectF((std::max)(layout.address.left, fb_rc.left - 16.0f * scale_),
                              layout.address.top,
                              (std::min)(layout.address.right, fb_rc.right + 8.0f * scale_),
                              layout.address.bottom)
                : D2D1::RectF((std::max)(layout.address.left, layout.address.right - 96.0f * scale_),
                              layout.address.top, layout.address.right, layout.address.bottom);
            tb_cache.addr_r_m = (layout.address.right > layout.address.left + 8.0f * scale_)
                ? glass_luma_grid_.SampleZonePx(
                    addr_tail_rc, frame_rect_, vm.dark, static_cast<int>(GlassZoneId::CustomBase) + 15)
                : tb_cache.left_m;
            tb_cache.refresh_m = (ref_rc.right > ref_rc.left)
                ? glass_luma_grid_.SampleZonePx(
                    D2D1::RectF((std::max)(tb_rc.left, ref_rc.left - 12.0f * scale_), ref_rc.top,
                                (std::min)(tb_rc.right, ref_rc.right + 12.0f * scale_), ref_rc.bottom),
                    frame_rect_, vm.dark, static_cast<int>(GlassZoneId::CustomBase) + 43)
                : tb_cache.right_m;
            if (kit_address) {
                GlassBackdropZoneMetrics km{};
                km.light_ink = vm.dark;
                km.dark_t = vm.dark ? 1.0f : 0.0f;
                km.mean_luma = km.p10_luma = km.p90_luma = vm.dark ? 0.10f : 0.92f;
                tb_cache.left_m = km;
                tb_cache.addr_r_m = km;
            }
            tb_cache.nav_theme = MakeGlassZoneTheme(glass_base_theme_, tb_cache.nav_m, true, GlassZoneRole::Chrome);
            tb_cache.left_theme = MakeGlassZoneTheme(glass_base_theme_, tb_cache.left_m, true, GlassZoneRole::Chrome);
            tb_cache.right_theme = MakeGlassZoneTheme(glass_base_theme_, tb_cache.right_m, true, GlassZoneRole::Chrome);
            tb_cache.addr_r_theme = MakeGlassZoneTheme(glass_base_theme_, tb_cache.addr_r_m, true, GlassZoneRole::Chrome);
            tb_cache.refresh_theme = MakeGlassZoneTheme(glass_base_theme_, tb_cache.refresh_m, true, GlassZoneRole::Chrome);
            tb_cache.cmd_left_theme = MakeGlassZoneTheme(glass_base_theme_, tb_cache.cmd_left_m, true, GlassZoneRole::Chrome);
            tb_cache.cmd_right_theme = MakeGlassZoneTheme(glass_base_theme_, tb_cache.cmd_right_m, true, GlassZoneRole::Chrome);
            tb_cache.luma_gen = glass_zone_cache_ctx_.luma_gen;
            tb_cache.tint_key = glass_zone_cache_ctx_.tint_key;
            tb_cache.key = tb_key;
            tb_cache.valid = glass_luma_grid_.Valid() && !glass_luma_grid_.HasUnconvergedPolarity();
        }
        tb_cache_ptr = &tb_cache;
        split_x = tb_cache.split_x;
        cmd_split_x = tb_cache.cmd_split_x;
        theme = tb_cache.left_theme;
        ApplyZoneSurface(theme, true, tb_cache.left_m.recommended_veil_alpha);
    }
    const GlassBackdropZoneMetrics empty_tb_m{};
    const Theme& nav_theme = tb_cache_ptr ? tb_cache_ptr->nav_theme : in_theme;
    const Theme& left_theme = tb_cache_ptr ? tb_cache_ptr->left_theme : in_theme;
    const Theme& right_theme = tb_cache_ptr ? tb_cache_ptr->right_theme : in_theme;
    const Theme& addr_r_theme = tb_cache_ptr ? tb_cache_ptr->addr_r_theme : in_theme;
    const Theme& refresh_theme = tb_cache_ptr ? tb_cache_ptr->refresh_theme : in_theme;
    const Theme& cmd_left_theme = tb_cache_ptr ? tb_cache_ptr->cmd_left_theme : in_theme;
    const Theme& cmd_right_theme = tb_cache_ptr ? tb_cache_ptr->cmd_right_theme : in_theme;
    const GlassBackdropZoneMetrics& nav_m = tb_cache_ptr ? tb_cache_ptr->nav_m : empty_tb_m;
    const GlassBackdropZoneMetrics& left_m = tb_cache_ptr ? tb_cache_ptr->left_m : empty_tb_m;
    const GlassBackdropZoneMetrics& right_m = tb_cache_ptr ? tb_cache_ptr->right_m : empty_tb_m;
    const GlassBackdropZoneMetrics& addr_r_m = tb_cache_ptr ? tb_cache_ptr->addr_r_m : empty_tb_m;
    const GlassBackdropZoneMetrics& refresh_m = tb_cache_ptr ? tb_cache_ptr->refresh_m : empty_tb_m;
    const GlassBackdropZoneMetrics& cmd_left_m = tb_cache_ptr ? tb_cache_ptr->cmd_left_m : empty_tb_m;
    const GlassBackdropZoneMetrics& cmd_right_m = tb_cache_ptr ? tb_cache_ptr->cmd_right_m : empty_tb_m;
    struct ToolbarGlassRestore {
        MainRenderer* self;
        const Theme* base;
        float veil;
        bool active;
        ~ToolbarGlassRestore() {
            if (active) self->ApplyZoneSurface(*base, true, veil);
        }
    } toolbar_glass_restore{this, &in_theme, saved_tb_veil, tb_glass};

    bool dark_ui = ThemeIsDark(theme);
    D2D1_COLOR_F accent_fg = painter_.GlassMode() ? GlassAccentInk(theme.accent, dark_ui) : theme.accent;
    D2D1_COLOR_F ink = PrepareIconTones(theme, dark_ui);
    auto set_tb_zone = [&](const Theme& zt, float veil) {
        if (!tb_glass) return;
        theme = zt;
        dark_ui = ThemeIsDark(theme);
        accent_fg = GlassAccentInk(theme.accent, dark_ui);
        ApplyZoneSurface(theme, true, veil);
        ink = PrepareIconTones(theme, dark_ui);
    };
    const bool searchOverlay=vm.address_searching && layout.merged_search;
    const auto address_colors = ClearGlassAddressColors(dark_ui,
        !vm.address_editing && IsHovered(vm, HitTestResult::AddressBar));
    ToolbarMotion& tm=ToolbarMotionFor(this);
    if (motion_now_-tm.animations_checked > 2000 || !tm.animations_checked) {
        // The Windows animation switch, re-read every couple of seconds.
        tm.animations_checked=motion_now_ ? motion_now_ : 1;
        tm.animations=motion::SystemAnimationsEnabled();
    }
    // High contrast keeps each button's own static hover.
    const bool plates=true;
    bool toolbar_moving=false;
    // Every return below asks for the next frame while a plate moves.
    struct FrameRequest {
        const MainRenderer* self;
        const bool& moving;
        ~FrameRequest() {
            if (moving) self->RequestMotionFrame();
        }
    } frame_request{this,toolbar_moving};
    const auto draw_plate=[&](const GlidePlate& plate) {
        if (plate.alpha <= 0.0f) return;
        // Keep live wallpaper's per-zone polarity and the existing spring.
        if (!tb_glass && glass_style_.Draw(GlassPart::Hover, plate.rect, true, plate.alpha)) return;
        D2D1_COLOR_F fill=theme.fill_hover;
        fill.a*=plate.alpha;
        painter_.FillRoundedRect(plate.rect,plate.radius,fill);
    };
    if (searchOverlay || !plates) tm.nav.Reset();
    if (searchOverlay || !plates || (vm.address_editing && !vm.address_searching)) tm.crumbs.Reset();
    {
        if (!searchOverlay) {
            glass::ControlState address_state{};
            address_state.focused = vm.address_editing && !vm.address_searching;
            address_state.hovered = !vm.address_editing && IsHovered(vm, HitTestResult::AddressBar);
            if (clear_address && address_state.focused) {
                // Both the edit bitmap and its raster matte need the ink of this field.
                toolbar_glass_zones_cache_->address_edit_ink = address_colors.text;
                painter_.DrawTextFieldFrame(layout.address, address_state, true);
            } else if (clear_address) {
                // Liquid glass: the address bar is a capsule like every other glass control.
                const float r = glass_style_.Active()
                    ? (std::max)(6.0f * scale_, (layout.address.bottom - layout.address.top) * 0.5f) : 6.0f * scale_;
                const bool kit_plate = kit_address && !AddressTitleStyle() &&
                    glass_style_.Widget(GlassWidget::Field, layout.address, address_state);
                if (!kit_plate) painter_.FillRoundedRect(layout.address, r, address_colors.plate);
                if (!kit_plate && !AddressTitleStyle()) {
                    painter_.StrokeRoundedRect(layout.address, r, left_theme.stroke_card, (std::max)(1.f, std::round(scale_)));
                    DrawGlassCapsuleSpecularRim(dc, layout.address, r, scale_, dark_ui, address_state.hovered);
                }
            } else if (AddressTitleStyle() && !address_state.focused) {
                // 标题式地址栏: a title, not a field; the crumbs keep their own hover.
            } else if (tb_glass && left_m.light_ink != addr_r_m.light_ink && !address_state.focused) {
                // Liquid glass: the address bar is a capsule like every other glass control.
                const float r = glass_style_.Active()
                    ? (std::max)(6.0f * scale_, (layout.address.bottom - layout.address.top) * 0.5f) : 6.0f * scale_;
                const D2D1_COLOR_F c_l = address_state.hovered ? left_theme.fill_input_hover : left_theme.fill_input;
                const D2D1_COLOR_F c_r = address_state.hovered ? addr_r_theme.fill_input_hover : addr_r_theme.fill_input;
                const float addr_mid_x = (layout.address.left + layout.address.right) * 0.5f;
                const auto addr_mid_m = glass_luma_grid_.SampleZonePx(
                    D2D1::RectF(addr_mid_x - 24.0f * scale_, layout.address.top,
                                addr_mid_x + 24.0f * scale_, layout.address.bottom),
                    frame_rect_, vm.dark, -1);
                const bool seam_late = (addr_mid_m.light_ink == left_m.light_ink);
                const float s0 = seam_late ? 0.66f : 0.42f;
                const float s1 = seam_late ? 0.84f : 0.58f;
                const D2D1_GRADIENT_STOP stops[4] = {
                    {0.00f, c_l}, {s0, c_l}, {s1, c_r}, {1.00f, c_r},
                };
                ComPtr<ID2D1GradientStopCollection> sc;
                ComPtr<ID2D1LinearGradientBrush> grad;
                if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 4, &sc)) && sc.get() &&
                    SUCCEEDED(dc->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(
                            D2D1::Point2F(layout.address.left, layout.address.top),
                            D2D1::Point2F(layout.address.right, layout.address.top)),
                        sc.get(), &grad)) && grad.get()) {
                    dc->FillRoundedRectangle(D2D1::RoundedRect(layout.address, r, r), grad.get());
                    painter_.StrokeRoundedRect(layout.address, r, left_theme.stroke_card, (std::max)(1.0f, std::round(scale_)));
                    DrawGlassCapsuleSpecularRim(dc, layout.address, r, scale_, dark_ui, address_state.hovered);
                } else {
                    painter_.DrawTextFieldFrame(layout.address, address_state);
                }
            } else {
                painter_.DrawTextFieldFrame(layout.address, address_state);
            }
        }
        if (glass_style_.Active() && !searchOverlay) {
            D2D1_RECT_F group{};
            for (int i = 0; i < 3; ++i) {
                const auto& button = layout.navigation[i];
                if (button.right <= button.left || button.bottom <= button.top) continue;
                if (group.right <= group.left) group = button;
                else if (button.left >= group.right && button.left - group.right <= 12.0f * scale_)
                    group.right = button.right;
            }
            // LiquidGlassUI ButtonGroup：← → ↑ 是一组相关操作，同在一块白色（暗页烟色）玻璃里；
            // 指针落到任意一项，整块玻璃一起亮起 / 膨胀（不是每个按钮各自一块）。
            bool group_hot = false;
            for (int i = 0; i < 3; ++i) {
                const bool enabled = i == 0 ? vm.can_go_back : i == 1 ? vm.can_go_forward : true;
                const HitTestResult::Region hits[] = {HitTestResult::NavBack, HitTestResult::NavForward, HitTestResult::NavUp};
                group_hot |= enabled && IsHovered(vm, hits[i]);
            }
            const bool lg_group = group.right - group.left > 1.5f * (group.bottom - group.top) &&
                glass_style_.Widget(GlassWidget::Button, group, {.hovered = group_hot, .pressed = group_hot && vm.button_pressed});
            if (!lg_group) glass_style_.Draw(GlassPart::Navigation, group);
        }
        const wchar_t* nav_glyphs[] = {kIconBack,kIconForward,kIconUp,kIconRefresh};
        const HitTestResult::Region nav_hits[] = {HitTestResult::NavBack,HitTestResult::NavForward,HitTestResult::NavUp,HitTestResult::NavRefresh};
        if (plates) {
            const D2D1_RECT_F* hot=nullptr;
            int hot_i=-1;
            for (int i=0;i<4;++i) {
                const auto& r=layout.navigation[i];
                const bool enabled=i==0 ? vm.can_go_back : i==1 ? vm.can_go_forward : true;
                if (r.right>r.left && enabled && IsHovered(vm,nav_hits[i])) { hot=&r; hot_i=i; }
            }
            if (tm.nav.Step(hot_i,hot,theme.radius_control*scale_,motion_frame_,motion_now_,tm.animations,
                            vm.button_pressed && hot_i >= 0))
                toolbar_moving=true;
            draw_plate(tm.nav);
        }
        for (int i=0;i<4;++i) {
            const auto r=layout.navigation[i];
            if (r.right<=r.left) continue;
            const bool enabled=i==0 ? vm.can_go_back : i==1 ? vm.can_go_forward : true;
            glass::ButtonSpec button;
            button.bounds = r; button.glyph = nav_glyphs[i];
            button.state.enabled = enabled;
            if (i == 2 && vm.drag_folders_active && !vm.pane.drag_parent_path.empty()) {
                painter_.StrokeRoundedRect(r, theme.radius_control * scale_, WithAlpha(theme.accent, vm.pane.drop_parent ? 1.0f : 0.3f));
                if (vm.pane.drop_parent && vm.pane.drop_parent_progress >= 0) {
                    const float progress = std::clamp(vm.pane.drop_parent_progress, 0.0f, 1.0f);
                    painter_.FillRoundedRect(D2D1::RectF(r.left + 4 * scale_, r.bottom - 4 * scale_,
                        r.left + 4 * scale_ + (r.right - r.left - 8 * scale_) * progress, r.bottom - 2 * scale_), scale_, theme.accent);
                    if (vm.pane.drop_parent_progress < 1.0f) RequestMotionFrame();
                }
            }
            button.state.hovered = !plates && enabled && IsHovered(vm, nav_hits[i]);
            // DrawCommandButton's look, with the toolbar's icon size.
            if (tb_glass) {
                if (i == 3) set_tb_zone(refresh_theme, refresh_m.recommended_veil_alpha);
                else set_tb_zone(nav_theme, nav_m.recommended_veil_alpha);
            }
            if (button.state.hovered)
                painter_.FillRoundedRect(r, theme.radius_control * scale_, theme.fill_hover);
            DrawIconText(r.left, r.top, r.right - r.left, r.bottom - r.top, nav_glyphs[i], L"",
                         enabled ? ink : theme.text_disabled);
            if (tb_glass) set_tb_zone(left_theme, left_m.recommended_veil_alpha);
        }
    }
    if (!searchOverlay) {
        // Breadcrumb address bar: segments clickable, empty area -> edit mode.
        D2D1_RECT_F addrRc = AddressBarRect(rect.right);
        if (clear_address) {
            theme.text = address_colors.text;
            theme.text_secondary = address_colors.secondary;
            theme.fill_hover = address_colors.hover;
            text_background_ = BlendOver(address_colors.plate, theme.bg);
            painter_.SetGlassMode(true, address_colors.plate.a);
        }
        // Frame precedes inline refresh/search buttons so it cannot paint over them.
        // A long path scrolled toward its root eases there, and back to its
        // end 1.5 s after the pointer leaves (SettleBreadcrumbScroll).
        const bool addr_hot = IsHovered(vm, HitTestResult::AddressBar) ||
                              IsHovered(vm, HitTestResult::BreadcrumbSegment) ||
                              IsHovered(vm, HitTestResult::BreadcrumbArrow);
        if (addr_hot) crumb_hover_left_ = 0;
        else if (crumb_scroll_ > 0.0f && crumb_hover_left_ == 0) crumb_hover_left_ = GetTickCount64();
        if (std::fabs(crumb_scroll_ - crumb_scroll_shown_) > 0.25f) {
            const float dt = crumb_scroll_tick_ && motion_now_ > crumb_scroll_tick_
                ? (std::min)(50.0f, static_cast<float>(motion_now_ - crumb_scroll_tick_))
                : (crumb_scroll_tick_ ? 0.0f : 16.0f);
            crumb_scroll_shown_ += (crumb_scroll_ - crumb_scroll_shown_) * (1.0f - std::exp(-dt / 70.0f));
            if (std::fabs(crumb_scroll_ - crumb_scroll_shown_) <= 0.25f) crumb_scroll_shown_ = crumb_scroll_;
            crumb_scroll_tick_ = motion_now_;
            toolbar_moving = true;
        } else {
            crumb_scroll_shown_ = crumb_scroll_;
            crumb_scroll_tick_ = 0;
        }
        if (EmbeddedPickerLayout() && !search_hidden_) addrRc.right = layout.address_text.right;
        dc->PushAxisAlignedClip(addrRc, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        if (!vm.address_editing || vm.address_searching) {
            std::vector<BreadcrumbPlaced> placed;
            BreadcrumbStrip strip;
            BreadcrumbLayout(vm.pane, rect.right, placed, &strip);
            // The strip shows through the bar; an end with more path past it fades.
            struct StripScope {
                ID2D1DeviceContext* dc;
                bool clip = false, layer = false;
                ~StripScope() {
                    if (layer) dc->PopLayer();
                    if (clip) dc->PopAxisAlignedClip();
                }
            } strip_scope{dc};
            if (strip.overflow > 0.0f) {
                const D2D1_RECT_F view = D2D1::RectF(strip.view.left - 2.0f * scale_, addrRc.top,
                                                     strip.view.right + 2.0f * scale_, addrRc.bottom);
                dc->PushAxisAlignedClip(view, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                strip_scope.clip = true;
                const bool more_left = strip.offset < strip.overflow - 0.5f;
                const bool more_right = strip.offset > 0.5f;
                const float view_w = view.right - view.left;
                const float f = view_w > 0.0f ? (std::min)(0.3f, 26.0f * scale_ / view_w) : 0.0f;
                if ((more_left || more_right) && f > 0.0f) {
                    const D2D1_GRADIENT_STOP stops[] = {
                        {0.0f, D2D1::ColorF(0, 0, 0, more_left ? 0.0f : 1.0f)},
                        {f, D2D1::ColorF(0, 0, 0, 1.0f)},
                        {1.0f - f, D2D1::ColorF(0, 0, 0, 1.0f)},
                        {1.0f, D2D1::ColorF(0, 0, 0, more_right ? 0.0f : 1.0f)}};
                    ComPtr<ID2D1GradientStopCollection> collection;
                    ComPtr<ID2D1LinearGradientBrush> mask;
                    if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 4, &collection)) &&
                        SUCCEEDED(dc->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(D2D1::Point2F(view.left, 0.0f),
                                                                D2D1::Point2F(view.right, 0.0f)),
                            collection.get(), &mask))) {
                        dc->PushLayer(D2D1::LayerParameters1(view, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                             D2D1::IdentityMatrix(), 1.0f, mask.get()),
                                      nullptr);
                        strip_scope.layer = true;
                    }
                }
            }
            if (plates) {
                // Shot hook: PULSE_SHOT_CRUMB_HOVER=<segment> hovers a breadcrumb segment.
                static const int shot_crumb = [] {
                    wchar_t v[16]{};
                    return GetEnvironmentVariableW(L"PULSE_SHOT_CRUMB_HOVER", v, ARRAYSIZE(v)) ? _wtoi(v) : -1;
                }();
                int hot_i = vm.breadcrumb_hover >= 0 && vm.breadcrumb_hover < static_cast<int>(placed.size()) &&
                            vm.breadcrumb_hover != vm.breadcrumb_drop ? vm.breadcrumb_hover : -1;
                if (hot_i < 0 && shot_crumb >= 0 && shot_crumb < static_cast<int>(placed.size())) hot_i = shot_crumb;
                if (tm.crumbs.Step(hot_i, hot_i >= 0 ? &placed[static_cast<size_t>(hot_i)].rc : nullptr,
                                   theme.radius_control * scale_, motion_frame_, motion_now_, tm.animations,
                                   vm.button_pressed && hot_i >= 0))
                    toolbar_moving = true;
                if (shot_crumb >= 0 && hot_i == shot_crumb) tm.crumbs.alpha = 1.0f;   // 截图只画一帧：直接到位
                // LiquidGlassUI Breadcrumb：悬停是一枚清透玻璃胶囊，从水珠长到字宽，滑动时拉成液滴。
                const bool lg_crumb = !tb_glass || kit_address
                    ? tm.crumbs.alpha > 0.0f && glass_style_.Active() &&
                      glass_style_.Widget(GlassWidget::Track, tm.crumbs.rect,
                                          {.hovered = true, .pressed = vm.button_pressed && hot_i >= 0}, {},
                                          tm.crumbs.alpha, 0, L"crumb")
                    : false;
                if (!lg_crumb) draw_plate(tm.crumbs);

            }
            if (clear_address) {
                // Resizing a collapsed path reveals several ancestors at once. Make
                // them readable on the first frame without per-crumb fade layers.
                crumb_born_.clear();
                crumb_keys_.clear();
            } else {
                std::vector<std::wstring> keys;
                keys.reserve(placed.size());
                for (const auto& seg : placed) keys.push_back(seg.path + L"|" + seg.text);
                if (keys != crumb_keys_) {
                    const bool animate = !crumb_keys_.empty() && motion::SystemAnimationsEnabled();
                    int k = 0;
                    for (const auto& key : keys) {
                        if (std::find(crumb_keys_.begin(), crumb_keys_.end(), key) != crumb_keys_.end()) continue;
                        if (animate) crumb_born_[key] = motion_now_ + 30u * static_cast<uint64_t>(k++);
                    }
                    crumb_keys_ = std::move(keys);
                }
                const uint64_t settle = motion::SpringSettleMs(motion::spring::Smooth);
                for (auto it = crumb_born_.begin(); it != crumb_born_.end();) {
                    if (motion_now_ > it->second && motion_now_ - it->second > settle) it = crumb_born_.erase(it);
                    else ++it;
                }
                if (!crumb_born_.empty()) RequestMotionFrame();
            }
            for (size_t i = 0; i < placed.size(); ++i) {
                const auto& seg = placed[i];
                struct CrumbEnter {
                    ID2D1DeviceContext* dc;
                    D2D1_MATRIX_3X2_F saved{};
                    bool moved = false, faded = false;
                    ~CrumbEnter() {
                        if (faded) dc->PopLayer();
                        if (moved) dc->SetTransform(saved);
                    }
                } enter{dc};
                if (!crumb_born_.empty() && i < crumb_keys_.size()) {
                    const auto born = crumb_born_.find(crumb_keys_[i]);
                    if (born != crumb_born_.end()) {
                        const float age = static_cast<float>(static_cast<int64_t>(motion_now_ - born->second));
                        const float p = motion::SpringProgress(motion::spring::Smooth, age);
                        if (p <= 0.0f) continue;
                        dc->GetTransform(&enter.saved);
                        dc->SetTransform(D2D1::Matrix3x2F::Translation(std::round(10.0f * scale_ * (1.0f - p)), 0.0f) *
                                         enter.saved);
                        enter.moved = true;
                        if (p < 0.999f) {
                            dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), nullptr,
                                                                 D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                                 D2D1::IdentityMatrix(), (std::min)(1.0f, p)),
                                          nullptr);
                            enter.faded = true;
                        }
                    }
                }
                if ((int)i == vm.breadcrumb_drop) {
                    // Drop target: accent 2px stroke (ui.md §5.2 rule 7).
                    dc->DrawRoundedRectangle(
                        D2D1::RoundedRect(seg.rc, theme.radius_control * scale_, theme.radius_control * scale_),
                        brAccent_.get(), 2.0f * scale_);
                } else if (vm.drag_folders_active && i + 1 < placed.size()) {
                    MakeBrush(dc, WithAlpha(theme.accent, 0.3f), brFillHover_);
                    dc->DrawRoundedRectangle(D2D1::RoundedRect(seg.rc, 5.0f * scale_, 5.0f * scale_), brFillHover_.get(), scale_);
                } else if (!plates && (int)i == vm.breadcrumb_hover) {
                    MakeBrush(dc, theme.fill_hover, brFillHover_);
                    FillRoundedRect(dc, brFillHover_.get(), seg.rc.left, seg.rc.top,
                        seg.rc.right - seg.rc.left, seg.rc.bottom - seg.rc.top,
                        theme.radius_control * scale_);
                }
                bool seg_override = false;
                Theme seg_local_theme{};
                float seg_local_veil = left_m.recommended_veil_alpha;
                // The clear field already has a matching plate and ink. Sampling the
                // wallpaper again would change only the text under a single segment.
                if (tb_glass && !clear_address && !kit_address && seg.rc.right > seg.rc.left) {
                    const auto seg_m = glass_luma_grid_.SampleZonePx(seg.rc, frame_rect_, vm.dark, -1);
                    if (seg_m.valid && seg_m.light_ink != left_m.light_ink) {
                        seg_override = true;
                        if (seg_m.light_ink == addr_r_m.light_ink) {
                            seg_local_theme = addr_r_theme;
                            seg_local_veil = addr_r_m.recommended_veil_alpha;
                        } else {
                            seg_local_theme = MakeGlassZoneTheme(glass_base_theme_, seg_m, true, GlassZoneRole::Chrome);
                            seg_local_veil = seg_m.recommended_veil_alpha;
                        }
                    }
                }
                const Theme& seg_theme = seg_override ? seg_local_theme : theme;
                if (seg_override) {
                    text_background_ = seg_theme.bg;
                    painter_.SetGlassMode(true, seg_local_veil);
                }
                if (i + 1 < placed.size() || (!vm.pane.is_query_search &&
                    (vm.pane.path.empty() || !fs::IsVirtualPath(vm.pane.path)))) {
                    const float chX = seg.rc.right;
                    if (IsHovered(vm, HitTestResult::BreadcrumbArrow, static_cast<int>(i))) {
                        MakeBrush(dc, seg_theme.fill_hover, brFillHover_);
                        FillRoundedRect(dc, brFillHover_.get(), chX, seg.rc.top,
                            14.0f * scale_, seg.rc.bottom - seg.rc.top, seg_theme.radius_control * scale_);
                    }
                    const bool crumb_line = AddressTitleStyle();
                    DrawIconText(chX, crumb_line ? seg.rc.top : addrRc.top, 14.0f * scale_,
                        crumb_line ? seg.rc.bottom - seg.rc.top : addrRc.bottom - addrRc.top,
                        kIconChevronRight, L">", seg.ghost && !clear_address ? WithAlpha(seg_theme.text_secondary, 0.55f)
                                                           : seg_theme.text_secondary, kIconSmall);
                }
                const bool search_crumb = vm.pane.is_query_search && vm.pane.has_search_origin &&
                    i + 1 == placed.size();
                if (search_crumb && (int)i != vm.breadcrumb_hover && (int)i != vm.breadcrumb_drop) {
                    auto tint = seg_theme.accent;
                    tint.a *= 0.16f;
                    ComPtr<ID2D1SolidColorBrush> tint_brush;
                    dc->CreateSolidColorBrush(tint, &tint_brush);
                    if (tint_brush.get()) FillRoundedRect(dc, tint_brush.get(), seg.rc.left, seg.rc.top,
                        seg.rc.right - seg.rc.left, seg.rc.bottom - seg.rc.top, seg_theme.radius_control * scale_);
                }
                // A stationary, overlong path should not begin with half a character.
                // Preserve the real segment bounds for hit testing and wheel scrolling.
                const bool left_tail = glass_style_.Active() && !seg.current && strip.overflow > 0.0f &&
                    strip.offset < 0.5f && seg.rc.left < strip.view.left - 1.0f;
                float text_left = left_tail ? strip.view.left + 2 * scale_ : seg.rc.left + 8 * scale_;
                if (seg.alias && !left_tail) {
                    // 别名 crumb: the mark, then the alias.
                    const float m = kAliasMarkDip * scale_;
                    const float my = std::round((seg.rc.top + seg.rc.bottom - m) * 0.5f);
                    const float mx = std::round(text_left);
                    painter_.DrawAliasMark(D2D1::RectF(mx, my, mx + m, my + m));
                    text_left += kCrumbAliasMarkDip * scale_;
                }
                // A faint tail segment comes forward under the pointer.
                // 标题式地址栏: the path under the title is quiet until pointed at.
                const bool quiet_crumb = AddressTitleStyle() && (int)i != vm.breadcrumb_hover;
                MakeBrush(dc, seg.ghost && (int)i != vm.breadcrumb_hover ? WithAlpha(seg_theme.text_secondary, clear_address ? 0.96f : 0.85f)
                              : quiet_crumb ? seg_theme.text_secondary : seg_theme.text, brText_);
                // Width measured exactly; let the ink use the right padding as slack
                // so the trailing glyph is not shaved by the clip rect.
                IDWriteTextFormat* crumb_fmt = EmbeddedPickerLayout()
                    ? (i + 1 == placed.size() ? compositor_->TabActiveFormat() : compositor_->FileNameFormat())
                    : AddressTitleStyle() ? compositor_->SmallFormat()
                    : seg.current ? AddressCurrentFormat() : compositor_->AddressFormat();
                const float text_width = (std::max)(0.0f, seg.rc.right - text_left);
                if (left_tail) {
                    // 左端被截断的祖先段：显示“…”加名称尾部，紧贴后面的分隔符，
                    // 不再只画一个“…”留下一大段空白。
                    const float room = text_width - 8 * scale_;
                    if (room >= 14 * scale_) {
                        std::wstring shown = L"\x2026";
                        if (IDWriteFactory2* dw = compositor_->DwriteFactory()) {
                            for (size_t cut = 1; cut < seg.text.size(); ++cut) {
                                if (IS_LOW_SURROGATE(seg.text[cut])) continue;
                                std::wstring s = L"\x2026" + seg.text.substr(cut);
                                if (MeasureTextWidth(dw, crumb_fmt, s) <= room) { shown = std::move(s); break; }
                            }
                        }
                        DrawGlassTextEndEllipsis(crumb_fmt, brText_.get(), shown, text_left,
                            seg.rc.top, text_width, seg.rc.bottom - seg.rc.top);
                    }
                } else {
                    DrawGlassTextEndEllipsis(crumb_fmt, brText_.get(), seg.text,
                        text_left, seg.rc.top, text_width, seg.rc.bottom - seg.rc.top);
                }
                if (seg_override) {
                    text_background_ = theme.bg;
                    painter_.SetGlassMode(true, left_m.recommended_veil_alpha);
                }
            }
            if (strip_scope.layer) { dc->PopLayer(); strip_scope.layer = false; }
            if (strip_scope.clip) { dc->PopAxisAlignedClip(); strip_scope.clip = false; }
            if (AddressTitleStyle() && !placed.empty()) {
                // 标题式地址栏: the folder's name large over its path; a click there
                // edits the path, as the field's empty space does.
                IDWriteTextFormat* title_fmt = AddressTitleFormat();
                const float title_left = strip.view.left + 8.0f * scale_;
                const float title_bottom = placed.back().rc.top + 1.0f * scale_;
                const float title_right = addrRc.right - (FavoritesButtonShown() ? 36.0f : 8.0f) * scale_;
                if (title_fmt && title_right > title_left) {
                    MakeBrush(dc, theme.text, brText_);
                    DrawGlassTextEndEllipsis(title_fmt, brText_.get(), placed.back().text, title_left, addrRc.top,
                                             title_right - title_left, title_bottom - addrRc.top);
                }
            }
            if (strip.overflow > 0.0f && addr_hot && strip.width > 0.0f) {
                // Where in the path the bar is: a short thumb along its foot.
                const float track = 120.0f * scale_;
                const float view_w = strip.view.right - strip.view.left;
                const float thumb = (std::max)(18.0f * scale_, track * (std::min)(1.0f, view_w / strip.width));
                const float track_left = std::round((strip.view.left + strip.view.right - track) * 0.5f);
                const float tx = std::round(track_left + (track - thumb) * (1.0f - strip.offset / strip.overflow));
                painter_.FillRoundedRect(D2D1::RectF(tx, addrRc.bottom - 4.0f * scale_, tx + thumb,
                                                     addrRc.bottom - 2.0f * scale_),
                                         scale_, WithAlpha(theme.text_secondary, 0.45f));
            }
            if (placed.empty() && !vm.pane.path.empty()) {
                MakeBrush(dc, theme.text, brText_);
                DrawTextRect(dc, EmbeddedPickerLayout() ? compositor_->FileNameFormat() : compositor_->AddressFormat(), brText_.get(), vm.pane.path,
                    addrRc.left + 12.0f * scale_, addrRc.top,
                    addrRc.right - addrRc.left - 18.0f * scale_,
                    addrRc.bottom - addrRc.top);
            }
        }
        if (FavoritesButtonShown() && !vm.address_editing && !vm.address_searching) {
            // ★⌄: the favorites dropdown while the 收藏栏 is hidden; filled
            // when the current folder is starred.
            const D2D1_RECT_F fb = AddressFavoritesRect(rect.right);
            const bool fb_split = tb_glass && !clear_address && left_m.light_ink != addr_r_m.light_ink;
            const Theme& fb_theme = fb_split ? addr_r_theme : theme;
            if (fb_split) painter_.SetGlassMode(true, addr_r_m.recommended_veil_alpha);
            if (IsHovered(vm, HitTestResult::AddressFavorites))
                painter_.FillRoundedRect(fb, fb_theme.radius_control * scale_, fb_theme.fill_hover);
            // Two bands (v7): the star alone, centred; a click stars the folder.
            const bool star_only = InlineCommands();
            DrawIconText(star_only ? fb.left : fb.left + 2 * scale_, fb.top,
                         star_only ? fb.right - fb.left : 16 * scale_, fb.bottom - fb.top,
                         vm.favorites_here ? L"\xE735" : L"\xE734", L"",
                         vm.favorites_here ? fb_theme.accent : fb_theme.text_secondary, kIconField);
            if (!star_only)
                DrawIconText(fb.left + 15 * scale_, fb.top, 12 * scale_, fb.bottom - fb.top, L"\xE70D", L"",
                             fb_theme.text_secondary, kIconSmall);
            if (fb_split) painter_.SetGlassMode(true, left_m.recommended_veil_alpha);
        }
        dc->PopAxisAlignedClip();
    }
    if (tb_glass) set_tb_zone(right_theme, right_m.recommended_veil_alpha);
    DrawAddressSearchChrome(vm, rect.right, theme);
    if (tb_glass) set_tb_zone(cmd_left_theme, cmd_left_m.recommended_veil_alpha);
    if (layout.tab_list.right > layout.tab_list.left) {
        const D2D1_RECT_F& tl = layout.tab_list;
        const bool hot = IsHovered(vm, HitTestResult::TabScroll, 0);
        if (hot) painter_.FillRoundedRect(tl, theme.radius_control * scale_, theme.fill_hover);
        int count = 0;
        for (const auto& tab : vm.tabs) count += tab.hidden ? 0 : 1;
        const float h = tl.bottom - tl.top;
        DrawIconText(tl.left + 8 * scale_, tl.top, 16 * scale_, h, L"\xF5C7", L"", theme.text_secondary, kIconField);  // kGlyphTabStrip
        painter_.DrawText(std::to_wstring(count), D2D1::RectF(tl.left + 28 * scale_, tl.top, tl.right - 18 * scale_, tl.bottom),
                          compositor_->TextFormat(), theme.text);
        DrawIconText(tl.right - 18 * scale_, tl.top, 12 * scale_, h, L"\xE70D", L"", theme.text_secondary, kIconSmall);
    }
    MakeBrush(dc,theme.stroke_divider,brStrokeDivider_);
    // Under the address row, or under the command row when the address row
    // moved into the title bar (nothing to separate when both are gone).
    if (!floating_chrome_ && (embedded_ || !TitleAddress() || (ui_chrome_.command_row && !CommandRowAtBottom())))
        FillRect(dc,brStrokeDivider_.get(),left+margin_,title_bar_height_+NavigationHeightDip()*scale_,ToolbarSpan(rect.right)-2*margin_,scale_);
    // Embedded hosts (the file picker) keep the address row only; 命令行 off
    // (界面布局) drops the command row.
    if (embedded_ || (!ui_chrome_.command_row && !InlineCommands())) return;
    if (InlineCommands()) {
        // v7 tool row (two bands): New, a divider, the view group, the details pane toggle.
        const float r=theme.radius_control*scale_;
        const D2D1_RECT_F panel=layout.commands[6];
        // The view group: a groove; the current view sits on a card-coloured plate.
        const bool view_pair=layout.view_details.right > layout.view_details.left;
        const bool sort_shown=layout.sort.right > layout.sort.left;
        if (view_pair || sort_shown) {
            const float pad=2.0f*scale_;
            const D2D1_RECT_F& first=view_pair ? layout.view_details : layout.sort;
            const float last=sort_shown ? layout.sort.right : layout.view_icons.right;
            const D2D1_RECT_F groove=D2D1::RectF(first.left-pad,first.top-pad,last+pad,first.bottom+pad);
            FillRect(dc,brStrokeDivider_.get(),(layout.create.right+groove.left)*0.5f,groove.top+6*scale_,scale_,
                     groove.bottom-groove.top-12*scale_);
            // Liquid glass: the view pair is the whole library lg::Segmented (icon cells, the glass drop
            // flowing between them, the kit's hover); Sort beside it is a library quiet button.
            const D2D1_RECT_F view_cells[2] = {layout.view_details, layout.view_icons};
            const int view_on = vm.pane.view_mode == ViewMode::Details ? 0 : IsZoomIconMode(vm.pane.view_mode) ? 1 : -1;
            const bool native_views = view_pair && NativeSegments(glass_style_, view_cells, 2, view_on,
                [&](int i) { return SegmentItem{std::wstring(), i == 0 ? lg::Icon::List : lg::Icon::LayoutGrid}; });
            if (native_views) {
                tm.view.Reset();
                if (sort_shown) {
                    glass_style_.Widget(GlassWidget::Quiet, layout.sort, {.hovered = IsHovered(vm, HitTestResult::ToolbarSort)});
                    DrawIconText(layout.sort.left,layout.sort.top,layout.sort.right-layout.sort.left,
                                 layout.sort.bottom-layout.sort.top,L"\xE8CB",L"",theme.text,0.85f);
                }
            } else {
            const bool native_track = !tb_glass && glass_style_.Widget(GlassWidget::Track, groove, {});
            if (!native_track) painter_.FillRoundedRect(groove, r, theme.fill_input);
            const bool details=vm.pane.view_mode==ViewMode::Details;
            const bool icons=IsZoomIconMode(vm.pane.view_mode);
            const float inner=(std::max)(r-pad*0.5f,2.0f*scale_);
            // 选中的视图由一枚镜片标出；切换视图时它带着液态拉伸滑到另一格，而不是瞬间换格。
            const D2D1_RECT_F* sel_rc=!view_pair ? nullptr : details ? &layout.view_details
                                     : icons ? &layout.view_icons : nullptr;
            const bool view_glide=sel_rc && sel_rc->right > sel_rc->left;
            // Liquid glass: the current view is a white (smoke) glass pill with
            // the pill's own ink, never a black plate picked from the wallpaper.
            bool kit_view_sel = false;
            if (view_glide) {
                if (tm.view.Step(details ? 0 : 1, sel_rc, inner, motion_frame_, motion_now_, tm.animations))
                    toolbar_moving=true;
                tm.view.alpha=1.0f;   // 选中态不淡入
                const bool sel_hot=IsHovered(vm,details ? HitTestResult::PaneDetails : HitTestResult::PaneMediumIcons);
                kit_view_sel = kit_address && glass_style_.Widget(GlassWidget::Quiet, tm.view.rect,
                        {.hovered = sel_hot, .selected = true});
                if (!kit_view_sel && !(native_track && glass_style_.Widget(GlassWidget::Segment, tm.view.rect,
                        {.hovered = sel_hot, .selected = true}, theme.accent))) {
                    painter_.FillRoundedRect(tm.view.rect,inner,theme.surface_card);
                    painter_.StrokeRoundedRect(tm.view.rect,inner,theme.stroke_card,scale_);
                }
            } else {
                tm.view.Reset();
            }
            const auto segment=[&](const D2D1_RECT_F& rc, HitTestResult::Region region, bool on) {
                if (rc.right <= rc.left) return;
                if (on && view_glide) return;   // 由上面的选中镜片画
                const bool hot = IsHovered(vm,region);
                if (native_track && (on || hot) && glass_style_.Widget(GlassWidget::Segment, rc,
                    {.hovered = hot, .selected = on}, theme.accent)) return;
                if (on) {
                    painter_.FillRoundedRect(rc,inner,theme.surface_card);
                    painter_.StrokeRoundedRect(rc,inner,theme.stroke_card,scale_);
                } else if (hot) {
                    painter_.FillRoundedRect(rc,inner,theme.fill_hover);
                }
            };
            segment(layout.view_details,HitTestResult::PaneDetails,details);
            segment(layout.view_icons,HitTestResult::PaneMediumIcons,icons);
            segment(layout.sort,HitTestResult::ToolbarSort,false);
            if (view_pair) {
                const auto selected_ink = kit_view_sel ? (vm.dark ? HexColor(0xF3F6FB) : HexColor(0x1A2232))
                    : native_track ? glass::AccentSubtleInk(theme.accent, dark_ui) : theme.text;
                DrawPaneHeaderIcon(layout.view_details,PaneHeaderIcon::View,details ? selected_ink : theme.text);
                DrawPaneHeaderIcon(layout.view_icons,PaneHeaderIcon::MediumIcons,icons ? selected_ink : theme.text);
            }
            if (sort_shown)
                DrawIconText(layout.sort.left,layout.sort.top,layout.sort.right-layout.sort.left,
                             layout.sort.bottom-layout.sort.top,L"\xE8CB",L"",theme.text,0.85f);
            }
        }
        if (panel.right > panel.left) {
            // 详情窗格: accent-tinted while open, like the mockup's toggle.
            const bool hot=IsHovered(vm,HitTestResult::DetailsToggle);
            const D2D1_COLOR_F bg=vm.details_visible ? WithAlpha(theme.accent,hot ? 0.22f : 0.14f)
                                                     : hot ? theme.fill_hover : kTransparent;
            DrawButton(panel,theme,bg,L"\xE8A0",L"",vm.details_visible ? theme.accent : ink,true,true);
        }
    }
    // The command row's plate: the file and pane commands, overflow, pinned
    // commands and apps, Sort / Filter / Group.
    const bool filter_field=!(vm.pane.filter_expand <= 0.015f && !vm.filter_editing);
    const bool group_chip=toolbar_group_ > 0;
    if (plates) {
        const D2D1_RECT_F* hot=nullptr;
        int64_t hot_key=-1;
        float hot_radius=theme.radius_control*scale_;
        const auto consider=[&](const D2D1_RECT_F& r, bool hovered, int64_t key, float radius) {
            if (!hot && hovered && r.right > r.left) { hot=&r; hot_key=key; hot_radius=radius; }
        };
        const float rc=theme.radius_control*scale_;
        consider(layout.overflow,IsHovered(vm,HitTestResult::ToolbarMore),PlateKey(HitTestResult::ToolbarMore,0),rc);
        const size_t from=vm.toolbar_pins.size();
        for (size_t i=0;i<layout.pins.size();++i) {
            const int idx=static_cast<int>(i);
            if (!IsHovered(vm,HitTestResult::ToolbarPin,idx)) continue;
            if (i<from) consider(layout.pins[i],vm.toolbar_pins[i].enabled,PlateKey(HitTestResult::ToolbarPin,idx),rc);
            else if (i-from<vm.toolbar_apps.size() && vm.toolbar_drop_app!=static_cast<int>(i-from))
                consider(layout.pins[i],true,PlateKey(HitTestResult::ToolbarPin,idx),6*scale_);
        }
        // Inline Sort belongs to the view segment above, not the second
        // animated command plate. Don't composite two hover faces on its icon.
        if (!InlineCommands() || !glass_style_.Active())
            consider(layout.sort,IsHovered(vm,HitTestResult::ToolbarSort),PlateKey(HitTestResult::ToolbarSort,0),rc);
        if (!filter_field)
            consider(layout.filter,IsHovered(vm,HitTestResult::FilterBox),PlateKey(HitTestResult::FilterBox,0),rc);
        if (!group_chip)
            consider(layout.group,IsHovered(vm,HitTestResult::ToolbarGroup),PlateKey(HitTestResult::ToolbarGroup,0),rc);
        if (tm.commands.Step(hot_key,hot,hot_radius,motion_frame_,motion_now_,tm.animations,
                             vm.button_pressed && hot != nullptr)) toolbar_moving=true;
        draw_plate(tm.commands);
    } else {
        tm.commands.Reset();
    }
    // Split New button: the main part creates a folder (Ctrl+Shift+N), the
    // chevron segment opens the New menu. Each segment gets its own hover.
    // The network page and a server's share list put 连接服务器 in this slot
    // (same width: the label is no wider than 新建文件夹 in any language).
    const bool connect=vm.pane.connect_server;
    // A phone folder takes 新建文件夹 but no text document (CreateDeviceFolder).
    const bool text_primary=NewPrimary()==1 && new_last_text_;
    const bool primary_enabled=connect || (text_primary ? vm.pane.can_create : vm.pane.can_create_folder);
    const std::wstring label=connect ? pulse::l10n::Get(pulse::l10n::StringId::ConnectServer) : NewButtonLabel();
    const std::wstring primary_glyph=connect ? std::wstring(L"\xE968") : std::wstring(NewButtonGlyph());
    const D2D1_RECT_F newArrow=NewArrowSegment(layout.create,compact);
    glass::ButtonSpec create;
    create.bounds=layout.create; create.text=compact ? std::wstring_view{} : std::wstring_view{label};
    // Concept v6 .newbtn: accent tint and accent ink, the label 13 semibold.
    create.glyph=primary_glyph.c_str(); create.kind=glass::ButtonKind::AccentSubtle;
    create.text_format=compositor_->TabActiveFormat();
    create.drop_down=true;
    // This PC, Pulse views: nothing can be created there.
    create.state.enabled=primary_enabled;
    create.skip_glyph=true;   // drawn below at the toolbar's icon size
    const bool kit_create = tb_glass && glass_style_.Workspace();
    if (kit_create) set_tb_zone(MakeTheme(vm.dark, theme.accent), 0.0f);
    const bool newMainHot=primary_enabled && IsHovered(vm,HitTestResult::NewButton);
    const bool newArrowHot=IsHovered(vm,HitTestResult::NewButtonArrow);
    // Liquid glass: the library's SplitButton, a capsule and a round drop bead
    // fused by a thin neck; the half under the pointer swells on its own.
    bool split_drawn=false;
    if (kit_create && newArrow.left > layout.create.left && newArrow.right > newArrow.left) {
        glass::ControlState split_state{};
        split_state.enabled=primary_enabled;
        split_state.hovered=newMainHot || newArrowHot;
        split_drawn=glass_style_.Widget(GlassWidget::Split,layout.create,split_state,theme.accent,
                                        newArrowHot ? 1.0f : newMainHot ? 0.0f : -1.0f);
    }
    if (split_drawn) {
        if (!create.text.empty()) {
            const D2D1_COLOR_F label_ink=!primary_enabled ? theme.text_disabled
                : (vm.dark ? HexColor(0xF3F6FB) : HexColor(0x1A2232));
            painter_.DrawText(create.text,D2D1::RectF(layout.create.left+33*scale_,layout.create.top,
                                  newArrow.left-4*scale_,layout.create.bottom),
                              compositor_->TabActiveFormat(),label_ink,glass::HorizontalAlignment::Left);
        }
    } else {
    painter_.DrawButton(create);
    if (newMainHot || newArrowHot) {
        D2D1_RECT_F hot=layout.create;
        if (newArrowHot) hot.left=newArrow.left; else hot.right=newArrow.left;
        dc->PushAxisAlignedClip(hot,D2D1_ANTIALIAS_MODE_ALIASED);
        create.state.hovered=true;
        painter_.DrawButton(create);
        dc->PopAxisAlignedClip();
    }
    }
    {
        // The painter's accent-subtle ink in its glyph slot; on glass the
        // primary button is coloured glass with its own contrasting ink.
        const bool glass_cta = painter_.GlassMode() && !kit_create;
        const D2D1_COLOR_F primary_fill = glass_cta
            ? GlassPrimaryCtaFill(theme.accent, newMainHot, false, primary_enabled, dark_ui)
            : theme.accent;
        const D2D1_COLOR_F primary_ink=!primary_enabled ? theme.text_disabled
            : glass_cta ? AutoAccentText(primary_fill)
            // A white (or smoke) glass pill: the pill's own ink, never a wallpaper-tinted grey.
            : kit_create ? (vm.dark ? HexColor(0xF3F6FB) : HexColor(0x1A2232))
            : glass::AccentSubtleInk(theme.accent,vm.dark);
        DrawIconText(layout.create.left+8*scale_,layout.create.top,20*scale_,layout.create.bottom-layout.create.top,
                     primary_glyph.c_str(),L"",primary_ink);
    }
    if (!split_drawn && newArrow.right > newArrow.left && newArrow.left > layout.create.left) {
        // .newbtn .arr::before: the ink at 30%.
        auto divider=painter_.GlassMode() && !kit_create && primary_enabled
                ? AutoAccentText(GlassPrimaryCtaFill(theme.accent, newMainHot, false, true, dark_ui))
                : glass::AccentSubtleInk(theme.accent,vm.dark);
        divider.a*=0.3f;
        ComPtr<ID2D1SolidColorBrush> divider_brush;
        dc->CreateSolidColorBrush(divider,&divider_brush);
        if (divider_brush.get()) FillRect(dc,divider_brush.get(),newArrow.left-0.5f*scale_,newArrow.top+7*scale_,
            scale_,newArrow.bottom-newArrow.top-14*scale_);
    }
    if (kit_create) set_tb_zone(cmd_left_theme, cmd_left_m.recommended_veil_alpha);
    // The split tool's pin shows the current layout (1 / 2 side by side /
    // 2 stacked / 3 / 4). A pane count that does not match the preset (a
    // custom split) is described from the pane rectangles instead.
    const auto split_icon=[&vm]() {
        constexpr int kPaneCount[]={1,2,2,3,4};
        int preset=std::clamp(vm.layout_preset,0,4);
        const int panes=static_cast<int>(vm.pane_slots.size());
        if (panes>0 && kPaneCount[preset]!=panes) {
            if (panes==1) preset=0;
            else if (panes==2) preset=vm.pane_slots[1].rect.top>=vm.pane_slots[0].rect.bottom-1.0f ? 2 : 1;
            else preset=panes==3 ? 3 : 4;
        }
        constexpr PaneHeaderIcon kIcons[]={PaneHeaderIcon::SplitSingle,PaneHeaderIcon::Split,
            PaneHeaderIcon::SplitStacked,PaneHeaderIcon::SplitThree,PaneHeaderIcon::SplitFour};
        return kIcons[preset];
    };
    if (layout.overflow.right > layout.overflow.left) {
        // The customize button (prototype #custBtn, T5): sliders, accent
        // while the popover is open.
        const bool ov_right = tb_glass && layout.overflow.left >= cmd_split_x;
        if (ov_right) set_tb_zone(cmd_right_theme, cmd_right_m.recommended_veil_alpha);
        const bool open=ToolbarPickerOpen();
        icon_tones_=!open;
        DrawButton(layout.overflow,theme,!plates && IsHovered(vm,HitTestResult::ToolbarMore) ? theme.fill_hover
                   : open ? theme.fill_selected : kTransparent,
            L"\xE9E9",L"",open ? theme.accent : ink,true,true);
        icon_tones_=false;
        if (ov_right) set_tb_zone(cmd_left_theme, cmd_left_m.recommended_veil_alpha);
    }
    // Pinned commands (自定义工具栏), after a divider.
    const ToolbarPinDragState& pin_drag=PinDragFor(this);
    bool first_pin=true;
    for (size_t i=0;i<layout.pins.size() && i<vm.toolbar_pins.size();++i) {
        const D2D1_RECT_F slot=layout.pins[i];
        if (slot.right <= slot.left) continue;
        const SelectionChipAction& pin=vm.toolbar_pins[i];
        const bool split_pin=pin.glyph==kToolbarSplitGlyph;
        if (first_pin) {
            MakeBrush(dc,theme.stroke_divider,brStrokeDivider_);
            FillRect(dc,brStrokeDivider_.get(),slot.left-7*scale_,slot.top+7*scale_,scale_,18*scale_);
            first_pin=false;
        }
        const bool dragged=pin_drag.index==static_cast<int>(i);
        if (dragged) {
            ComPtr<ID2D1SolidColorBrush> target_brush;
            dc->CreateSolidColorBrush(pin_drag.out ? theme.danger : theme.accent, &target_brush);
            if (target_brush.get()) dc->DrawRoundedRectangle(D2D1::RoundedRect(slot, 4*scale_, 4*scale_),
                target_brush.get(), scale_, PreviewDashes(dc));
        }
        const bool preview=pin_drag.preview_command!=0 && pin.command==pin_drag.preview_command;
        // Toggle tools that are on look like the selected pane buttons.
        const bool hovered=pin.enabled && IsHovered(vm,HitTestResult::ToolbarPin,static_cast<int>(i));
        D2D1_COLOR_F bg=hovered && !plates ? theme.fill_hover : pin.checked ? theme.fill_selected : kTransparent;
        D2D1_COLOR_F fg=!pin.enabled ? theme.text_disabled : pin.checked ? theme.accent : ink;
        if (dragged && pin_drag.out) { fg.a*=0.35f; bg.a*=0.35f; }
        const bool resting=pin.enabled && !pin.checked && !(dragged && pin_drag.out);
        PinMotion& pm=tm.pins.Touch(L"c"+std::to_wstring(pin.command),pin.checked,motion_frame_,motion_now_,tm.animations);
        float turn=0.0f, glyph_scale=1.0f;
        tm.pins.Turn(pm,motion_now_,turn,glyph_scale);
        const D2D1_RECT_F b=tm.pins.Place(pm,slot,static_cast<int>(i),pin_drag,motion_now_,tm.animations);
        if (i < 64 && (layout.pin_dividers >> i & 1)) {
            // The user's separator (自定义工具栏): a short line like the one before the apps.
            const float x=(dragged ? slot.left : b.left)-6.5f*scale_;
            MakeBrush(dc,theme.stroke_divider,brStrokeDivider_);
            FillRect(dc,brStrokeDivider_.get(),x,slot.top+9*scale_,scale_,14*scale_);
        }
        const D2D1_POINT_2F centre=D2D1::Point2F((b.left+b.right)*0.5f,(b.top+b.bottom)*0.5f);
        const AroundCentre pop(dc,centre,tm.pins.Pop(pm,motion_now_)*(dragged ? 1.08f : 1.0f));
        if (preview) {
            // The picker's hovered tool: where it would go, dashed and faint.
            D2D1_COLOR_F line=theme.accent;
            line.a*=0.7f;
            ComPtr<ID2D1SolidColorBrush> brush;
            dc->CreateSolidColorBrush(line,&brush);
            const float h=0.5f*scale_;
            if (brush.get())
                dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.left+h,b.top+h,b.right-h,b.bottom-h),
                    theme.radius_control*scale_,theme.radius_control*scale_),brush.get(),scale_,PreviewDashes(dc));
            D2D1_COLOR_F faint=theme.text_secondary;
            faint.a*=0.5f;
            DrawIconText(b.left,b.top,b.right-b.left,b.bottom-b.top,pin.glyph,L"",faint);
        } else if (slot.right-slot.left > 31.0f*scale_ && !pin.name.empty() && !split_pin) {
            // A labelled pin (命令栏在底部 with 按钮文字): icon and name, as 排序 draws them.
            if (bg.a > 0.0f) painter_.FillRoundedRect(b,theme.radius_control*scale_,bg);
            glass::ButtonSpec named;
            named.bounds=b;
            named.text=pin.name;
            named.glyph=pin.glyph;
            named.kind=glass::ButtonKind::Transparent;
            named.bordered=false;
            named.skip_glyph=true;
            named.state.enabled=pin.enabled;
            painter_.DrawButton(named);
            icon_tones_=resting;
            DrawIconText(b.left+8*scale_,b.top,20*scale_,b.bottom-b.top,pin.glyph,L"",fg);
            icon_tones_=false;
        } else if (turn==0.0f && glyph_scale==1.0f) {
            icon_tones_=resting;
            DrawButton(b,theme,bg,split_pin ? L"" : pin.glyph.c_str(),L"",fg,true,true);
            if (split_pin) DrawPaneHeaderIcon(b,split_icon(),fg);
            icon_tones_=false;
        } else {
            if (bg.a > 0.0f) painter_.FillRoundedRect(b,theme.radius_control*scale_,bg);
            const AroundCentre spin(dc,centre,glyph_scale,turn);
            icon_tones_=resting;
            if (split_pin) DrawPaneHeaderIcon(b,split_icon(),fg);
            else DrawIconText(b.left,b.top,b.right-b.left,b.bottom-b.top,pin.glyph,L"",fg);
            icon_tones_=false;
        }
        if (!preview && pin.badge_count > 0) {
            // The same count pill as More's folded count below (16 DIP, accent,
            // overhanging the top-right corner), so the toolbar has one badge.
            const std::wstring btxt = pin.badge_count > 99 ? std::wstring(L"99+") : std::to_wstring(pin.badge_count);
            const float bh = 16.0f * scale_;
            const float bw = btxt.size() == 1 ? bh : btxt.size() == 2 ? 22.0f * scale_
                : (std::max)(22.0f * scale_, std::ceil(MeasureTextWidth(compositor_->DwriteFactory(),
                                                                         compositor_->SmallFormat(), btxt) + 9.0f * scale_));
            const D2D1_RECT_F badge_rc = D2D1::RectF(b.right - bw + 3.0f * scale_, b.top - 2.0f * scale_,
                                                     b.right + 3.0f * scale_, b.top - 2.0f * scale_ + bh);
            painter_.FillRoundedRect(badge_rc, bh * 0.5f, pin.enabled ? theme.accent : theme.text_disabled);
            painter_.DrawText(btxt, D2D1::RectF(badge_rc.left, badge_rc.top - 3.0f * scale_, badge_rc.right,
                                                badge_rc.bottom + 3.0f * scale_),
                              compositor_->SmallFormat(), theme.accent_text, glass::HorizontalAlignment::Center,
                              pin.enabled ? theme.accent : theme.text_disabled);
        }
    }
    DrawToolbarApps(vm,layout,theme);
    if (pin_drag.out) {
        painter_.StrokeRoundedRect(layout.overflow, 4*scale_, theme.danger, 1.5f*scale_);
        const std::wstring release_label = l10n::Get(l10n::StringId::ToolbarDragReleaseMore);
        const float width = MeasureTextWidth(compositor_->DwriteFactory(), compositor_->SmallFormat(), release_label);
        const float x = std::clamp(pin_drag.left, 4*scale_, std::max(4*scale_, layout.overflow.right-width));
        MakeBrush(dc, theme.danger, brAccentText_);
        DrawTextEndEllipsis(compositor_, compositor_->SmallFormat(), brAccentText_.get(), release_label,
            x, layout.create.bottom + 2*scale_, width+1, 22*scale_);
    }
    // The picker's hovered pinned tile: its pin breathes an accent ring
    // (prototype .tb.linked: 1.5 px strong to 3 px soft, 0.9 s each way).
    if (pin_drag.linked>=0 && static_cast<size_t>(pin_drag.linked)<layout.pins.size() &&
        layout.pins[pin_drag.linked].right>layout.pins[pin_drag.linked].left) {
        float k=0.0f;
        if (tm.animations) {
            const float t=static_cast<float>(motion_now_%1800)/900.0f;
            const float tri=t<=1.0f ? t : 2.0f-t;
            k=tri*tri*(3.0f-2.0f*tri);
            toolbar_moving=true;
        }
        const float width=(1.5f+1.5f*k)*scale_;
        D2D1_COLOR_F ring=theme.accent;
        ring.a*=0.7f+(0.22f-0.7f)*k;
        ComPtr<ID2D1SolidColorBrush> brush;
        dc->CreateSolidColorBrush(ring,&brush);
        if (brush.get()) {
            const D2D1_RECT_F r=layout.pins[pin_drag.linked];
            const float o=width*0.5f, radius=theme.radius_control*scale_+o;
            dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left-o,r.top-o,r.right+o,r.bottom+o),radius,radius),
                                     brush.get(),width);
        }
    }
    // Pins with no room (narrow window, open filter) are in More: a small
    // count on it says how many.
    if (layout.overflow.right > layout.overflow.left) {
        const size_t total=vm.toolbar_pins.size()+vm.toolbar_apps.size();
        int folded=0;
        for (size_t i=0;i<total;++i) {
            if (i<vm.toolbar_pins.size() && !vm.toolbar_pins[i].visible) continue;
            if (i>=layout.pins.size() || layout.pins[i].right <= layout.pins[i].left) ++folded;
        }
        if (folded!=tm.folded) {
            if (folded>tm.folded && tm.pins.primed && tm.animations) tm.folded_born=motion_now_ ? motion_now_ : 1;
            tm.folded=folded;
        }
        if (folded>0) {
            float s=1.0f;
            if (tm.folded_born) {
                const float t=static_cast<float>(motion_now_-tm.folded_born);
                if (t < static_cast<float>(motion::SpringSettleMs(motion::spring::Pop))) {
                    s=kPinPopFrom+(1.0f-kPinPopFrom)*motion::SpringProgress(motion::spring::Pop,t);
                    toolbar_moving=true;
                } else {
                    tm.folded_born=0;
                }
            }
            const std::wstring count=folded>9 ? L"9+" : std::to_wstring(folded);
            const float h=16*scale_;
            const float w=(count.size()>1 ? 22.0f : 16.0f)*scale_;
            const D2D1_RECT_F badge=D2D1::RectF(layout.overflow.right-w+3*scale_,layout.overflow.top-2*scale_,
                                                layout.overflow.right+3*scale_,layout.overflow.top-2*scale_+h);
            const AroundCentre pop(dc,D2D1::Point2F((badge.left+badge.right)*0.5f,(badge.top+badge.bottom)*0.5f),s);
            painter_.FillRoundedRect(badge,h*0.5f,theme.accent);
            // The caption box is taller than the pill; let it overhang so the
            // digits are not clipped.
            painter_.DrawText(count,D2D1::RectF(badge.left,badge.top-3*scale_,badge.right,badge.bottom+3*scale_),
                              compositor_->SmallFormat(),theme.accent_text,glass::HorizontalAlignment::Center,theme.accent);
        }
    } else {
        tm.folded=0;
    }
    tm.pins.Sweep(motion_frame_);
    if (tm.pins.moving) toolbar_moving=true;
    tm.pins.moving=false;
    if(pin_drag.view>=0 && pin_drag.view<3) {
        D2D1_RECT_F* views[]{&layout.sort,&layout.filter,&layout.group};
        auto& view=*views[pin_drag.view];
        ComPtr<ID2D1SolidColorBrush> brush;
        dc->CreateSolidColorBrush(pin_drag.out?theme.danger:theme.accent,&brush);
        if(brush.get())dc->DrawRoundedRectangle(D2D1::RoundedRect(view,4*scale_,4*scale_),brush.get(),scale_,PreviewDashes(dc));
        const float width=view.right-view.left;
        view={pin_drag.left,view.top+pin_drag.dy,pin_drag.left+width,view.bottom+pin_drag.dy};
        painter_.FillRoundedRect(view,4*scale_,theme.fill_hover);
    }
    const auto command = [&](D2D1_RECT_F bounds, const wchar_t* glyph, l10n::StringId label,
                             HitTestResult::Region region, bool dropdown, float turn = 0.0f) {
        glass::ButtonSpec button;
        button.bounds=bounds;
        button.glyph=glyph;
        button.icon_only=bounds.right-bounds.left < 60*scale_;
        button.text=button.icon_only ? std::wstring_view{} : std::wstring_view{l10n::Get(label)};
        button.kind=glass::ButtonKind::Transparent;
        button.bordered=false;
        button.drop_down=dropdown && !button.icon_only;
        button.chevron_turn=turn;
        button.state.hovered=!plates && IsHovered(vm,region);
        // The icon is drawn here like every other toolbar icon (20 DIP, the
        // pins' colour): icon only, the painter's padding would shrink it.
        button.skip_glyph=true;
        painter_.DrawButton(button);
        const float icon_left=button.icon_only ? bounds.left : bounds.left+8*scale_;
        const float icon_w=button.icon_only ? bounds.right-bounds.left : 20*scale_;
        icon_tones_=true;
        DrawIconText(icon_left,bounds.top,icon_w,bounds.bottom-bounds.top,glyph,L"",ink);
        icon_tones_=false;
    };
    // The divider after 新建 comes with the first pin (above); the pane
    // buttons are pins now (T3d), so More needs none.
    // The shared drum picker turns the chevron of the button that opened it,
    // in step with its open/close fade.
    const float picker_open=group_wheel_.OpenAmount();
    const bool sort_picker=group_wheel_.IsSortPicker();
    if (tb_glass) set_tb_zone(cmd_right_theme, cmd_right_m.recommended_veil_alpha);
    if (layout.sort.right > layout.sort.left && !InlineCommands())
        command(layout.sort,L"\xE8CB",l10n::StringId::ToolbarSort,HitTestResult::ToolbarSort,true,
            sort_picker ? picker_open : 0.0f);
    if (layout.filter.right <= layout.filter.left) {
        // hidden (自定义工具栏 → 排序与筛选)
    } else if (!filter_field) {
        command(layout.filter,kIconFilter,l10n::StringId::ToolbarFilter,HitTestResult::FilterBox,false);
    } else {
        glass::TextFieldSpec field;
        field.bounds=layout.filter;
        field.placeholder=l10n::Get(l10n::StringId::FilterPlaceholder);
        field.text=vm.pane.filter_text;
        field.leading_glyph=kIconFilter;
        field.compact_leading_glyph=true;
        field.suppress_text=vm.filter_editing;
        field.state.focused=vm.filter_editing;
        field.state.hovered=IsHovered(vm,HitTestResult::FilterBox);
        if (!vm.pane.filter_text.empty()) field.trailing_width=30;
        painter_.DrawTextField(field);
        if (!vm.pane.filter_text.empty() && vm.pane.filter_expand >= 0.985f) {
            DrawButton(FilterClearRect(rect,vm.pane.filter_expand),theme,
                IsHovered(vm,HitTestResult::FilterClear) ? theme.fill_hover : kTransparent,
                L"\xE711",L"",theme.text_secondary,true,true,kIconSmall);
        }
    }
    // "Group" sits with Sort and Filter so grouping is findable and, once on,
    // always visible: the chip names the grouping and its x switches it off.
    if (layout.group.right > layout.group.left) {
        const D2D1_RECT_F g=layout.group;
        const bool icon_only=g.right-g.left < 60*scale_;
        if (!group_chip) {
            command(g,L"\xF168",l10n::StringId::ToolbarGroup,HitTestResult::ToolbarGroup,true,
                sort_picker ? 0.0f : picker_open);
        } else if (icon_only) {
            DrawButton(g,theme,IsHovered(vm,HitTestResult::ToolbarGroup) ? theme.fill_hover : theme.fill_selected,
                L"\xF168",L"",accent_fg,true,true);
        } else {
            const float radius=(g.bottom-g.top)*0.5f;
            D2D1_COLOR_F fill=theme.accent;
            fill.a*=IsHovered(vm,HitTestResult::ToolbarGroup) ? 0.26f : 0.16f;
            painter_.FillRoundedRect(g,radius,fill);
            DrawIconText(g.left+6*scale_,g.top,24*scale_,g.bottom-g.top,L"\xF168",L"",accent_fg,kIconField);
            const D2D1_RECT_F x=ToolbarGroupClearRect(g,scale_);
            if (IsHovered(vm,HitTestResult::ToolbarGroupClear)) {
                D2D1_COLOR_F xf=theme.accent;
                xf.a*=0.28f;
                painter_.FillRoundedRect(x,(x.bottom-x.top)*0.5f,xf);
            }
            DrawIconText(x.left,x.top,x.right-x.left,x.bottom-x.top,kIconCloseSmall,L"x",accent_fg,kIconSmall);
            std::wstring group_label=ToolbarGroupLabel();
            const D2D1_RECT_F text_rc=D2D1::RectF(g.left+30*scale_,g.top,x.left-2*scale_,g.bottom);
            if (IDWriteFactory2* f=compositor_->DwriteFactory()) {
                group_label=FitEndEllipsis(group_label,std::max(0.0f,text_rc.right-text_rc.left),
                    [&](const std::wstring& t){ return MeasureTextWidth(f,compositor_->TextFormat(),t); });
            }
            painter_.DrawText(group_label,text_rc,compositor_->TextFormat(),accent_fg);
        }
    }
    // Selection context (prototype note 4): shows up after the file commands
    // while something is selected and folds away with the selection.
    const ToolbarSelectionChip sel=SelectionChipAt(layout,rect.right,vm.toolbar_drop_mode ? 0 : vm.pane.selected_count,
        static_cast<int>(vm.selection_actions.size()));
    if (tb_glass && sel.chip.right > sel.chip.left) {
        // Read the same backdrop grid as the command row, but at the
        // capsule's actual position (including when commands are at the bottom).
        const auto chip_m = glass_luma_grid_.SampleZonePx(
            sel.chip, frame_rect_, vm.dark, static_cast<int>(GlassZoneId::CustomBase) + 47);
        set_tb_zone(MakeGlassZoneTheme(glass_base_theme_, chip_m, true, GlassZoneRole::Chrome),
                    chip_m.recommended_veil_alpha);
    }
    DrawSelectionChip(vm,sel,theme,false);
}
namespace { SelectionChipDragState SelectionChipDragFor(const void* renderer); }
void MainRenderer::DrawSelectionChip(const WindowViewModel& vm, const ToolbarSelectionChip& sel, const Theme& theme,
                                     bool floating) {
    ID2D1DeviceContext* dc=compositor_->Dc();
    if (sel.chip.right <= sel.chip.left) return;
    // Floating: the capsule plate the snack notifications and the dragged tab
    // use (snack_style), with the theme's flyout corner (a pill at most) and
    // half its key shadow.
    SnackPalette pal=MakeSnackPalette(theme);
    pal.shadow_key.a*=0.5f;
    pal.shadow_ambient.a*=0.7f;
    struct TextBackground { D2D1_COLOR_F& ref; D2D1_COLOR_F saved; ~TextBackground() { ref=saved; } }
        text_bg{text_background_,text_background_};
    const bool glass_chip = !floating && painter_.GlassMode();
    const bool dark_chip = ThemeIsDark(theme);
    bool bar_chip = false;   // 画成了 lg::Toolbar 面玻璃胶囊（亮、暗两套都走这里）
    if (floating) {
        const D2D1_RECT_F card=FloatingSelectionCard(sel.chip);
        const float radius = (std::min)(theme.radius_flyout * scale_, (card.bottom-card.top) * 0.5f);
        auto surface = theme;
        if (DrawInFrameFlyout(card, radius, surface)) pal = MakeSnackPalette(surface);
        else DrawSnackPlate(dc, card, radius, pal, scale_);
        text_background_=pal.plate;
    } else if (glass_style_.Active() && glass_style_.Draw(GlassPart::Bar, sel.chip)) {
        bar_chip = true;
        // LiquidGlassUI：整条是 lg::Toolbar 的面玻璃胶囊（磨砂、细线、细投影），不是鼓起的按钮。
        text_background_ = dark_chip ? D2D1::ColorF(0.17f, 0.17f, 0.18f, 1.0f) : D2D1::ColorF(0.97f, 0.97f, 0.98f, 1.0f);
    } else if (glass_chip || !glass_style_.Draw(GlassPart::Command, sel.chip)) {
        FillRect(dc,brStrokeDivider_.get(),sel.chip.left-7*scale_,sel.chip.top+7*scale_,scale_,18*scale_);
        D2D1_COLOR_F fill=theme.accent;
        if (glass_chip) {
            // This chip sits in the window's glass already. A weak neutral
            // tint groups the controls without hiding or recoloring the material.
            fill = dark_chip ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.18f)
                             : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f);
        } else {
            // A quiet neutral capsule: the accent is kept for the count and the
            // situational actions (1.0.63 selection bar).
            fill = dark_chip ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.055f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.72f);
        }
        const float chip_r=(std::min)(theme.radius_control*scale_,(sel.chip.bottom-sel.chip.top)*0.5f);
        painter_.FillRoundedRect(sel.chip,chip_r,fill);
        const D2D1_COLOR_F edge = glass_chip ? WithAlpha(theme.text, dark_chip ? 0.19f : 0.16f)
                                            : WithAlpha(theme.text, dark_chip ? 0.10f : 0.09f);
        MakeBrush(dc, edge, brStrokeCard_);
        if (brStrokeCard_.get()) {
            const float h=0.5f*scale_;
            dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(sel.chip.left+h,sel.chip.top+h,
                sel.chip.right-h,sel.chip.bottom-h),chip_r,chip_r),brStrokeCard_.get(),scale_);
        }
        if (glass_chip) {
            text_background_ = BlendOver(fill, theme.bg);
        }
    }
    {
        // 玻璃上的悬停与 List / DocTabs 一样很淡。
        D2D1_COLOR_F hot=WithAlpha(theme.text, bar_chip ? (dark_chip ? 0.06f : 0.045f) : glass_chip ? 0.13f : 0.08f);
        if (floating) hot=pal.hover;
        const D2D1_COLOR_F chip_ink = floating ? pal.text : theme.text;
        const D2D1_COLOR_F chip_btn_ink = floating ? pal.text : theme.text;
        const D2D1_COLOR_F sit_ink = floating ? pal.accent : theme.accent;
        if (sel.label.right > sel.label.left) {
            // The count opens the selection menu: it lights up like a button.
            if (IsHovered(vm,HitTestResult::ToolbarSelAction,kSelChipLabel)) {
                const D2D1_RECT_F face{sel.label.left-6*scale_,sel.label.top+2*scale_,
                                      sel.label.right+4*scale_,sel.label.bottom-2*scale_};
                if (bar_chip || glass_chip || !glass_style_.Draw(GlassPart::Hover, face, true))
                    painter_.FillRoundedRect(face,5*scale_,hot);
            }
            // 已选中 [3] 项 ⌄
            const SelectionChipParts p=SplitSelectionChipLabel(vm.pane.selected_count);
            IDWriteTextFormat* fmt=compositor_->SmallFormat();
            const auto measure=[&](const std::wstring& t) { return t.empty() ? 0.0f : typography::MeasureLine(compositor_,fmt,t); };
            float x=sel.label.left;
            if (!p.before.empty()) {
                painter_.DrawText(p.before,D2D1::RectF(x,sel.label.top,sel.label.right,sel.label.bottom),fmt,chip_ink);
                x+=measure(p.before)+5*scale_;
            }
            if (!p.number.empty()) {
                const float num_w=measure(p.number);
                const float badge_w=std::max(20.0f*scale_,num_w+12.0f*scale_);
                const float cy=std::round((sel.label.top+sel.label.bottom)*0.5f);
                const D2D1_RECT_F badge=D2D1::RectF(x,cy-10*scale_,x+badge_w,cy+10*scale_);
                const D2D1_COLOR_F badge_fill=floating ? pal.accent : theme.accent;
                // LiquidGlassUI 的计数徽标（lg::Badge 计数）：数字由库按徽标的几何居中排版。
                if (!glass_style_.Widget(GlassWidget::Count, badge, {}, badge_fill, 0.0f, 0, p.number)) {
                    painter_.FillRoundedRect(badge,10*scale_,badge_fill);
                    const float lum=0.2126f*badge_fill.r+0.7152f*badge_fill.g+0.0722f*badge_fill.b;
                    const D2D1_COLOR_F on_badge=lum > 0.55f ? D2D1::ColorF(0.0f,0.0f,0.0f,0.88f) : D2D1::ColorF(1.0f,1.0f,1.0f,1.0f);
                    const D2D1_COLOR_F saved=text_background_;
                    text_background_=badge_fill;
                    painter_.DrawText(p.number,D2D1::RectF(x+(badge_w-num_w)*0.5f,sel.label.top,badge.right+4*scale_,sel.label.bottom),
                                      fmt,on_badge);
                    text_background_=saved;
                }
                x+=badge_w;
            }
            if (!p.after.empty()) {
                x+=5*scale_;
                painter_.DrawText(p.after,D2D1::RectF(x,sel.label.top,sel.label.right+16*scale_,sel.label.bottom),fmt,chip_ink);
                x+=measure(p.after);
            }
            // The count opens the selection menu: a small chevron says so.
            DrawButton(D2D1::RectF(x+1*scale_,sel.label.top,x+15*scale_,sel.label.bottom),theme,kTransparent,
                       L"\xE70D",L"",WithAlpha(chip_ink,0.55f),true,true,kIconSmall*0.75f);
        }
        bool any_action=false;
        for (int i=0;i<kSelChipPin;++i)
            any_action=any_action || sel.buttons[static_cast<size_t>(i)].right > sel.buttons[static_cast<size_t>(i)].left;
        // lg::Toolbar 的刻痕：一道暗线贴一道亮线，上下各让出 11 DIP。
        const auto notch=[&](float x, float top, float bottom) {
            if (!bar_chip) {
                FillRect(dc,brStrokeDivider_.get(),x,top,scale_,bottom-top);
                return;
            }
            const float px=std::round(x), t=std::round(sel.chip.top+11*scale_), b=std::round(sel.chip.bottom-11*scale_);
            const float w=(std::max)(1.0f,std::round(scale_));
            painter_.FillRoundedRect(D2D1::RectF(px,t,px+w,b),0.0f,
                dark_chip ? D2D1::ColorF(0.0f,0.0f,0.0f,0.5f) : D2D1::ColorF(0.0f,0.0f,0.0f,0.12f));
            painter_.FillRoundedRect(D2D1::RectF(px+w,t,px+2*w,b),0.0f,
                dark_chip ? D2D1::ColorF(1.0f,1.0f,1.0f,0.09f) : D2D1::ColorF(1.0f,1.0f,1.0f,0.9f));
            (void)top; (void)bottom;
        };
        if (sel.label.right > sel.label.left && any_action)   // count | actions
            notch(sel.label.right+7.5f*scale_,sel.label.top+9*scale_,sel.label.bottom-9*scale_);
        {
            // Situational actions share one accent island with a dot (was a 2 DIP underline).
            int first=-1,last=-1;
            for (int i=0;i<kSelChipPin;++i) {
                const D2D1_RECT_F b=sel.buttons[static_cast<size_t>(i)];
                if (b.right<=b.left || static_cast<size_t>(i)>=vm.selection_actions.size() ||
                    !vm.selection_actions[static_cast<size_t>(i)].situational) continue;
                if (first<0) first=i;
                last=i;
            }
            if (first>=0) {
                const D2D1_RECT_F a=sel.buttons[static_cast<size_t>(first)], z=sel.buttons[static_cast<size_t>(last)];
                const D2D1_RECT_F island=D2D1::RectF(a.left-1*scale_,a.top,z.right+1*scale_,z.bottom);
                painter_.FillRoundedRect(island,7*scale_,WithAlpha(sit_ink,0.13f));
                MakeBrush(dc,WithAlpha(sit_ink,0.30f),brStrokeCard_);
                if (brStrokeCard_.get()) {
                    const float h=0.5f*scale_;
                    dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(island.left+h,island.top+h,island.right-h,island.bottom-h),
                        7*scale_,7*scale_),brStrokeCard_.get(),scale_);
                }
                painter_.FillRoundedRect(D2D1::RectF(island.right-5*scale_,island.top-1*scale_,island.right+1*scale_,island.top+5*scale_),
                                         3*scale_,sit_ink);
            }
        }
        int last_action=-1;
        // A dragged action (SetSelectionChipDrag): the others make room for it.
        const SelectionChipDragState drag=floating ? SelectionChipDragState{} : SelectionChipDragFor(this);
        const auto drag_shift=[&](int i) -> float {
            if (drag.index<0 || i==drag.index || i>=kSelChipPin) return 0.0f;
            const float step=30*scale_;
            if (drag.out) return i>drag.index ? -step : 0.0f;
            if (drag.index<drag.target && i>drag.index && i<=drag.target) return -step;
            if (drag.index>drag.target && i<drag.index && i>=drag.target) return step;
            return 0.0f;
        };
        for (int i=0;i<kSelChipSlots;++i) {
            D2D1_RECT_F b=sel.buttons[static_cast<size_t>(i)];
            if (b.right <= b.left) continue;
            if (i < kSelChipPin) last_action=i;
            if (i==drag.index) continue;   // drawn last, lifted
            b.left+=drag_shift(i);
            b.right+=drag_shift(i);
            const bool action=i < kSelChipPin && static_cast<size_t>(i) < vm.selection_actions.size();
            const std::wstring glyph=i==kSelChipMore ? std::wstring(L"\xE712")
                : i==kSelChipPin ? std::wstring(L"\xE718")
                : i==kSelChipClear ? std::wstring(kIconCloseSmall)
                : action ? vm.selection_actions[static_cast<size_t>(i)].glyph : std::wstring();
            const std::wstring name=action && floating && InlineCommands() && b.right-b.left > 33*scale_
                ? vm.selection_actions[static_cast<size_t>(i)].name : std::wstring();
            if (!name.empty()) {
                // Two bands (v7): icon and name; 删除 in the danger colour.
                const bool danger=vm.selection_actions[static_cast<size_t>(i)].danger;
                const D2D1_COLOR_F tone=danger ? theme.danger : pal.text;
                {
                    // 安静钮：悬停时玻璃凝出，移开时缩回（没悬停也交给玻璃控件把收回演完）。
                    const bool sel_hot=IsHovered(vm,HitTestResult::ToolbarSelAction,i);
                    const D2D1_RECT_F face{b.left,b.top+scale_,b.right,b.bottom-scale_};
                    if (!glass_style_.Widget(GlassWidget::Quiet, face,
                            {.hovered = sel_hot, .pressed = sel_hot && vm.button_pressed}) && sel_hot)
                        painter_.FillRoundedRect(face,6*scale_,hot);
                }
                DrawIconText(b.left+7*scale_,b.top,20*scale_,b.bottom-b.top,glyph.c_str(),L"",tone);
                painter_.DrawText(name,D2D1::RectF(b.left+31*scale_,b.top,b.right-6*scale_,b.bottom),
                                  compositor_->SmallFormat(),tone);
            } else {
                const bool danger=action && floating && vm.selection_actions[static_cast<size_t>(i)].danger;
                DrawButton(b,theme,IsHovered(vm,HitTestResult::ToolbarSelAction,i) ? hot : kTransparent,
                    glyph,L"",danger ? theme.danger
                        : action && vm.selection_actions[static_cast<size_t>(i)].situational ? sit_ink : chip_btn_ink,true,true,
                    i==kSelChipClear ? kIconSmall : 1.0f);
            }
        }
        // Actions the cap folded into ⋯: a small dot on it says so.
        if (!vm.selection_actions.empty() && vm.selection_actions.front().folded) {
            const D2D1_RECT_F m=sel.buttons[static_cast<size_t>(kSelChipMore)];
            if (m.right > m.left) {
                const float cx=m.right-8*scale_, cy=m.top+8*scale_;
                painter_.FillRoundedRect(D2D1::RectF(cx-2.5f*scale_,cy-2.5f*scale_,cx+2.5f*scale_,cy+2.5f*scale_),2.5f*scale_,
                                         WithAlpha(theme.text,0.55f));
            }
        }
        if (drag.index>=0 && drag.index<kSelChipPin && static_cast<size_t>(drag.index)<vm.selection_actions.size() &&
            sel.buttons[static_cast<size_t>(drag.index)].right > sel.buttons[static_cast<size_t>(drag.index)].left) {
            // Lifted on a flyout plate; off the chip it fades and shows a red minus (drop removes it).
            const D2D1_RECT_F home=sel.buttons[static_cast<size_t>(drag.index)];
            // Off the chip it stays in the toolbar row (the list paints over anything lower).
            const float oy=drag.out ? std::clamp(drag.dy,-12*scale_,12*scale_) : drag.dy*0.35f;
            const D2D1_RECT_F b=D2D1::RectF(home.left+drag.dx,home.top+oy,home.right+drag.dx,home.bottom+oy);
            const D2D1_RECT_F plate=D2D1::RectF(b.left-2*scale_,b.top-1*scale_,b.right+2*scale_,b.bottom+1*scale_);
            if (!glass_style_.Draw(GlassPart::Flyout, plate, true, drag.out ? 0.60f : 1.0f)) {
                painter_.FillRoundedRect(D2D1::RectF(plate.left+1*scale_,plate.top+3*scale_,plate.right-1*scale_,plate.bottom+3*scale_),
                                         8*scale_,D2D1::ColorF(0.0f,0.0f,0.0f,drag.out ? 0.08f : 0.16f));
                D2D1_COLOR_F plate_fill=theme.surface_flyout;
                plate_fill.a=drag.out ? 0.6f : 1.0f;
                painter_.FillRoundedRect(plate,8*scale_,plate_fill);
                MakeBrush(dc,WithAlpha(theme.text,0.14f),brStrokeCard_);
                if (brStrokeCard_.get()) {
                    const float h=0.5f*scale_;
                    dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(plate.left+h,plate.top+h,plate.right-h,plate.bottom-h),
                        8*scale_,8*scale_),brStrokeCard_.get(),scale_);
                }
            }
            DrawButton(b,theme,kTransparent,vm.selection_actions[static_cast<size_t>(drag.index)].glyph,L"",
                       WithAlpha(chip_btn_ink,drag.out ? 0.5f : 1.0f),true,true,1.0f);
            if (drag.out) {
                const float cx=plate.right-1*scale_, cy=plate.top+1*scale_;
                painter_.FillRoundedRect(D2D1::RectF(cx-7*scale_,cy-7*scale_,cx+7*scale_,cy+7*scale_),7*scale_,theme.danger);
                painter_.FillRoundedRect(D2D1::RectF(cx-3.5f*scale_,cy-0.75f*scale_,cx+3.5f*scale_,cy+0.75f*scale_),
                                         0.75f*scale_,D2D1::ColorF(1.0f,1.0f,1.0f,1.0f));
            }
        }
        if (last_action >= 0) {
            // Quick actions | more and clear.
            const D2D1_RECT_F b=sel.buttons[static_cast<size_t>(last_action)];
            notch(b.right+4.5f*scale_,b.top+7*scale_,b.bottom-7*scale_);
        }
    }
}
std::wstring MainRenderer::ToolbarGroupLabel() const {
    constexpr l10n::StringId names[]={l10n::StringId::GroupByName,l10n::StringId::GroupByDate,
        l10n::StringId::GroupByType,l10n::StringId::GroupBySize,l10n::StringId::GroupByTag,
        l10n::StringId::Location};
    std::wstring label=l10n::Get(l10n::StringId::ToolbarGroupActive);
    const size_t at=label.find(L"{g}");
    if (at!=std::wstring::npos) label.replace(at,3,l10n::Get(names[std::clamp(toolbar_group_,1,6)-1]));
    return label;
}

void GulpToolbarApp(const void* renderer, int app) {
    Gulps()[renderer] = ToolbarGulp{app, 0};   // born on the next frame
}
namespace {
struct ChipDragSlot { const void* renderer = nullptr; SelectionChipDragState state; };
ChipDragSlot& ChipDrag() { static ChipDragSlot slot; return slot; }   // one drag at a time
SelectionChipDragState SelectionChipDragFor(const void* renderer) {
    return ChipDrag().renderer == renderer ? ChipDrag().state : SelectionChipDragState{};
}
} // namespace
void SetSelectionChipDrag(const void* renderer, const SelectionChipDragState& state) {
    if (state.index < 0) ChipDrag() = ChipDragSlot{};
    else ChipDrag() = ChipDragSlot{renderer, state};
}
void SetToolbarPinDrag(const void* renderer, const ToolbarPinDragState& state) {
    if (state.index < 0 && state.preview_command == 0 && state.linked < 0) PinDrags().erase(renderer);
    else PinDrags()[renderer] = state;
}
// 收藏栏 (toolbar redesign §8): the row under the command row, as wide as the
// toolbar; icons only when the toolbar is narrower than 820 DIP.
FavoritesBarLayout MainRenderer::FavoritesBarLayoutAt(const WindowViewModel& vm, float w) const {
    const float left=ToolbarLeft(w);
    const float bottom=title_bar_height_+toolbar_height_;
    const D2D1_RECT_F band=D2D1::RectF(left+margin_-10*scale_,bottom-kFavoritesBarHeightDip*scale_,
                                       ToolbarRight(w)-margin_+8*scale_,bottom);
    const bool icon_only=vm.favorites_bar_icon_only || ToolbarSpan(w) < kFavoritesBarIconOnlyBelowDip*scale_;
    std::vector<float> widths;
    std::vector<bool> separators;
    widths.reserve(vm.favorites_bar.size());
    separators.reserve(vm.favorites_bar.size());
    // A folder keeps 12 DIP more for the ⌄ it shows on hover, so the name
    // does not shorten under the pointer; a group always shows its count and ⌄.
    for (const auto& f : vm.favorites_bar) {
        separators.push_back(f.separator);
        float tw=0.0f;
        if (!icon_only && f.group) tw=CellTextWidth(f.label,true)+CellTextWidth(std::to_wstring(f.count),true)+24*scale_;
        else if (!icon_only && !f.separator) tw=CellTextWidth(f.label,true)+(f.folder && !f.offline ? 12*scale_ : 0.0f);
        widths.push_back(tw);
    }
    return MakeFavoritesBarLayout(band,scale_,widths,icon_only,separators,true);
}

void MainRenderer::DrawFavoritesBar(const WindowViewModel& vm, const D2D1_RECT_F& rect, const Theme& theme) {
    struct IconScope {
        float* stroke; float* box;
        ~IconScope() { *stroke=0.0f; *box=20.0f; }
    } icon_scope{&icon_stroke_px_,&icon_box_dip_};
    icon_stroke_px_=kIconStrokeDip*scale_;
    icon_box_dip_=kIconBoxDip;
    const float bottom=title_bar_height_+toolbar_height_;
    const float top=bottom-kFavoritesBarHeightDip*scale_;
    const FavoritesBarLayout lay=FavoritesBarLayoutAt(vm,rect.right);
    if (lay.dock.right>lay.dock.left) {
        // 放回侧边栏: the list goes back to the sidebar (Ctrl+Shift+B).
        const bool hot=IsHovered(vm,HitTestResult::FavoritesBarDock);
        if (hot) painter_.FillRoundedRect(lay.dock,6*scale_,theme.fill_hover);
        DrawIconText(lay.dock.left,lay.dock.top,lay.dock.right-lay.dock.left,lay.dock.bottom-lay.dock.top,
                     L"\xE90C",L"",hot ? theme.text : WithAlpha(theme.text_secondary,0.8f),kIconField);
    }
    if (vm.favorites_bar.empty()) {
        // Nothing starred yet: say how to add something.
        const float x=ToolbarLeft(rect.right)+margin_;
        const float h=30*scale_;
        const float text_right=lay.dock.right>lay.dock.left ? lay.dock.left-6*scale_ : ToolbarRight(rect.right)-margin_;
        DrawIconText(x,top,20*scale_,h,L"\xE734",L"",theme.text_secondary,kIconField);
        painter_.DrawText(vm.favorites_bar_hint,D2D1::RectF(x+26*scale_,top,text_right,top+h),
                          compositor_->SmallFormat(),theme.text_secondary);
        return;
    }
    const float radius=6*scale_;
    const auto measure=[&](const std::wstring& text) { return CellTextWidth(text,true); };
    ID2D1DeviceContext* dc=compositor_->Dc();
    ToolbarMotion& tm=ToolbarMotionFor(this);
    // A dragged favorite rides the toolbar pins' motion (PinMotions): it
    // follows the pointer, the others slide to their new places.
    ToolbarPinDragState drag;
    drag.index=vm.favorites_bar_drag;
    drag.left=vm.favorites_bar_drag_left;
    drag.dy=vm.favorites_bar_drag_dy;
    drag.out=vm.favorites_bar_drag_out;
    // Keyboard focus (F6): the Fluent focus stroke, 2px in the text colour.
    const auto draw_focus=[&](const D2D1_RECT_F& b) {
        ComPtr<ID2D1SolidColorBrush> pen;
        dc->CreateSolidColorBrush(theme.text,&pen);
        const float o=1*scale_;
        if (pen.get())
            dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.left-o,b.top-o,b.right+o,b.bottom+o),radius+o,radius+o),
                                     pen.get(),2*scale_);
    };
    const auto draw_item=[&](size_t i) {
        const D2D1_RECT_F slot=lay.items[i];
        const auto& f=vm.favorites_bar[i];
        const bool dragged=drag.index==static_cast<int>(i);
        PinMotion& pm=tm.favorites.Touch(L"f"+f.path,false,motion_frame_,motion_now_,tm.animations);
        const D2D1_RECT_F b=tm.favorites.Place(pm,slot,static_cast<int>(i),drag,motion_now_,tm.animations);
        if (f.separator) {
            // 收藏夹's separator: the toolbar's short divider line.
            MakeBrush(dc,theme.stroke_divider,brStrokeDivider_);
            FillRect(dc,brStrokeDivider_.get(),std::round((b.left+b.right)*0.5f),b.top+7*scale_,scale_,b.bottom-b.top-14*scale_);
            return;
        }
        const D2D1_POINT_2F centre=D2D1::Point2F((b.left+b.right)*0.5f,(b.top+b.bottom)*0.5f);
        const AroundCentre pop(dc,centre,tm.favorites.Pop(pm,motion_now_)*(dragged ? 1.08f : 1.0f));
        const float offline_fade = painter_.GlassMode() ? (ThemeIsDark(theme) ? 0.68f : 0.60f) : 0.45f;
        const float fade=dragged && drag.out ? 0.35f : f.offline ? offline_fade : 1.0f;
        const bool chevron_hot=IsHovered(vm,HitTestResult::FavoritesBarChevron,static_cast<int>(i));
        const bool hot=vm.favorites_bar_drag<0 &&
            (chevron_hot || IsHovered(vm,HitTestResult::FavoritesBarItem,static_cast<int>(i)));
        if (f.current || hot || dragged) {
            D2D1_COLOR_F bg=theme.fill_hover;
            bg.a*=fade;
            painter_.FillRoundedRect(b,radius,bg);
        }
        if (vm.favorites_bar_drop==static_cast<int>(i)) {
            // Files dragged over a favorite folder: the drop-target ring
            // (ui.md §5.2 rule 7), like the breadcrumb.
            ComPtr<ID2D1SolidColorBrush> ring;
            dc->CreateSolidColorBrush(theme.accent,&ring);
            if (ring.get()) dc->DrawRoundedRectangle(D2D1::RoundedRect(b,radius,radius),ring.get(),2*scale_);
        }
        if (vm.favorites_bar_focus==static_cast<int>(i)) draw_focus(b);
        // The sidebar's starred folder colour, or a theme pack's place tone; files in the secondary text.
        const int32_t place_rgb=CurrentLookIconTone(static_cast<size_t>(command_icons::Tone::Place));
        D2D1_COLOR_F icon=!f.folder ? theme.text_secondary
                        : HexColor(place_rgb>=0 ? static_cast<uint32_t>(place_rgb) : 0xFBBF24u);
        D2D1_COLOR_F ink=theme.text;
        icon.a*=fade;
        ink.a*=fade;
        const float icon_x=lay.icon_only ? std::round((b.left+b.right)*0.5f-10*scale_) : b.left+5*scale_;
        DrawIconText(icon_x,b.top,20*scale_,b.bottom-b.top,f.group ? command_icons::kGlyphFolderList : f.folder ? L"\xE8B7" : L"\xE8A5",L"",
                     icon,kIconField);
        if (f.group) {
            // A group: its name, how many, and ⌄ (a click lists them).
            if (!lay.icon_only) {
                const std::wstring count=std::to_wstring(f.count);
                const float count_w=CellTextWidth(count,true);
                const float chevron_left=b.right-20*scale_;
                const float count_left=chevron_left-count_w-2*scale_;
                const float text_left=b.left+29*scale_;
                painter_.DrawText(FitEndEllipsis(f.label,count_left-6*scale_-text_left,measure),
                                  D2D1::RectF(text_left,b.top,count_left-4*scale_,b.bottom),compositor_->SmallFormat(),ink);
                painter_.DrawText(count,D2D1::RectF(count_left,b.top,chevron_left+2*scale_,b.bottom),
                                  compositor_->SmallFormat(),theme.text_secondary);
                DrawIconText(chevron_left,b.top,17*scale_,b.bottom-b.top,L"\xE70D",L"",theme.text_secondary,kIconSmall);
            }
            if (f.current)
                painter_.FillRoundedRect(D2D1::RectF(b.left+8*scale_,b.bottom-3*scale_,b.right-8*scale_,b.bottom-1*scale_),
                                         scale_,theme.accent);
            return;
        }
        if (f.offline)   // §8 不可用: dimmed, with a small ⚠ on the icon
            DrawIconText(icon_x+9*scale_,b.top+8*scale_,12*scale_,b.bottom-b.top-8*scale_,L"\xE7BA",L"!",
                         HexColor(0xF59E0B),0.5f);
        if (!lay.icon_only) {
            // A hovered folder shows ⌄ in its last 20 DIP (the subfolders).
            const bool chevron=hot && f.folder && !f.offline;
            const float text_left=b.left+29*scale_;
            const float text_right=b.right-(chevron ? 20 : 8)*scale_;
            painter_.DrawText(FitEndEllipsis(f.label,text_right-text_left,measure),
                              D2D1::RectF(text_left,b.top,text_right+2*scale_,b.bottom),
                              compositor_->SmallFormat(),ink);
            if (chevron) {
                if (chevron_hot) {
                    D2D1_COLOR_F plate=theme.fill_hover;
                    painter_.FillRoundedRect(D2D1::RectF(b.right-20*scale_,b.top+4*scale_,b.right-3*scale_,b.bottom-4*scale_),
                                             4*scale_,plate);
                }
                DrawIconText(b.right-20*scale_,b.top,17*scale_,b.bottom-b.top,L"\xE70D",L"",theme.text_secondary,kIconSmall);
            }
        }
        if (f.current)   // prototype .fav.cur: a 2px accent underline
            painter_.FillRoundedRect(D2D1::RectF(b.left+8*scale_,b.bottom-3*scale_,b.right-8*scale_,b.bottom-1*scale_),
                                     scale_,theme.accent);
    };
    // The dragged one last, over its neighbours.
    for (size_t i=0;i<vm.favorites_bar.size() && i<lay.items.size();++i) {
        if (lay.items[i].right<=lay.items[i].left || drag.index==static_cast<int>(i)) continue;
        draw_item(i);
    }
    if (drag.index>=0 && static_cast<size_t>(drag.index)<vm.favorites_bar.size() &&
        static_cast<size_t>(drag.index)<lay.items.size() &&
        lay.items[static_cast<size_t>(drag.index)].right>lay.items[static_cast<size_t>(drag.index)].left)
        draw_item(static_cast<size_t>(drag.index));
    tm.favorites.Sweep(motion_frame_);
    if (tm.favorites.moving) RequestMotionFrame();
    tm.favorites.moving=false;
    if (vm.favorites_bar_drop_add) {
        // Items over the bar's empty part: where they would land, after the last.
        float x=ToolbarLeft(rect.right)+8*scale_;
        for (const auto& item : lay.items) if (item.right>item.left) x=std::max(x,item.right);
        painter_.FillRoundedRect(D2D1::RectF(x+3*scale_,top+7*scale_,x+5*scale_,top+27*scale_),scale_,theme.accent);
    }
    if (lay.first_hidden>=0) {
        const D2D1_RECT_F m=lay.more;
        if (IsHovered(vm,HitTestResult::FavoritesBarMore)) painter_.FillRoundedRect(m,radius,theme.fill_hover);
        painter_.DrawText(L"\u00BB",D2D1::RectF(m.left+10*scale_,m.top,m.right,m.bottom),
                          compositor_->SmallFormat(),theme.text_secondary);
        if (vm.favorites_bar_focus==static_cast<int>(vm.favorites_bar.size())) draw_focus(m);
    }
}

}
