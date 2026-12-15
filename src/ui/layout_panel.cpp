#include "dialog_glass_link.h"
#include "layout_panel.h"

#include "../common/localization.h"
#include "../common/windows_compat.h"
#include "typography.h"
#include "panel_metrics.h"

#include <dwmapi.h>
#include <d2d1effects.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>

namespace pulse::ui {
namespace {

constexpr wchar_t kLayoutPanelClass[] = L"PulseLayoutPanel";
// ui_modes_mockup .fly: 388 wide, 16 padding; the rest follows the CSS rows.
constexpr float kWidthDip = 388.0f;
constexpr float kPadDip = 16.0f;
constexpr float kHeaderDip = 40.0f;        // h4 15px + p 12.5px
constexpr float kPresetGapDip = 8.0f;
constexpr float kCardLabelDip = 18.0f;
constexpr float kSectionDip = 38.0f;       // h6: 14 margin + 16 line + 8
constexpr float kToggleDip = 62.0f;
constexpr float kToggleGapDip = 6.0f;
constexpr float kRowDip = 36.0f;           // .orow: 10 margin + 26 segment
constexpr int kShadowMarginPx = 20;          // = FluentMenu::kShadowMargin
constexpr UINT_PTR kHoverTimer = 1;
constexpr UINT_PTR kGlassOpenTimer = 2;
constexpr ULONGLONG kGlassOpenBudgetMs = 110;
constexpr float kHoverMs = 140.0f;
// CLSID_D2D1Shadow (d2d1.lib does not export the effect CLSIDs), as in color_picker.cpp.
constexpr GUID kLpShadowEffectClsid = {0xC67EA361, 0x1863, 0x4e69, {0x89, 0xDB, 0x69, 0x5D, 0x3E, 0x9D, 0x5B, 0x53}};
constexpr float kFooterDip = 50.0f;        // .ff: 10 + 30 button + 10
// 编辑布局 sheet (v5 .esheet: 318 wide, under the title bar, 8 from the edges).
constexpr float kSheetHeaderDip = 60.0f;
constexpr float kSheetHintDip = 30.0f;
constexpr float kSheetSliderDip = 54.0f;
constexpr float kSheetPartDip = 28.0f;
// Top to bottom as v5's 位置 group; 行距 is the 列表行高 slider there.
constexpr LayoutPanelSegment kSheetRows[] = {
    LayoutPanelSegment::Sidebar, LayoutPanelSegment::SidebarFull, LayoutPanelSegment::PanelCards, LayoutPanelSegment::Address,
    LayoutPanelSegment::AddressTitle,
    LayoutPanelSegment::Commands, LayoutPanelSegment::Panes, LayoutPanelSegment::DetailsDock, LayoutPanelSegment::ExtDock,
    LayoutPanelSegment::Favorites};

using Sid = pulse::l10n::StringId;

bool InsideRect(const D2D1_RECT_F& rc, float x, float y) {
    return x >= rc.left && x < rc.right && y >= rc.top && y < rc.bottom;
}

bool HighContrastOn() {
    HIGHCONTRASTW hc{sizeof(hc)};
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) &&
           (hc.dwFlags & HCF_HIGHCONTRASTON);
}

D2D1_COLOR_F LpHex(uint32_t rgb, float a = 1.0f) {
    return D2D1::ColorF(rgb, a);
}
D2D1_COLOR_F LpAlpha(D2D1_COLOR_F c, float a) {
    c.a = a;
    return c;
}
// Quieter than `c` by `k`: dark themes draw secondary text translucent, so
// setting an alpha (LpAlpha) would make a hint brighter than its label.
D2D1_COLOR_F LpFade(D2D1_COLOR_F c, float k) {
    c.a *= k;
    return c;
}
D2D1_COLOR_F LpMix(D2D1_COLOR_F a, D2D1_COLOR_F b, float k) {
    return D2D1_COLOR_F{a.r * k + b.r * (1 - k), a.g * k + b.g * (1 - k), a.b * k + b.b * (1 - k), 1};
}

// a -> b by t, alpha included (hover transitions).
D2D1_COLOR_F LpLerp(D2D1_COLOR_F a, D2D1_COLOR_F b, float t) {
    return D2D1_COLOR_F{a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
}

constexpr int kSegmentOptions[kLayoutPanelSegmentCount] = {4, 4, 2, 3, 3, 3, 2, 2, 2, 2, 2};
constexpr Sid kSegmentLabels[kLayoutPanelSegmentCount] = {
    Sid::LayoutRowSidebar, Sid::LayoutRowCommandBar, Sid::LayoutRowAddress, Sid::LayoutRowDensityAll,
    Sid::LayoutRowDetails, Sid::LayoutRowPanes, Sid::UilSheetExtDock, Sid::FavoritesBar, Sid::UilSidebarFull,
    Sid::UilPanelCards, Sid::UilAddressTitle};
// Concept v6 位置: sidebar, command bar, panes, details, then 密度 (toolbar
// row, list row and gap together). The address row, 扩展面板 and 收藏栏 are
// the sheet's.
constexpr LayoutPanelSegment kRowOrder[] = {
    LayoutPanelSegment::Sidebar, LayoutPanelSegment::Commands, LayoutPanelSegment::Panes,
    LayoutPanelSegment::DetailsDock, LayoutPanelSegment::Density};
// Slots past kSegmentOptions[row] are never read; they repeat the last option.
constexpr Sid kSegmentText[kLayoutPanelSegmentCount][kLayoutPanelMaxOptions] = {
    {Sid::LayoutSegLeftShort, Sid::LayoutSegRightShort, Sid::LayoutSegFloating, Sid::LayoutSegHidden},
    {Sid::LayoutSegTop, Sid::UilSegBottom, Sid::LayoutSegInline, Sid::LayoutSegCollapsed},
    {Sid::LayoutSegOwnRow, Sid::LayoutSegInTitle, Sid::LayoutSegInTitle, Sid::LayoutSegInTitle},
    {Sid::LayoutSegCompact, Sid::LayoutSegStandard, Sid::LayoutSegRoomy, Sid::LayoutSegRoomy},
    {Sid::LayoutSegOff, Sid::UilSegRight, Sid::UilSegBottom, Sid::UilSegBottom},
    {Sid::LayoutSegSingle, Sid::LayoutSegSideBySide, Sid::LayoutSegStacked, Sid::LayoutSegStacked},
    {Sid::UilSegRight, Sid::UilSegBottom, Sid::UilSegBottom, Sid::UilSegBottom},
    {Sid::LayoutSegOff, Sid::LayoutPanelShow, Sid::LayoutPanelShow, Sid::LayoutPanelShow},
    {Sid::LayoutSegOff, Sid::SetupOn, Sid::SetupOn, Sid::SetupOn},
    {Sid::LayoutSegOff, Sid::SetupOn, Sid::SetupOn, Sid::SetupOn},
    {Sid::LayoutSegOff, Sid::SetupOn, Sid::SetupOn, Sid::SetupOn}};
struct ToggleDef { const wchar_t* glyph; Sid label; };
constexpr ToggleDef kToggles[kLayoutPanelToggleCount] = {
    // One shape per meaning (command_icons kGlyph*): TabStrip, StatusBar, Tray,
    // SelectionBar and FileExt instead of glyphs other commands already show.
    {L"\xF5C7", Sid::LayoutTglTabs},      {L"\xE734", Sid::LayoutTglLite},
    {L"\xE8A0", Sid::LayoutTglDetails},   {L"\xF5C8", Sid::LayoutTglStatus},
    {L"\xE8A1", Sid::LayoutTglTray},      {L"\xE8BF", Sid::LayoutTglZebra},
    {L"\xF5CC", Sid::LayoutTglSelection}, {L"\xF5CE", Sid::LayoutTglExtensions}};
constexpr Sid kModeNames[3] = {Sid::SetupModeZen, Sid::SetupModeStandard, Sid::SetupModePro};
constexpr const wchar_t* kModeGlyphs[3] = {L"\xF5C9", L"\xF5CA", L"\xF5CB"};  // command_icons kGlyphMode*
// v6 flyout rhythm (DIP): .presets cards, h6 heads, .mchip chips, .segrow rows, .ffoot.
constexpr float kPresetCardDip = 36.0f;    // 8 + 20 line + 8
constexpr float kHeadDip = 34.0f;          // h6: 12 + 16 + 6
constexpr float kChipDip = 28.0f;
constexpr float kChipGapDip = 6.0f;
constexpr float kSegRowDip = 36.0f;
constexpr float kSegHeightDip = 26.0f;
constexpr float kFootDip = 52.0f;
constexpr float kFootGapDip = 12.0f;
constexpr const wchar_t* kModeKeys[3] = {L"Alt\u21E71", L"Alt\u21E72", L"Alt\u21E73"};
constexpr Sid kSizeNames[kUiMetricCount] = {Sid::UilSizeSidebar, Sid::SettingsRowHeight, Sid::UilSizeSearch,
                                            Sid::UilSizeRadius, Sid::UilSizeSpacing, Sid::UilSizeBar};
// The sheet's order (the mockup's): 侧边栏宽度, 工具栏行高, 列表行高, 搜索框宽度, 圆角, 间距.
constexpr int kSheetSizeOrder[kUiMetricCount] = {0, 5, 1, 2, 3, 4};
constexpr Sid kPartNames[kLayoutPartCount] = {
    Sid::LayoutRowSidebar, Sid::LayoutTglTabs, Sid::UilPartCommands, Sid::LayoutTglDetails, Sid::LayoutTglStatus};

}  // namespace

LayoutPanel::~LayoutPanel() {
    if (hwnd_ && IsWindow(hwnd_)) {
        compositor_.Shutdown();
        DestroyWindow(hwnd_);
    }
    hwnd_ = nullptr;
}

bool LayoutPanel::IsOpen() const noexcept {
    return hwnd_ && (glass_open_deadline_ || IsWindowVisible(hwnd_));
}

Theme LayoutPanel::CurrentTheme() const {
    return HighContrastOn() ? MakeHighContrastTheme() : MakeTheme(dark_, accent_);
}

// .mchip widths: 8 + dot 8 / glyph 14 + 6 + label + 10 (DIP). Flowed into
// rows of kChipDip with kChipGapDip between; returns the rows' height (px)
// and, when `out` is given, each chip's rect then 存当前's.
float LayoutPanel::FlowChips(float left, float right, float top, std::vector<D2D1_RECT_F>* out, D2D1_RECT_F* save) const {
    const float s = scale_;
    float x = left, y = top;
    const auto place = [&](float w) {
        w = (std::min)(w, right - left);
        if (x > left && x + w > right) { x = left; y += (kChipDip + kChipGapDip) * s; }
        const D2D1_RECT_F rc = D2D1::RectF(x, y, x + w, y + kChipDip * s);
        x += w + kChipGapDip * s;
        return rc;
    };
    for (const auto& chip : state_.chips) {
        const float lead = (chip.saved ? 14.0f : 8.0f) * s;
        const D2D1_RECT_F rc = place(std::ceil(Measure(chip.label, seg_.get())) + lead + 24.0f * s);
        if (out) out->push_back(rc);
    }
    const D2D1_RECT_F add = place(std::ceil(Measure(l10n::Get(Sid::LayoutPanelSaveCurrent), seg_bold_.get())) + 38.0f * s);
    if (save) *save = add;
    return y + kChipDip * s - top;
}

float LayoutPanel::FlowFlyoutParts(float left, float right, float top, std::array<D2D1_RECT_F, kLayoutPartCount>* out,
                                   std::array<LayoutPart, kLayoutPartCount>* parts, int* count) const {
    // A theme pack's layout may hide them, and nothing else in the flyout puts
    // them back: 侧边栏 / 命令栏 / 详情 have their 位置 rows.
    std::array<LayoutPart, kLayoutPartCount> all{};
    std::array<LayoutPart, kLayoutPartCount> shown{};
    int n = 0;
    for (int i = 0, total = LayoutHiddenParts(state_, all); i < total; ++i)
        if (all[static_cast<size_t>(i)] == LayoutPart::Tabs || all[static_cast<size_t>(i)] == LayoutPart::StatusBar)
            shown[static_cast<size_t>(n++)] = all[static_cast<size_t>(i)];
    if (out) out->fill(D2D1::RectF());
    if (parts) *parts = shown;
    if (count) *count = n;
    if (n == 0) return 0.0f;
    const float s = scale_;
    float x = left, y = top + kHeadDip * s;
    for (int i = 0; i < n; ++i) {
        // .mchip: + 14, 6, the label, 10.
        const float w = std::ceil(Measure(l10n::Get(kPartNames[static_cast<int>(shown[static_cast<size_t>(i)])]), seg_.get())) +
                        38.0f * s;
        if (x > left && x + w > right) {
            x = left;
            y += (kChipDip + kChipGapDip) * s;
        }
        if (out) (*out)[static_cast<size_t>(i)] = D2D1::RectF(x, y, x + w, y + kChipDip * s);
        x += w + kChipGapDip * s;
    }
    return y + kChipDip * s - top;
}

std::optional<POINT> LayoutPanel::HiddenPartPoint(LayoutPart part) {
    if (!IsOpen() || sheet_ || theme_) return std::nullopt;
    Layout();  // the chips as the next frame draws them
    for (int i = 0; i < part_count_; ++i) {
        if (parts_[static_cast<size_t>(i)] != part) continue;
        const D2D1_RECT_F& rc = part_rc_[static_cast<size_t>(i)];
        return POINT{static_cast<LONG>(std::lround((rc.left + rc.right) * 0.5f)),
                     static_cast<LONG>(std::lround((rc.top + rc.bottom) * 0.5f))};
    }
    return std::nullopt;
}

float LayoutPanel::PanelHeightDip() const {
    if (theme_) return ThemeHeightDip();
    const float chips = FlowChips(0.0f, (kWidthDip - 2 * kPadDip) * scale_, 0.0f, nullptr, nullptr) / scale_;
    const float hidden = FlowFlyoutParts(0.0f, (kWidthDip - 2 * kPadDip) * scale_, 0.0f, nullptr, nullptr, nullptr) / scale_;
    return kPadDip + 20.0f + 10.0f + kPresetCardDip + kHeadDip + chips + kHeadDip +
           static_cast<float>(std::size(kRowOrder)) * kSegRowDip + hidden + kFootGapDip + kFootDip;
}

bool LayoutPanel::EnsureWindow(HWND owner) {
    if (hwnd_) return true;
    static bool registered = false;
    HINSTANCE instance = GetModuleHandleW(nullptr);
    if (!registered) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = &LayoutPanel::WndProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kLayoutPanelClass;
        if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
        registered = true;
    }
    CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW, kLayoutPanelClass, L"",
                    WS_POPUP, 0, 0, 100, 100, owner, nullptr, instance, this);
    return hwnd_ != nullptr;
}

void LayoutPanel::PositionPanel() {
    if (!hwnd_) return;
    HMONITOR mon = MonitorFromPoint(anchor_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    SyncScale();
    // The card keeps the old placement; the window adds the shadow border.
    margin_ = compositor_.UsesTransparentComposition() ? kShadowMarginPx : 0;
    const int w = static_cast<int>(std::lround(PanelWidthDip() * scale_));
    const int h = static_cast<int>(std::lround(PanelHeightDip() * scale_));
    const int margin = static_cast<int>(std::lround(8.0f * scale_));
    int x = anchor_.x - w;
    x = std::clamp(x, static_cast<int>(mi.rcWork.left) + margin,
                   (std::max)(static_cast<int>(mi.rcWork.left) + margin, static_cast<int>(mi.rcWork.right) - margin - w));
    int y = anchor_.y;
    if (y + h > mi.rcWork.bottom - margin) y = (std::max)(static_cast<int>(mi.rcWork.top) + margin,
                                                         static_cast<int>(mi.rcWork.bottom) - margin - h);
    SetWindowPos(hwnd_, HWND_TOP, x - margin_, y - margin_, w + 2 * margin_, h + 2 * margin_, SWP_NOACTIVATE);
}

void LayoutPanel::SyncScale() {
    const UINT dpi = pulse::compat::WindowDpi(owner_ ? owner_ : hwnd_);
    const float old_scale = scale_;
    scale_ = static_cast<float>(dpi) / 96.0f;
    if (old_scale != scale_) {
        compositor_.RecreateTextFormats(scale_);
        painter_.SetScale(scale_);
        RecreateFormats();
    }
}

void LayoutPanel::ShowSheet(HWND owner, const RECT& bounds, bool dark, D2D1_COLOR_F accent,
                            const LayoutPanelState& state, LayoutPanelCallbacks callbacks) {
    sheet_ = true;
    owner_ = owner;
    dark_ = dark;
    accent_ = accent;
    state_ = state;
    callbacks_ = std::move(callbacks);
    closing_ = false;
    hover_ = Hit{};
    pressed_ = Hit{};
    drag_size_ = kNoDrag;
    scroll_ = 0.0f;
    if (!EnsureWindow(owner)) return;
    if (owner && GetWindow(hwnd_, GW_OWNER) != owner)
        SetWindowLongPtrW(hwnd_, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(owner));
    MoveSheet(bounds);
    ApplyTheme();
    PrepareShow();
}

void LayoutPanel::MoveSheet(const RECT& bounds) {
    if (!hwnd_ || !sheet_) return;
    sheet_bounds_ = bounds;
    SyncScale();
    margin_ = compositor_.UsesTransparentComposition() ? kShadowMarginPx : 0;
    const int w = (std::max)(1, static_cast<int>(bounds.right - bounds.left));
    const int h = (std::max)(1, static_cast<int>(bounds.bottom - bounds.top));
    SetWindowPos(hwnd_, nullptr, bounds.left - margin_, bounds.top - margin_, w + 2 * margin_, h + 2 * margin_,
                 SWP_NOACTIVATE | SWP_NOZORDER);
    if (IsWindowVisible(hwnd_) && !IsIconic(hwnd_) && !rendering_) {
        RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
    } else {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void LayoutPanel::ApplyTheme() {
    if (!hwnd_) return;
    const BOOL dark = dark_ ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd_, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    // With the drawn card (shadow border) DWM must not round or outline the
    // window, and Clear Liquid Glass requires DWMSBT_NONE + empty DWM client margins.
    const DWORD corner = margin_ > 0 ? 1 /* DWMWCP_DONOTROUND */ : 2 /* DWMWCP_ROUND */;
    DwmSetWindowAttribute(hwnd_, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof(corner));
    if (margin_ > 0) {
        const DWORD backdrop_none = 1 /* DWMSBT_NONE */;
        DwmSetWindowAttribute(hwnd_, 38 /* DWMWA_SYSTEMBACKDROP_TYPE */, &backdrop_none, sizeof(backdrop_none));
        const MARGINS zero{};
        DwmExtendFrameIntoClientArea(hwnd_, &zero);
    }
}

void LayoutPanel::Show(HWND owner, POINT anchor, bool dark, D2D1_COLOR_F accent,
                       const LayoutPanelState& state, LayoutPanelCallbacks callbacks) {
    theme_ = false;
    state_ = state;
    ShowFlyout(owner, anchor, dark, accent, std::move(callbacks));
}

void LayoutPanel::ShowTheme(HWND owner, POINT anchor, bool dark, D2D1_COLOR_F accent,
                            const ThemePanelState& state, LayoutPanelCallbacks callbacks) {
    theme_ = true;
    theme_state_ = state;
    ShowFlyout(owner, anchor, dark, accent, std::move(callbacks));
}

void LayoutPanel::UpdateTheme(const ThemePanelState& state, bool dark, D2D1_COLOR_F accent) {
    theme_state_ = state;
    const bool theme_changed = dark != dark_;
    dark_ = dark;
    accent_ = accent;
    if (!IsOpen()) return;
    if (theme_changed) ApplyTheme();
    PositionPanel();  // the tab or the cards may change the height
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LayoutPanel::ShowFlyout(HWND owner, POINT anchor, bool dark, D2D1_COLOR_F accent, LayoutPanelCallbacks callbacks) {
    owner_ = owner;
    anchor_ = anchor;
    dark_ = dark;
    accent_ = accent;
    callbacks_ = std::move(callbacks);
    closing_ = false;
    hover_ = Hit{};
    pressed_ = Hit{};
    hover_t_ = {};
    if (!EnsureWindow(owner)) return;
    if (owner && GetWindow(hwnd_, GW_OWNER) != owner)
        SetWindowLongPtrW(hwnd_, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(owner));
    PositionPanel();
    ApplyTheme();
    Layout();
    PrepareShow();
}

void LayoutPanel::PrepareShow() {
    KillTimer(hwnd_, kGlassOpenTimer);
    glass_open_fallback_ = false;
    glass_open_ready_ = false;
    const HWND z_after = owner_ && (GetWindowLongPtrW(owner_, GWL_EXSTYLE) & WS_EX_TOPMOST)
        ? HWND_TOPMOST : HWND_TOP;
    SetWindowPos(hwnd_, z_after, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    const BOOL optical = !HighContrastOn() && compositor_.UsesTransparentComposition() &&
        dialog_glass::Mode(hwnd_, owner_) == dialog_glass::Policy::Optical;
    DwmSetWindowAttribute(hwnd_, DWMWA_TRANSITIONS_FORCEDISABLED, &optical, sizeof(optical));
    const bool live = optical && dialog_glass::Realtime(hwnd_, owner_);
    if (optical && !live) {
        RECT owner_rect{}, panel{};
        GetClientRect(owner_, &owner_rect);
        GetClientRect(hwnd_, &panel);
        MapWindowPoints(hwnd_, owner_, reinterpret_cast<POINT*>(&panel), 2);
        // Static glass cannot sample beyond its owner; avoid waiting for an
        // impossible frame when the panel straddles the window boundary.
        const LONG margin = margin_;
        if (panel.left + margin < 0 || panel.top + margin < 0 ||
            panel.right - margin > owner_rect.right || panel.bottom - margin > owner_rect.bottom) {
            glass_open_fallback_ = true;
        }
    }
    glass_open_deadline_ = optical && !glass_open_fallback_ ? GetTickCount64() + kGlassOpenBudgetMs : 0;
    if (live) {
        // WUC binds to a visible HWND. Clear any swap-chain image from an
        // earlier opening, expose only the transparent surface without focus,
        // and don't paint fallback chrome while the sample arrives.
        compositor_.Dc()->BeginDraw();
        compositor_.Dc()->Clear(D2D1::ColorF(0, 0, 0, 0));
        if (SUCCEEDED(compositor_.Dc()->EndDraw())) compositor_.Present();
        SetWindowPos(hwnd_, z_after, 0, 0, 0, 0,
                     SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        if (SetTimer(hwnd_, kGlassOpenTimer, 15, nullptr)) return;
    }
    TryShowPrepared();
}

void LayoutPanel::TryShowPrepared() {
    if (!hwnd_ || closing_) return;
    Render();
    if (glass_open_deadline_ && !glass_open_ready_) {
        if (GetTickCount64() < glass_open_deadline_ && SetTimer(hwnd_, kGlassOpenTimer, 15, nullptr)) return;
        Hide();  // The compositor could not produce even a fallback frame.
        return;
    }
    KillTimer(hwnd_, kGlassOpenTimer);
    // A queued first frame must not reclaim focus after the owner has lost it.
    const bool activate = !sheet_ && (!glass_open_deadline_ ||
        GetAncestor(GetForegroundWindow(), GA_ROOTOWNER) == GetAncestor(owner_, GA_ROOTOWNER));
    glass_open_deadline_ = 0;
    const HWND z_after = owner_ && (GetWindowLongPtrW(owner_, GWL_EXSTYLE) & WS_EX_TOPMOST)
        ? HWND_TOPMOST : HWND_TOP;
    SetWindowPos(hwnd_, z_after, 0, 0, 0, 0,
                 SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE | (activate ? 0 : SWP_NOACTIVATE));
    if (activate) { SetForegroundWindow(hwnd_); SetFocus(hwnd_); }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LayoutPanel::Update(const LayoutPanelState& state, bool dark, D2D1_COLOR_F accent) {
    state_ = state;
    const bool theme_changed = dark != dark_;
    dark_ = dark;
    accent_ = accent;
    if (!IsOpen()) return;
    if (theme_changed) ApplyTheme();
    if (!sheet_) PositionPanel();  // 存当前 may add a row of chips
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void LayoutPanel::Hide() {
    if (closing_) return;
    closing_ = true;
    if (drag_size_ != kNoDrag) EndSizeDrag();
    const bool was_visible = IsOpen();
    if (hwnd_) {
        KillTimer(hwnd_, kGlassOpenTimer);
        if (glass_open_deadline_) dialog_glass::Reset(hwnd_);
        glass_open_deadline_ = 0;
        KillTimer(hwnd_, kHoverTimer);
        ShowWindow(hwnd_, SW_HIDE);
    }
    hide_tick_ = GetTickCount64();
    if (was_visible && callbacks_.on_closed) {
        auto fn = std::move(callbacks_.on_closed);
        callbacks_.on_closed = nullptr;
        fn();
    }
}

void LayoutPanel::RecreateFormats() {
    auto* factory = compositor_.DwriteFactory();
    if (!factory) return;
    // The main window's type ramp (Painter / Compositor): the shared family,
    // the interface font size, and the same token sizes.
    auto make = [&](typography::FontRole role, DWRITE_FONT_WEIGHT weight, float dip, ComPtr<IDWriteTextFormat>& out) {
        out.reset();
        if (FAILED(typography::CreateTextFormat(factory, {role, dip * scale_, weight}, &out)) || !out.get())
            return;
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        out->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    };
    using typography::FontRole;
    make(FontRole::Display, DWRITE_FONT_WEIGHT_SEMI_BOLD, 14.0f, title_);   // = HeaderFormat
    make(FontRole::Text, DWRITE_FONT_WEIGHT_NORMAL, 13.0f, body_);          // = Painter nav
    make(FontRole::Text, DWRITE_FONT_WEIGHT_NORMAL, 12.0f, caption_);       // = Painter caption
    make(FontRole::Text, DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.0f, caption_bold_);
    make(FontRole::Text, DWRITE_FONT_WEIGHT_NORMAL, 12.0f, small_);         // = SmallFormat
    make(FontRole::Text, DWRITE_FONT_WEIGHT_NORMAL, 11.0f, kbd_);
    // Concept v6: .fseg 12 (on: 600), .lf-cur / .btn-std / .btn-acc 12.5, .nw 10 bold.
    make(FontRole::Text, DWRITE_FONT_WEIGHT_SEMI_BOLD, 13.0f, body_bold_);
    make(FontRole::Text, DWRITE_FONT_WEIGHT_NORMAL, 12.0f, seg_);
    make(FontRole::Text, DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.0f, seg_bold_);
    make(FontRole::Text, DWRITE_FONT_WEIGHT_NORMAL, 12.5f, lead_);
    make(FontRole::Text, DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.5f, lead_bold_);
    make(FontRole::Text, DWRITE_FONT_WEIGHT_BOLD, 10.0f, badge_);
}

float LayoutPanel::Measure(std::wstring_view text, IDWriteTextFormat* format) const {
    auto* factory = compositor_.DwriteFactory();
    if (!factory || !format || text.empty()) return 0.0f;
    // Measure as it is drawn: LumaText when the UI text uses it.
    if (!HighContrastOn()) {
        float luma_w = 0.0f;
        if (const_cast<Compositor&>(compositor_).MeasureLumaText(text, format, luma_w)) return luma_w;
    }
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(factory->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), format, 4096.0f,
                                         256.0f, &layout)) || !layout.get())
        return 0.0f;
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    return m.widthIncludingTrailingWhitespace;
}

// The preview and the editor have the same segment hit geometry. Keep the
// measured variant when localized labels would overflow equal-width cells.
static void FitGlassSegments(float left, float right, float scale, int count,
                             std::array<D2D1_RECT_F, kLayoutPanelMaxOptions>& items) {
    const float w = (right - left) / static_cast<float>(count);
    float needed = 0.0f;
    bool even = true;
    for (int i = 0; i < count; ++i) {
        const float width = items[i].right - items[i].left;
        needed += width;
        even = even && width <= w + 8 * scale;
    }
    const float offset = (right - left - needed) / static_cast<float>(count);
    float x = left;
    for (int i = 0; i < count; ++i) {
        const float width = even ? w : items[i].right - items[i].left + offset;
        items[i].left = x;
        x += width;
        items[i].right = x;
    }
}

static bool DrawGlassSegments(fluent::Painter& painter,
                              const std::array<D2D1_RECT_F, kLayoutPanelMaxOptions>& items,
                              int count, int selected, std::wstring_view labels = {}) {
    if (!painter.GlassWorkspace()) return false;
    const auto& first = items.front();
    for (int i = 1; i < count; ++i) {
        if (std::abs((items[i].right - items[i].left) - (first.right - first.left)) > 0.5f) return false;
    }
    return painter.Glass().Widget(GlassWidget::Segmented,
        D2D1::RectF(first.left, first.top, items[count-1].right, first.bottom), {}, {},
        static_cast<float>(selected), count, labels);
}

// 整行交给库的 lg::Segmented（含它的字、悬停与流动动画）；有禁用项的行仍由 Pulse 画字。
static std::wstring SegmentLabels(const Sid (&texts)[kLayoutPanelMaxOptions], int count, uint32_t disabled) {
    std::wstring joined;
    if (disabled) return joined;
    for (int k = 0; k < count; ++k) joined += (k ? L"\n" : L"") + l10n::Get(texts[k]);
    return joined;
}

void LayoutPanel::Layout() {
    if (sheet_) {
        LayoutSheet();
        return;
    }
    if (theme_) {
        LayoutTheme();
        return;
    }
    // Concept v6 #layoutFly: 当前 line, three preset cards, 来自主题包的布局
    // chips, 位置 rows, then .ffoot with 更多界面设置 and 编辑布局….
    const float s = scale_;
    const float pad = kPadDip * s;
    const float w = kWidthDip * s;
    const float m = Margin();  // card origin inside the shadow border
    const float left = m + pad, right = m + w - pad;
    float y = m + pad;
    // .lf-cur: 恢复 at the right of the line.
    const float restore_w = Measure(l10n::Get(Sid::LayoutPanelRestore), lead_bold_.get()) + 12.0f * s;
    restore_rc_ = D2D1::RectF(right - restore_w, y, right, y + 20.0f * s);
    y += 20.0f * s + 10.0f * s;
    // If no layouts have been saved, the save action shares its caption row.
    const bool preview = painter_.GlassWorkspace() && state_.chips.empty();
    const float preset_h = kPresetCardDip + (preview ? kChipDip : 0.0f);
    // .presets: three cards, 8 apart.
    const float card_w = (w - 2 * pad - 2 * kPresetGapDip * s) / 3;
    for (int i = 0; i < 3; ++i) {
        const float x = left + i * (card_w + kPresetGapDip * s);
        preset_rc_[static_cast<size_t>(i)] = D2D1::RectF(x, y, x + card_w, y + preset_h * s);
    }
    y += preset_h * s;
    toggle_rc_ = {};  // the 显示 switches live in the 编辑布局 sheet now
    // 来自主题包的布局 · 新, then the chips and 存当前.
    chips_head_y_ = y;
    y += kHeadDip * s;
    chip_rc_.clear();
    const float chip_height = FlowChips(left, right, y, &chip_rc_, &save_rc_);
    if (preview) {
        const float save_w = save_rc_.right - save_rc_.left;
        save_rc_ = D2D1::RectF(right-save_w, chips_head_y_+6*s, right, chips_head_y_+34*s);
    }
    y += chip_height - (preview ? kChipDip*s : 0.0f);
    // 位置: options right-aligned in a 26 DIP track, centred in each 36 DIP row.
    position_head_y_ = y;
    y += kHeadDip * s;
    for (auto& rcs : segment_rc_) rcs = {};
    for (const LayoutPanelSegment row : kRowOrder) {
        const int r = static_cast<int>(row);
        const float top = y + (kSegRowDip - kSegHeightDip) * 0.5f * s, bottom = top + kSegHeightDip * s;
        segment_y_[static_cast<size_t>(r)] = top;
        float widths[kLayoutPanelMaxOptions]{};
        float total = 0.0f;
        for (int k = 0; k < kSegmentOptions[r]; ++k) {
            // .fseg button: 0 8 padding around a 12px label (600 when chosen).
            widths[k] = std::ceil(Measure(l10n::Get(kSegmentText[r][k]), seg_bold_.get())) + 18.0f * s;
            total += widths[k];
        }
        float x = right - total;
        for (int k = 0; k < kSegmentOptions[r]; ++k) {
            segment_rc_[static_cast<size_t>(r)][static_cast<size_t>(k)] = D2D1::RectF(x, top, x + widths[k], bottom);
            x += widths[k];
        }
        if (painter_.GlassWorkspace())
            // 行名最长三个字（约 40 DIP）：轨道从 64 起，四段的「命令栏」也能等分，
            // 走库的 Segmented，而不是退回量宽手画的那条轨道。
            FitGlassSegments(left + 64*s, right - 6*s, s, kSegmentOptions[r], segment_rc_[static_cast<size_t>(r)]);
        y += kSegRowDip * s;
    }
    // 隐藏的区块: only while a part the rows cannot reach is off.
    const float hidden = FlowFlyoutParts(left, right, y, &part_rc_, &parts_, &part_count_);
    hidden_head_y_ = hidden > 0.0f ? y : -1.0f;
    y += hidden;
    y += kFootGapDip * s;
    footer_y_ = y;
    // .btn-std 更多界面设置 at the left, .btn-acc 编辑布局… at the right (30 DIP, 12.5px).
    const float by = y + (kFootDip - 30.0f) * 0.5f * s;
    const float edit_w = std::ceil(Measure(l10n::Get(Sid::UilEditLayoutBtn), lead_bold_.get())) + 46.0f * s;
    edit_rc_ = D2D1::RectF(right - edit_w, by, right, by + 30.0f * s);
    const float more_w = std::ceil(Measure(l10n::Get(Sid::LayoutPanelMoreSettings), lead_.get())) + 24.0f * s;
    more_rc_ = D2D1::RectF(left, by, left + more_w, by + 30.0f * s);
}

// Segment row options right-aligned from `right`, 11 px around each label.
static void LayoutSegmentRow(LayoutPanelSegment row, float top, float right, float s,
                             const std::function<float(std::wstring_view)>& measure,
                             std::array<D2D1_RECT_F, kLayoutPanelMaxOptions>& out) {
    const int r = static_cast<int>(row);
    float widths[kLayoutPanelMaxOptions]{};
    float total = 0.0f;
    for (int k = 0; k < kSegmentOptions[r]; ++k) {
        widths[k] = std::ceil(measure(l10n::Get(kSegmentText[r][k]))) + 18.0f * s;  // as the flyout: .fseg 0 8
        total += widths[k];
    }
    float x = right - total;
    for (int k = 0; k < kLayoutPanelMaxOptions; ++k) {
        auto& rc = out[static_cast<size_t>(k)];
        if (k >= kSegmentOptions[r]) { rc = D2D1::RectF(); continue; }
        rc = D2D1::RectF(x, top, x + widths[k], top + 26.0f * s);
        x += widths[k];
    }
}

void LayoutPanel::LayoutSheet() {
    const float s = scale_;
    const D2D1_RECT_F card = CardRect();
    const float pad = kPadDip * s;
    const float left = card.left + pad, right = card.right - pad;
    // Footer: 恢复 (when something changed) and 完成, right-aligned.
    footer_y_ = card.bottom - kFooterDip * s;
    const std::wstring done = l10n::Get(Sid::ToolbarDone);
    const float done_w = (std::max)(76.0f * s, std::ceil(Measure(done, lead_bold_.get())) + 24.0f * s);
    done_rc_ = D2D1::RectF(right - done_w, footer_y_ + 10.0f * s, right, footer_y_ + 40.0f * s);
    const float restore_w = (std::max)(64.0f * s, std::ceil(Measure(l10n::Get(Sid::LayoutPanelRestore), lead_.get())) + 24.0f * s);
    restore_rc_ = state_.changed > 0
        ? D2D1::RectF(done_rc_.left - 8.0f * s - restore_w, done_rc_.top, done_rc_.left - 8.0f * s, done_rc_.bottom)
        : D2D1::RectF();
    // 导出为主题包 sits at the footer's left (v5 .es-foot), while it fits.
    const float export_w = (std::max)(96.0f * s, std::ceil(Measure(l10n::Get(Sid::UilExportPack), lead_.get())) + 24.0f * s);
    const float export_right = (state_.changed > 0 ? restore_rc_.left : done_rc_.left) - 8.0f * s;
    export_rc_ = left + export_w <= export_right
        ? D2D1::RectF(left, done_rc_.top, left + export_w, done_rc_.bottom) : D2D1::RectF();
    edit_rc_ = more_rc_ = D2D1::RectF();
    // Body: scrolls between the header and the footer.
    const float body_top = card.top + kSheetHeaderDip * s;
    body_rc_ = D2D1::RectF(card.left, body_top, card.right, footer_y_);
    float y = body_top - scroll_;
    sheet_hint_y_ = y + 8.0f * s;
    y += kSheetHintDip * s;
    // 位置: the flyout's rows but 行距 (the 列表行高 slider below).
    for (auto& rcs : segment_rc_) rcs = {};
    sheet_section_y_[0] = y;
    y += kSectionDip * s - 10.0f * s;
    const auto measure = [this](std::wstring_view t) { return Measure(t, seg_bold_.get()); };
    const bool glass = painter_.GlassWorkspace();
    if (glass) y += 12*s;
    for (const LayoutPanelSegment row : kSheetRows) {
        const float top = y + (glass ? 22.0f : 8.0f) * s;
        segment_y_[static_cast<size_t>(row)] = top;
        auto& cells = segment_rc_[static_cast<size_t>(row)];
        LayoutSegmentRow(row, top, right, s, measure, cells);
        if (glass) FitGlassSegments(left, right, s, kSegmentOptions[static_cast<int>(row)], cells);
        y += (glass ? 60.0f : kRowDip - 2.0f) * s;
    }
    // 尺寸: label and value on one line, the track under them.
    sheet_section_y_[1] = y;
    y += kSectionDip * s;
    for (const int k : kSheetSizeOrder) {
        size_rc_[static_cast<size_t>(k)] = D2D1::RectF(left + 9.0f * s, y + 28.0f * s, right - 9.0f * s, y + 44.0f * s);
        y += kSheetSliderDip * s;
    }
    // 显示: the flyout's tiles.
    sheet_section_y_[2] = y;
    y += kSectionDip * s;
    const float tile_w = (right - left - 3 * kToggleGapDip * s) / 4;
    for (int i = 0; i < kLayoutPanelToggleCount; ++i) {
        const float x = left + (i % 4) * (tile_w + kToggleGapDip * s);
        const float ty = y + (i / 4) * (kToggleDip + kToggleGapDip) * s;
        toggle_rc_[static_cast<size_t>(i)] = D2D1::RectF(x, ty, x + tile_w, ty + kToggleDip * s);
    }
    y += (2 * kToggleDip + kToggleGapDip) * s;
    // 隐藏的区块: one chip per part that is off, flowing onto new lines.
    sheet_section_y_[3] = y;
    y += kSectionDip * s;
    part_count_ = LayoutHiddenParts(state_, parts_);
    float cx = left;
    for (int i = 0; i < kLayoutPartCount; ++i) {
        auto& rc = part_rc_[static_cast<size_t>(i)];
        if (i >= part_count_) { rc = D2D1::RectF(); continue; }
        const float cw = Measure(l10n::Get(kPartNames[static_cast<int>(parts_[static_cast<size_t>(i)])]), caption_.get()) + 40.0f * s;
        if (cx > left && cx + cw > right) { cx = left; y += kSheetPartDip * s + 6.0f * s; }
        rc = D2D1::RectF(cx, y, cx + cw, y + kSheetPartDip * s);
        cx += cw + 6.0f * s;
    }
    y += kSheetPartDip * s;
    // 命令按钮 (v5 备用区 · 命令按钮): the commands not on the command row as
    // chips, then 自定义… for the rest; a click puts one at the row's end.
    sheet_section_y_[4] = y;
    y += kSectionDip * s;
    cx = left;
    const auto flow = [&](float cw) {
        if (cx > left && cx + cw > right) { cx = left; y += kSheetPartDip * s + 6.0f * s; }
        const D2D1_RECT_F rc = D2D1::RectF(cx, y, (std::min)(cx + cw, right), y + kSheetPartDip * s);
        cx += cw + 6.0f * s;
        return rc;
    };
    tool_rc_.assign(state_.spare_tools.size(), D2D1::RectF());
    for (size_t i = 0; i < state_.spare_tools.size(); ++i)
        tool_rc_[i] = flow(std::ceil(Measure(state_.spare_tools[i].label, caption_.get())) + 42.0f * s);
    all_tools_rc_ = flow(std::ceil(Measure(l10n::Get(Sid::UilTbcOpen), caption_.get())) + 42.0f * s);
    y += kSheetPartDip * s;
    // 标题栏按钮 (v5 备用区 · 标题栏按钮): the hidden ones; a click shows one again.
    sheet_section_y_[5] = y;
    y += kSectionDip * s;
    cx = left;
    title_rc_.assign(state_.spare_titles.size(), D2D1::RectF());
    for (size_t i = 0; i < state_.spare_titles.size(); ++i)
        title_rc_[i] = flow(std::ceil(Measure(state_.spare_titles[i].label, caption_.get())) + 42.0f * s);
    y += kSheetPartDip * s;
    // 状态栏 (v5 备用区 · 状态栏): the items switched off; a click shows one again.
    sheet_section_y_[6] = y;
    y += kSectionDip * s;
    cx = left;
    status_rc_.assign(state_.spare_status.size(), D2D1::RectF());
    for (size_t i = 0; i < state_.spare_status.size(); ++i)
        status_rc_[i] = flow(std::ceil(Measure(state_.spare_status[i].label, caption_.get())) + 42.0f * s);
    y += kSheetPartDip * s;
    // 侧边栏分组 (v5 备用区 · 侧边栏分组): the hidden groups; a click shows one again.
    sheet_section_y_[7] = y;
    y += kSectionDip * s;
    cx = left;
    section_rc_.assign(state_.spare_sections.size(), D2D1::RectF());
    for (size_t i = 0; i < state_.spare_sections.size(); ++i)
        section_rc_[i] = flow(std::ceil(Measure(state_.spare_sections[i].label, caption_.get())) + 42.0f * s);
    y += kSheetPartDip * s + 16.0f * s;
    content_h_ = y + scroll_ - body_top;
    const float max_scroll = (std::max)(0.0f, content_h_ - (footer_y_ - body_top));
    if (scroll_ > max_scroll) {
        scroll_ = max_scroll;
        LayoutSheet();
    }
}

void LayoutPanel::SizeChanged(int metric, int value, bool done) {
    if (theme_) {
        if (callbacks_.on_icon_stroke) callbacks_.on_icon_stroke(value, done);
    } else if (callbacks_.on_size) {
        callbacks_.on_size(metric, value, done);
    }
}

int LayoutPanel::SizeValueAt(int metric, float x) const {
    if (theme_) return StrokeValueAt(x);
    const int k = std::clamp(metric, 0, kUiMetricCount - 1);
    const D2D1_RECT_F& g = size_rc_[static_cast<size_t>(k)];
    const float t = std::clamp((x - g.left) / (std::max)(1.0f, g.right - g.left), 0.0f, 1.0f);
    const int lo = kUiMetricMin[k], hi = kUiMetricMax[k];
    return SnapUiMetric(k, lo + static_cast<int>(std::lround(t * static_cast<float>(hi - lo))));
}

void LayoutPanel::EndSizeDrag() {
    const int k = drag_size_;
    drag_size_ = kNoDrag;
    if (k != kNoDrag) SizeChanged(k, drag_value_, true);
}

D2D1_RECT_F LayoutPanel::CardRect() const {
    const float m = Margin();
    if (sheet_) {
        RECT client{};
        if (hwnd_) GetClientRect(hwnd_, &client);
        return D2D1::RectF(m, m, (std::max)(m + 1.0f, static_cast<float>(client.right) - m),
                           (std::max)(m + 1.0f, static_cast<float>(client.bottom) - m));
    }
    return D2D1::RectF(m, m, m + std::round(PanelWidthDip() * scale_), m + std::round(PanelHeightDip() * scale_));
}

// Preset-card hover fades in/out over kHoverMs (instant without animations).
void LayoutPanel::StepHover(bool restart) {
    const ULONGLONG now = GetTickCount64();
    BOOL anim = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0);
    const float dt = restart || !hover_step_tick_ ? 16.0f : static_cast<float>(now - hover_step_tick_);
    hover_step_tick_ = now;
    bool moving = false;
    for (int i = 0; i < 3; ++i) {
        const float target = hover_.kind == HitKind::Preset && hover_.index == i ? 1.0f : 0.0f;
        float& t = hover_t_[static_cast<size_t>(i)];
        if (!anim) t = target;
        else if (t < target) t = (std::min)(target, t + dt / kHoverMs);
        else if (t > target) t = (std::max)(target, t - dt / kHoverMs);
        moving |= t != target;
    }
    if (moving) SetTimer(hwnd_, kHoverTimer, 15, nullptr);
    else KillTimer(hwnd_, kHoverTimer);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

// Port of the installer's Wizard::MiniPreview (setup_ui.cpp), itself the
// mockup's .mini CSS: one unit u = width / 120 and a 16:10 window.
void DrawLayoutMiniPreview(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* brush, const D2D1_RECT_F& box,
                           int mode, const Theme& theme, bool dark, float scale, float corner_dip) {
    struct Cfg { bool sidebar, peek, lite, tabs, merge, toolbar, inline_cmd, status, tray, icons, roomy; };
    static const Cfg kCfg[] = {
        {false, true, true, false, true, false, false, false, false, true, true},     // zen
        {true, false, true, true, false, false, true, false, false, false, false},    // standard
        {true, false, false, true, false, true, false, true, true, false, false},     // pro
    };
    const Cfg& c = kCfg[std::clamp(mode, 0, 2)];
    const float W = box.right - box.left, H = W * 10.f / 16.f, u = W / 120.f;
    const float x0 = box.left, y0 = box.top;
    const D2D1_COLOR_F accent = theme.accent;
    const D2D1_COLOR_F sheet = LpHex(dark ? 0x202020 : 0xF7F8F4), title = LpHex(dark ? 0x1A1A1A : 0xF1F3EE),
        card = LpHex(dark ? 0x272727 : 0xFFFFFF), stroke = dark ? LpHex(0xFFFFFF, .07f) : LpHex(0xDCE3D9),
        track = dark ? LpHex(0xFFFFFF, .059f) : LpHex(0x000000, .047f), text3 = dark ? LpHex(0xFFFFFF, .40f) : LpHex(0x929CAE),
        tone = dark ? LpMix(accent, LpHex(0xFFFFFF), .70f) : LpMix(accent, LpHex(0x000000), .86f),
        flyout = LpHex(dark ? 0x2B2B2B : 0xFFFFFF), place = LpHex(dark ? 0xF3B744 : 0xC7860A),
        folder = LpHex(dark ? 0xF6C462 : 0xF0B84E);
    auto fill = [&](const D2D1_RECT_F& r, D2D1_COLOR_F col, float radius = 0) {
        brush->SetColor(col);
        if (radius > 0) dc->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush);
        else dc->FillRectangle(r, brush);
    };
    auto stroke_rc = [&](const D2D1_RECT_F& r, D2D1_COLOR_F col, float radius, float width) {
        brush->SetColor(col);
        const float h = width / 2;
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + h, r.top + h, r.right - h, r.bottom - h),
                                                   radius, radius), brush, width);
    };
    const D2D1_RECT_F win{x0, y0, x0 + W, y0 + H};
    const float corner = (std::max)(0.0f, corner_dip) * scale;
    // Clip to the rounded window so the square title strip follows the corners
    // (concentric with a glass tile around the preview).
    bool layered = false;
    {
        ID2D1Factory* factory = nullptr;
        dc->GetFactory(&factory);
        ID2D1RoundedRectangleGeometry* geo = nullptr;
        if (factory && SUCCEEDED(factory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(win, corner, corner), &geo)) && geo) {
            dc->PushLayer(D2D1::LayerParameters1(win, geo, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), 1.0f,
                                                 nullptr, D2D1_LAYER_OPTIONS1_NONE), nullptr);
            geo->Release();
            layered = true;
        }
        if (factory) factory->Release();
    }
    if (!layered) dc->PushAxisAlignedClip(win, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    fill(win, sheet, corner);

    const float mt = 9 * u, pad = 3 * u;
    fill({x0, y0, x0 + W, y0 + mt}, title);
    float x = x0 + pad;
    const float mid = y0 + mt / 2;
    fill({x, mid - 2.25f * u, x + 4.5f * u, mid + 2.25f * u}, LpMix(LpHex(0xC3C0FF), LpHex(0x4B3FC6), .4f), 1.2f * u);
    x += 7 * u;
    const float cap_w = 15 * u, right_edge = x0 + W - pad;
    fill({right_edge - cap_w, mid - 1.75f * u, right_edge, mid + 1.75f * u}, track, 1.5f * u);
    auto field = [&](float l, float r, float cy) {
        const D2D1_RECT_F f{l, cy - 2.5f * u, r, cy + 2.5f * u};
        fill(f, card, 1.4f * u);
        stroke_rc(f, stroke, 1.4f * u, (std::max)(.6f, .5f * u));
    };
    if (c.tabs && !c.merge) {
        const D2D1_RECT_F tab{x, y0 + mt - 6.5f * u, x + 20 * u, y0 + mt + 1.6f * u};
        fill(tab, sheet, 1.6f * u);
        fill({tab.left + 2.5f * u, y0 + mt - 1.9f * u, tab.left + 7.5f * u, y0 + mt - 1.f * u}, accent, .45f * u);
    }
    if (c.merge) {
        const float srch = 22 * u, fixed = srch + cap_w + 2 * 2.5f * u;
        const float addr = (std::min)(.48f * W, (std::max)(0.f, (right_edge - x - fixed - 2.5f * u) / 2));
        field(x, x + addr, mid);
        field(x + addr + 2.5f * u, x + addr + 2.5f * u + srch, mid);
    }
    float y = y0 + mt;
    if (!c.merge) {
        const float h = 8 * u, cy = y + h / 2, srch = 22 * u, gap = 2 * u;
        float r = x0 + W - pad;
        if (c.inline_cmd && !c.toolbar) {
            fill({r - 11 * u, cy - 2.5f * u, r, cy + 2.5f * u}, accent, 1.2f * u);
            r -= 11 * u + gap;
        }
        field(r - srch, r, cy);
        field(x0 + pad, r - srch - gap, cy);
        y += h;
    }
    if (c.toolbar) {
        const float h = 8 * u, cy = y + h / 2, gap = 2.2f * u, sq = 3.4f * u;
        float bx = x0 + pad;
        fill({bx, cy - 2.5f * u, bx + 15 * u, cy + 2.5f * u}, accent, 1.2f * u);
        bx += 15 * u + gap;
        auto square = [&](bool colored) {
            fill({bx, cy - sq / 2, bx + sq, cy + sq / 2}, colored ? LpAlpha(tone, .8f) : LpAlpha(text3, .55f), .8f * u);
            bx += sq + gap;
        };
        square(true); square(true); square(false); square(false); square(true);
        bx = x0 + W - pad - 2 * sq - gap;
        square(false); square(false);
        y += h;
    }
    const float status_h = c.status ? 5 * u : 0;
    const D2D1_RECT_F body{x0 + 2.5f * u, y, x0 + W - 2.5f * u, y0 + H - status_h - 2.5f * u};
    float pane_left = body.left;
    if (c.sidebar) {
        const float sw = (body.right - body.left) * (c.lite ? .19f : .22f);
        float sy = body.top + 1.5f * u;
        const float ih = 2.4f * u, gap = 2.1f * u;
        auto item = [&](float frac, D2D1_COLOR_F col, float extra_top = 0) {
            sy += extra_top;
            fill({body.left, sy, body.left + sw * frac, sy + ih}, col, 1.0f);
            sy += ih + gap;
        };
        if (c.lite) {
            const D2D1_COLOR_F t = LpAlpha(tone, .35f);
            for (float f : {.62f, .70f, .56f, .66f, .52f}) item(f, t);
            item(.60f, t, 1.5f * u);
            for (float f : {.86f, .70f}) {
                const float bh = 1.6f * u;
                fill({body.left, sy, body.left + sw * f, sy + bh}, track, 1);
                fill({body.left, sy, body.left + sw * f * .7f, sy + bh}, LpAlpha(place, .7f), 1);
                sy += bh + gap;
            }
        } else {
            const D2D1_COLOR_F t = LpAlpha(text3, .35f), head = LpAlpha(text3, .6f);
            item(.55f, head); item(.70f, t); item(.62f, LpAlpha(accent, .75f)); item(.76f, t);
            item(.55f, head, 1.5f * u); item(.58f, t); item(.66f, t);
            item(.55f, head, 1.5f * u); item(.50f, LpHex(0xE5484D, .6f)); item(.56f, LpHex(0x2FB55A, .6f));
            if (c.tray)
                fill({body.left, body.bottom - 5 * u, body.left + sw, body.bottom}, LpAlpha(accent, dark ? .15f : .095f), 1.2f * u);
        }
        pane_left = body.left + sw + 2 * u;
    }
    const D2D1_RECT_F pane{pane_left, body.top, body.right, body.bottom};
    fill(pane, card, 1.6f * u);
    stroke_rc(pane, stroke, 1.6f * u, (std::max)(.6f, .5f * u));
    if (c.icons) {
        const float p = 3.5f * u, cg = 2.5f * u, rg = 3 * u, ih = 6.5f * u;
        const float cw = (pane.right - pane.left - 2 * p - 4 * cg) / 5;
        for (int i = 0; i < 10; ++i) {
            const float ix = pane.left + p + (i % 5) * (cw + cg), iy = pane.top + p + (i / 5) * (ih + rg);
            if (iy + ih > pane.bottom - 1) break;
            // A folder (tab + body) at its own aspect, centred in the cell,
            // with the name line under it (the mockup's track shadow).
            const float fw = (std::min)(cw, 8.0f * u), fx = ix + (cw - fw) / 2;
            fill({fx, iy, fx + fw * .45f, iy + 2.0f * u}, LpAlpha(folder, .62f), .7f * u);
            fill({fx, iy + 1.1f * u, fx + fw, iy + ih}, LpAlpha(folder, .8f), u);
            const float lw = (std::min)(cw, fw + 1.0f * u);
            fill({ix + (cw - lw) / 2, iy + ih + .8f * u, ix + (cw + lw) / 2, iy + ih + 1.8f * u}, track, .5f * u);
        }
    } else {
        static const float widths[] = {.78f, .62f, .88f, .54f, .70f, .84f, .58f, .66f, .74f, .60f};
        const int rows = c.roomy ? 5 : 7;
        const float gap = (c.roomy ? 3.4f : 2.3f) * u, ih = 2.3f * u, p = 2.5f * u;
        float ry = pane.top + p;
        for (int i = 0; i < rows && ry + ih <= pane.bottom - p * .5f; ++i, ry += ih + gap)
            fill({pane.left + p, ry, pane.left + p + (pane.right - pane.left - 2 * p) * widths[i], ry + ih},
                 i == 2 ? LpAlpha(accent, .7f) : LpAlpha(text3, .32f), 1.0f);
    }
    if (c.status) {
        const float cy = y0 + H - status_h / 2;
        fill({x0 + pad, cy - .9f * u, x0 + pad + 10 * u, cy + .9f * u}, LpAlpha(text3, .4f), 1.0f);
        fill({x0 + pad + 13 * u, cy - .9f * u, x0 + pad + 20 * u, cy + .9f * u}, LpAlpha(text3, .4f), 1.0f);
    }
    if (!c.toolbar) {
        const float fw = 38 * u, fh = 7 * u, fx = x0 + (W - fw) / 2, fy = y0 + H - 4 * u - fh;
        fill({fx, fy + .6f * u, fx + fw, fy + fh + .6f * u}, LpHex(0x000000, dark ? .30f : .10f), 2 * u);
        fill({fx, fy, fx + fw, fy + fh}, flyout, 2 * u);
        stroke_rc({fx, fy, fx + fw, fy + fh}, stroke, 2 * u, (std::max)(.6f, .5f * u));
        float bx = fx + 3 * u;
        const float cy = fy + fh / 2, sq = 3.4f * u;
        fill({bx, cy - sq / 2, bx + 9 * u, cy + sq / 2}, accent, .8f * u);
        bx += 9 * u + 2.5f * u;
        for (int i = 0; i < 3; ++i, bx += sq + 2.5f * u)
            fill({bx, cy - sq / 2, bx + sq, cy + sq / 2}, LpAlpha(tone, .7f), .8f * u);
    }
    if (!c.sidebar && c.peek)
        fill({x0 + .6f * u, y0 + H * .56f - 5 * u, x0 + 1.6f * u, y0 + H * .56f + 5 * u}, LpAlpha(accent, .45f), u);
    if (layered) dc->PopLayer();
    else dc->PopAxisAlignedClip();
    stroke_rc(win, stroke, corner, 1.0f);
}

void LayoutPanel::DrawMiniPreview(ID2D1DeviceContext* dc, const D2D1_RECT_F& box, int mode, const Theme& theme) {
    DrawLayoutMiniPreview(dc, brush_.get(), box, mode, theme, dark_, scale_);
}

void LayoutPanel::Render() {
    if (rendering_ || !compositor_.Dc()) return;
    struct RenderGuard { bool& f; explicit RenderGuard(bool& r) : f(r) { f = true; } ~RenderGuard() { f = false; } } guard(rendering_);
    if (compositor_.NeedsRecovery()) {
        if (!compositor_.Recover()) return;
        compositor_.RecreateTextFormats(scale_);
        brush_.reset();
    }
    RECT client{};
    GetClientRect(hwnd_, &client);
    compositor_.Resize((std::max)(1L, client.right), (std::max)(1L, client.bottom));

    auto* dc = compositor_.Dc();
    const bool hc = HighContrastOn();
    Theme theme = CurrentTheme();
    const float s = scale_;
    // Card rect inside the shadow border; `w`/`h` stay the card edges.
    const D2D1_RECT_F card_rc = CardRect();
    const float cl = card_rc.left, ct = card_rc.top;
    const float w = card_rc.right;  // the card's right edge
    const float pad = kPadDip * s;
    const float line_w = (std::max)(1.0f, std::floor(s));
    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    // Same card as FluentMenu / the color picker: drop shadow from the card
    // silhouette, then Painter::DrawMenuSurface (fill, radius, border).
    // With its own shadow margin the flyout owns its corners: the same large
    // glass radius as the dialogs (22 DIP), not the 8 DIP menu corner.
    const float card_radius = (margin_ > 0 && !HighContrastOn() ? (std::max)(theme.radius_flyout, 22.0f) : theme.radius_flyout) * s;
    dc->Clear(margin_ > 0 ? D2D1::ColorF(0, 0, 0, 0) : theme.surface_flyout);
    if (!brush_.get()) dc->CreateSolidColorBrush(theme.text, &brush_);
    bool light = dark_;
    bool optical = !hc && !glass_open_fallback_ &&
        dialog_glass::Draw(compositor_, card_rc, s, dark_, light, owner_, nullptr, card_radius,
                           glass_open_deadline_ != 0);
    if (glass_open_deadline_) {
        dialog_glass::SampledGrid sampled{};
        const bool material_ready = optical && (dialog_glass::HasCompleteFrame(hwnd_) ||
            (dialog_glass::CopySampledGrid(hwnd_, sampled) && sampled.valid));
        if (!material_ready && GetTickCount64() < glass_open_deadline_) {
            // Do not present a light fallback and then swap it for sampled
            // glass. The owner renders normally while this window is hidden.
            const HRESULT warm_hr = dc->EndDraw();
            if (FAILED(warm_hr)) compositor_.NotifyDeviceLost(warm_hr);
            return;
        }
        if (!material_ready && !optical) {
            // Bounded fallback: no late material flip on this opening.
            dc->EndDraw();
            dialog_glass::Reset(hwnd_);
            glass_open_fallback_ = true;
            optical = false;
            dc->BeginDraw();
            dc->Clear(margin_ > 0 ? D2D1::ColorF(0, 0, 0, 0) : theme.surface_flyout);
        }
        glass_open_ready_ = true;
    }
    const bool ink_dark = optical ? light : dark_;
    frame_optical_ = optical;
    frame_ink_dark_ = ink_dark;
    if (optical) {
        theme = MakeTheme(ink_dark, accent_);
        if (ink_dark) {
            theme.text = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f);
            theme.text_secondary = D2D1::ColorF(0.95f, 0.96f, 0.99f, 0.88f);
            theme.text_disabled = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.50f);
        } else {
            theme.text = D2D1::ColorF(0.024f, 0.035f, 0.059f, 0.98f);
            theme.text_secondary = D2D1::ColorF(0.06f, 0.08f, 0.12f, 0.86f);
            theme.text_disabled = D2D1::ColorF(0.06f, 0.08f, 0.12f, 0.48f);
        }
    }
    const D2D1_COLOR_F card_fill = theme.surface_flyout;
    const D2D1_COLOR_F card_border = optical
        ? (ink_dark ? LpHex(0xFFFFFF, 0.14f) : LpHex(0x000000, 0.12f))
        : theme.stroke_card;
    if (margin_ > 0 && !optical) {
        ComPtr<ID2D1Image> target;
        dc->GetTarget(&target);
        ComPtr<ID2D1CommandList> silhouette;
        if (target.get() && SUCCEEDED(dc->CreateCommandList(&silhouette))) {
            dc->SetTarget(silhouette.get());
            brush_->SetColor(D2D1::ColorF(0, 0, 0, 1.0f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(card_rc, card_radius, card_radius), brush_.get());
            silhouette->Close();
            dc->SetTarget(target.get());
            ComPtr<ID2D1Effect> shadow;
            if (SUCCEEDED(dc->CreateEffect(kLpShadowEffectClsid, &shadow))) {
                shadow->SetInput(0, silhouette.get());
                shadow->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, 7.0f);
                shadow->SetValue(D2D1_SHADOW_PROP_COLOR, D2D1::Vector4F(0.0f, 0.0f, 0.0f, 0.36f));
                dc->DrawImage(shadow.get(), D2D1::Point2F(0.0f, 4.0f * s));
            }
        }
    }
    // mockup tokens: --track, --sel (accent tint), --accent-text.
    const D2D1_COLOR_F track = hc ? theme.bg : (ink_dark ? LpHex(0xFFFFFF, .059f) : LpHex(0x000000, .035f));
    const D2D1_COLOR_F track_edge = hc ? theme.text : theme.stroke_card;
    const D2D1_COLOR_F sel = hc ? theme.fill_selected : LpAlpha(theme.accent, ink_dark ? .20f : .11f);
    // Text on the accent tint: the accent itself on light (accent_text is the
    // light-on-dark tone), lifted on dark like Painter::DrawTrackSegment.
    const D2D1_COLOR_F accent_fg = hc ? theme.accent_text : ink_dark ? LpMix(theme.accent, LpHex(0xFFFFFF), .7f) : theme.accent;

    painter_.SetCompositor(&compositor_);
    painter_.SetScale(s);
    painter_.BeginFrame(theme, hc);
    painter_.SetGlassMode(optical, 0.0f);
    Layout();
    const bool glass = painter_.GlassWorkspace();
    brush_->SetColor(card_fill);
    if (!optical) {
        if (glass) {
            brush_->SetColor(ink_dark ? LpHex(0x142337) : LpHex(0xE7F0F9));
            dc->FillRoundedRectangle(D2D1::RoundedRect(card_rc, 21*s, 21*s), brush_.get());
            painter_.Glass().Widget(GlassWidget::Sheet, card_rc, {});
        } else dc->FillRoundedRectangle(D2D1::RoundedRect(card_rc, card_radius, card_radius), brush_.get());
    }

    auto text_at = [&](std::wstring_view txt, const D2D1_RECT_F& rc, IDWriteTextFormat* fmt, const D2D1_COLOR_F& col,
                       DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
        if (!fmt || txt.empty() || rc.right <= rc.left) return;
        if (optical) {
            const auto ha = align == DWRITE_TEXT_ALIGNMENT_CENTER ? fluent::HorizontalAlignment::Center
                : align == DWRITE_TEXT_ALIGNMENT_TRAILING ? fluent::HorizontalAlignment::Right
                : fluent::HorizontalAlignment::Left;
            painter_.DrawText(txt, rc, fmt, col, ha);
            return;
        }
        // LumaText like the main window's text; DirectWrite when it is off or in high contrast.
        if (!hc && compositor_.DrawLumaText(txt, fmt, typography::SnapVerticalBounds(rc), col, card_fill, align))
            return;
        fmt->SetTextAlignment(align);
        brush_->SetColor(col);
        dc->DrawTextW(txt.data(), static_cast<UINT32>(txt.size()), fmt, rc, brush_.get(),
                      D2D1_DRAW_TEXT_OPTIONS_CLIP, DWRITE_MEASURING_MODE_NATURAL);
        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    };
    auto fill = [&](const D2D1_RECT_F& r, D2D1_COLOR_F col, float radius) {
        brush_->SetColor(col);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush_.get());
    };
    auto inset_ring = [&](const D2D1_RECT_F& r, D2D1_COLOR_F col, float radius, float width) {
        brush_->SetColor(col);
        const float k = width / 2;
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + k, r.top + k, r.right - k, r.bottom - k),
                                                   radius - k, radius - k), brush_.get(), width);
    };
    const int mode = std::clamp(state_.mode, 0, 2);
    const std::wstring mode_name = l10n::Get(kModeNames[mode]);
    if (theme_) {
        RenderTheme(dc, theme, text_at);
        if (!glass) painter_.StrokeRoundedRect(card_rc, card_radius, card_border);
        const HRESULT theme_hr = dc->EndDraw();
        if (theme_hr == D2DERR_RECREATE_TARGET || theme_hr == DXGI_ERROR_DEVICE_REMOVED || theme_hr == DXGI_ERROR_DEVICE_RESET)
            compositor_.NotifyDeviceLost(theme_hr);
        else
            compositor_.Present();
        return;
    }
    if (sheet_) {
        RenderSheet(dc, theme, text_at);
        if (!glass) painter_.StrokeRoundedRect(card_rc, card_radius, card_border);
        const HRESULT sheet_hr = dc->EndDraw();
        if (sheet_hr == D2DERR_RECREATE_TARGET || sheet_hr == DXGI_ERROR_DEVICE_REMOVED || sheet_hr == DXGI_ERROR_DEVICE_RESET)
            compositor_.NotifyDeviceLost(sheet_hr);
        else
            compositor_.Present();
        return;
    }

    // Concept v6 #layoutFly. .lf-cur: 当前：<b>X</b>, or 当前：<b>自定义</b> ·
    // 基于X改了 n 项 with 恢复 at the right (12.5px, flex gap 8).
    float y = ct + pad;
    {
        const float line_top = y, line_bottom = y + 20.0f * s;
        float x = cl + pad;
        std::wstring prefix = l10n::Get(Sid::LayoutPanelCurrent);
        if (!prefix.empty() && prefix.back() == L':') prefix += L' ';  // "Current: " (zh ends in a full-width colon)
        text_at(prefix, D2D1::RectF(x, line_top, w - pad, line_bottom), lead_.get(), theme.text_secondary);
        x += Measure(prefix, lead_.get()) + 8.0f * s;
        const std::wstring bold = state_.changed > 0 ? l10n::Get(Sid::LayoutPanelCustom) : state_.base_label;
        text_at(bold, D2D1::RectF(x, line_top, w - pad, line_bottom), lead_bold_.get(), theme.text);
        x += Measure(bold, lead_bold_.get()) + 8.0f * s;
        if (state_.changed > 0) {
            std::wstring rest = l10n::Get(Sid::LayoutPanelBasedOnBase);
            if (const size_t p = rest.find(L"{base}"); p != std::wstring::npos) rest.replace(p, 6, state_.base_label);
            if (const size_t p = rest.find(L"{n}"); p != std::wstring::npos) rest.replace(p, 3, std::to_wstring(state_.changed));
            // A larger interface font (a theme pack's layout may set one) or a longer
            // language can outgrow the line: end it with … rather than cut a word.
            const float room = restore_rc_.left - 4.0f * s - x;
            if (room > 0.0f && Measure(rest, lead_.get()) > room) {
                while (!rest.empty() && Measure(rest + L"…", lead_.get()) > room) rest.pop_back();
                while (!rest.empty() && rest.back() == L' ') rest.pop_back();
                rest += L"…";
            }
            text_at(rest, D2D1::RectF(x, line_top, restore_rc_.left - 4.0f * s, line_bottom), lead_.get(),
                    theme.text_secondary);
            if (hover_.kind == HitKind::Restore) fill(restore_rc_, sel, 5.0f * s);
            text_at(l10n::Get(Sid::LayoutPanelRestore), restore_rc_, lead_bold_.get(), accent_fg,
                    DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    }

    // .preset cards: the starting point's glyph and name (13px semibold). The
    // base, unchanged, has the accent ring and tint; hover eases in.
    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F rc = preset_rc_[static_cast<size_t>(i)];
        const bool on = state_.base_preset && i == mode && state_.changed == 0;
        const float lin = hover_t_[static_cast<size_t>(i)];
        const float ht = hc ? (lin > 0.5f ? 1.0f : 0.0f) : 1.0f - (1.0f - lin) * (1.0f - lin) * (1.0f - lin);
        if (glass && state_.chips.empty()) {
            // 与窗口管理菜单的排列格子同一种做法：格子是库的安静钮（悬停凝出一滴玻璃、选中是静止的
            // 中性胶囊），上面是玻璃屏幕和几扇玻璃小窗示意这种布局（内容区是强调色）。
            fluent::ControlState st;
            st.hovered = lin > 0.5f;
            st.selected = on;
            if (painter_.Glass().Widget(GlassWidget::Lens, rc, st, theme.accent, static_cast<float>(10 + i), 0, L"arrange")) {
                text_at(l10n::Get(kModeNames[i]), D2D1::RectF(rc.left, rc.bottom - 23*s, rc.right, rc.bottom),
                        body_bold_.get(), theme.text, DWRITE_TEXT_ALIGNMENT_CENTER);
                continue;
            }
        }
        if (glass) {
            painter_.Glass().Widget(GlassWidget::Sheet, rc, {});
            if (on || ht > 0.0f) fill(rc, on ? sel : LpAlpha(theme.accent, 0.09f*ht), 19*s);
            if (on) inset_ring(rc, theme.accent, 19*s, 1.5f*s);
            const float mid = (rc.left + rc.right) * 0.5f;
            if (state_.chips.empty()) {
                DrawMiniPreview(dc, D2D1::RectF(mid-27*s,rc.top+6*s,mid+27*s,rc.top+40*s), i, theme);
            }
            const float t = state_.chips.empty() ? rc.bottom-23*s : rc.top;
            text_at(l10n::Get(kModeNames[i]), D2D1::RectF(rc.left,t,rc.right,rc.bottom),
                    body_bold_.get(), on ? accent_fg : theme.text, DWRITE_TEXT_ALIGNMENT_CENTER);
            continue;
        }
        const float radius = 10.0f * s;
        const D2D1_COLOR_F card_bg = hc ? theme.bg
            : (optical ? (ink_dark ? LpHex(0xFFFFFF, 0.09f) : LpHex(0xFFFFFF, 0.42f)) : theme.surface_card);
        fill(rc, on ? sel : hc && ht > 0 ? theme.fill_hover : LpLerp(card_bg, theme.fill_hover, ht), radius);
        if (on) inset_ring(rc, theme.accent, radius, 2.0f * s);
        else inset_ring(rc, hc ? (ht > 0 ? theme.accent : track_edge) : LpLerp(track_edge, LpAlpha(theme.accent, .6f), ht),
                        radius, line_w);
        const float cy = (rc.top + rc.bottom) * 0.5f;
        const D2D1_COLOR_F fg = on ? accent_fg : theme.text;
        painter_.DrawGlyph(kModeGlyphs[i], D2D1::RectF(rc.left + 10.0f * s, cy - 8.0f * s, rc.left + 26.0f * s, cy + 8.0f * s), fg);
        text_at(l10n::Get(kModeNames[i]), D2D1::RectF(rc.left + 32.0f * s, cy - 10.0f * s, rc.right - 6.0f * s, cy + 10.0f * s),
                body_bold_.get(), fg);
    }

    // h6 heads: 12px semibold, secondary.
    const auto head = [&](float top, Sid label, bool badge) {
        const float t = top + 12.0f * s, b = t + 16.0f * s;
        const std::wstring text = l10n::Get(label);
        text_at(text, D2D1::RectF(cl + pad, t, w - pad, b), caption_bold_.get(), theme.text_secondary);
        if (!badge) return;
        // .nw: 10px bold on the concept's orange, 15 tall, 4 radius.
        const std::wstring nw = l10n::Get(Sid::LayoutPanelNewBadge);
        // h6 is justify-content: space-between, so the badge sits at the row's right end.
        const float bw = Measure(nw, badge_.get()) + 8.0f * s;
        const D2D1_RECT_F br = D2D1::RectF(w - pad - bw, (t + b) * 0.5f - 7.5f * s, w - pad, (t + b) * 0.5f + 7.5f * s);
        // 玻璃模式：库的 lg::Badge（橙色实色玻璃），字由宿主画在玻璃之上。
        if (glass && painter_.Glass().Widget(GlassWidget::Badge, br, {}, LpHex(0xC25B00))) {
            text_at(nw, br, badge_.get(), LpHex(0xFFFFFF), DWRITE_TEXT_ALIGNMENT_CENTER);
            return;
        }
        fill(br, hc ? theme.accent : LpHex(0xC25B00), 4.0f * s);
        text_at(nw, br, badge_.get(), hc ? theme.accent_text : LpHex(0xFFFFFF), DWRITE_TEXT_ALIGNMENT_CENTER);
    };
    // Pack layouts lead the row under their own head (with 新); with none, the
    // row holds the user's saved layouts and 存当前, so it reads 我的布局.
    const bool pack_chips = std::any_of(state_.chips.begin(), state_.chips.end(),
                                        [](const LayoutPanelChip& chip) { return !chip.saved; });
    head(chips_head_y_, pack_chips ? Sid::LayoutPanelFromPacks : Sid::LayoutPanelMine, pack_chips);

    // .mchip: 28 tall pills, a 1 DIP ring; a pack layout leads with its
    // theme's dot, a saved one with the layout glyph; 存当前 in the accent.
    for (size_t i = 0; i < state_.chips.size() && i < chip_rc_.size(); ++i) {
        const auto& chip = state_.chips[i];
        const D2D1_RECT_F rc = chip_rc_[i];
        const bool hot = hover_.kind == HitKind::Chip && hover_.index == static_cast<int>(i);
        const float radius = (rc.bottom - rc.top) * 0.5f;
        if (glass) painter_.Glass().Widget(GlassWidget::Button, rc, {.hovered = hot, .selected = chip.selected});
        else {
            if (chip.selected || hot) fill(rc, chip.selected ? sel : theme.fill_hover, radius);
            inset_ring(rc, chip.selected ? LpAlpha(theme.accent, .38f) : track_edge, radius, line_w);
        }
        const float cy = (rc.top + rc.bottom) * 0.5f;
        const D2D1_COLOR_F fg = chip.selected ? accent_fg : hot ? theme.text : theme.text_secondary;
        float x = rc.left + 8.0f * s;
        if (chip.saved) {
            painter_.DrawGlyph(L"\xF5C5", D2D1::RectF(x, cy - 7.0f * s, x + 14.0f * s, cy + 7.0f * s), fg);
            x += 14.0f * s + 6.0f * s;
        } else {
            if (chip.has_dot) {
                brush_->SetColor(chip.dot);
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 4.0f * s, cy), 4.0f * s, 4.0f * s), brush_.get());
            }
            x += 8.0f * s + 6.0f * s;
        }
        text_at(chip.label, D2D1::RectF(x, rc.top, rc.right - 8.0f * s, rc.bottom),
                chip.selected ? seg_bold_.get() : seg_.get(), fg);
    }
    {
        const D2D1_RECT_F rc = save_rc_;
        const bool hot = hover_.kind == HitKind::SaveLayout;
        const float radius = (rc.bottom - rc.top) * 0.5f;
        if (glass) painter_.Glass().Widget(GlassWidget::Button, rc, {.hovered = hot});
        else {
            if (hot) fill(rc, theme.fill_hover, radius);
            inset_ring(rc, track_edge, radius, line_w);
        }
        const float cy = (rc.top + rc.bottom) * 0.5f;
        painter_.DrawGlyph(L"\xE710", D2D1::RectF(rc.left + 8.0f * s, cy - 7.0f * s, rc.left + 22.0f * s, cy + 7.0f * s), accent_fg);
        text_at(l10n::Get(Sid::LayoutPanelSaveCurrent), D2D1::RectF(rc.left + 28.0f * s, rc.top, rc.right - 8.0f * s, rc.bottom),
                seg_bold_.get(), accent_fg);
    }

    // 位置 rows: 13px label, the options in a 12px track.
    // 与「我的布局」同一种分组标题（左对齐的次级粗体小字），不再是居中的胶囊分隔线。
    head(position_head_y_, Sid::Location, false);
    for (const LayoutPanelSegment seg_row : kRowOrder) {
        const int r = static_cast<int>(seg_row);
        const float top = segment_y_[static_cast<size_t>(r)];
        const auto& rcs = segment_rc_[static_cast<size_t>(r)];
        text_at(l10n::Get(kSegmentLabels[r]), D2D1::RectF(cl + pad, top, rcs[0].left - 8.0f * s, top + kSegHeightDip * s),
                body_.get(), theme.text);
        const int n = kSegmentOptions[r];
        const std::wstring labels = SegmentLabels(kSegmentText[r], n, state_.disabled[static_cast<size_t>(r)]);
        const bool unified = DrawGlassSegments(painter_, rcs, n, state_.segments[static_cast<size_t>(r)], labels);
        if (!unified) painter_.DrawSegmentedTrack(D2D1::RectF(rcs[0].left, top, rcs[static_cast<size_t>(n - 1)].right, top + kSegHeightDip * s));
        for (int k = 0; k < n && !(unified && !labels.empty()); ++k) {
            fluent::SegmentedItemSpec item{};
            item.bounds = rcs[static_cast<size_t>(k)];
            const std::wstring text = l10n::Get(kSegmentText[r][k]);
            item.text = text;
            item.shared_track = true;
            item.text_format = seg_.get();
            item.selected_format = seg_bold_.get();
            item.neutral_selected = true;
            item.position = k == 0 ? fluent::SegmentPosition::First
                          : k == n - 1 ? fluent::SegmentPosition::Last : fluent::SegmentPosition::Middle;
            item.state.selected = state_.segments[static_cast<size_t>(r)] == k;
            item.state.enabled = (state_.disabled[static_cast<size_t>(r)] & (1u << k)) == 0;
            item.state.checked = item.state.selected;
            item.state.hovered = item.state.enabled && hover_.kind == HitKind::Segment && hover_.index == r && hover_.value == k;
            item.state.pressed = item.state.hovered && pressed_ == hover_;
            if (unified) {
                if (item.state.hovered && !item.state.selected)
                    painter_.Glass().Draw(GlassPart::Hover, item.bounds, item.state.pressed);
                painter_.DrawText(text, item.bounds, item.state.selected ? seg_bold_.get() : seg_.get(),
                    !item.state.enabled ? theme.text_disabled : item.state.selected ? theme.text : theme.text_secondary,
                    fluent::HorizontalAlignment::Center);
            } else painter_.DrawTrackSegment(item);
        }
    }

    // 隐藏的区块 (a theme pack's layout may hide 标签页 / 状态栏): + chips as
    // 存当前's, “点一下放回窗口” at the head's right.
    if (hidden_head_y_ >= 0.0f) {
        head(hidden_head_y_, Sid::UilSheetHidden, false);
        const float ht = hidden_head_y_ + 12.0f * s;
        text_at(l10n::Get(Sid::UilSheetHiddenHint), D2D1::RectF(cl + pad, ht, w - pad, ht + 16.0f * s), small_.get(),
                LpFade(theme.text_secondary, .75f), DWRITE_TEXT_ALIGNMENT_TRAILING);
        for (int i = 0; i < part_count_; ++i) {
            const D2D1_RECT_F rc = part_rc_[static_cast<size_t>(i)];
            const LayoutPart part = parts_[static_cast<size_t>(i)];
            const bool hot = hover_.kind == HitKind::Part && hover_.index == static_cast<int>(part);
            const float radius = (rc.bottom - rc.top) * 0.5f;
            if (hot) fill(rc, theme.fill_hover, radius);
            inset_ring(rc, track_edge, radius, line_w);
            const float cy = (rc.top + rc.bottom) * 0.5f;
            painter_.DrawGlyph(L"\xE710", D2D1::RectF(rc.left + 8.0f * s, cy - 7.0f * s, rc.left + 22.0f * s, cy + 7.0f * s),
                               accent_fg);
            text_at(l10n::Get(kPartNames[static_cast<int>(part)]),
                    D2D1::RectF(rc.left + 28.0f * s, rc.top, rc.right - 8.0f * s, rc.bottom), seg_.get(),
                    hot ? theme.text : theme.text_secondary);
        }
    }

    // .ffoot: a divider, then the two buttons (12.5px).
    {
        brush_->SetColor(theme.stroke_divider);
        dc->FillRectangle(D2D1::RectF(cl + line_w, footer_y_, w - line_w, footer_y_ + line_w), brush_.get());
        fluent::ButtonSpec more{};
        more.bounds = more_rc_;
        const std::wstring more_text = l10n::Get(Sid::LayoutPanelMoreSettings);
        more.text = more_text;
        more.text_format = lead_.get();
        more.quiet_text = true;
        more.state.hovered = hover_.kind == HitKind::MoreSettings;
        more.state.pressed = more.state.hovered && pressed_.kind == HitKind::MoreSettings;
        painter_.DrawButton(more);
        fluent::ButtonSpec edit{};
        edit.bounds = edit_rc_;
        const std::wstring edit_text = l10n::Get(Sid::UilEditLayoutBtn);
        edit.text = edit_text;
        edit.glyph = L"\xE8AC";
        edit.kind = fluent::ButtonKind::Primary;
        edit.text_format = lead_bold_.get();
        edit.state.hovered = hover_.kind == HitKind::Edit;
        edit.state.pressed = edit.state.hovered && pressed_.kind == HitKind::Edit;
        painter_.DrawButton(edit);
    }
    // Re-stroke the card border over the footer strip (DrawMenuSurface's stroke).
    if (!glass) painter_.StrokeRoundedRect(card_rc, card_radius, card_border);
    const HRESULT hr = dc->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
        compositor_.NotifyDeviceLost(hr);
    else
        compositor_.Present();
}

bool LayoutPanel::SaveSnapshot(const wchar_t* path) {
    if (!IsOpen()) return false;
    // Two frames: the flip-model swap chain then holds this frame in both
    // buffers, whichever one the snapshot reads.
    Render();
    Render();
    return compositor_.SaveSnapshot(path);
}

LayoutPanel::Hit LayoutPanel::HitTest(float x, float y) const {
    if (sheet_) return HitTestSheet(x, y);
    if (theme_) return HitTestTheme(x, y);
    if (state_.changed > 0 && InsideRect(restore_rc_, x, y)) return {HitKind::Restore, state_.mode, -1};
    for (int i = 0; i < 3; ++i)
        if (InsideRect(preset_rc_[static_cast<size_t>(i)], x, y)) return {HitKind::Preset, i, -1};
    for (size_t i = 0; i < chip_rc_.size() && i < state_.chips.size(); ++i)
        if (InsideRect(chip_rc_[i], x, y)) return {HitKind::Chip, static_cast<int>(i), -1};
    if (InsideRect(save_rc_, x, y)) return {HitKind::SaveLayout, -1, -1};
    for (const LayoutPanelSegment seg_row : kRowOrder)
        for (int k = 0, r = static_cast<int>(seg_row); k < kSegmentOptions[r]; ++k)
            if (InsideRect(segment_rc_[static_cast<size_t>(r)][static_cast<size_t>(k)], x, y))
                return (state_.disabled[static_cast<size_t>(r)] & (1u << k)) != 0 ? Hit{} : Hit{HitKind::Segment, r, k};
    for (int i = 0; i < part_count_; ++i)
        if (InsideRect(part_rc_[static_cast<size_t>(i)], x, y))
            return {HitKind::Part, static_cast<int>(parts_[static_cast<size_t>(i)]), -1};
    if (InsideRect(more_rc_, x, y)) return {HitKind::MoreSettings, -1, -1};
    if (InsideRect(edit_rc_, x, y)) return {HitKind::Edit, -1, -1};
    return {};
}

void LayoutPanel::OnClick(const Hit& hit) {
    switch (hit.kind) {
    case HitKind::Restore:
        if (callbacks_.on_restore_base) callbacks_.on_restore_base();
        else if (callbacks_.on_preset) callbacks_.on_preset(hit.index);
        break;
    case HitKind::Preset:
        if (callbacks_.on_preset) callbacks_.on_preset(hit.index);
        break;
    case HitKind::Chip:
        if (callbacks_.on_chip) callbacks_.on_chip(hit.index);
        break;
    case HitKind::ThemeTab:
        if (callbacks_.on_theme_tab) callbacks_.on_theme_tab(hit.index);
        break;
    case HitKind::ThemeCard:
        if (callbacks_.on_theme_card) callbacks_.on_theme_card(hit.index);
        break;
    case HitKind::Tune:
        if (callbacks_.on_tune) callbacks_.on_tune(hit.index, hit.value);
        break;
    case HitKind::Mix:
        if (callbacks_.on_mix) callbacks_.on_mix(hit.index, hit.value);
        break;
    case HitKind::Install: {
        auto fn = callbacks_.on_install;
        Hide();
        if (fn) fn();
        break;
    }
    case HitKind::SaveLayout:
        if (callbacks_.on_save_layout) callbacks_.on_save_layout();
        break;
    case HitKind::Toggle:
        if (callbacks_.on_toggle) callbacks_.on_toggle(static_cast<LayoutPanelToggle>(hit.index));
        break;
    case HitKind::Segment:
        if (callbacks_.on_segment) callbacks_.on_segment(static_cast<LayoutPanelSegment>(hit.index), hit.value);
        break;
    case HitKind::MoreSettings: {
        auto fn = callbacks_.on_more_settings;
        Hide();
        if (fn) fn();
        break;
    }
    case HitKind::Edit: {
        auto fn = callbacks_.on_edit;
        Hide();
        if (fn) fn();
        break;
    }
    case HitKind::Done:
        Hide();
        break;
    case HitKind::Part:
        if (callbacks_.on_restore) callbacks_.on_restore(static_cast<LayoutPart>(hit.index));
        break;
    case HitKind::Tool:
        if (callbacks_.on_pin_tool) callbacks_.on_pin_tool(hit.index);
        break;
    case HitKind::AllTools:
        if (callbacks_.on_all_tools) callbacks_.on_all_tools();
        break;
    case HitKind::Title:
        if (callbacks_.on_show_title) callbacks_.on_show_title(hit.index);
        break;
    case HitKind::Section:
        if (callbacks_.on_show_section) callbacks_.on_show_section(hit.index);
        break;
    case HitKind::Status:
        if (callbacks_.on_show_status) callbacks_.on_show_status(hit.index);
        break;
    case HitKind::ExportPack:
        if (callbacks_.on_export_pack) callbacks_.on_export_pack();
        break;
    case HitKind::Size:  // handled as a drag
        break;
    case HitKind::None:
        break;
    }
}

LRESULT CALLBACK LayoutPanel::WndProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    LayoutPanel* self = nullptr;
    if (message == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
        self = static_cast<LayoutPanel*>(cs->lpCreateParams);
        self->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<LayoutPanel*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->HandleMessage(message, wparam, lparam);
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT LayoutPanel::HandleMessage(UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_CREATE:
        scale_ = static_cast<float>(pulse::compat::WindowDpi(owner_ ? owner_ : hwnd_)) / 96.0f;
        if (!compositor_.Init(hwnd_)) return -1;
        compositor_.SetSyncInterval(0);
        compositor_.RecreateTextFormats(scale_);
        painter_.SetCompositor(&compositor_);
        painter_.SetScale(scale_);
        RecreateFormats();
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wparam) == WA_INACTIVE && !sheet_) Hide();
        return 0;
    case WM_MOUSEACTIVATE:
        return sheet_ ? MA_NOACTIVATE : MA_ACTIVATE;
    case WM_MOUSEWHEEL:
        if (sheet_) {
            scroll_ = (std::max)(0.0f, scroll_ - static_cast<float>(GET_WHEEL_DELTA_WPARAM(wparam)) / WHEEL_DELTA * 48.0f * scale_);
            Layout();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        break;
    case WM_SIZE:
        if (wparam != SIZE_MINIMIZED && sheet_) {
            if (compositor_.Dc()) compositor_.Resize(LOWORD(lparam), HIWORD(lparam));
            if (IsWindowVisible(hwnd_) && !IsIconic(hwnd_) && !rendering_) {
                RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
            }
        }
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd_, &ps);
        Render();
        EndPaint(hwnd_, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (drag_size_ != kNoDrag) {
            const int v = SizeValueAt(drag_size_, static_cast<float>(GET_X_LPARAM(lparam)));
            if (v != drag_value_) {
                drag_value_ = v;
                SizeChanged(drag_size_, v, false);
            }
            return 0;
        }
        if (!tracking_leave_) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
            tracking_leave_ = TrackMouseEvent(&tme) != FALSE;
        }
        const Hit hit = HitTest(static_cast<float>(GET_X_LPARAM(lparam)), static_cast<float>(GET_Y_LPARAM(lparam)));
        if (!(hit == hover_)) {
            const bool preset_changed = hit.kind == HitKind::Preset || hover_.kind == HitKind::Preset;
            hover_ = hit;
            if (preset_changed) StepHover(true);
            else InvalidateRect(hwnd_, nullptr, FALSE);
        }
        SetCursor(LoadCursorW(nullptr, hit.kind == HitKind::None ? IDC_ARROW : IDC_HAND));
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lparam) == HTCLIENT) return TRUE;  // WM_MOUSEMOVE picks the cursor
        break;
    case WM_MOUSELEAVE:
        tracking_leave_ = false;
        if (hover_.kind != HitKind::None) {
            const bool preset = hover_.kind == HitKind::Preset;
            hover_ = Hit{};
            if (preset) StepHover(true);
            else InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return 0;
    case WM_TIMER:
        if (wparam == kGlassOpenTimer) {
            if (glass_open_deadline_) TryShowPrepared();
            else KillTimer(hwnd_, kGlassOpenTimer);
            return 0;
        }
        if (wparam == kHoverTimer) {
            StepHover(false);
            return 0;
        }
        break;
    case WM_NCHITTEST: {
        if (glass_open_deadline_ && !glass_open_ready_) return HTTRANSPARENT;
        // The shadow border is click-through (to the owner below, which then
        // takes the activation and closes the panel).
        if (margin_ <= 0) break;
        POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        ScreenToClient(hwnd_, &pt);
        const D2D1_RECT_F card = CardRect();
        if (!InsideRect(card, static_cast<float>(pt.x), static_cast<float>(pt.y))) return HTTRANSPARENT;
        return HTCLIENT;
    }
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        pressed_ = HitTest(static_cast<float>(GET_X_LPARAM(lparam)), static_cast<float>(GET_Y_LPARAM(lparam)));
        if (pressed_.kind == HitKind::Size) {
            // 尺寸 slider: live while dragging, saved on release.
            drag_size_ = pressed_.index;
            drag_value_ = pressed_.value;
            SizeChanged(drag_size_, drag_value_, false);
        }
        SetCapture(hwnd_);
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP: {
        const Hit pressed = pressed_;
        pressed_ = Hit{};
        if (drag_size_ != kNoDrag) {
            EndSizeDrag();
            if (GetCapture() == hwnd_) ReleaseCapture();
            if (IsOpen()) InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (GetCapture() == hwnd_) ReleaseCapture();
        const Hit hit = HitTest(static_cast<float>(GET_X_LPARAM(lparam)), static_cast<float>(GET_Y_LPARAM(lparam)));
        if (pressed.kind != HitKind::None && hit == pressed) OnClick(hit);
        if (IsOpen()) InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }
    case WM_KEYDOWN:
        if (wparam == VK_ESCAPE) {
            Hide();
            return 0;
        }
        break;
    case WM_SYSKEYDOWN: {
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (wparam == L'L' && !shift && !ctrl) {  // Alt+L again closes it
            Hide();
            return 0;
        }
        if (!theme_ && shift && !ctrl && wparam >= L'1' && wparam <= L'3') {
            if (callbacks_.on_preset) callbacks_.on_preset(static_cast<int>(wparam - L'1'));
            return 0;
        }
        if (wparam == VK_F4) {
            Hide();
            return 0;
        }
        break;
    }
    case WM_SYSCHAR:
        return 0;  // no beep for the Alt keys above
    case WM_CAPTURECHANGED:
        if (drag_size_ != kNoDrag) EndSizeDrag();  // capture lost mid-drag
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd_, message, wparam, lparam);
}

// 编辑布局 sheet: header, the scrolling body (位置 / 尺寸 / 显示 / 隐藏的区块),
// the footer. Called inside Render's BeginDraw, after the card surface.
void LayoutPanel::RenderSheet(ID2D1DeviceContext* dc, const Theme& theme,
                              const std::function<void(std::wstring_view, const D2D1_RECT_F&, IDWriteTextFormat*,
                                                       const D2D1_COLOR_F&, DWRITE_TEXT_ALIGNMENT)>& text_at) {
    const bool hc = HighContrastOn();
    const float s = scale_;
    const D2D1_RECT_F card = CardRect();
    const float pad = kPadDip * s;
    const float left = card.left + pad, right = card.right - pad;
    const float line_w = (std::max)(1.0f, std::floor(s));
    const auto lead = DWRITE_TEXT_ALIGNMENT_LEADING;
    const bool ink_dark = frame_optical_ ? frame_ink_dark_ : dark_;
    const D2D1_COLOR_F track = hc ? theme.bg : (ink_dark ? LpHex(0xFFFFFF, .059f) : LpHex(0x000000, .035f));
    const D2D1_COLOR_F track_edge = hc ? theme.text : theme.stroke_card;
    const D2D1_COLOR_F sel = hc ? theme.fill_selected : LpAlpha(theme.accent, ink_dark ? .20f : .11f);
    const D2D1_COLOR_F accent_fg = hc ? theme.accent_text : ink_dark ? LpMix(theme.accent, LpHex(0xFFFFFF), .7f) : theme.accent;
    auto fill = [&](const D2D1_RECT_F& r, D2D1_COLOR_F col, float radius) {
        brush_->SetColor(col);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush_.get());
    };
    auto inset_ring = [&](const D2D1_RECT_F& r, D2D1_COLOR_F col, float radius, float width) {
        brush_->SetColor(col);
        const float k = width / 2;
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + k, r.top + k, r.right - k, r.bottom - k),
                                                   radius - k, radius - k), brush_.get(), width);
    };
    const int mode = std::clamp(state_.mode, 0, 2);
    const std::wstring mode_name = l10n::Get(kModeNames[mode]);

    // Header: the 界面 glyph, 编辑布局, and what it is based on.
    {
        const float top = card.top + 14.0f * s;
        painter_.DrawGlyph(L"\xF5C5", D2D1::RectF(left, top + 1.0f * s, left + 18.0f * s, top + 19.0f * s), accent_fg);
        text_at(l10n::Get(Sid::UilEditLayout), D2D1::RectF(left + 26.0f * s, top, right, top + 20.0f * s), title_.get(),
                theme.text, lead);
        std::wstring sub = mode_name;
        if (state_.changed > 0) {
            sub = l10n::Get(Sid::LayoutPanelCustom) + L" " + l10n::Get(Sid::LayoutPanelBasedOn);
            if (const size_t p = sub.find(L"{mode}"); p != std::wstring::npos) sub.replace(p, 6, mode_name);
            if (const size_t p = sub.find(L"{n}"); p != std::wstring::npos) sub.replace(p, 3, std::to_wstring(state_.changed));
        }
        text_at(sub, D2D1::RectF(left + 26.0f * s, top + 22.0f * s, right, top + 40.0f * s), caption_.get(),
                theme.text_secondary, lead);
        brush_->SetColor(theme.stroke_divider);
        dc->FillRectangle(D2D1::RectF(card.left + line_w, body_rc_.top - line_w, card.right - line_w, body_rc_.top), brush_.get());
    }

    dc->PushAxisAlignedClip(body_rc_, D2D1_ANTIALIAS_MODE_ALIASED);
    text_at(l10n::Get(Sid::UilSheetHint), D2D1::RectF(left, sheet_hint_y_, right, sheet_hint_y_ + 18.0f * s), caption_.get(),
            LpFade(theme.text_secondary, .85f), lead);
    // Section titles (v5 .esheet h6), with a hint at the right for 隐藏的区块.
    static constexpr Sid kSections[8] = {Sid::Location,     Sid::UilSecSize,  Sid::LayoutPanelShow, Sid::UilSheetHidden,
                                         Sid::UilSheetTools, Sid::UilSecTitle, Sid::LayoutTglStatus, Sid::UilSheetSections};
    for (int i = 0; i < 8; ++i) {
        const float top = sheet_section_y_[static_cast<size_t>(i)] + 14.0f * s;
        text_at(l10n::Get(kSections[i]), D2D1::RectF(left, top, right, top + 16.0f * s), caption_bold_.get(),
                theme.text_secondary, lead);
        if (i == 3 && part_count_ > 0)
            text_at(l10n::Get(Sid::UilSheetHiddenHint), D2D1::RectF(left, top, right, top + 16.0f * s), small_.get(),
                    LpFade(theme.text_secondary, .75f), DWRITE_TEXT_ALIGNMENT_TRAILING);
        // Commands inline (the two bands) or collapsed: there is no command row,
        // so say where the buttons go instead of promising they appear now.
        const int commands = state_.segments[static_cast<size_t>(LayoutPanelSegment::Commands)];
        if (i == 4)
            text_at(l10n::Get(state_.spare_tools.empty() ? Sid::UilSheetToolsNone
                              : commands >= 2 ? Sid::UilSheetToolsInline : Sid::UilSheetToolsHint),
                    D2D1::RectF(left, top, right, top + 16.0f * s), small_.get(), LpFade(theme.text_secondary, .75f),
                    DWRITE_TEXT_ALIGNMENT_TRAILING);
        if (i == 5 && !state_.spare_titles.empty())
            text_at(l10n::Get(Sid::UilSheetTitlesHint), D2D1::RectF(left, top, right, top + 16.0f * s), small_.get(),
                    LpFade(theme.text_secondary, .75f), DWRITE_TEXT_ALIGNMENT_TRAILING);
        if (i == 6 && !state_.spare_status.empty())
            text_at(l10n::Get(Sid::UilSheetStatusHint), D2D1::RectF(left, top, right, top + 16.0f * s), small_.get(),
                    LpFade(theme.text_secondary, .75f), DWRITE_TEXT_ALIGNMENT_TRAILING);
        if (i == 7 && !state_.spare_sections.empty())
            text_at(l10n::Get(Sid::UilSheetSectionsHint), D2D1::RectF(left, top, right, top + 16.0f * s), small_.get(),
                    LpFade(theme.text_secondary, .75f), DWRITE_TEXT_ALIGNMENT_TRAILING);
    }
    // 位置 rows.
    for (const LayoutPanelSegment row : kSheetRows) {
        const int r = static_cast<int>(row);
        const float top = segment_y_[static_cast<size_t>(r)];
        const auto& rcs = segment_rc_[static_cast<size_t>(r)];
        if (painter_.GlassWorkspace()) {
            text_at(l10n::Get(kSegmentLabels[r]), D2D1::RectF(left+4*s, top-22*s, right, top-2*s), seg_bold_.get(),
                    theme.text, lead);
        } else {
            text_at(l10n::Get(kSegmentLabels[r]), D2D1::RectF(left, top, rcs[0].left - 8.0f * s, top + 26.0f * s), body_.get(),
                    theme.text, lead);
        }
        const int n = kSegmentOptions[r];
        const std::wstring labels = SegmentLabels(kSegmentText[r], n, state_.disabled[static_cast<size_t>(r)]);
        const bool unified = DrawGlassSegments(painter_, rcs, n, state_.segments[static_cast<size_t>(r)], labels);
        if (!unified) painter_.DrawSegmentedTrack(D2D1::RectF(rcs[0].left, top, rcs[static_cast<size_t>(n - 1)].right, top + 26.0f * s));
        for (int k = 0; k < n && !(unified && !labels.empty()); ++k) {
            fluent::SegmentedItemSpec item{};
            item.bounds = rcs[static_cast<size_t>(k)];
            const std::wstring text = l10n::Get(kSegmentText[r][k]);
            item.text = text;
            item.shared_track = true;
            item.text_format = seg_.get();
            item.selected_format = seg_bold_.get();
            item.neutral_selected = true;
            item.position = k == 0 ? fluent::SegmentPosition::First
                          : k == n - 1 ? fluent::SegmentPosition::Last : fluent::SegmentPosition::Middle;
            item.state.selected = state_.segments[static_cast<size_t>(r)] == k;
            item.state.enabled = (state_.disabled[static_cast<size_t>(r)] & (1u << k)) == 0;
            item.state.checked = item.state.selected;
            item.state.hovered = item.state.enabled && hover_.kind == HitKind::Segment && hover_.index == r && hover_.value == k;
            item.state.pressed = item.state.hovered && pressed_ == hover_;
            if (unified) {
                if (item.state.hovered && !item.state.selected)
                    painter_.Glass().Draw(GlassPart::Hover, item.bounds, item.state.pressed);
                painter_.DrawText(text, item.bounds, item.state.selected ? seg_bold_.get() : seg_.get(),
                    !item.state.enabled ? theme.text_disabled : item.state.selected ? theme.text : theme.text_secondary,
                    fluent::HorizontalAlignment::Center);
            } else painter_.DrawTrackSegment(item);
        }
    }
    // 尺寸 sliders: accent fill up to the thumb, the value (or 自动) at the right.
    for (int k = 0; k < kUiMetricCount; ++k) {
        const D2D1_RECT_F g = size_rc_[static_cast<size_t>(k)];
        const float top = g.top - 26.0f * s;
        const int stored = state_.sizes[static_cast<size_t>(k)];
        const int value = drag_size_ == k ? drag_value_ : stored;
        const bool automatic = k == 2 && value <= 0;
        text_at(l10n::Get(kSizeNames[k]), D2D1::RectF(left, top, right - 70.0f * s, top + 20.0f * s), body_.get(), theme.text, lead);
        // 圆角 reads as what it adds (标准 at 0), the others as their size.
        const std::wstring shown = automatic ? std::wstring(l10n::Get(Sid::TextRenderAuto))
                                 : k == 3 && value <= 0 ? std::wstring(l10n::Get(Sid::LayoutSegStandard))
                                 : (k == 3 ? L"+" : L"") + std::to_wstring(value) + L" px";
        text_at(shown, D2D1::RectF(right - 90.0f * s, top, right, top + 20.0f * s), caption_.get(), theme.text_secondary,
                DWRITE_TEXT_ALIGNMENT_TRAILING);
        const int lo = kUiMetricMin[k], hi = kUiMetricMax[k];
        const float t = std::clamp(static_cast<float>((automatic ? lo : value) - lo) / static_cast<float>((std::max)(1, hi - lo)), 0.0f, 1.0f);
        if (painter_.GlassWorkspace() && painter_.Glass().Widget(GlassWidget::Slider,
            D2D1::RectF(g.left - 10.56f*s, g.top, g.right + 10.56f*s, g.bottom),
            {.hovered = hover_.kind == HitKind::Size && hover_.index == k, .pressed = drag_size_ == k},
            theme.accent, t)) continue;
        const float cy = (g.top + g.bottom) * 0.5f, th = 4.0f * s;
        const float x = g.left + (g.right - g.left) * t;
        fill(D2D1::RectF(g.left, cy - th / 2, g.right, cy + th / 2), LpAlpha(theme.text, hc ? 0.6f : 0.16f), th / 2);
        if (x > g.left) fill(D2D1::RectF(g.left, cy - th / 2, x, cy + th / 2), theme.accent, th / 2);
        const bool hot = (hover_.kind == HitKind::Size && hover_.index == k) || drag_size_ == k;
        brush_->SetColor(hc ? theme.bg : LpHex(ink_dark ? 0x454545 : 0xFFFFFF));
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, cy), 9.0f * s, 9.0f * s), brush_.get());
        brush_->SetColor(track_edge);
        dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x, cy), 9.0f * s, 9.0f * s), brush_.get(), line_w);
        brush_->SetColor(theme.accent);
        const float inner = (drag_size_ == k ? 4.0f : hot ? 6.0f : 5.0f) * s;
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, cy), inner, inner), brush_.get());
    }
    // 显示 tiles (as the flyout).
    for (int i = 0; i < kLayoutPanelToggleCount; ++i) {
        const D2D1_RECT_F rc = toggle_rc_[static_cast<size_t>(i)];
        const bool on = state_.toggles[static_cast<size_t>(i)];
        const bool hot = hover_.kind == HitKind::Toggle && hover_.index == i;
        const float radius = 9.0f * s;
        if (painter_.GlassWorkspace()) {
            painter_.Glass().Widget(GlassWidget::Sheet, rc, {});
            if (on || hot) fill(rc, on ? sel : theme.fill_hover, 21*s);
        } else {
            fill(rc, on ? sel : hot ? theme.fill_hover : track, radius);
            inset_ring(rc, on ? LpAlpha(theme.accent, .35f) : track_edge, radius, line_w);
        }
        const D2D1_COLOR_F fg = on ? accent_fg : hot ? theme.text : theme.text_secondary;
        const float cx = (rc.left + rc.right) / 2;
        const float gy = rc.top + 12.0f * s;
        painter_.DrawGlyph(kToggles[i].glyph, D2D1::RectF(cx - 10.0f * s, gy, cx + 10.0f * s, gy + 20.0f * s), fg);
        text_at(l10n::Get(kToggles[i].label), D2D1::RectF(rc.left + 2.0f * s, gy + 24.0f * s, rc.right - 2.0f * s, gy + 40.0f * s),
                small_.get(), fg, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    // 隐藏的区块: + chips, or a quiet line when everything is shown.
    if (part_count_ == 0) {
        const float top = sheet_section_y_[3] + kSectionDip * s;
        text_at(l10n::Get(Sid::UilSheetHiddenNone), D2D1::RectF(left, top, right, top + kSheetPartDip * s), caption_.get(),
                LpFade(theme.text_secondary, .75f), lead);
    }
    for (int i = 0; i < part_count_; ++i) {
        const D2D1_RECT_F rc = part_rc_[static_cast<size_t>(i)];
        const bool hot = hover_.kind == HitKind::Part && hover_.index == static_cast<int>(parts_[static_cast<size_t>(i)]);
        const float radius = (rc.bottom - rc.top) / 2;
        fill(rc, hot ? sel : track, radius);
        inset_ring(rc, hot ? LpAlpha(theme.accent, .45f) : track_edge, radius, line_w);
        const D2D1_COLOR_F fg = hot ? accent_fg : theme.text;
        painter_.DrawGlyph(L"\xE710", D2D1::RectF(rc.left + 10.0f * s, rc.top + 8.0f * s, rc.left + 22.0f * s, rc.bottom - 8.0f * s), fg);
        text_at(l10n::Get(kPartNames[static_cast<int>(parts_[static_cast<size_t>(i)])]),
                D2D1::RectF(rc.left + 28.0f * s, rc.top, rc.right - 8.0f * s, rc.bottom), caption_.get(), fg, lead);
    }
    // 命令按钮: each command's own glyph; 自定义… with the More dots, quieter.
    const auto tool_chip = [&](const D2D1_RECT_F& rc, std::wstring_view glyph, std::wstring_view label, bool hot, bool quiet) {
        const float radius = (rc.bottom - rc.top) / 2;
        fill(rc, hot ? sel : quiet ? LpAlpha(track, 0.0f) : track, radius);
        inset_ring(rc, hot ? LpAlpha(theme.accent, .45f) : track_edge, radius, line_w);
        const D2D1_COLOR_F fg = hot ? accent_fg : quiet ? theme.text_secondary : theme.text;
        painter_.DrawGlyph(std::wstring(glyph).c_str(),
                           D2D1::RectF(rc.left + 9.0f * s, rc.top + 6.0f * s, rc.left + 25.0f * s, rc.bottom - 6.0f * s), fg);
        text_at(label, D2D1::RectF(rc.left + 30.0f * s, rc.top, rc.right - 8.0f * s, rc.bottom), caption_.get(), fg, lead);
    };
    for (size_t i = 0; i < state_.spare_tools.size() && i < tool_rc_.size(); ++i)
        tool_chip(tool_rc_[i], state_.spare_tools[i].glyph, state_.spare_tools[i].label,
                  hover_.kind == HitKind::Tool && hover_.index == state_.spare_tools[i].id, false);
    tool_chip(all_tools_rc_, L"\xE712", l10n::Get(Sid::UilTbcOpen), hover_.kind == HitKind::AllTools, true);
    // 标题栏按钮: chips with the title bar's own glyphs, or a quiet line.
    if (state_.spare_titles.empty()) {
        const float top = sheet_section_y_[5] + kSectionDip * s;
        text_at(l10n::Get(Sid::UilSheetTitlesNone), D2D1::RectF(left, top, right, top + kSheetPartDip * s), caption_.get(),
                LpFade(theme.text_secondary, .75f), lead);
    }
    for (size_t i = 0; i < state_.spare_titles.size() && i < title_rc_.size(); ++i)
        tool_chip(title_rc_[i], state_.spare_titles[i].glyph, state_.spare_titles[i].label,
                  hover_.kind == HitKind::Title && hover_.index == state_.spare_titles[i].id, false);
    // 状态栏: chips with a glyph each, or a quiet line.
    if (state_.spare_status.empty()) {
        const float top = sheet_section_y_[6] + kSectionDip * s;
        text_at(l10n::Get(Sid::UilSheetStatusNone), D2D1::RectF(left, top, right, top + kSheetPartDip * s),
                caption_.get(), LpFade(theme.text_secondary, .75f), lead);
    }
    for (size_t i = 0; i < state_.spare_status.size() && i < status_rc_.size(); ++i)
        tool_chip(status_rc_[i], state_.spare_status[i].glyph, state_.spare_status[i].label,
                  hover_.kind == HitKind::Status && hover_.index == state_.spare_status[i].id, false);
    // 侧边栏分组: chips with each group's glyph, or a quiet line.
    if (state_.spare_sections.empty()) {
        const float top = sheet_section_y_[7] + kSectionDip * s;
        text_at(l10n::Get(Sid::UilSheetSectionsNone), D2D1::RectF(left, top, right, top + kSheetPartDip * s),
                caption_.get(), LpFade(theme.text_secondary, .75f), lead);
    }
    for (size_t i = 0; i < state_.spare_sections.size() && i < section_rc_.size(); ++i)
        tool_chip(section_rc_[i], state_.spare_sections[i].glyph, state_.spare_sections[i].label,
                  hover_.kind == HitKind::Section && hover_.index == state_.spare_sections[i].id, false);
    dc->PopAxisAlignedClip();
    // A thin scroll thumb when the body is taller than the sheet.
    const float view_h = body_rc_.bottom - body_rc_.top;
    if (content_h_ > view_h + 1.0f) {
        const float thumb_h = (std::max)(24.0f * s, view_h * view_h / content_h_);
        const float thumb_y = body_rc_.top + (view_h - thumb_h) * (scroll_ / (std::max)(1.0f, content_h_ - view_h));
        fill(D2D1::RectF(card.right - 6.0f * s, thumb_y + 2.0f * s, card.right - 3.0f * s, thumb_y + thumb_h - 2.0f * s),
             LpFade(theme.text_secondary, .45f), 1.5f * s);
    }

    // Footer strip (as the flyout's): 恢复 and 完成.
    {
        const float in = line_w;
        const float card_radius = (margin_ > 0 && !HighContrastOn() ? (std::max)(theme.radius_flyout, 22.0f) : theme.radius_flyout) * s;
        const D2D1_RECT_F strip = D2D1::RectF(card.left + in, footer_y_, card.right - in, card.bottom - in);
        brush_->SetColor(frame_optical_ ? (ink_dark ? LpHex(0xFFFFFF, 0.06f) : LpHex(0x000000, 0.04f)) : theme.surface_sheet);
        dc->FillRoundedRectangle(D2D1::RoundedRect(strip, card_radius - in, card_radius - in), brush_.get());
        dc->FillRectangle(D2D1::RectF(strip.left, strip.top, strip.right, strip.top + card_radius), brush_.get());
        brush_->SetColor(theme.stroke_divider);
        dc->FillRectangle(D2D1::RectF(card.left + in, footer_y_, card.right - in, footer_y_ + line_w), brush_.get());
        if (state_.changed > 0) {
            fluent::ButtonSpec restore{};
            restore.bounds = restore_rc_;
            const std::wstring restore_text = l10n::Get(Sid::LayoutPanelRestore);
            restore.text = restore_text;
            restore.text_format = lead_.get();
            restore.quiet_text = true;
            restore.state.hovered = hover_.kind == HitKind::Restore;
            restore.state.pressed = restore.state.hovered && pressed_.kind == HitKind::Restore;
            painter_.DrawButton(restore);
        }
        if (export_rc_.right > export_rc_.left) {
            fluent::ButtonSpec pack{};
            pack.bounds = export_rc_;
            const std::wstring pack_text = l10n::Get(Sid::UilExportPack);
            pack.text = pack_text;
            pack.text_format = lead_.get();
            pack.quiet_text = true;
            pack.state.hovered = hover_.kind == HitKind::ExportPack;
            pack.state.pressed = pack.state.hovered && pressed_.kind == HitKind::ExportPack;
            painter_.DrawButton(pack);
        }
        fluent::ButtonSpec done{};
        done.bounds = done_rc_;
        const std::wstring done_text = l10n::Get(Sid::ToolbarDone);
        done.text = done_text;
        done.text_format = lead_bold_.get();
        done.kind = fluent::ButtonKind::Primary;
        done.state.hovered = hover_.kind == HitKind::Done;
        done.state.pressed = done.state.hovered && pressed_.kind == HitKind::Done;
        painter_.DrawButton(done);
    }
}

LayoutPanel::Hit LayoutPanel::HitTestSheet(float x, float y) const {
    if (InsideRect(done_rc_, x, y)) return {HitKind::Done, -1, -1};
    if (state_.changed > 0 && InsideRect(restore_rc_, x, y)) return {HitKind::Restore, state_.mode, -1};
    if (export_rc_.right > export_rc_.left && InsideRect(export_rc_, x, y)) return {HitKind::ExportPack, -1, -1};
    if (!InsideRect(body_rc_, x, y)) return {};
    for (const LayoutPanelSegment row : kSheetRows) {
        const int r = static_cast<int>(row);
        for (int k = 0; k < kSegmentOptions[r]; ++k)
            if (InsideRect(segment_rc_[static_cast<size_t>(r)][static_cast<size_t>(k)], x, y))
                return (state_.disabled[static_cast<size_t>(r)] & (1u << k)) != 0 ? Hit{} : Hit{HitKind::Segment, r, k};
    }
    const float s = scale_;
    for (int k = 0; k < kUiMetricCount; ++k) {
        const D2D1_RECT_F& g = size_rc_[static_cast<size_t>(k)];
        if (InsideRect(D2D1::RectF(g.left - 10.0f * s, g.top - 6.0f * s, g.right + 10.0f * s, g.bottom + 6.0f * s), x, y))
            return {HitKind::Size, k, SizeValueAt(k, x)};
    }
    for (int i = 0; i < kLayoutPanelToggleCount; ++i)
        if (InsideRect(toggle_rc_[static_cast<size_t>(i)], x, y)) return {HitKind::Toggle, i, -1};
    for (int i = 0; i < part_count_; ++i)
        if (InsideRect(part_rc_[static_cast<size_t>(i)], x, y))
            return {HitKind::Part, static_cast<int>(parts_[static_cast<size_t>(i)]), -1};
    for (size_t i = 0; i < state_.spare_tools.size() && i < tool_rc_.size(); ++i)
        if (InsideRect(tool_rc_[i], x, y)) return {HitKind::Tool, state_.spare_tools[i].id, -1};
    if (InsideRect(all_tools_rc_, x, y)) return {HitKind::AllTools, -1, -1};
    for (size_t i = 0; i < state_.spare_titles.size() && i < title_rc_.size(); ++i)
        if (InsideRect(title_rc_[i], x, y)) return {HitKind::Title, state_.spare_titles[i].id, -1};
    for (size_t i = 0; i < state_.spare_status.size() && i < status_rc_.size(); ++i)
        if (InsideRect(status_rc_[i], x, y)) return {HitKind::Status, state_.spare_status[i].id, -1};
    for (size_t i = 0; i < state_.spare_sections.size() && i < section_rc_.size(); ++i)
        if (InsideRect(section_rc_[i], x, y)) return {HitKind::Section, state_.spare_sections[i].id, -1};
    return {};
}

}  // namespace pulse::ui