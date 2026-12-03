// dock_app_drawer.cpp - Flagship Android-style Dock Applications Drawer inside DesktopOverlayController:
// responsive 4-6 column grid, horizontal scrollable category pills, inline category create/rename bar,
// right-edge A-Z quick-jump rail with press-and-drag floating letter bubble, async icon upload budget
// (<= 12/frame, LRU 256), full keyboard navigation, and 3 native Fluent right-click context menus.
#include "host/overlays/dock_app_drawer.h"
#include "host/overlays/desktop_overlays.h"
#include "host/render/wallpaper_backdrop.h"

#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <unordered_set>

namespace pulse::desktop::overlays {
namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT kMsgAppDrawerIconsReady = WM_APP + 74;

constexpr float kPadX = 16.0f;
constexpr float kHeaderH = 56.0f;
constexpr float kCatBarH = 38.0f;
constexpr float kInlineBarH = 42.0f;
constexpr float kFooterH = 28.0f;
constexpr float kRailW = 22.0f;
constexpr float kRailGap = 8.0f;
constexpr float kGridGapX = 6.0f;
constexpr float kGridGapY = 6.0f;
constexpr float kCellH = 94.0f;
constexpr float kSectionHeaderH = 28.0f;
constexpr float kSectionGapY = 8.0f;

int64_t NowUtcSeconds() noexcept {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::seconds>(now).count();
}

D2D1_COLOR_F ArgbToColorF(uint32_t argb, float alpha_mul = 1.0f) noexcept {
    const float a = static_cast<float>((argb >> 24) & 0xFFu) / 255.0f;
    const float r = static_cast<float>((argb >> 16) & 0xFFu) / 255.0f;
    const float g = static_cast<float>((argb >> 8) & 0xFFu) / 255.0f;
    const float b = static_cast<float>(argb & 0xFFu) / 255.0f;
    return D2D1::ColorF(r, g, b, std::clamp(a * alpha_mul, 0.0f, 1.0f));
}

float RelativeLuminance(uint32_t argb) noexcept {
    const float r = static_cast<float>((argb >> 16) & 0xFFu) / 255.0f;
    const float g = static_cast<float>((argb >> 8) & 0xFFu) / 255.0f;
    const float b = static_cast<float>(argb & 0xFFu) / 255.0f;
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

uint32_t ScaleColorRgb(uint32_t argb, float factor) noexcept {
    const uint32_t a = (argb >> 24) & 0xFFu;
    const uint32_t r = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(((argb >> 16) & 0xFFu) * factor)), 0, 255));
    const uint32_t g = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(((argb >> 8) & 0xFFu) * factor)), 0, 255));
    const uint32_t b = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround((argb & 0xFFu) * factor)), 0, 255));
    return (a << 24) | (r << 16) | (g << 8) | b;
}

uint32_t BlendTowardWhite(uint32_t argb, float t) noexcept {
    const uint32_t a = (argb >> 24) & 0xFFu;
    auto mix = [&](uint32_t c) -> uint32_t {
        return static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(c + (255.0f - static_cast<float>(c)) * t)), 0, 255));
    };
    return (a << 24) | (mix((argb >> 16) & 0xFFu) << 16) | (mix((argb >> 8) & 0xFFu) << 8) | mix(argb & 0xFFu);
}

uint32_t AccentSolidFill(uint32_t accent_argb, bool dark_mode) noexcept {
    const uint32_t solid = 0xFF000000u | (accent_argb & 0x00FFFFFFu);
    if (!dark_mode && RelativeLuminance(solid) > 0.56f) {
        return ScaleColorRgb(solid, 0.72f);
    }
    return solid;
}

uint32_t AccentTextOnFill(uint32_t fill_argb) noexcept {
    return RelativeLuminance(fill_argb) > 0.48f ? 0xFF09131Fu : 0xFFFFFFFFu;
}

uint32_t AccentReadableText(uint32_t accent_argb, bool dark_mode) noexcept {
    const uint32_t solid = 0xFF000000u | (accent_argb & 0x00FFFFFFu);
    const float lum = RelativeLuminance(solid);
    if (dark_mode) {
        return lum < 0.45f ? BlendTowardWhite(solid, 0.35f) : solid;
    }
    return lum > 0.36f ? ScaleColorRgb(solid, 0.62f) : solid;
}

bool PtInRectF(const D2D1_RECT_F& rc, float x, float y) noexcept {
    return x >= rc.left && x < rc.right && y >= rc.top && y < rc.bottom;
}

D2D1_RECT_F SnapRect(const D2D1_RECT_F& rc) noexcept {
    return D2D1::RectF(std::round(rc.left), std::round(rc.top), std::round(rc.right), std::round(rc.bottom));
}

void StrokeCrispRR(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc, float radius,
                   ID2D1Brush* brush, float width = 1.0f) noexcept {
    if (!dc || !brush) return;
    const float half = width * 0.5f;
    const D2D1_RECT_F s = SnapRect(rc);
    const D2D1_RECT_F inset = D2D1::RectF(s.left + half, s.top + half, s.right - half, s.bottom - half);
    if (inset.right <= inset.left || inset.bottom <= inset.top) return;
    const float r = std::max(0.0f, radius - half);
    dc->DrawRoundedRectangle(D2D1::RoundedRect(inset, r, r), brush, width);
}

std::wstring TrimWhitespace(std::wstring_view sv) {
    size_t start = 0;
    while (start < sv.size() && std::iswspace(sv[start])) ++start;
    size_t end = sv.size();
    while (end > start && std::iswspace(sv[end - 1])) --end;
    return std::wstring(sv.substr(start, end - start));
}

std::wstring FirstDisplayChar(std::wstring_view s) {
    for (wchar_t ch : s) {
        if (ch <= 0x0020 || ch == 0x00A0 || ch == 0xFEFF || ch == 0x3000) continue;
        if ((ch >= 0x200B && ch <= 0x200F) || (ch >= 0x202A && ch <= 0x202E)) continue;
        if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - L'a' + L'A');
        return std::wstring(1, ch);
    }
    return L"A";
}

float EstimateTextWidthDip(std::wstring_view text, float font_size) noexcept {
    float w = 0.0f;
    for (wchar_t ch : text) {
        if (ch >= 0x2E80) w += font_size * 1.02f;
        else if (ch >= L'A' && ch <= L'Z') w += font_size * 0.66f;
        else if (ch == L' ' || ch == L'i' || ch == L'l' || ch == L'1') w += font_size * 0.36f;
        else w += font_size * 0.56f;
    }
    return w;
}

float MeasureLabelWidth(std::wstring_view text, float fallback_font_size,
                        IDWriteFactory* dwrite, IDWriteTextFormat* fmt) {
    if (text.empty()) return 0.0f;
    if (dwrite && fmt) {
        ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(dwrite->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), fmt,
                                               400.0f, 32.0f, &layout)) && layout) {
            DWRITE_TEXT_METRICS m{};
            if (SUCCEEDED(layout->GetMetrics(&m))) {
                return std::ceil(m.widthIncludingTrailingWhitespace);
            }
        }
    }
    return std::ceil(EstimateTextWidthDip(text, fallback_font_size));
}

std::pair<uint32_t, uint32_t> FallbackBadgeGradient(const model::AppDrawerItem& item) noexcept {
    if (item.category_id == model::kAppCatSocial)  return {0xFF10B981u, 0xFF047857u};
    if (item.category_id == model::kAppCatDev)     return {0xFF6366F1u, 0xFF4338CAu};
    if (item.category_id == model::kAppCatBrowser) return {0xFF0EA5E9u, 0xFF0369A1u};
    if (item.category_id == model::kAppCatMedia)   return {0xFFF43F5Eu, 0xFFBE123Cu};
    if (item.category_id == model::kAppCatOffice)  return {0xFF3B82F6u, 0xFF1D4ED8u};
    if (item.category_id == model::kAppCatDesign)  return {0xFFA855F7u, 0xFF7E22CEu};
    if (item.category_id == model::kAppCatGames)   return {0xFFF59E0Bu, 0xFFB45309u};
    if (item.category_id == model::kAppCatSystem)  return {0xFF64748Bu, 0xFF334155u};

    static constexpr std::pair<uint32_t, uint32_t> kPalette[6] = {
        {0xFF14B8A6u, 0xFF0F766Eu},
        {0xFFEC4899u, 0xFFBE185Du},
        {0xFF8B5CF6u, 0xFF6D28D9u},
        {0xFF06B6D4u, 0xFF0E7490u},
        {0xFFF97316u, 0xFFC2410Cu},
        {0xFF22C55Eu, 0xFF15803Du},
    };
    uint32_t h = 2166136261u;
    for (wchar_t ch : item.raw.app_id) {
        h ^= static_cast<uint32_t>(ch);
        h *= 16777619u;
    }
    return kPalette[h % 6u];
}

void DrawFallbackSquircleIcon(ID2D1DeviceContext* dc, const D2D1_RECT_F& icon_rc,
                              const model::AppDrawerItem& item, IDWriteTextFormat* fmt_initial,
                              float opacity) {
    const float inset = 1.0f;
    const D2D1_RECT_F rc = D2D1::RectF(icon_rc.left + inset, icon_rc.top + inset,
                                       icon_rc.right - inset, icon_rc.bottom - inset);
    const float rad = 11.0f;
    const auto [top_col, bot_col] = FallbackBadgeGradient(item);

    D2D1_GRADIENT_STOP stops[2] = {
        {0.0f, ArgbToColorF(top_col, opacity)},
        {1.0f, ArgbToColorF(bot_col, opacity)},
    };
    ComPtr<ID2D1GradientStopCollection> stop_col;
    ComPtr<ID2D1LinearGradientBrush> grad;
    if (SUCCEEDED(dc->CreateGradientStopCollection(stops, 2, &stop_col)) && stop_col &&
        SUCCEEDED(dc->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(D2D1::Point2F(rc.left, rc.top), D2D1::Point2F(rc.right, rc.bottom)),
            stop_col.Get(), &grad)) && grad) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(rc, rad, rad), grad.Get());
    } else {
        ComPtr<ID2D1SolidColorBrush> solid;
        if (SUCCEEDED(dc->CreateSolidColorBrush(ArgbToColorF(top_col, opacity), &solid)) && solid) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(rc, rad, rad), solid.Get());
        }
    }

    // Subtle top specular highlight & crisp hairline border for tactile depth
    ComPtr<ID2D1SolidColorBrush> rim;
    if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f * opacity), &rim)) && rim) {
        StrokeCrispRR(dc, rc, rad, rim.Get(), 1.0f);
    }

    if (fmt_initial) {
        const std::wstring ch = FirstDisplayChar(item.raw.display_name);
        ComPtr<ID2D1SolidColorBrush> fg;
        if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f * opacity), &fg)) && fg) {
            dc->DrawText(ch.c_str(), static_cast<UINT32>(ch.size()), fmt_initial, rc, fg.Get(),
                         D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
    }
}

wchar_t SectionGlyphFor(const model::AppDrawerCatalog& catalog, const model::AppDrawerSection& sec) {
    if (sec.id == "pinned") return L'\xE735';
    if (sec.id.starts_with("cat:")) {
        if (auto cat = catalog.FindCategory(sec.id.substr(4))) {
            return cat->glyph;
        }
        return L'\xE8EC';
    }
    return 0;
}

bool SaveWicBitmapToPng(IWICImagingFactory* wic, IWICBitmapSource* source, UINT w, UINT h, const wchar_t* path) {
    if (!wic || !source || !path || !*path) return false;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(wic->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromFilename(path, GENERIC_WRITE)) ||
        FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) ||
        FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(&frame, nullptr)) ||
        FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(w, h))) {
        return false;
    }
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    frame->SetPixelFormat(&pf);
    return SUCCEEDED(frame->WriteSource(source, nullptr)) &&
           SUCCEEDED(frame->Commit()) &&
           SUCCEEDED(enc->Commit());
}

} // namespace

// ---------------------------------------------------------------------------
// Pure Testable Native Fluent Context Menu Builders
// ---------------------------------------------------------------------------

std::vector<ui::FluentMenuItem> BuildAppDrawerItemMenu(
    const model::AppDrawerItem& item,
    const model::AppDrawerCatalog& catalog,
    bool is_pinned_to_dock,
    std::vector<std::string>& out_move_cat_ids) {
    out_move_cat_ids.clear();
    std::vector<ui::FluentMenuItem> items;
    items.reserve(10);

    const bool has_local_target = !item.raw.target_path.empty();
    const bool has_location = has_local_target || !item.raw.shortcut_path.empty();
    const bool can_run_admin = !item.raw.is_uwp && has_local_target;
    const bool can_properties = !item.raw.is_uwp && has_location;
    const bool has_copy_path = has_local_target || !item.raw.launch_uri.empty();

    auto mk = [](int cmd, std::wstring text, const wchar_t* glyph, bool enabled = true, bool sep = false) {
        ui::FluentMenuItem it;
        it.command = cmd;
        it.text = std::move(text);
        if (glyph && *glyph) it.glyph = glyph;
        it.enabled = enabled;
        it.separator_after = sep;
        return it;
    };

    // 1. Open
    items.push_back(mk(kAppCmdOpen, L"打开", L"\xE8A7", true, false));
    // 2. Run as administrator
    items.push_back(mk(kAppCmdRunAdmin, L"以管理员身份运行", L"\xE7EF", can_run_admin, false));
    // 3. Open file location
    items.push_back(mk(kAppCmdOpenLocation, L"打开文件所在位置", L"\xE8B7", has_location, true));

    // 4. Pin/Unpin to drawer top
    items.push_back(mk(kAppCmdTogglePinDrawer,
                       item.pinned ? L"取消置顶" : L"置顶到抽屉顶部",
                       item.pinned ? L"\xE77A" : L"\xE718", true, false));
    // 5. Pin/Unpin to Dock
    items.push_back(mk(kAppCmdTogglePinDock,
                       is_pinned_to_dock ? L"从 Dock 取消固定" : L"固定到 Dock 栏",
                       is_pinned_to_dock ? L"\xE77A" : L"\xE840", true, false));

    // 6. Move to category submenu (all 9 built-in + custom categories + Reset Auto + New Category)
    {
        ui::FluentMenuItem move_sub;
        move_sub.text = L"移动到分类";
        move_sub.glyph = L"\xE8DE";
        move_sub.enabled = true;

        const auto all_cats = catalog.Categories(/*include_empty_builtin=*/true);
        move_sub.children.reserve(all_cats.size() + 2);
        for (const auto& cat : all_cats) {
            const int idx = static_cast<int>(out_move_cat_ids.size());
            out_move_cat_ids.push_back(cat.id);
            ui::FluentMenuItem c;
            c.command = kAppCmdMoveCatBase + idx;
            c.text = cat.name;
            if (cat.glyph != 0) c.glyph.assign(1, cat.glyph);
            c.radio_group = true;
            c.radio = (item.category_id == cat.id);
            c.enabled = true;
            move_sub.children.push_back(std::move(c));
        }
        if (!move_sub.children.empty()) {
            move_sub.children.back().separator_after = true;
        }
        move_sub.children.push_back(
            mk(kAppCmdResetAutoCat, L"恢复自动分类", L"\xE777", item.has_manual_category, false));
        move_sub.children.push_back(
            mk(kAppCmdMoveToNewCat, L"新建分类…", L"\xE710", true, false));
        items.push_back(std::move(move_sub));
    }

    // 7. Hide / Unhide
    items.push_back(mk(kAppCmdToggleHide,
                       item.hidden ? L"取消隐藏" : L"隐藏此应用",
                       item.hidden ? L"\xE890" : L"\xED1A", true, true));

    // 8. Copy path
    items.push_back(mk(kAppCmdCopyPath, L"复制路径", L"\xE8C8", has_copy_path, false));
    // 9. Properties
    items.push_back(mk(kAppCmdProperties, L"属性", L"\xE946", can_properties, false));

    return items;
}

std::vector<ui::FluentMenuItem> BuildAppDrawerCategoryMenu(std::string_view category_id) {
    std::vector<ui::FluentMenuItem> items;
    const bool is_custom = model::IsCustomAppDrawerCategory(category_id);
    if (is_custom) {
        ui::FluentMenuItem ren;
        ren.command = kAppCmdRenameCat;
        ren.text = L"重命名分类…";
        ren.glyph = L"\xE8AC";
        items.push_back(std::move(ren));

        ui::FluentMenuItem del;
        del.command = kAppCmdDeleteCat;
        del.text = L"删除分类";
        del.glyph = L"\xE74D";
        del.separator_after = true;
        items.push_back(std::move(del));
    }
    ui::FluentMenuItem create;
    create.command = kAppCmdNewCat;
    create.text = L"新建分类…";
    create.glyph = L"\xE710";
    items.push_back(std::move(create));
    return items;
}

std::vector<ui::FluentMenuItem> BuildAppDrawerSortMenu(model::AppDrawerSortMode current_sort) {
    static constexpr model::AppDrawerSortMode kModes[5] = {
        model::AppDrawerSortMode::Smart,
        model::AppDrawerSortMode::NameAsc,
        model::AppDrawerSortMode::NameDesc,
        model::AppDrawerSortMode::RecentUsed,
        model::AppDrawerSortMode::RecentInstalled,
    };
    std::vector<ui::FluentMenuItem> out;
    out.reserve(5);
    for (int i = 0; i < 5; ++i) {
        ui::FluentMenuItem it;
        it.command = kAppCmdSortBase + i;
        it.text = std::wstring(model::AppDrawerSortModeLabel(kModes[i]));
        it.radio_group = true;
        it.radio = (current_sort == kModes[i]);
        out.push_back(std::move(it));
    }
    return out;
}

std::vector<ui::FluentMenuItem> BuildAppDrawerEmptyMenu(const model::AppDrawerState& state,
                                                        size_t hidden_count) {
    std::vector<ui::FluentMenuItem> items;
    items.reserve(6);

    // Sort submenu
    {
        ui::FluentMenuItem sort_sub;
        sort_sub.text = L"排序方式";
        sort_sub.glyph = L"\xE8CB";
        sort_sub.children = BuildAppDrawerSortMenu(state.sort_mode);
        items.push_back(std::move(sort_sub));
    }

    // View mode submenu
    {
        static constexpr model::AppDrawerViewMode kViews[3] = {
            model::AppDrawerViewMode::CategoryTabs,
            model::AppDrawerViewMode::GroupedByCat,
            model::AppDrawerViewMode::GroupedByAlpha,
        };
        ui::FluentMenuItem view_sub;
        view_sub.text = L"分组视图";
        view_sub.glyph = L"\xE8A9";
        for (int i = 0; i < 3; ++i) {
            ui::FluentMenuItem c;
            c.command = kAppCmdViewBase + i;
            c.text = std::wstring(model::AppDrawerViewModeLabel(kViews[i]));
            c.radio_group = true;
            c.radio = (state.view_mode == kViews[i]);
            view_sub.children.push_back(std::move(c));
        }
        items.push_back(std::move(view_sub));
    }

    // New category
    {
        ui::FluentMenuItem create;
        create.command = kAppCmdNewCat;
        create.text = L"新建分类…";
        create.glyph = L"\xE710";
        items.push_back(std::move(create));
    }

    // Show hidden toggle
    {
        ui::FluentMenuItem hid;
        hid.command = kAppCmdToggleShowHidden;
        hid.text = L"显示隐藏的应用 (" + std::to_wstring(hidden_count) + L")";
        hid.glyph = L"\xED1A";
        hid.toggle = true;
        hid.checked = state.show_hidden;
        hid.separator_after = true;
        items.push_back(std::move(hid));
    }

    // Refresh
    {
        ui::FluentMenuItem ref;
        ref.command = kAppCmdRefresh;
        ref.text = L"刷新应用列表";
        ref.glyph = L"\xE72C";
        items.push_back(std::move(ref));
    }

    // Reset default categories
    {
        ui::FluentMenuItem rst;
        rst.command = kAppCmdResetCategories;
        rst.text = L"恢复默认分类";
        rst.glyph = L"\xE777";
        items.push_back(std::move(rst));
    }

    return items;
}

std::vector<ui::FluentMenuItem> BuildAppDrawerViewManageMenu(const model::AppDrawerState& state,
                                                             size_t hidden_count) {
    static constexpr model::AppDrawerViewMode kViews[3] = {
        model::AppDrawerViewMode::CategoryTabs,
        model::AppDrawerViewMode::GroupedByCat,
        model::AppDrawerViewMode::GroupedByAlpha,
    };
    std::vector<ui::FluentMenuItem> items;
    items.reserve(7);
    for (int i = 0; i < 3; ++i) {
        ui::FluentMenuItem v;
        v.command = kAppCmdViewBase + i;
        v.text = std::wstring(model::AppDrawerViewModeLabel(kViews[i]));
        v.radio_group = true;
        v.radio = (state.view_mode == kViews[i]);
        v.separator_after = (i == 2);
        items.push_back(std::move(v));
    }
    {
        ui::FluentMenuItem hid;
        hid.command = kAppCmdToggleShowHidden;
        hid.text = L"显示隐藏的应用 (" + std::to_wstring(hidden_count) + L")";
        hid.glyph = L"\xED1A";
        hid.toggle = true;
        hid.checked = state.show_hidden;
        hid.separator_after = true;
        items.push_back(std::move(hid));
    }
    {
        ui::FluentMenuItem create;
        create.command = kAppCmdNewCat;
        create.text = L"新建分类…";
        create.glyph = L"\xE710";
        items.push_back(std::move(create));
    }
    {
        ui::FluentMenuItem ref;
        ref.command = kAppCmdRefresh;
        ref.text = L"刷新应用列表";
        ref.glyph = L"\xE72C";
        items.push_back(std::move(ref));
    }
    {
        ui::FluentMenuItem rst;
        rst.command = kAppCmdResetCategories;
        rst.text = L"恢复默认分类";
        rst.glyph = L"\xE777";
        items.push_back(std::move(rst));
    }
    return items;
}

// ---------------------------------------------------------------------------
// Responsive Geometry & Deterministic Layout Engine
// ---------------------------------------------------------------------------

void ComputeAppDrawerDimensions(const RECT& work_area, int& out_w, int& out_h) noexcept {
    const int avail_w = std::max(360, static_cast<int>(work_area.right - work_area.left));
    const int avail_h = std::max(320, static_cast<int>(work_area.bottom - work_area.top));
    const int max_w = std::max(460, avail_w - 32);
    const int min_w = std::min(480, max_w);
    const int max_h = std::max(360, std::min(580, avail_h - 96));
    const int min_h = std::min(360, max_h);
    out_w = std::clamp(700, min_w, max_w);
    out_h = std::clamp(560, min_h, max_h);
}

void AnchorDockAppDrawer(const RECT& work_area, const RECT& anchor_screen_rc,
                         uint8_t dock_position, int w, int h,
                         int& out_x, int& out_y) noexcept {
    const int wa_l = static_cast<int>(work_area.left) + 12;
    const int wa_t = static_cast<int>(work_area.top) + 12;
    const int wa_r = static_cast<int>(work_area.right) - 12;
    const int wa_b = static_cast<int>(work_area.bottom) - 12;
    const int acx = (static_cast<int>(anchor_screen_rc.left) + static_cast<int>(anchor_screen_rc.right)) / 2;
    const int acy = (static_cast<int>(anchor_screen_rc.top) + static_cast<int>(anchor_screen_rc.bottom)) / 2;
    if (dock_position == 1) {
        out_x = static_cast<int>(anchor_screen_rc.right) + 14;
        out_y = acy - h / 2;
    } else if (dock_position == 2) {
        out_x = static_cast<int>(anchor_screen_rc.left) - w - 14;
        out_y = acy - h / 2;
    } else {
        out_x = acx - w / 2;
        out_y = static_cast<int>(anchor_screen_rc.top) - h - 14;
    }
    out_x = std::clamp(out_x, wa_l, std::max(wa_l, wa_r - w));
    out_y = std::clamp(out_y, wa_t, std::max(wa_t, wa_b - h));
}

int AppDrawerLayout::HitTestItem(float card_x, float card_y, float scroll_y) const noexcept {
    if (!PtInRectF(grid_viewport, card_x, card_y)) return -1;
    const float cy = (card_y - grid_viewport.top) + scroll_y;
    for (const auto& box : items) {
        if (card_x >= box.content_x && card_x < box.content_x + box.w &&
            cy >= box.content_y && cy < box.content_y + box.h) {
            return static_cast<int>(box.item_idx);
        }
    }
    return -1;
}

int AppDrawerLayout::HitTestCategoryPill(float card_x, float card_y) const noexcept {
    if (!PtInRectF(cat_pills_clip_rect, card_x, card_y)) return -1;
    for (size_t i = 0; i < category_pills.size(); ++i) {
        if (PtInRectF(category_pills[i].rect, card_x, card_y)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

wchar_t AppDrawerLayout::HitTestRailKey(float card_x, float card_y, bool clamp_y) const noexcept {
    if (!show_rail || rail_slots.empty()) return 0;
    if (!clamp_y && !PtInRectF(rail_rect, card_x, card_y)) return 0;
    const float y = std::clamp(card_y, rail_rect.top, rail_rect.bottom - 0.1f);
    for (const auto& sl : rail_slots) {
        if (y >= sl.rect.top && y < sl.rect.bottom) return sl.key;
    }
    return rail_slots.back().key;
}

bool AppDrawerLayout::ResolveRailJumpScrollY(wchar_t key, const model::AppDrawerQueryResult& query,
                                             float& out_scroll_y, wchar_t& out_resolved_key) const noexcept {
    if (key == 0 || query.items.empty()) return false;

    auto find_exact = [&](wchar_t target) -> std::optional<float> {
        for (const auto& sec : sections) {
            if (sec.alpha_key == target) {
                return std::clamp(sec.content_y, 0.0f, max_scroll_y);
            }
        }
        // Fallback for non-alpha sections: first item matching alpha_bucket (or pinned for ★)
        for (const auto& box : items) {
            if (box.item_idx >= query.items.size()) continue;
            const auto& it = query.items[box.item_idx];
            if ((target == model::kAppAlphaPinned && it.pinned) ||
                (target != model::kAppAlphaPinned && it.alpha_bucket == target)) {
                return std::clamp(std::max(0.0f, box.content_y - 4.0f), 0.0f, max_scroll_y);
            }
        }
        return std::nullopt;
    };

    if (auto exact = find_exact(key)) {
        out_scroll_y = *exact;
        out_resolved_key = key;
        return true;
    }

    // Nearest enabled slot in the rail so scrubbing smoothly tracks through sparse letters.
    int target_idx = -1;
    for (size_t i = 0; i < rail_slots.size(); ++i) {
        if (rail_slots[i].key == key) {
            target_idx = static_cast<int>(i);
            break;
        }
    }
    if (target_idx < 0) return false;
    int best_dist = 999;
    wchar_t best_key = 0;
    for (size_t i = 0; i < rail_slots.size(); ++i) {
        if (!rail_slots[i].enabled) continue;
        const int d = std::abs(static_cast<int>(i) - target_idx);
        if (d < best_dist) {
            best_dist = d;
            best_key = rail_slots[i].key;
        }
    }
    if (best_key != 0) {
        if (auto nearest = find_exact(best_key)) {
            out_scroll_y = *nearest;
            out_resolved_key = best_key;
            return true;
        }
    }
    return false;
}

wchar_t AppDrawerLayout::ActiveAlphaKeyAtScroll(float scroll_y,
                                                const model::AppDrawerQueryResult& query) const noexcept {
    if (!show_rail || query.items.empty()) return 0;
    const float probe_y = scroll_y + 10.0f;
    wchar_t last_sec_key = 0;
    for (const auto& sec : sections) {
        if (sec.alpha_key != 0) {
            if (sec.content_y <= probe_y) {
                last_sec_key = sec.alpha_key;
            } else {
                break;
            }
        }
    }
    if (last_sec_key != 0) return last_sec_key;
    for (const auto& box : items) {
        if (box.content_y + box.h >= probe_y && box.item_idx < query.items.size()) {
            const auto& it = query.items[box.item_idx];
            return it.pinned ? model::kAppAlphaPinned : it.alpha_bucket;
        }
    }
    return 0;
}

AppDrawerLayout ComputeAppDrawerLayout(const model::AppDrawerCatalog& catalog,
                                       const model::AppDrawerQueryResult& query,
                                       const AppDrawerLayoutInput& input,
                                       IDWriteFactory* dwrite,
                                       IDWriteTextFormat* pill_fmt) {
    AppDrawerLayout lo;
    lo.card_w = std::max(440, input.card_w);
    lo.card_h = std::max(340, input.card_h);
    const float w = static_cast<float>(lo.card_w);
    const float h = static_cast<float>(lo.card_h);
    const auto& state = catalog.State();

    // 1. Header controls (y = 11..45, height 34 DIP, pill radius 17 DIP)
    const float ctrl_top = 11.0f;
    const float ctrl_bot = 45.0f;
    lo.compact_header = (lo.card_w < 540);

    const float view_w = lo.compact_header ? 46.0f : 78.0f;
    const std::wstring sort_lbl(model::AppDrawerSortModeLabel(state.sort_mode));
    const float sort_text_w = MeasureLabelWidth(sort_lbl, 12.0f, dwrite, pill_fmt);
    const float sort_max_w = lo.compact_header ? 118.0f : 142.0f;
    const float sort_w = std::clamp(std::ceil(sort_text_w) + 52.0f, 96.0f, sort_max_w);

    lo.view_btn_rect = D2D1::RectF(w - kPadX - view_w, ctrl_top, w - kPadX, ctrl_bot);
    lo.sort_btn_rect = D2D1::RectF(lo.view_btn_rect.left - 8.0f - sort_w, ctrl_top,
                                   lo.view_btn_rect.left - 8.0f, ctrl_bot);
    lo.search_rect = D2D1::RectF(kPadX, ctrl_top, std::max(kPadX + 140.0f, lo.sort_btn_rect.left - 8.0f), ctrl_bot);

    const bool has_query = !input.search_query.empty();
    if (has_query) {
        const float cx = lo.search_rect.right - 17.0f;
        const float cy = (ctrl_top + ctrl_bot) * 0.5f;
        lo.search_clear_rect = D2D1::RectF(cx - 11.0f, cy - 11.0f, cx + 11.0f, cy + 11.0f);
    }
    lo.search_edit_rect = D2D1::RectF(
        lo.search_rect.left + 34.0f, ctrl_top + 4.0f,
        lo.search_rect.right - (has_query ? 32.0f : 12.0f), ctrl_bot - 4.0f);

    // 2. Category Pill Strip / Grouped Mode Summary Bar (y = 56..94)
    const float pill_top = 60.0f;
    const float pill_bot = 88.0f;
    if (state.view_mode == model::AppDrawerViewMode::CategoryTabs) {
        const float add_w = 30.0f;
        lo.cat_add_btn_rect = D2D1::RectF(w - kPadX - add_w, pill_top, w - kPadX, pill_bot);
        lo.cat_bar_rect = D2D1::RectF(kPadX, kHeaderH, lo.cat_add_btn_rect.left - 8.0f, kHeaderH + kCatBarH);

        struct PillSpec {
            std::string id;
            std::wstring label;
            wchar_t glyph;
            size_t count;
            bool custom;
        };
        std::vector<PillSpec> specs;
        specs.push_back({std::string(model::kAppCatAll), L"全部", L'\xE71D',
                         catalog.CategoryCount(model::kAppCatAll, state.show_hidden), false});
        if (catalog.PinnedCount() > 0) {
            specs.push_back({std::string(model::kAppCatPinned), L"已固定", L'\xE735',
                             catalog.PinnedCount(), false});
        }
        const auto cats = catalog.Categories(/*include_empty_builtin=*/false);
        for (const auto& c : cats) {
            specs.push_back({c.id, c.name, c.glyph,
                             catalog.CategoryCount(c.id, state.show_hidden), !c.builtin});
        }

        // Compute total strip width first to know whether scroll arrows are needed.
        float total_w = 0.0f;
        std::vector<float> pill_widths;
        pill_widths.reserve(specs.size());
        for (size_t i = 0; i < specs.size(); ++i) {
            const float lbl_w = MeasureLabelWidth(specs[i].label, 12.0f, dwrite, pill_fmt);
            const std::wstring cnt_s = specs[i].count > 0 ? std::to_wstring(specs[i].count) : std::wstring{};
            const float cnt_w = cnt_s.empty() ? 0.0f : (MeasureLabelWidth(cnt_s, 10.0f, dwrite, nullptr) + 12.0f);
            const float pw = std::round(10.0f + 16.0f + 5.0f + lbl_w + (cnt_w > 0.0f ? (5.0f + cnt_w) : 0.0f) + 10.0f);
            pill_widths.push_back(pw);
            total_w += pw + (i + 1 < specs.size() ? 6.0f : 0.0f);
        }
        lo.cat_content_w = total_w;
        const float full_strip_w = std::max(1.0f, lo.cat_bar_rect.right - lo.cat_bar_rect.left);
        const bool overflows = (total_w > full_strip_w + 1.0f);

        // Reserve dedicated non-overlapping scroll chevron slots outside the clipped pill viewport when overflowing.
        const float arrow_w = 24.0f;
        const float arrow_gap = 4.0f;
        float clip_l = lo.cat_bar_rect.left;
        float clip_r = lo.cat_bar_rect.right;
        if (overflows) {
            const float provisional_max = std::max(0.0f, total_w - std::max(1.0f, full_strip_w - (arrow_w + arrow_gap)));
            const bool need_left = (input.cat_scroll_x > 1.0f);
            const bool need_right = (input.cat_scroll_x < provisional_max - 1.0f);
            if (need_left) {
                lo.cat_can_scroll_left = true;
                lo.cat_left_arrow_rect = D2D1::RectF(lo.cat_bar_rect.left, pill_top, lo.cat_bar_rect.left + arrow_w, pill_bot);
                clip_l = lo.cat_left_arrow_rect.right + arrow_gap;
            }
            if (need_right) {
                lo.cat_can_scroll_right = true;
                lo.cat_right_arrow_rect = D2D1::RectF(lo.cat_bar_rect.right - arrow_w, pill_top, lo.cat_bar_rect.right, pill_bot);
                clip_r = lo.cat_right_arrow_rect.left - arrow_gap;
            }
        }
        lo.cat_pills_clip_rect = D2D1::RectF(clip_l, kHeaderH, std::max(clip_l + 40.0f, clip_r), kHeaderH + kCatBarH);
        const float visible_strip_w = std::max(1.0f, lo.cat_pills_clip_rect.right - lo.cat_pills_clip_rect.left);
        lo.cat_max_scroll_x = std::max(0.0f, total_w - visible_strip_w);
        const float scroll_x = std::clamp(input.cat_scroll_x, 0.0f, lo.cat_max_scroll_x);

        const bool search_active = !input.search_query.empty();
        float x = lo.cat_pills_clip_rect.left - scroll_x;
        lo.category_pills.reserve(specs.size());
        for (size_t i = 0; i < specs.size(); ++i) {
            AppDrawerCategoryPillBox pb;
            pb.id = specs[i].id;
            pb.label = specs[i].label;
            pb.glyph = specs[i].glyph;
            pb.count = specs[i].count;
            pb.custom = specs[i].custom;
            pb.active = !search_active && (pb.id == input.active_category);
            pb.rect = D2D1::RectF(x, pill_top, x + pill_widths[i], pill_bot);
            lo.category_pills.push_back(std::move(pb));
            x += pill_widths[i] + 6.0f;
        }
    } else {
        const float add_w = 88.0f;
        lo.cat_add_btn_rect = D2D1::RectF(w - kPadX - add_w, pill_top + 1.0f, w - kPadX, pill_bot - 1.0f);
        lo.cat_bar_rect = D2D1::RectF(kPadX, kHeaderH, lo.cat_add_btn_rect.left - 8.0f, kHeaderH + kCatBarH);
        lo.cat_pills_clip_rect = lo.cat_bar_rect;
    }

    // 3. Optional Inline Category Editor Bar (y = 94..138 when open)
    lo.inline_editor_open = input.inline_editor_open;
    float body_top = kHeaderH + kCatBarH;
    if (lo.inline_editor_open) {
        lo.inline_bar_rect = D2D1::RectF(kPadX, body_top + 4.0f, w - kPadX, body_top + kInlineBarH - 2.0f);
        const float btn_h = 26.0f;
        const float btn_y0 = std::round((lo.inline_bar_rect.top + lo.inline_bar_rect.bottom - btn_h) * 0.5f);
        const float btn_y1 = btn_y0 + btn_h;
        lo.inline_cancel_rect = D2D1::RectF(lo.inline_bar_rect.right - 6.0f - 54.0f, btn_y0,
                                            lo.inline_bar_rect.right - 6.0f, btn_y1);
        lo.inline_ok_rect = D2D1::RectF(lo.inline_cancel_rect.left - 6.0f - 54.0f, btn_y0,
                                        lo.inline_cancel_rect.left - 6.0f, btn_y1);
        lo.inline_edit_rect = D2D1::RectF(lo.inline_bar_rect.left + 88.0f, btn_y0,
                                          std::max(lo.inline_bar_rect.left + 160.0f, lo.inline_ok_rect.left - 8.0f),
                                          btn_y1);
        body_top += kInlineBarH + 4.0f;
    }

    lo.divider_y = body_top;
    const float footer_top = h - kFooterH;
    lo.footer_rect = D2D1::RectF(kPadX, footer_top, w - kPadX, h);

    // 4. Right-edge Android A-Z Quick-Jump Index Rail (strictly honors query.active_alpha_keys)
    std::unordered_set<wchar_t> enabled_keys;
    for (wchar_t k : query.active_alpha_keys) {
        enabled_keys.insert(k);
    }
    const bool has_pinned_bucket = enabled_keys.contains(model::kAppAlphaPinned);
    lo.show_rail = !query.items.empty() && !enabled_keys.empty();
    if (lo.show_rail) {
        lo.rail_rect = D2D1::RectF(w - 8.0f - kRailW, body_top + 8.0f, w - 8.0f, footer_top - 8.0f);
        std::vector<wchar_t> rail_chars;
        rail_chars.reserve(28);
        if (has_pinned_bucket) rail_chars.push_back(model::kAppAlphaPinned);
        for (wchar_t ch = L'A'; ch <= L'Z'; ++ch) rail_chars.push_back(ch);
        rail_chars.push_back(L'#');

        const float rail_h = std::max(1.0f, lo.rail_rect.bottom - lo.rail_rect.top);
        const float slot_h = rail_h / static_cast<float>(rail_chars.size());
        lo.rail_slots.reserve(rail_chars.size());
        for (size_t i = 0; i < rail_chars.size(); ++i) {
            AppDrawerRailSlot sl;
            sl.key = rail_chars[i];
            sl.enabled = enabled_keys.contains(sl.key);
            sl.rect = D2D1::RectF(lo.rail_rect.left, lo.rail_rect.top + slot_h * static_cast<float>(i),
                                  lo.rail_rect.right, lo.rail_rect.top + slot_h * static_cast<float>(i + 1));
            lo.rail_slots.push_back(sl);
        }
    }

    // 5. Responsive App Grid Viewport & Content Layout
    const float grid_left = kPadX;
    const float grid_right = lo.show_rail ? (lo.rail_rect.left - kRailGap) : (w - kPadX);
    lo.grid_viewport = D2D1::RectF(grid_left, body_top + 4.0f, std::max(grid_left + 200.0f, grid_right), footer_top - 4.0f);

    const float avail_grid_w = std::max(200.0f, (lo.grid_viewport.right - lo.grid_viewport.left) - 6.0f);
    lo.grid_cols = std::clamp(static_cast<int>(std::floor((avail_grid_w + kGridGapX) / 102.0f)), 4, 6);
    lo.cell_w = std::floor((avail_grid_w - kGridGapX * static_cast<float>(lo.grid_cols - 1)) /
                           static_cast<float>(lo.grid_cols));
    lo.cell_h = kCellH;

    float cy = 4.0f;
    const bool multi_section = query.sections.size() > 1;
    lo.sections.reserve(query.sections.size());
    lo.items.reserve(query.items.size());
    for (size_t si = 0; si < query.sections.size(); ++si) {
        const auto& sec = query.sections[si];
        const bool show_hdr = multi_section || (sec.id != "all" && !sec.title.empty());

        AppDrawerSectionBox sb;
        sb.section_idx = si;
        sb.id = sec.id;
        sb.title = sec.title;
        sb.alpha_key = sec.alpha_key;
        sb.glyph = SectionGlyphFor(catalog, sec);
        sb.count = sec.item_indices.size();
        sb.content_y = cy;
        sb.height = show_hdr ? kSectionHeaderH : 0.0f;
        sb.visible_header = show_hdr;
        lo.sections.push_back(std::move(sb));

        if (show_hdr) {
            cy += kSectionHeaderH + 4.0f;
        }

        const size_t n = sec.item_indices.size();
        const int rows = static_cast<int>((n + static_cast<size_t>(lo.grid_cols) - 1u) /
                                          static_cast<size_t>(lo.grid_cols));
        for (size_t k = 0; k < n; ++k) {
            const int r = static_cast<int>(k) / lo.grid_cols;
            const int c = static_cast<int>(k) % lo.grid_cols;
            AppDrawerItemBox ib;
            ib.item_idx = sec.item_indices[k];
            ib.section_idx = si;
            ib.row_in_section = r;
            ib.col = c;
            ib.content_x = lo.grid_viewport.left + static_cast<float>(c) * (lo.cell_w + kGridGapX);
            ib.content_y = cy + static_cast<float>(r) * (lo.cell_h + kGridGapY);
            ib.w = lo.cell_w;
            ib.h = lo.cell_h;
            lo.items.push_back(ib);
        }
        if (rows > 0) {
            cy += static_cast<float>(rows) * lo.cell_h + static_cast<float>(rows - 1) * kGridGapY;
        }
        if (si + 1 < query.sections.size()) {
            cy += kSectionGapY;
        }
    }
    cy += 8.0f;

    lo.content_h = cy;
    const float vp_h = std::max(1.0f, lo.grid_viewport.bottom - lo.grid_viewport.top);
    lo.max_scroll_y = std::max(0.0f, lo.content_h - vp_h);

    // 6. Active rail highlight & floating 44x44 DIP letter bubble
    if (lo.show_rail) {
        const wchar_t active_k = input.active_bubble_key != 0
                                     ? input.active_bubble_key
                                     : (input.hovered_rail_key != 0
                                            ? input.hovered_rail_key
                                            : lo.ActiveAlphaKeyAtScroll(std::clamp(input.scroll_y, 0.0f, lo.max_scroll_y), query));
        float slot_cy = (lo.rail_rect.top + lo.rail_rect.bottom) * 0.5f;
        for (auto& sl : lo.rail_slots) {
            sl.active = (sl.key == active_k);
            if (sl.key == input.active_bubble_key) {
                slot_cy = (sl.rect.top + sl.rect.bottom) * 0.5f;
            }
        }
        if (input.active_bubble_key != 0) {
            lo.show_bubble = true;
            lo.bubble_key = input.active_bubble_key;
            const float by_center = (input.bubble_anchor_y >= 0.0f) ? input.bubble_anchor_y : slot_cy;
            const float bsize = 44.0f;
            const float btop = std::clamp(by_center - bsize * 0.5f,
                                          lo.grid_viewport.top + 6.0f,
                                          std::max(lo.grid_viewport.top + 6.0f, lo.grid_viewport.bottom - 6.0f - bsize));
            const float bright = lo.rail_rect.left - 22.0f;
            lo.bubble_rect = D2D1::RectF(bright - bsize, btop, bright, btop + bsize);
        }
    }

    // 7. Empty-state quick clear button (when search returns 0 hits)
    if (query.items.empty() && has_query) {
        const float cx = (lo.grid_viewport.left + lo.grid_viewport.right) * 0.5f;
        const float cy_mid = (lo.grid_viewport.top + lo.grid_viewport.bottom) * 0.5f;
        lo.empty_action_rect = D2D1::RectF(cx - 52.0f, cy_mid + 34.0f, cx + 52.0f, cy_mid + 64.0f);
    }

    return lo;
}

// ---------------------------------------------------------------------------
// DesktopOverlayController: App Drawer Lifecycle & State Methods
// ---------------------------------------------------------------------------

void DesktopOverlayController::SetAppDrawerScanner(AppDrawerScanner* scanner) noexcept {
    app_drawer_.scanner = scanner;
}

void DesktopOverlayController::SetAppDrawerState(const model::AppDrawerState& state) {
    app_drawer_.catalog.SetState(state);
    app_drawer_.active_category = app_drawer_.catalog.State().last_category;
    if (active_kind_ == OverlayKind::DockAppDrawer) {
        RefreshAppDrawerQuery(false, true);
        Render();
    }
}

const model::AppDrawerState& DesktopOverlayController::CurrentAppDrawerState() const noexcept {
    return app_drawer_.catalog.State();
}

void DesktopOverlayController::SetAppDrawerApps(std::vector<model::AppDrawerRawItem> apps, bool scanning) {
    app_drawer_.scanning = scanning;
    if (!apps.empty() || !scanning) {
        app_drawer_.has_loaded_apps = true;
        app_drawer_.catalog.SetApps(std::move(apps));
    }
    if (active_kind_ == OverlayKind::DockAppDrawer) {
        RefreshAppDrawerQuery(false, true);
        QueueVisibleAppDrawerIcons();
        Render();
    }
}

bool DesktopOverlayController::WasAppDrawerRecentlyDismissed(uint64_t within_ms) const noexcept {
    if (app_drawer_.last_dismiss_ms == 0) return false;
    const uint64_t now = GetTickCount64();
    return now >= app_drawer_.last_dismiss_ms && (now - app_drawer_.last_dismiss_ms) <= within_ms;
}

void DesktopOverlayController::EnsureAppDrawerTextFormats() {
    if (!dwrite_ || app_drawer_.fmt_app_label) return;

    auto family_exists = [this](const wchar_t* name) noexcept -> bool {
        ComPtr<IDWriteFontCollection> col;
        if (FAILED(dwrite_->GetSystemFontCollection(&col, FALSE)) || !col) return false;
        UINT32 idx = 0;
        BOOL exists = FALSE;
        return SUCCEEDED(col->FindFamilyName(name, &idx, &exists)) && exists;
    };
    const wchar_t* const body_family = family_exists(L"Segoe UI Variable Text")
        ? L"Segoe UI Variable Text"
        : (family_exists(L"Microsoft YaHei UI") ? L"Microsoft YaHei UI" : L"Segoe UI");
    const wchar_t* const display_family = family_exists(L"Segoe UI Variable Display")
        ? L"Segoe UI Variable Display"
        : body_family;

    auto mk = [&](const wchar_t* fam, float px, DWRITE_FONT_WEIGHT weight,
                  DWRITE_TEXT_ALIGNMENT h_align, DWRITE_PARAGRAPH_ALIGNMENT v_align,
                  bool wrap, bool trim, ComPtr<IDWriteTextFormat>& out) {
        if (FAILED(dwrite_->CreateTextFormat(fam, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                             DWRITE_FONT_STRETCH_NORMAL, px, L"zh-CN", &out))) {
            dwrite_->CreateTextFormat(L"Microsoft YaHei UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, px, L"zh-CN", &out);
        }
        if (!out) return;
        out->SetTextAlignment(h_align);
        out->SetParagraphAlignment(v_align);
        out->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
        if (trim) {
            ComPtr<IDWriteInlineObject> ell;
            if (SUCCEEDED(dwrite_->CreateEllipsisTrimmingSign(out.Get(), &ell)) && ell) {
                DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                out->SetTrimming(&tr, ell.Get());
            }
        }
    };

    mk(body_family, 11.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER,
       DWRITE_PARAGRAPH_ALIGNMENT_NEAR, true, true, app_drawer_.fmt_app_label);
    if (app_drawer_.fmt_app_label) {
        app_drawer_.fmt_app_label->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, 14.0f, 11.2f);
    }
    mk(body_family, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true, app_drawer_.fmt_pill);
    mk(body_family, 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true, app_drawer_.fmt_pill_bold);
    mk(body_family, 9.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, false, app_drawer_.fmt_rail);
    mk(display_family, 22.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, false, app_drawer_.fmt_bubble);
    mk(display_family, 18.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, false, app_drawer_.fmt_badge_initial);
    mk(body_family, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true, app_drawer_.fmt_section);
    mk(body_family, 13.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true, app_drawer_.fmt_search_cue);
}

void DesktopOverlayController::RefreshAppDrawerQuery(bool reset_scroll, bool keep_selection) {
    std::wstring prev_selected_id;
    if (keep_selection && app_drawer_.selected_item_idx >= 0 &&
        static_cast<size_t>(app_drawer_.selected_item_idx) < app_drawer_.query.items.size()) {
        prev_selected_id = app_drawer_.query.items[static_cast<size_t>(app_drawer_.selected_item_idx)].raw.app_id;
    }

    // Validate active_category still exists (e.g. after deleting a custom category or unpinning last item).
    if (app_drawer_.active_category == model::kAppCatPinned && app_drawer_.catalog.PinnedCount() == 0) {
        app_drawer_.active_category = std::string(model::kAppCatAll);
    } else if (app_drawer_.active_category != model::kAppCatAll &&
               app_drawer_.active_category != model::kAppCatPinned &&
               !app_drawer_.catalog.FindCategory(app_drawer_.active_category).has_value()) {
        app_drawer_.active_category = std::string(model::kAppCatAll);
    }

    app_drawer_.query = app_drawer_.catalog.Query(app_drawer_.active_category, app_drawer_.search_query, 0);
    if (reset_scroll) {
        app_drawer_.scroll_y = 0.0f;
    }

    app_drawer_.selected_item_idx = -1;
    if (!prev_selected_id.empty()) {
        for (size_t i = 0; i < app_drawer_.query.items.size(); ++i) {
            if (app_drawer_.query.items[i].raw.app_id == prev_selected_id) {
                app_drawer_.selected_item_idx = static_cast<int>(i);
                break;
            }
        }
    }
    if (app_drawer_.hovered_item_idx >= static_cast<int>(app_drawer_.query.items.size())) {
        app_drawer_.hovered_item_idx = -1;
    }
    RecomputeAppDrawerLayout();
}

void DesktopOverlayController::RecomputeAppDrawerLayout() {
    EnsureAppDrawerTextFormats();
    AppDrawerLayoutInput in;
    in.card_w = card_w_ > 0 ? card_w_ : 700;
    in.card_h = card_h_ > 0 ? card_h_ : 560;
    in.active_category = app_drawer_.active_category;
    in.search_query = app_drawer_.search_query;
    in.inline_editor_open = (app_drawer_.inline_mode != AppDrawerInlineMode::None);
    in.cat_scroll_x = app_drawer_.cat_scroll_x;
    in.scroll_y = app_drawer_.scroll_y;
    in.hovered_rail_key = app_drawer_.rail_hovered_key;
    in.active_bubble_key = app_drawer_.rail_bubble_key;
    in.bubble_anchor_y = app_drawer_.rail_bubble_y;

    app_drawer_.layout = ComputeAppDrawerLayout(
        app_drawer_.catalog, app_drawer_.query, in, dwrite_.Get(), app_drawer_.fmt_pill.Get());
    app_drawer_.cat_scroll_x = std::clamp(app_drawer_.cat_scroll_x, 0.0f, app_drawer_.layout.cat_max_scroll_x);
    app_drawer_.scroll_y = std::clamp(app_drawer_.scroll_y, 0.0f, app_drawer_.layout.max_scroll_y);

    // Keep hosted EDIT cleanly aligned if active.
    if (active_kind_ == OverlayKind::DockAppDrawer && popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_)) {
        popup_edit_card_dip_ = (app_drawer_.inline_mode != AppDrawerInlineMode::None)
                                   ? app_drawer_.layout.inline_edit_rect
                                   : app_drawer_.layout.search_edit_rect;
        PlaceHostedPopupEdit();
    }
}

void DesktopOverlayController::AttachAppDrawerEditToSearch() {
    RecomputeAppDrawerLayout();
    const int qlen = static_cast<int>(app_drawer_.search_query.size());
    AttachHostedPopupEdit(app_drawer_.layout.search_edit_rect,
                          app_drawer_.search_query,
                          L"搜索应用、拼音首字母…",
                          /*multiline=*/false, /*use_13px=*/true, qlen, qlen, 96);
}

void DesktopOverlayController::BeginAppDrawerInlineCategoryEdit(
    AppDrawerInlineMode mode, const std::string& target_cat_id,
    const std::wstring& pending_move_app_id) {
    app_drawer_.inline_mode = mode;
    app_drawer_.inline_target_cat_id = target_cat_id;
    app_drawer_.inline_pending_move_app_id = pending_move_app_id;
    app_drawer_.inline_text.clear();

    std::wstring cue = L"输入新分类名称…";
    int sel_start = 0, sel_end = 0;
    if (mode == AppDrawerInlineMode::RenameCategory) {
        if (auto cat = app_drawer_.catalog.FindCategory(target_cat_id)) {
            app_drawer_.inline_text = cat->name;
            sel_start = 0;
            sel_end = static_cast<int>(app_drawer_.inline_text.size());
        }
        cue = L"输入分类名称…";
    }

    RecomputeAppDrawerLayout();
    if (hwnd_ && IsWindow(hwnd_)) {
        AttachHostedPopupEdit(app_drawer_.layout.inline_edit_rect,
                              app_drawer_.inline_text, cue,
                              /*multiline=*/false, /*use_13px=*/true, sel_start, sel_end, 32);
        if (popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_)) {
            SetFocus(popup_edit_hwnd_);
        }
    }
    Render();
}

void DesktopOverlayController::CommitAppDrawerInlineCategoryEdit() {
    if (app_drawer_.inline_mode == AppDrawerInlineMode::None) return;
    if (popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_)) {
        app_drawer_.inline_text = ReadHostedPopupEditText();
    }
    const std::wstring name = TrimWhitespace(app_drawer_.inline_text);
    const AppDrawerInlineMode mode = app_drawer_.inline_mode;
    const std::string target_cat = app_drawer_.inline_target_cat_id;
    const std::wstring pending_app = app_drawer_.inline_pending_move_app_id;

    app_drawer_.inline_mode = AppDrawerInlineMode::None;
    app_drawer_.inline_target_cat_id.clear();
    app_drawer_.inline_pending_move_app_id.clear();
    app_drawer_.inline_text.clear();

    bool changed = false;
    if (!name.empty()) {
        if (mode == AppDrawerInlineMode::CreateCategory) {
            const std::string new_id = app_drawer_.catalog.CreateCustomCategory(name);
            if (!new_id.empty()) {
                changed = true;
                if (!pending_app.empty()) {
                    app_drawer_.catalog.SetManualCategory(pending_app, new_id);
                    SetAppDrawerStatusNotice(L"已创建并移动到「" + name + L"」");
                } else {
                    if (app_drawer_.catalog.State().view_mode == model::AppDrawerViewMode::CategoryTabs) {
                        app_drawer_.active_category = new_id;
                        app_drawer_.catalog.SetLastCategory(new_id);
                    }
                    SetAppDrawerStatusNotice(L"已创建分类「" + name + L"」");
                }
            }
        } else if (mode == AppDrawerInlineMode::RenameCategory) {
            if (app_drawer_.catalog.RenameCustomCategory(target_cat, name)) {
                changed = true;
                SetAppDrawerStatusNotice(L"已重命名为「" + name + L"」");
            }
        }
    }

    RefreshAppDrawerQuery(false, true);
    if (changed) {
        if (app_drawer_.catalog.State().view_mode == model::AppDrawerViewMode::CategoryTabs) {
            EnsureAppDrawerCategoryVisible(app_drawer_.active_category);
        }
        NotifyAppDrawerStateChanged();
    }
    if (hwnd_ && IsWindow(hwnd_)) {
        AttachAppDrawerEditToSearch();
        if (popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_)) {
            SetFocus(popup_edit_hwnd_);
        }
    }
    Render();
}

void DesktopOverlayController::CancelAppDrawerInlineCategoryEdit() {
    if (app_drawer_.inline_mode == AppDrawerInlineMode::None) return;
    app_drawer_.inline_mode = AppDrawerInlineMode::None;
    app_drawer_.inline_target_cat_id.clear();
    app_drawer_.inline_pending_move_app_id.clear();
    app_drawer_.inline_text.clear();
    RecomputeAppDrawerLayout();
    if (hwnd_ && IsWindow(hwnd_)) {
        AttachAppDrawerEditToSearch();
        if (popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_)) {
            SetFocus(popup_edit_hwnd_);
        }
    }
    Render();
}

bool DesktopOverlayController::OpenDockAppDrawer(const RECT& work_area,
                                                 const RECT& anchor_screen_rc,
                                                 uint8_t dock_position) {
    Dismiss();
    work_area_ = work_area;
    dock_panel_light_ink_ = dark_mode_;
    active_kind_ = OverlayKind::DockAppDrawer;

    // Reset transient session interaction state while preserving user preferences & cached catalog.
    app_drawer_.search_query.clear();
    app_drawer_.inline_mode = AppDrawerInlineMode::None;
    app_drawer_.inline_target_cat_id.clear();
    app_drawer_.inline_pending_move_app_id.clear();
    app_drawer_.inline_text.clear();
    app_drawer_.scroll_y = 0.0f;
    app_drawer_.selected_item_idx = -1;
    app_drawer_.hovered_item_idx = -1;
    app_drawer_.hovered_cat_pill_idx = -1;
    app_drawer_.hovered_control_id.clear();
    app_drawer_.rail_dragging = false;
    app_drawer_.rail_hovered_key = 0;
    app_drawer_.rail_bubble_key = 0;
    app_drawer_.rail_bubble_y = -1.0f;
    app_drawer_.status_notice.clear();
    app_drawer_.status_notice_until_ms = 0;
    app_drawer_.active_category = app_drawer_.catalog.State().last_category;
    if (app_drawer_.active_category.empty()) {
        app_drawer_.active_category = std::string(model::kAppCatAll);
    }

    int w = 700, h = 560;
    ComputeAppDrawerDimensions(work_area, w, h);
    int x = 0, y = 0;
    AnchorDockAppDrawer(work_area, anchor_screen_rc, dock_position, w, h, x, y);
    card_w_ = w;
    card_h_ = h;

    EnsureRenderDevices();
    EnsureAppDrawerTextFormats();
    RefreshAppDrawerQuery(true, false);
    EnsureAppDrawerCategoryVisible(app_drawer_.active_category);

    const model::CardMaterial eff_mat = (beautify_settings_.default_material == model::CardMaterial::FollowHost)
                                            ? host_material_
                                            : beautify_settings_.default_material;
    if (eff_mat == model::CardMaterial::LiquidGlass && callbacks_.on_prepare_menu_underlay) {
        const POINT center_px{
            static_cast<LONG>(std::lround((static_cast<float>(x) + static_cast<float>(w) * 0.5f) * scale_)),
            static_cast<LONG>(std::lround((static_cast<float>(y) + static_cast<float>(h) * 0.5f) * scale_)),
        };
        callbacks_.on_prepare_menu_underlay(center_px);
    }

    AttachAppDrawerEditToSearch();
    RepositionAndShow(x, y, w, h, true);
    QueueVisibleAppDrawerIcons();
    return true;
}

void DesktopOverlayController::NotifyAppDrawerStateChanged() {
    if (callbacks_.on_app_drawer_state_changed) {
        callbacks_.on_app_drawer_state_changed(app_drawer_.catalog.State());
    }
}

void DesktopOverlayController::SetAppDrawerStatusNotice(const std::wstring& text, uint64_t duration_ms) {
    app_drawer_.status_notice = text;
    app_drawer_.status_notice_until_ms = GetTickCount64() + duration_ms;
}

void DesktopOverlayController::CopyTextToClipboard(const std::wstring& text) {
    if (text.empty()) return;
    if (!OpenClipboard(hwnd_)) return;
    EmptyClipboard();
    const size_t bytes = (text.size() + 1u) * sizeof(wchar_t);
    if (HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        if (void* dst = GlobalLock(hmem)) {
            std::memcpy(dst, text.c_str(), bytes);
            GlobalUnlock(hmem);
            if (!SetClipboardData(CF_UNICODETEXT, hmem)) {
                GlobalFree(hmem);
            }
        } else {
            GlobalFree(hmem);
        }
    }
    CloseClipboard();
}

// ---------------------------------------------------------------------------
// Async Icon Upload & Visible-First Request Queue (<= 12/frame, LRU 256)
// ---------------------------------------------------------------------------

ID2D1Bitmap* DesktopOverlayController::GetOrUploadAppDrawerIcon(ID2D1DeviceContext* dc,
                                                                const std::wstring& app_id) {
    if (!dc || app_id.empty()) return nullptr;
    if (app_drawer_.gpu_icon_dc != dc) {
        app_drawer_.ClearGpuIcons();
        app_drawer_.gpu_icon_dc = dc;
    }

    if (auto it = app_drawer_.gpu_icons.find(app_id); it != app_drawer_.gpu_icons.end()) {
        app_drawer_.gpu_icon_lru.splice(app_drawer_.gpu_icon_lru.begin(), app_drawer_.gpu_icon_lru, it->second.lru_it);
        return it->second.bitmap.Get();
    }

    auto upload = [&](const DecodedAppIcon& decoded) -> ID2D1Bitmap* {
        while (app_drawer_.gpu_icons.size() >= AppDrawerRuntimeState::kMaxGpuIcons &&
               !app_drawer_.gpu_icon_lru.empty()) {
            const std::wstring victim = app_drawer_.gpu_icon_lru.back();
            app_drawer_.gpu_icon_lru.pop_back();
            app_drawer_.gpu_icons.erase(victim);
        }
        ComPtr<ID2D1Bitmap> bmp;
        if (!decoded.failed && decoded.width > 0 && decoded.height > 0 &&
            decoded.pbgra.size() >= static_cast<size_t>(decoded.width) * decoded.height * 4u) {
            dc->CreateBitmap(
                D2D1::SizeU(decoded.width, decoded.height),
                decoded.pbgra.data(),
                decoded.width * 4u,
                D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)),
                &bmp);
        }
        app_drawer_.gpu_icon_lru.push_front(app_id);
        AppDrawerRuntimeState::GpuIconEntry entry;
        entry.bitmap = bmp;
        entry.failed = !bmp;
        entry.lru_it = app_drawer_.gpu_icon_lru.begin();
        app_drawer_.gpu_icons.emplace(app_id, std::move(entry));
        return bmp.Get();
    };

    // Optional synthetic icons for deterministic offscreen snapshots.
    if (app_drawer_.snapshot_icons) {
        if (auto sit = app_drawer_.snapshot_icons->find(app_id); sit != app_drawer_.snapshot_icons->end()) {
            return upload(sit->second);
        }
    }

    // Fast non-blocking lookup from scanner's CPU LRU cache (instant reopen!).
    if (app_drawer_.scanner) {
        DecodedAppIcon cached;
        if (app_drawer_.scanner->LookupCachedIcon(app_id, cached)) {
            return upload(cached);
        }
    }
    return nullptr;
}

void DesktopOverlayController::QueueVisibleAppDrawerIcons() {
    if (!app_drawer_.scanner || !hwnd_ || !IsWindow(hwnd_) || app_drawer_.query.items.empty()) return;
    const float vp_top = app_drawer_.scroll_y - 100.0f;
    const float vp_bot = app_drawer_.scroll_y + (app_drawer_.layout.grid_viewport.bottom - app_drawer_.layout.grid_viewport.top) + 120.0f;

    std::vector<AppIconRequest> reqs;
    reqs.reserve(48);
    for (const auto& box : app_drawer_.layout.items) {
        if (box.item_idx >= app_drawer_.query.items.size()) continue;
        const auto& item = app_drawer_.query.items[box.item_idx];
        if (app_drawer_.gpu_icons.contains(item.raw.app_id)) continue;
        const bool visible = (box.content_y + box.h >= vp_top && box.content_y <= vp_bot);
        if (!visible && reqs.size() >= 36) continue;
        AppIconRequest r;
        r.app_id = item.raw.app_id;
        r.launch_uri = item.raw.launch_uri;
        r.target_path = item.raw.target_path;
        r.shortcut_path = item.raw.shortcut_path;
        r.is_uwp = item.raw.is_uwp;
        r.high_priority = visible;
        reqs.push_back(std::move(r));
        if (reqs.size() >= 48) break;
    }
    if (!reqs.empty()) {
        const uint32_t want_px = static_cast<uint32_t>(std::clamp(static_cast<int>(std::ceil(48.0f * scale_)), 48, 80));
        app_drawer_.scanner->RequestIcons(hwnd_, kMsgAppDrawerIconsReady, reqs, want_px);
    }
}

void DesktopOverlayController::DrainAppDrawerReadyIcons() {
    if (active_kind_ != OverlayKind::DockAppDrawer || !app_drawer_.scanner || !d2d_dc_) return;
    auto ready = app_drawer_.scanner->DrainReadyIcons(AppDrawerRuntimeState::kMaxIconUploadsPerFrame);
    if (ready.empty()) return;

    if (app_drawer_.gpu_icon_dc != d2d_dc_.Get()) {
        app_drawer_.ClearGpuIcons();
        app_drawer_.gpu_icon_dc = d2d_dc_.Get();
    }
    for (const auto& dec : ready) {
        if (dec.app_id.empty()) continue;
        if (app_drawer_.gpu_icons.contains(dec.app_id)) continue;
        while (app_drawer_.gpu_icons.size() >= AppDrawerRuntimeState::kMaxGpuIcons &&
               !app_drawer_.gpu_icon_lru.empty()) {
            const std::wstring victim = app_drawer_.gpu_icon_lru.back();
            app_drawer_.gpu_icon_lru.pop_back();
            app_drawer_.gpu_icons.erase(victim);
        }
        ComPtr<ID2D1Bitmap> bmp;
        if (!dec.failed && dec.width > 0 && dec.height > 0 &&
            dec.pbgra.size() >= static_cast<size_t>(dec.width) * dec.height * 4u) {
            d2d_dc_->CreateBitmap(
                D2D1::SizeU(dec.width, dec.height),
                dec.pbgra.data(),
                dec.width * 4u,
                D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)),
                &bmp);
        }
        app_drawer_.gpu_icon_lru.push_front(dec.app_id);
        AppDrawerRuntimeState::GpuIconEntry entry;
        entry.bitmap = bmp;
        entry.failed = !bmp;
        entry.lru_it = app_drawer_.gpu_icon_lru.begin();
        app_drawer_.gpu_icons.emplace(dec.app_id, std::move(entry));
    }

    Render();
    if (app_drawer_.scanner->HasReadyIcons() && hwnd_ && IsWindow(hwnd_)) {
        PostMessageW(hwnd_, kMsgAppDrawerIconsReady, 0, 0);
    }
}

// ---------------------------------------------------------------------------
// Rendering: Apple / Google / Windows 11 Fluent 2 Flagship Craft
// ---------------------------------------------------------------------------

void DesktopOverlayController::DrawDockAppDrawer(ID2D1DeviceContext* dc, float ox, float oy) {
    EnsureAppDrawerTextFormats();
    RecomputeAppDrawerLayout();

    const auto& lo = app_drawer_.layout;
    const auto& state = app_drawer_.catalog.State();
    const float w = static_cast<float>(lo.card_w);
    const float h = static_cast<float>(lo.card_h);

    // Subtle frosted readability veil over live refracting Liquid Glass so text stays crisp.
    if (dock_panel_drew_live_glass_) {
        dc->FillRectangle(D2D1::RectF(ox, oy, ox + w, oy + h),
                          Brush(dc, dark_mode_ ? 0x240D1119u : 0x26FFFFFFu));
    }

    const uint32_t accent_fill = AccentSolidFill(accent_argb_, dark_mode_);
    const uint32_t accent_on_fill = AccentTextOnFill(accent_fill);
    const uint32_t accent_text = AccentReadableText(accent_argb_, dark_mode_);

    const uint32_t pri = dark_mode_ ? 0xF5FFFFFFu : 0xEE141821u;
    const uint32_t sec = dark_mode_ ? 0xA8E2E8F4u : 0xA63A4352u;
    const uint32_t mut = dark_mode_ ? 0x72CBD5E1u : 0x7A566173u;
    const uint32_t divider = dark_mode_ ? 0x1CFFFFFFu : 0x15000000u;

    const uint32_t input_bg = dark_mode_ ? 0x18FFFFFFu : 0xD4FFFFFFu;
    const uint32_t input_border = dark_mode_ ? 0x28FFFFFFu : 0x1E000000u;
    const uint32_t ctrl_bg = dark_mode_ ? 0x14FFFFFFu : 0xB8FFFFFFu;
    const uint32_t ctrl_hot = dark_mode_ ? 0x24FFFFFFu : 0xE6FFFFFFu;
    const uint32_t ctrl_border = dark_mode_ ? 0x22FFFFFFu : 0x19000000u;

    const uint32_t pill_bg = dark_mode_ ? 0x11FFFFFFu : 0x8CFFFFFFu;
    const uint32_t pill_hot = dark_mode_ ? 0x22FFFFFFu : 0xD8FFFFFFu;
    const uint32_t pill_border = dark_mode_ ? 0x1CFFFFFFu : 0x15000000u;

    const uint32_t card_hot_bg = dark_mode_ ? 0x1AFFFFFFu : 0xBCFFFFFFu;
    const uint32_t card_hot_border = dark_mode_ ? 0x2CFFFFFFu : 0x1C000000u;

    const uint32_t pin_gold = dark_mode_ ? 0xFFFFC13Bu : 0xFFD97706u;

    auto off_rect = [&](const D2D1_RECT_F& r) {
        return D2D1::RectF(ox + r.left, oy + r.top, ox + r.right, oy + r.bottom);
    };

    // -----------------------------------------------------------------------
    // 1. Header Bar: Search Capsule + Sort Pill + View/Manage Pill
    // -----------------------------------------------------------------------
    const bool search_focused = (app_drawer_.inline_mode == AppDrawerInlineMode::None) &&
                                (!popup_edit_hwnd_ || GetFocus() == popup_edit_hwnd_ || !app_drawer_.search_query.empty());
    {
        const D2D1_RECT_F sr = off_rect(lo.search_rect);
        const float srad = 17.0f;
        dc->FillRoundedRectangle(D2D1::RoundedRect(sr, srad, srad), Brush(dc, input_bg));
        StrokeCrispRR(dc, sr, srad,
                      Brush(dc, search_focused ? accent_fill : input_border, search_focused ? 0.72f : 1.0f),
                      search_focused ? 1.25f : 1.0f);

        // Magnifying glass glyph
        const wchar_t search_g[2] = {L'\xE721', 0};
        dc->DrawText(search_g, 1, fmt_fluent_12_.Get(),
                     D2D1::RectF(sr.left + 11.0f, sr.top, sr.left + 30.0f, sr.bottom),
                     Brush(dc, search_focused ? accent_text : sec));

        // Render search text / cue when hosted child EDIT is not painting live (e.g. offscreen snapshot)
        const bool hosted_edit_live =
            (dc == d2d_dc_.Get() && app_drawer_.inline_mode == AppDrawerInlineMode::None &&
             popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_) &&
             (GetWindowLongPtrW(popup_edit_hwnd_, GWL_STYLE) & WS_VISIBLE) != 0);
        if (!hosted_edit_live) {
            const D2D1_RECT_F tr = off_rect(lo.search_edit_rect);
            if (app_drawer_.search_query.empty()) {
                const wchar_t* cue = L"搜索应用、拼音首字母…";
                dc->DrawText(cue, static_cast<UINT32>(std::wcslen(cue)), app_drawer_.fmt_search_cue.Get(),
                             tr, Brush(dc, mut), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            } else {
                dc->DrawText(app_drawer_.search_query.c_str(), static_cast<UINT32>(app_drawer_.search_query.size()),
                             app_drawer_.fmt_search_cue.Get(), tr, Brush(dc, pri), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }

        // Clear '×' button when query is non-empty
        if (!app_drawer_.search_query.empty()) {
            const D2D1_RECT_F cr = off_rect(lo.search_clear_rect);
            const bool hot = (app_drawer_.hovered_control_id == "clear");
            dc->FillRoundedRectangle(D2D1::RoundedRect(cr, 11.0f, 11.0f),
                                     Brush(dc, hot ? (dark_mode_ ? 0x32FFFFFFu : 0x20000000u)
                                                   : (dark_mode_ ? 0x1AFFFFFFu : 0x10000000u)));
            const wchar_t clr_g[2] = {L'\xE711', 0};
            dc->DrawText(clr_g, 1, fmt_fluent_12_.Get(), cr, Brush(dc, hot ? pri : sec));
        }
    }

    // Sort pill button
    {
        const D2D1_RECT_F br = off_rect(lo.sort_btn_rect);
        const bool hot = (app_drawer_.hovered_control_id == "sort");
        dc->FillRoundedRectangle(D2D1::RoundedRect(br, 17.0f, 17.0f), Brush(dc, hot ? ctrl_hot : ctrl_bg));
        StrokeCrispRR(dc, br, 17.0f, Brush(dc, ctrl_border), 1.0f);

        const wchar_t sg[2] = {L'\xE8CB', 0};
        dc->DrawText(sg, 1, fmt_fluent_12_.Get(), D2D1::RectF(br.left + 8.0f, br.top, br.left + 25.0f, br.bottom),
                     Brush(dc, accent_text));

        const std::wstring sort_lbl(model::AppDrawerSortModeLabel(state.sort_mode));
        dc->DrawText(sort_lbl.c_str(), static_cast<UINT32>(sort_lbl.size()), app_drawer_.fmt_pill.Get(),
                     D2D1::RectF(br.left + 26.0f, br.top, br.right - 20.0f, br.bottom),
                     Brush(dc, pri), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        const wchar_t chv[2] = {L'\xE70D', 0};
        dc->DrawText(chv, 1, fmt_fluent_12_.Get(), D2D1::RectF(br.right - 20.0f, br.top, br.right - 6.0f, br.bottom),
                     Brush(dc, sec));
    }

    // View/Manage pill button
    {
        const D2D1_RECT_F br = off_rect(lo.view_btn_rect);
        const bool hot = (app_drawer_.hovered_control_id == "view");
        dc->FillRoundedRectangle(D2D1::RoundedRect(br, 17.0f, 17.0f), Brush(dc, hot ? ctrl_hot : ctrl_bg));
        StrokeCrispRR(dc, br, 17.0f, Brush(dc, ctrl_border), 1.0f);

        const wchar_t vg[2] = {L'\xE8A9', 0};
        if (lo.compact_header) {
            dc->DrawText(vg, 1, fmt_fluent_12_.Get(), D2D1::RectF(br.left + 7.0f, br.top, br.left + 25.0f, br.bottom),
                         Brush(dc, pri));
            const wchar_t chv[2] = {L'\xE70D', 0};
            dc->DrawText(chv, 1, fmt_fluent_12_.Get(), D2D1::RectF(br.right - 19.0f, br.top, br.right - 5.0f, br.bottom),
                         Brush(dc, sec));
        } else {
            dc->DrawText(vg, 1, fmt_fluent_12_.Get(), D2D1::RectF(br.left + 9.0f, br.top, br.left + 26.0f, br.bottom),
                         Brush(dc, pri));
            const wchar_t* vlbl = L"视图";
            dc->DrawText(vlbl, 2, app_drawer_.fmt_pill.Get(),
                         D2D1::RectF(br.left + 27.0f, br.top, br.right - 19.0f, br.bottom),
                         Brush(dc, pri), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            const wchar_t chv[2] = {L'\xE70D', 0};
            dc->DrawText(chv, 1, fmt_fluent_12_.Get(), D2D1::RectF(br.right - 20.0f, br.top, br.right - 6.0f, br.bottom),
                         Brush(dc, sec));
        }
    }

    // -----------------------------------------------------------------------
    // 2. Category Pill Bar (CategoryTabs) OR Summary Bar (Grouped modes)
    // -----------------------------------------------------------------------
    if (state.view_mode == model::AppDrawerViewMode::CategoryTabs) {
        const D2D1_RECT_F clip_cat = off_rect(lo.cat_pills_clip_rect);
        const bool need_edge_fade = lo.cat_can_scroll_left || lo.cat_can_scroll_right;
        ComPtr<ID2D1LinearGradientBrush> fade_mask;
        if (need_edge_fade && clip_cat.right > clip_cat.left + 8.0f) {
            const float cw = clip_cat.right - clip_cat.left;
            const float fade_frac = std::clamp(22.0f / cw, 0.04f, 0.25f);
            std::vector<D2D1_GRADIENT_STOP> stops;
            if (lo.cat_can_scroll_left) {
                stops.push_back({0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)});
                stops.push_back({fade_frac, D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f)});
            } else {
                stops.push_back({0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f)});
            }
            if (lo.cat_can_scroll_right) {
                stops.push_back({1.0f - fade_frac, D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f)});
                stops.push_back({1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f)});
            } else {
                stops.push_back({1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f)});
            }
            ComPtr<ID2D1GradientStopCollection> sc;
            if (SUCCEEDED(dc->CreateGradientStopCollection(stops.data(), static_cast<UINT32>(stops.size()), &sc)) && sc) {
                dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(clip_cat.left, clip_cat.top),
                        D2D1::Point2F(clip_cat.right, clip_cat.top)),
                    sc.Get(), &fade_mask);
            }
        }
        if (fade_mask) {
            dc->PushLayer(
                D2D1::LayerParameters1(clip_cat, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                       D2D1::IdentityMatrix(), 1.0f, fade_mask.Get(), D2D1_LAYER_OPTIONS1_NONE),
                nullptr);
        } else {
            dc->PushAxisAlignedClip(clip_cat, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        }

        for (size_t i = 0; i < lo.category_pills.size(); ++i) {
            const auto& pb = lo.category_pills[i];
            if (pb.rect.right < lo.cat_pills_clip_rect.left - 4.0f || pb.rect.left > lo.cat_pills_clip_rect.right + 4.0f) continue;

            const D2D1_RECT_F pr = off_rect(pb.rect);
            const bool hot = (static_cast<int>(i) == app_drawer_.hovered_cat_pill_idx);
            const float prad = 14.0f;

            if (pb.active) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(pr, prad, prad), Brush(dc, accent_fill));
                StrokeCrispRR(dc, pr, prad, Brush(dc, 0x30FFFFFFu), 1.0f);
            } else {
                dc->FillRoundedRectangle(D2D1::RoundedRect(pr, prad, prad), Brush(dc, hot ? pill_hot : pill_bg));
                StrokeCrispRR(dc, pr, prad, Brush(dc, pill_border), 1.0f);
            }

            const uint32_t fg = pb.active ? accent_on_fill : pri;
            const uint32_t glyph_fg = pb.active
                                          ? accent_on_fill
                                          : (pb.id == model::kAppCatPinned ? pin_gold : sec);

            float cx = pr.left + 10.0f;
            if (pb.glyph != 0) {
                const wchar_t gs[2] = {pb.glyph, 0};
                dc->DrawText(gs, 1, fmt_fluent_12_.Get(), D2D1::RectF(cx, pr.top, cx + 15.0f, pr.bottom),
                             Brush(dc, glyph_fg));
                cx += 20.0f;
            }

            const std::wstring cnt_s = pb.count > 0 ? std::to_wstring(pb.count) : std::wstring{};
            const float cnt_pill_w = cnt_s.empty()
                                         ? 0.0f
                                         : (MeasureLabelWidth(cnt_s, 10.0f, dwrite_.Get(), nullptr) + 10.0f);
            const float text_right = pr.right - 9.0f - (cnt_pill_w > 0.0f ? (cnt_pill_w + 5.0f) : 0.0f);

            dc->DrawText(pb.label.c_str(), static_cast<UINT32>(pb.label.size()),
                         pb.active ? app_drawer_.fmt_pill_bold.Get() : app_drawer_.fmt_pill.Get(),
                         D2D1::RectF(cx, pr.top, std::max(cx + 8.0f, text_right), pr.bottom),
                         Brush(dc, fg), D2D1_DRAW_TEXT_OPTIONS_CLIP);

            if (!cnt_s.empty()) {
                const D2D1_RECT_F badge_rc = D2D1::RectF(pr.right - 8.0f - cnt_pill_w, pr.top + 5.0f,
                                                         pr.right - 8.0f, pr.bottom - 5.0f);
                const uint32_t badge_bg = pb.active
                                              ? (accent_on_fill == 0xFFFFFFFFu ? 0x2EFFFFFFu : 0x22000000u)
                                              : (dark_mode_ ? 0x16FFFFFFu : 0x12000000u);
                dc->FillRoundedRectangle(D2D1::RoundedRect(badge_rc, 9.0f, 9.0f), Brush(dc, badge_bg));
                dc->DrawText(cnt_s.c_str(), static_cast<UINT32>(cnt_s.size()), fmt_small_center_.Get(),
                             badge_rc, Brush(dc, pb.active ? accent_on_fill : sec), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }

        if (fade_mask) {
            dc->PopLayer();
        } else {
            dc->PopAxisAlignedClip();
        }

        // Dedicated non-overlapping left / right scroll chevrons outside the clipped pill strip
        if (lo.cat_can_scroll_left) {
            const D2D1_RECT_F ar = off_rect(lo.cat_left_arrow_rect);
            const bool hot = (app_drawer_.hovered_control_id == "cat-l");
            dc->FillRoundedRectangle(D2D1::RoundedRect(ar, 12.0f, 12.0f), Brush(dc, hot ? ctrl_hot : ctrl_bg));
            StrokeCrispRR(dc, ar, 12.0f, Brush(dc, ctrl_border), 1.0f);
            const wchar_t lg[2] = {L'\xE76B', 0};
            dc->DrawText(lg, 1, fmt_fluent_12_.Get(), ar, Brush(dc, pri));
        }
        if (lo.cat_can_scroll_right) {
            const D2D1_RECT_F ar = off_rect(lo.cat_right_arrow_rect);
            const bool hot = (app_drawer_.hovered_control_id == "cat-r");
            dc->FillRoundedRectangle(D2D1::RoundedRect(ar, 12.0f, 12.0f), Brush(dc, hot ? ctrl_hot : ctrl_bg));
            StrokeCrispRR(dc, ar, 12.0f, Brush(dc, ctrl_border), 1.0f);
            const wchar_t rg[2] = {L'\xE76C', 0};
            dc->DrawText(rg, 1, fmt_fluent_12_.Get(), ar, Brush(dc, pri));
        }

        // Pinned right-side '+' New Category pill button
        {
            const D2D1_RECT_F ar = off_rect(lo.cat_add_btn_rect);
            const bool hot = (app_drawer_.hovered_control_id == "add-cat") ||
                             (app_drawer_.inline_mode == AppDrawerInlineMode::CreateCategory);
            dc->FillRoundedRectangle(D2D1::RoundedRect(ar, 14.0f, 14.0f),
                                     Brush(dc, hot ? accent_fill : ctrl_bg, hot ? 0.90f : 1.0f));
            StrokeCrispRR(dc, ar, 14.0f, Brush(dc, hot ? accent_fill : ctrl_border), 1.0f);
            const wchar_t pg[2] = {L'\xE710', 0};
            dc->DrawText(pg, 1, fmt_fluent_12_.Get(), ar, Brush(dc, hot ? accent_on_fill : pri));
        }
    } else {
        // GroupedByCat / GroupedByAlpha compact summary bar
        const D2D1_RECT_F bar = off_rect(lo.cat_bar_rect);
        const std::wstring mode_lbl(model::AppDrawerViewModeLabel(state.view_mode));
        const float badge_w = MeasureLabelWidth(mode_lbl, 12.0f, dwrite_.Get(), app_drawer_.fmt_pill_bold.Get()) + 34.0f;
        const D2D1_RECT_F mode_rc = D2D1::RectF(bar.left, bar.top + 5.0f,
                                                std::min(bar.right, bar.left + badge_w), bar.bottom - 5.0f);
        dc->FillRoundedRectangle(D2D1::RoundedRect(mode_rc, 14.0f, 14.0f), Brush(dc, accent_fill, 0.18f));
        StrokeCrispRR(dc, mode_rc, 14.0f, Brush(dc, accent_fill, 0.45f), 1.0f);
        const wchar_t mg[2] = {state.view_mode == model::AppDrawerViewMode::GroupedByAlpha ? L'\xE8CB' : L'\xE8A9', 0};
        dc->DrawText(mg, 1, fmt_fluent_12_.Get(), D2D1::RectF(mode_rc.left + 8.0f, mode_rc.top, mode_rc.left + 24.0f, mode_rc.bottom),
                     Brush(dc, accent_text));
        dc->DrawText(mode_lbl.c_str(), static_cast<UINT32>(mode_lbl.size()), app_drawer_.fmt_pill_bold.Get(),
                     D2D1::RectF(mode_rc.left + 26.0f, mode_rc.top, mode_rc.right - 8.0f, mode_rc.bottom),
                     Brush(dc, accent_text), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        std::wstring summary = L"共 " + std::to_wstring(app_drawer_.query.total_visible) + L" 个应用 · " +
                               std::wstring(model::AppDrawerSortModeLabel(state.sort_mode));
        if (app_drawer_.query.sections.size() > 1) {
            summary += L" · " + std::to_wstring(app_drawer_.query.sections.size()) + L" 组";
        }
        dc->DrawText(summary.c_str(), static_cast<UINT32>(summary.size()), fmt_small_.Get(),
                     D2D1::RectF(mode_rc.right + 10.0f, bar.top, bar.right, bar.bottom),
                     Brush(dc, sec), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        // Right-side "+ 新建分类" button
        const D2D1_RECT_F ar = off_rect(lo.cat_add_btn_rect);
        const bool hot = (app_drawer_.hovered_control_id == "add-cat") ||
                         (app_drawer_.inline_mode == AppDrawerInlineMode::CreateCategory);
        dc->FillRoundedRectangle(D2D1::RoundedRect(ar, 13.0f, 13.0f),
                                 Brush(dc, hot ? ctrl_hot : ctrl_bg));
        StrokeCrispRR(dc, ar, 13.0f, Brush(dc, ctrl_border), 1.0f);
        const wchar_t pg[2] = {L'\xE710', 0};
        dc->DrawText(pg, 1, fmt_fluent_12_.Get(), D2D1::RectF(ar.left + 8.0f, ar.top, ar.left + 22.0f, ar.bottom),
                     Brush(dc, accent_text));
        const wchar_t* add_lbl = L"新建分类";
        dc->DrawText(add_lbl, 4, app_drawer_.fmt_pill.Get(),
                     D2D1::RectF(ar.left + 24.0f, ar.top, ar.right - 8.0f, ar.bottom),
                     Brush(dc, pri), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    // -----------------------------------------------------------------------
    // 3. Inline Category Editor Bar (collapsible, 42 DIP)
    // -----------------------------------------------------------------------
    if (lo.inline_editor_open) {
        const D2D1_RECT_F bar = off_rect(lo.inline_bar_rect);
        dc->FillRoundedRectangle(D2D1::RoundedRect(bar, 10.0f, 10.0f),
                                 Brush(dc, accent_fill, dark_mode_ ? 0.14f : 0.10f));
        StrokeCrispRR(dc, bar, 10.0f, Brush(dc, accent_fill, 0.45f), 1.0f);

        const wchar_t fg[2] = {app_drawer_.inline_mode == AppDrawerInlineMode::RenameCategory ? L'\xE8AC' : L'\xE8EC', 0};
        dc->DrawText(fg, 1, fmt_fluent_12_.Get(), D2D1::RectF(bar.left + 10.0f, bar.top, bar.left + 26.0f, bar.bottom),
                     Brush(dc, accent_text));
        const wchar_t* mode_txt = (app_drawer_.inline_mode == AppDrawerInlineMode::RenameCategory)
                                      ? L"重命名" : L"新建分类";
        dc->DrawText(mode_txt, static_cast<UINT32>(std::wcslen(mode_txt)), app_drawer_.fmt_pill_bold.Get(),
                     D2D1::RectF(bar.left + 28.0f, bar.top, bar.left + 84.0f, bar.bottom),
                     Brush(dc, pri), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        const D2D1_RECT_F er = off_rect(lo.inline_edit_rect);
        dc->FillRoundedRectangle(D2D1::RoundedRect(er, 8.0f, 8.0f),
                                 Brush(dc, dark_mode_ ? 0x260F141Eu : 0xF2FFFFFFu));
        StrokeCrispRR(dc, er, 8.0f, Brush(dc, accent_fill, 0.82f), 1.25f);

        const bool hosted_inline_live =
            (dc == d2d_dc_.Get() && popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_) &&
             (GetWindowLongPtrW(popup_edit_hwnd_, GWL_STYLE) & WS_VISIBLE) != 0);
        if (!hosted_inline_live) {
            const D2D1_RECT_F tr = D2D1::RectF(er.left + 8.0f, er.top, er.right - 8.0f, er.bottom);
            if (app_drawer_.inline_text.empty()) {
                const wchar_t* cue = (app_drawer_.inline_mode == AppDrawerInlineMode::RenameCategory)
                                         ? L"输入分类名称…" : L"输入新分类名称…";
                dc->DrawText(cue, static_cast<UINT32>(std::wcslen(cue)), app_drawer_.fmt_search_cue.Get(),
                             tr, Brush(dc, mut), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            } else {
                dc->DrawText(app_drawer_.inline_text.c_str(), static_cast<UINT32>(app_drawer_.inline_text.size()),
                             app_drawer_.fmt_search_cue.Get(), tr, Brush(dc, pri), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                const float tw = MeasureLabelWidth(app_drawer_.inline_text, 13.0f, dwrite_.Get(),
                                                   app_drawer_.fmt_search_cue.Get());
                const float caret_x = std::min(tr.right - 2.0f, tr.left + tw + 1.0f);
                dc->DrawLine(D2D1::Point2F(caret_x, er.top + 5.0f), D2D1::Point2F(caret_x, er.bottom - 5.0f),
                             Brush(dc, accent_text), 1.5f);
            }
        }

        // OK accent button
        {
            const D2D1_RECT_F okr = off_rect(lo.inline_ok_rect);
            const bool hot = (app_drawer_.hovered_control_id == "inline-ok");
            dc->FillRoundedRectangle(D2D1::RoundedRect(okr, 8.0f, 8.0f),
                                     Brush(dc, hot ? BlendTowardWhite(accent_fill, 0.10f) : accent_fill));
            dc->DrawText(L"确定", 2, fmt_small_center_.Get(), okr, Brush(dc, accent_on_fill));
        }
        // Cancel subtle button
        {
            const D2D1_RECT_F ccr = off_rect(lo.inline_cancel_rect);
            const bool hot = (app_drawer_.hovered_control_id == "inline-cancel");
            dc->FillRoundedRectangle(D2D1::RoundedRect(ccr, 8.0f, 8.0f), Brush(dc, hot ? ctrl_hot : ctrl_bg));
            StrokeCrispRR(dc, ccr, 8.0f, Brush(dc, ctrl_border), 1.0f);
            dc->DrawText(L"取消", 2, fmt_small_center_.Get(), ccr, Brush(dc, pri));
        }
    }

    // Top divider hairline
    const float div_y = std::round(oy + lo.divider_y) + 0.5f;
    dc->DrawLine(D2D1::Point2F(ox + kPadX, div_y), D2D1::Point2F(ox + w - kPadX, div_y), Brush(dc, divider), 1.0f);

    // -----------------------------------------------------------------------
    // 4. Scrollable App Grid (or Clean Empty / Loading States)
    // -----------------------------------------------------------------------
    const D2D1_RECT_F vp = off_rect(lo.grid_viewport);
    dc->PushAxisAlignedClip(vp, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (app_drawer_.query.items.empty()) {
        const float cx = (vp.left + vp.right) * 0.5f;
        const float cy = (vp.top + vp.bottom) * 0.5f;
        const D2D1_RECT_F circle = D2D1::RectF(cx - 26.0f, cy - 64.0f, cx + 26.0f, cy - 12.0f);
        dc->FillRoundedRectangle(D2D1::RoundedRect(circle, 26.0f, 26.0f),
                                 Brush(dc, accent_fill, dark_mode_ ? 0.16f : 0.12f));
        const wchar_t eg[2] = {
            app_drawer_.scanning ? L'\xE71D' : (!app_drawer_.search_query.empty() ? L'\xE721' : L'\xE8EC'), 0};
        dc->DrawText(eg, 1, fmt_fluent_20_.Get(), circle, Brush(dc, accent_text));

        std::wstring title;
        std::wstring sub;
        if (app_drawer_.scanning && !app_drawer_.has_loaded_apps) {
            title = L"正在扫描应用程序…";
            sub = L"正在后台加载已安装的桌面与应用商店程序";
        } else if (!app_drawer_.search_query.empty()) {
            title = L"未找到匹配「" + app_drawer_.search_query + L"」的应用";
            sub = L"试试更换关键词，或输入中文拼音首字母（如 wx、vsc）";
        } else {
            title = L"此分类下暂无应用";
            sub = L"右键任意应用可将其移动到此分类，或切换到「全部」查看";
        }

        ComPtr<IDWriteTextFormat> center_title;
        if (dwrite_) {
            dwrite_->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 14.0f, L"zh-CN", &center_title);
            if (center_title) {
                center_title->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                center_title->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                center_title->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            }
        }
        dc->DrawText(title.c_str(), static_cast<UINT32>(title.size()),
                     center_title ? center_title.Get() : fmt_title_.Get(),
                     D2D1::RectF(vp.left + 20.0f, cy - 4.0f, vp.right - 20.0f, cy + 20.0f),
                     Brush(dc, pri), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        dc->DrawText(sub.c_str(), static_cast<UINT32>(sub.size()), fmt_small_center_.Get(),
                     D2D1::RectF(vp.left + 20.0f, cy + 18.0f, vp.right - 20.0f, cy + 36.0f),
                     Brush(dc, sec), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        if (!app_drawer_.search_query.empty() && lo.empty_action_rect.right > lo.empty_action_rect.left) {
            const D2D1_RECT_F er = off_rect(lo.empty_action_rect);
            const bool hot = (app_drawer_.hovered_control_id == "empty-clear");
            dc->FillRoundedRectangle(D2D1::RoundedRect(er, 15.0f, 15.0f),
                                     Brush(dc, hot ? BlendTowardWhite(accent_fill, 0.10f) : accent_fill));
            dc->DrawText(L"清空搜索", 4, fmt_small_center_.Get(), er, Brush(dc, accent_on_fill));
        }
    } else {
        const float scroll_y = app_drawer_.scroll_y;
        const float vp_h = vp.bottom - vp.top;

        // Section headers
        for (const auto& sb : lo.sections) {
            if (!sb.visible_header) continue;
            const float sy = vp.top + sb.content_y - scroll_y;
            if (sy + sb.height < vp.top - 8.0f || sy > vp.bottom + 8.0f) continue;

            float label_right_x = vp.left;
            if (sb.id.starts_with("alpha:")) {
                const D2D1_RECT_F badge = D2D1::RectF(vp.left + 2.0f, sy + 3.0f, vp.left + 24.0f, sy + 25.0f);
                dc->FillRoundedRectangle(D2D1::RoundedRect(badge, 6.0f, 6.0f),
                                         Brush(dc, accent_fill, dark_mode_ ? 0.22f : 0.14f));
                dc->DrawText(sb.title.c_str(), static_cast<UINT32>(sb.title.size()), fmt_small_center_.Get(),
                             badge, Brush(dc, accent_text));
                const std::wstring cnt_s = std::to_wstring(sb.count) + L" 项";
                dc->DrawText(cnt_s.c_str(), static_cast<UINT32>(cnt_s.size()), fmt_small_.Get(),
                             D2D1::RectF(badge.right + 8.0f, sy, badge.right + 60.0f, sy + sb.height),
                             Brush(dc, mut));
                label_right_x = badge.right + 12.0f + MeasureLabelWidth(cnt_s, 11.0f, dwrite_.Get(), fmt_small_.Get());
            } else {
                float tx = vp.left + 2.0f;
                if (sb.glyph != 0) {
                    const wchar_t gs[2] = {sb.glyph, 0};
                    dc->DrawText(gs, 1, fmt_fluent_12_.Get(), D2D1::RectF(tx, sy, tx + 16.0f, sy + sb.height),
                                 Brush(dc, sb.id == "pinned" ? pin_gold : accent_text));
                    tx += 20.0f;
                }
                const float tw = MeasureLabelWidth(sb.title, 12.5f, dwrite_.Get(), app_drawer_.fmt_section.Get());
                dc->DrawText(sb.title.c_str(), static_cast<UINT32>(sb.title.size()), app_drawer_.fmt_section.Get(),
                             D2D1::RectF(tx, sy, tx + tw + 6.0f, sy + sb.height), Brush(dc, pri),
                             D2D1_DRAW_TEXT_OPTIONS_CLIP);
                const std::wstring cnt_s = std::to_wstring(sb.count);
                const float cw = MeasureLabelWidth(cnt_s, 10.5f, dwrite_.Get(), nullptr) + 12.0f;
                const D2D1_RECT_F badge = D2D1::RectF(tx + tw + 8.0f, sy + 5.0f, tx + tw + 8.0f + cw, sy + sb.height - 5.0f);
                dc->FillRoundedRectangle(D2D1::RoundedRect(badge, 9.0f, 9.0f),
                                         Brush(dc, dark_mode_ ? 0x16FFFFFFu : 0x10000000u));
                dc->DrawText(cnt_s.c_str(), static_cast<UINT32>(cnt_s.size()), fmt_small_center_.Get(),
                             badge, Brush(dc, sec));
                label_right_x = badge.right + 10.0f;
            }

            const float line_y = std::round(sy + sb.height * 0.5f) + 0.5f;
            if (label_right_x + 20.0f < vp.right - 8.0f) {
                dc->DrawLine(D2D1::Point2F(label_right_x, line_y), D2D1::Point2F(vp.right - 8.0f, line_y),
                             Brush(dc, divider), 1.0f);
            }
        }

        // App item cards
        for (const auto& box : lo.items) {
            if (box.item_idx >= app_drawer_.query.items.size()) continue;
            const float cy_card = vp.top + box.content_y - scroll_y;
            if (cy_card + box.h < vp.top - 4.0f || cy_card > vp.bottom + 4.0f) continue;

            const auto& item = app_drawer_.query.items[box.item_idx];
            const bool is_hovered = (static_cast<int>(box.item_idx) == app_drawer_.hovered_item_idx);
            const bool is_selected = (static_cast<int>(box.item_idx) == app_drawer_.selected_item_idx);
            const D2D1_RECT_F card = D2D1::RectF(ox + box.content_x, cy_card,
                                                 ox + box.content_x + box.w, cy_card + box.h);

            if (is_selected) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(card, 12.0f, 12.0f),
                                         Brush(dc, accent_fill, dark_mode_ ? 0.22f : 0.14f));
                StrokeCrispRR(dc, card, 12.0f, Brush(dc, accent_fill, 0.85f), 1.5f);
            } else if (is_hovered) {
                dc->FillRoundedRectangle(D2D1::RoundedRect(card, 12.0f, 12.0f), Brush(dc, card_hot_bg));
                StrokeCrispRR(dc, card, 12.0f, Brush(dc, card_hot_border), 1.0f);
            }

            const float item_opacity = item.hidden ? 0.52f : 1.0f;

            // Crisp 44x44 DIP icon centered near top
            const float icon_sz = 44.0f;
            const float icon_x = std::round((card.left + card.right - icon_sz) * 0.5f);
            const float icon_y = std::round(card.top + 11.0f);
            const D2D1_RECT_F icon_rc = D2D1::RectF(icon_x, icon_y, icon_x + icon_sz, icon_y + icon_sz);

            if (ID2D1Bitmap* bmp = GetOrUploadAppDrawerIcon(dc, item.raw.app_id)) {
                const D2D1_SIZE_F bsz = bmp->GetSize();
                D2D1_RECT_F draw_rc = icon_rc;
                if (bsz.width > 0.0f && bsz.height > 0.0f) {
                    const float ratio = std::min(icon_sz / bsz.width, icon_sz / bsz.height);
                    const float dw = bsz.width * ratio;
                    const float dh = bsz.height * ratio;
                    draw_rc = D2D1::RectF(icon_x + (icon_sz - dw) * 0.5f, icon_y + (icon_sz - dh) * 0.5f,
                                          icon_x + (icon_sz + dw) * 0.5f, icon_y + (icon_sz + dh) * 0.5f);
                }
                dc->DrawBitmap(bmp, draw_rc, item_opacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else {
                DrawFallbackSquircleIcon(dc, icon_rc, item, app_drawer_.fmt_badge_initial.Get(), item_opacity);
            }

            // Subtle top-right ★ pin badge
            if (item.pinned) {
                const D2D1_RECT_F prc = D2D1::RectF(card.right - 22.0f, card.top + 6.0f,
                                                    card.right - 6.0f, card.top + 22.0f);
                dc->FillRoundedRectangle(D2D1::RoundedRect(prc, 8.0f, 8.0f),
                                         Brush(dc, dark_mode_ ? 0x38000000u : 0xCCFFFFFFu));
                const wchar_t star[2] = {L'\xE735', 0};
                dc->DrawText(star, 1, fmt_fluent_12_.Get(), prc, Brush(dc, pin_gold, item_opacity));
            }

            // Subtle top-left hidden eye-slash badge when viewing hidden apps
            if (item.hidden) {
                const D2D1_RECT_F hrc = D2D1::RectF(card.left + 6.0f, card.top + 6.0f,
                                                    card.left + 22.0f, card.top + 22.0f);
                dc->FillRoundedRectangle(D2D1::RoundedRect(hrc, 8.0f, 8.0f),
                                         Brush(dc, dark_mode_ ? 0x30FFFFFFu : 0x1A000000u));
                const wchar_t hg[2] = {L'\xED1A', 0};
                dc->DrawText(hg, 1, fmt_fluent_12_.Get(), hrc, Brush(dc, sec));
            }

            // Crisp centered 2-line trimmed label
            const D2D1_RECT_F lbl_rc = D2D1::RectF(card.left + 4.0f, card.top + 59.0f,
                                                   card.right - 4.0f, card.bottom - 5.0f);
            dc->DrawText(item.raw.display_name.c_str(), static_cast<UINT32>(item.raw.display_name.size()),
                         app_drawer_.fmt_app_label.Get(), lbl_rc, Brush(dc, pri, item_opacity),
                         D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // Sleek thin scrollbar at right edge of viewport
        if (lo.max_scroll_y > 1.0f) {
            const float track_h = std::max(24.0f, vp_h - 12.0f);
            const float thumb_h = std::clamp(track_h * (vp_h / std::max(vp_h, lo.content_h)), 28.0f, track_h);
            const float t = scroll_y / lo.max_scroll_y;
            const float ty = vp.top + 6.0f + (track_h - thumb_h) * t;
            const D2D1_RECT_F sbr = D2D1::RectF(vp.right - 4.0f, ty, vp.right - 1.0f, ty + thumb_h);
            dc->FillRoundedRectangle(D2D1::RoundedRect(sbr, 1.5f, 1.5f),
                                     Brush(dc, dark_mode_ ? 0x44FFFFFFu : 0x36000000u));
        }
    }

    dc->PopAxisAlignedClip();

    // -----------------------------------------------------------------------
    // 5. Right-Edge Android A-Z Quick-Jump Index Rail + Floating 44x44 Bubble
    // -----------------------------------------------------------------------
    if (lo.show_rail && !lo.rail_slots.empty()) {
        const D2D1_RECT_F rr = off_rect(lo.rail_rect);
        const bool rail_hot = app_drawer_.rail_dragging || (app_drawer_.rail_hovered_key != 0);
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(rr, 11.0f, 11.0f),
            Brush(dc, dark_mode_ ? (rail_hot ? 0x1EFFFFFFu : 0x10FFFFFFu)
                                 : (rail_hot ? 0xBAFFFFFFu : 0x76FFFFFFu)));
        StrokeCrispRR(dc, rr, 11.0f, Brush(dc, dark_mode_ ? 0x18FFFFFFu : 0x14000000u), 1.0f);

        for (const auto& sl : lo.rail_slots) {
            const D2D1_RECT_F sr = off_rect(sl.rect);
            const float rcx = (sr.left + sr.right) * 0.5f;
            const float rcy = (sr.top + sr.bottom) * 0.5f;
            if (sl.active) {
                const float r = std::min(8.0f, (sr.bottom - sr.top) * 0.48f + 1.5f);
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(rcx, rcy), r, r), Brush(dc, accent_fill));
            }
            const wchar_t ch_s[2] = {sl.key, 0};
            const uint32_t fg = sl.active ? accent_on_fill : (sl.enabled ? pri : mut);
            const float alpha = sl.active ? 1.0f : (sl.enabled ? 0.94f : 0.62f);
            dc->DrawText(ch_s, 1, app_drawer_.fmt_rail.Get(), sr, Brush(dc, fg, alpha));
        }

        // Sleek floating accent 44x44 DIP letter bubble immediately left of rail
        if (lo.show_bubble && lo.bubble_key != 0) {
            const D2D1_RECT_F br = off_rect(lo.bubble_rect);
            const float brad = 14.0f;
            // Soft ambient drop shadow behind floating bubble
            for (int si = 2; si >= 0; --si) {
                const float exp = static_cast<float>(si + 1) * 2.2f;
                const D2D1_RECT_F sh = D2D1::RectF(br.left - exp, br.top - exp + 2.0f,
                                                   br.right + exp, br.bottom + exp + 2.0f);
                dc->FillRoundedRectangle(D2D1::RoundedRect(sh, brad + exp * 0.5f, brad + exp * 0.5f),
                                         Brush(dc, 0x14000000u));
            }
            dc->FillRoundedRectangle(D2D1::RoundedRect(br, brad, brad), Brush(dc, accent_fill));
            StrokeCrispRR(dc, br, brad, Brush(dc, 0x48FFFFFFu), 1.0f);

            const wchar_t bs[2] = {lo.bubble_key, 0};
            dc->DrawText(bs, 1, app_drawer_.fmt_bubble.Get(), br, Brush(dc, accent_on_fill));
        }
    }

    // -----------------------------------------------------------------------
    // 6. Quiet Anchored Footer Bar (status / hidden count / keyboard hints)
    // -----------------------------------------------------------------------
    const float foot_div_y = std::round(oy + lo.footer_rect.top) + 0.5f;
    dc->DrawLine(D2D1::Point2F(ox + kPadX, foot_div_y), D2D1::Point2F(ox + w - kPadX, foot_div_y),
                 Brush(dc, divider), 1.0f);

    const D2D1_RECT_F fr = off_rect(lo.footer_rect);
    const uint64_t now_ms = GetTickCount64();
    std::wstring left_status;
    if (!app_drawer_.status_notice.empty() && now_ms < app_drawer_.status_notice_until_ms) {
        left_status = app_drawer_.status_notice;
    } else if (app_drawer_.scanning) {
        left_status = L"正在刷新应用列表…";
    } else if (!app_drawer_.search_query.empty()) {
        left_status = L"找到 " + std::to_wstring(app_drawer_.query.total_visible) + L" 个匹配应用";
    } else {
        left_status = L"共 " + std::to_wstring(app_drawer_.query.total_visible) + L" 个应用";
        if (app_drawer_.query.hidden_count > 0) {
            left_status += L" · 已隐藏 " + std::to_wstring(app_drawer_.query.hidden_count) + L" 个";
        }
    }

    const wchar_t* right_hint = (lo.card_w < 540)
                                    ? L"右键管理 · Enter 打开"
                                    : L"右键应用管理分类/固定 · 方向键选择 · Enter 打开";
    const float hint_w = MeasureLabelWidth(right_hint, 11.0f, dwrite_.Get(), fmt_small_right_.Get()) + 10.0f;

    dc->DrawText(left_status.c_str(), static_cast<UINT32>(left_status.size()), fmt_small_.Get(),
                 D2D1::RectF(fr.left, fr.top, std::max(fr.left + 80.0f, fr.right - hint_w - 8.0f), fr.bottom),
                 Brush(dc, (!app_drawer_.status_notice.empty() && now_ms < app_drawer_.status_notice_until_ms)
                               ? accent_text : sec),
                 D2D1_DRAW_TEXT_OPTIONS_CLIP);
    dc->DrawText(right_hint, static_cast<UINT32>(std::wcslen(right_hint)), fmt_small_right_.Get(),
                 D2D1::RectF(fr.right - hint_w, fr.top, fr.right, fr.bottom),
                 Brush(dc, mut), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

// ---------------------------------------------------------------------------
// Input & Interaction: Mouse, Scroll, A-Z Drag, Keyboard, & Fluent Menus
// ---------------------------------------------------------------------------

void DesktopOverlayController::HandleAppDrawerMouseMove(int card_x, int card_y) {
    const float fx = static_cast<float>(card_x);
    const float fy = static_cast<float>(card_y);
    const auto& lo = app_drawer_.layout;

    // Press-and-drag scrubbing on right-edge Android A-Z index rail
    if (app_drawer_.rail_dragging && lo.show_rail) {
        const wchar_t key = lo.HitTestRailKey(fx, fy, /*clamp_y=*/true);
        if (key != 0) {
            float target_y = app_drawer_.scroll_y;
            wchar_t resolved = key;
            if (lo.ResolveRailJumpScrollY(key, app_drawer_.query, target_y, resolved)) {
                app_drawer_.scroll_y = target_y;
            }
            app_drawer_.rail_hovered_key = key;
            app_drawer_.rail_bubble_key = key;
            app_drawer_.rail_bubble_y = std::clamp(fy, lo.rail_rect.top, lo.rail_rect.bottom);
            QueueVisibleAppDrawerIcons();
            Render();
        }
        return;
    }

    int new_item = lo.HitTestItem(fx, fy, app_drawer_.scroll_y);
    int new_cat = lo.HitTestCategoryPill(fx, fy);
    wchar_t new_rail = lo.HitTestRailKey(fx, fy, /*clamp_y=*/false);
    std::string new_ctrl;
    if (!app_drawer_.search_query.empty() && PtInRectF(lo.search_clear_rect, fx, fy)) {
        new_ctrl = "clear";
    } else if (PtInRectF(lo.sort_btn_rect, fx, fy)) {
        new_ctrl = "sort";
    } else if (PtInRectF(lo.view_btn_rect, fx, fy)) {
        new_ctrl = "view";
    } else if (PtInRectF(lo.cat_add_btn_rect, fx, fy)) {
        new_ctrl = "add-cat";
    } else if (lo.cat_can_scroll_left && PtInRectF(lo.cat_left_arrow_rect, fx, fy)) {
        new_ctrl = "cat-l";
        new_cat = -1;
    } else if (lo.cat_can_scroll_right && PtInRectF(lo.cat_right_arrow_rect, fx, fy)) {
        new_ctrl = "cat-r";
        new_cat = -1;
    } else if (lo.inline_editor_open && PtInRectF(lo.inline_ok_rect, fx, fy)) {
        new_ctrl = "inline-ok";
    } else if (lo.inline_editor_open && PtInRectF(lo.inline_cancel_rect, fx, fy)) {
        new_ctrl = "inline-cancel";
    } else if (app_drawer_.query.items.empty() && !app_drawer_.search_query.empty() &&
               PtInRectF(lo.empty_action_rect, fx, fy)) {
        new_ctrl = "empty-clear";
    }

    if (new_item != app_drawer_.hovered_item_idx ||
        new_cat != app_drawer_.hovered_cat_pill_idx ||
        new_rail != app_drawer_.rail_hovered_key ||
        new_ctrl != app_drawer_.hovered_control_id) {
        app_drawer_.hovered_item_idx = new_item;
        app_drawer_.hovered_cat_pill_idx = new_cat;
        app_drawer_.rail_hovered_key = new_rail;
        app_drawer_.hovered_control_id = std::move(new_ctrl);
        Render();
    }
}

void DesktopOverlayController::HandleAppDrawerLeftDown(int card_x, int card_y) {
    const float fx = static_cast<float>(card_x);
    const float fy = static_cast<float>(card_y);
    const auto lo = app_drawer_.layout; // snapshot copy before mutations

    // 1. Search clear button
    if (!app_drawer_.search_query.empty() && PtInRectF(lo.search_clear_rect, fx, fy)) {
        app_drawer_.search_query.clear();
        if (app_drawer_.inline_mode == AppDrawerInlineMode::None && popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_)) {
            SetWindowTextW(popup_edit_hwnd_, L"");
            SetFocus(popup_edit_hwnd_);
        }
        RefreshAppDrawerQuery(true, false);
        QueueVisibleAppDrawerIcons();
        Render();
        return;
    }

    // 2. Search capsule focus
    if (PtInRectF(lo.search_rect, fx, fy)) {
        if (app_drawer_.inline_mode != AppDrawerInlineMode::None) {
            CancelAppDrawerInlineCategoryEdit();
        } else if (popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_)) {
            SetFocus(popup_edit_hwnd_);
        }
        return;
    }

    // 3. Sort dropdown pill button -> Fluent radio menu
    if (PtInRectF(lo.sort_btn_rect, fx, fy)) {
        POINT anchor{ToPx(card_screen_x_ + static_cast<int>(std::lround(lo.sort_btn_rect.left))),
                     ToPx(card_screen_y_ + static_cast<int>(std::lround(lo.sort_btn_rect.bottom + 4.0f)))};
        const int cmd = TrackOverlayFluentMenu(anchor, BuildAppDrawerSortMenu(app_drawer_.catalog.State().sort_mode));
        if (cmd != kAppCmdNone) {
            ExecuteAppDrawerMenuCommand(cmd, nullptr, {}, {});
        }
        return;
    }

    // 4. View/Manage dropdown pill button -> Fluent menu
    if (PtInRectF(lo.view_btn_rect, fx, fy)) {
        POINT anchor{ToPx(card_screen_x_ + static_cast<int>(std::lround(lo.view_btn_rect.left))),
                     ToPx(card_screen_y_ + static_cast<int>(std::lround(lo.view_btn_rect.bottom + 4.0f)))};
        const int cmd = TrackOverlayFluentMenu(
            anchor, BuildAppDrawerViewManageMenu(app_drawer_.catalog.State(), app_drawer_.catalog.HiddenCount()));
        if (cmd != kAppCmdNone) {
            ExecuteAppDrawerMenuCommand(cmd, nullptr, {}, {});
        }
        return;
    }

    // 5. Inline category editor controls
    if (lo.inline_editor_open) {
        if (PtInRectF(lo.inline_ok_rect, fx, fy)) {
            CommitAppDrawerInlineCategoryEdit();
            return;
        }
        if (PtInRectF(lo.inline_cancel_rect, fx, fy)) {
            CancelAppDrawerInlineCategoryEdit();
            return;
        }
        if (PtInRectF(lo.inline_edit_rect, fx, fy)) {
            if (popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_)) SetFocus(popup_edit_hwnd_);
            return;
        }
    }

    // 6. Category '+' button (or '+ 新建分类')
    if (PtInRectF(lo.cat_add_btn_rect, fx, fy)) {
        if (app_drawer_.inline_mode == AppDrawerInlineMode::CreateCategory) {
            CancelAppDrawerInlineCategoryEdit();
        } else {
            BeginAppDrawerInlineCategoryEdit(AppDrawerInlineMode::CreateCategory);
        }
        return;
    }

    // 7. Category bar overflow arrows
    if (lo.cat_can_scroll_left && PtInRectF(lo.cat_left_arrow_rect, fx, fy)) {
        app_drawer_.cat_scroll_x = std::max(0.0f, app_drawer_.cat_scroll_x - 160.0f);
        RecomputeAppDrawerLayout();
        Render();
        return;
    }
    if (lo.cat_can_scroll_right && PtInRectF(lo.cat_right_arrow_rect, fx, fy)) {
        app_drawer_.cat_scroll_x = std::min(lo.cat_max_scroll_x, app_drawer_.cat_scroll_x + 160.0f);
        RecomputeAppDrawerLayout();
        Render();
        return;
    }

    // 8. Category pill selection
    const int cat_idx = lo.HitTestCategoryPill(fx, fy);
    if (cat_idx >= 0 && static_cast<size_t>(cat_idx) < lo.category_pills.size()) {
        const std::string chosen = lo.category_pills[static_cast<size_t>(cat_idx)].id;
        // Selecting a category tab while search is active clears search so user sees that category immediately.
        if (!app_drawer_.search_query.empty()) {
            app_drawer_.search_query.clear();
            if (app_drawer_.inline_mode == AppDrawerInlineMode::None && popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_)) {
                SetWindowTextW(popup_edit_hwnd_, L"");
            }
        }
        app_drawer_.active_category = chosen;
        if (app_drawer_.catalog.SetLastCategory(chosen)) {
            NotifyAppDrawerStateChanged();
        }
        RefreshAppDrawerQuery(true, false);
        EnsureAppDrawerCategoryVisible(chosen);
        QueueVisibleAppDrawerIcons();
        Render();
        return;
    }

    // 9. Right-edge A-Z quick-jump index rail (click OR press-and-drag)
    if (lo.show_rail && PtInRectF(lo.rail_rect, fx, fy)) {
        const wchar_t key = lo.HitTestRailKey(fx, fy, /*clamp_y=*/true);
        if (key != 0) {
            app_drawer_.rail_dragging = true;
            if (hwnd_) SetCapture(hwnd_);
            float target_y = app_drawer_.scroll_y;
            wchar_t resolved = key;
            if (lo.ResolveRailJumpScrollY(key, app_drawer_.query, target_y, resolved)) {
                app_drawer_.scroll_y = target_y;
            }
            app_drawer_.rail_hovered_key = key;
            app_drawer_.rail_bubble_key = key;
            app_drawer_.rail_bubble_y = std::clamp(fy, lo.rail_rect.top, lo.rail_rect.bottom);
            QueueVisibleAppDrawerIcons();
            Render();
        }
        return;
    }

    // 10. Empty state "清空搜索" button
    if (app_drawer_.query.items.empty() && !app_drawer_.search_query.empty() &&
        PtInRectF(lo.empty_action_rect, fx, fy)) {
        app_drawer_.search_query.clear();
        if (app_drawer_.inline_mode == AppDrawerInlineMode::None && popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_)) {
            SetWindowTextW(popup_edit_hwnd_, L"");
            SetFocus(popup_edit_hwnd_);
        }
        RefreshAppDrawerQuery(true, false);
        QueueVisibleAppDrawerIcons();
        Render();
        return;
    }

    // 11. App card left-click -> launch app + record usage + dismiss
    const int hit_idx = lo.HitTestItem(fx, fy, app_drawer_.scroll_y);
    if (hit_idx >= 0 && static_cast<size_t>(hit_idx) < app_drawer_.query.items.size()) {
        const model::AppDrawerItem item_copy = app_drawer_.query.items[static_cast<size_t>(hit_idx)];
        LaunchAppDrawerItem(item_copy, /*run_as_admin=*/false);
        return;
    }
}

void DesktopOverlayController::HandleAppDrawerLeftUp() {
    if (!app_drawer_.rail_dragging) return;
    app_drawer_.rail_dragging = false;
    app_drawer_.rail_bubble_key = 0;
    app_drawer_.rail_bubble_y = -1.0f;
    if (hwnd_ && GetCapture() == hwnd_) ReleaseCapture();
    Render();
}

void DesktopOverlayController::HandleAppDrawerRightClick(int card_x, int card_y) {
    const float fx = static_cast<float>(card_x);
    const float fy = static_cast<float>(card_y);
    const auto lo = app_drawer_.layout;
    const POINT screen_px{
        ToPx(card_screen_x_ + card_x),
        ToPx(card_screen_y_ + card_y),
    };

    // 1. App item right-click
    const int hit_idx = lo.HitTestItem(fx, fy, app_drawer_.scroll_y);
    if (hit_idx >= 0 && static_cast<size_t>(hit_idx) < app_drawer_.query.items.size()) {
        app_drawer_.selected_item_idx = hit_idx;
        Render();
        const model::AppDrawerItem item_copy = app_drawer_.query.items[static_cast<size_t>(hit_idx)];
        const bool pinned_dock = callbacks_.on_app_drawer_is_pinned_to_dock
                                     ? callbacks_.on_app_drawer_is_pinned_to_dock(item_copy.raw)
                                     : false;
        std::vector<std::string> move_cat_ids;
        auto menu_items = BuildAppDrawerItemMenu(item_copy, app_drawer_.catalog, pinned_dock, move_cat_ids);
        const int cmd = TrackOverlayFluentMenu(screen_px, std::move(menu_items));
        if (cmd != kAppCmdNone) {
            ExecuteAppDrawerMenuCommand(cmd, &item_copy, move_cat_ids, {});
        }
        return;
    }

    // 2. Category pill right-click
    const int cat_idx = lo.HitTestCategoryPill(fx, fy);
    if (cat_idx >= 0 && static_cast<size_t>(cat_idx) < lo.category_pills.size()) {
        const std::string cat_id = lo.category_pills[static_cast<size_t>(cat_idx)].id;
        auto menu_items = BuildAppDrawerCategoryMenu(cat_id);
        const int cmd = TrackOverlayFluentMenu(screen_px, std::move(menu_items));
        if (cmd != kAppCmdNone) {
            ExecuteAppDrawerMenuCommand(cmd, nullptr, {}, cat_id);
        }
        return;
    }

    // 3. Empty area right-click
    auto menu_items = BuildAppDrawerEmptyMenu(app_drawer_.catalog.State(), app_drawer_.catalog.HiddenCount());
    const int cmd = TrackOverlayFluentMenu(screen_px, std::move(menu_items));
    if (cmd != kAppCmdNone) {
        ExecuteAppDrawerMenuCommand(cmd, nullptr, {}, {});
    }
}

void DesktopOverlayController::HandleAppDrawerContextMenuKey() {
    if (app_drawer_.selected_item_idx >= 0 &&
        static_cast<size_t>(app_drawer_.selected_item_idx) < app_drawer_.query.items.size()) {
        for (const auto& box : app_drawer_.layout.items) {
            if (static_cast<int>(box.item_idx) == app_drawer_.selected_item_idx) {
                const int cx = static_cast<int>(std::lround(box.content_x + box.w * 0.5f));
                const int cy = static_cast<int>(std::lround(
                    app_drawer_.layout.grid_viewport.top + box.content_y - app_drawer_.scroll_y + box.h * 0.5f));
                HandleAppDrawerRightClick(cx, cy);
                return;
            }
        }
    }
    HandleAppDrawerRightClick(card_w_ / 2, card_h_ / 2);
}

void DesktopOverlayController::HandleAppDrawerMouseWheel(int delta, bool horizontal, int card_x, int card_y) {
    const float fx = static_cast<float>(card_x);
    const float fy = static_cast<float>(card_y);
    const auto& lo = app_drawer_.layout;

    // Horizontal scrolling on Category Pill Bar
    if ((horizontal || PtInRectF(lo.cat_bar_rect, fx, fy)) && lo.cat_max_scroll_x > 0.0f) {
        const float step = static_cast<float>(delta) * 0.55f;
        const float next = std::clamp(app_drawer_.cat_scroll_x + (horizontal ? step : -step),
                                      0.0f, lo.cat_max_scroll_x);
        if (std::abs(next - app_drawer_.cat_scroll_x) > 0.5f) {
            app_drawer_.cat_scroll_x = next;
            RecomputeAppDrawerLayout();
            Render();
        }
        return;
    }

    if (lo.max_scroll_y > 0.0f) {
        const float next = std::clamp(app_drawer_.scroll_y - static_cast<float>(delta) * 0.55f,
                                      0.0f, lo.max_scroll_y);
        if (std::abs(next - app_drawer_.scroll_y) > 0.5f) {
            app_drawer_.scroll_y = next;
            RecomputeAppDrawerLayout();
            QueueVisibleAppDrawerIcons();
            Render();
        }
    }
}

void DesktopOverlayController::EnsureAppDrawerSelectedVisible() {
    if (app_drawer_.selected_item_idx < 0) return;
    const auto& lo = app_drawer_.layout;
    const float vp_h = std::max(1.0f, lo.grid_viewport.bottom - lo.grid_viewport.top);
    for (const auto& box : lo.items) {
        if (static_cast<int>(box.item_idx) != app_drawer_.selected_item_idx) continue;
        if (box.content_y < app_drawer_.scroll_y) {
            app_drawer_.scroll_y = std::max(0.0f, box.content_y - 8.0f);
        } else if (box.content_y + box.h > app_drawer_.scroll_y + vp_h) {
            app_drawer_.scroll_y = std::clamp(box.content_y + box.h - vp_h + 8.0f, 0.0f, lo.max_scroll_y);
        }
        RecomputeAppDrawerLayout();
        QueueVisibleAppDrawerIcons();
        return;
    }
}

void DesktopOverlayController::EnsureAppDrawerCategoryVisible(std::string_view cat_id) {
    const auto& lo = app_drawer_.layout;
    if (lo.cat_max_scroll_x <= 0.0f) return;
    for (const auto& pb : lo.category_pills) {
        if (pb.id != cat_id) continue;
        const float left_edge = lo.cat_pills_clip_rect.left + 4.0f;
        const float right_edge = lo.cat_pills_clip_rect.right - 4.0f;
        if (pb.rect.left < left_edge) {
            app_drawer_.cat_scroll_x = std::clamp(app_drawer_.cat_scroll_x - (left_edge - pb.rect.left),
                                                  0.0f, lo.cat_max_scroll_x);
            RecomputeAppDrawerLayout();
        } else if (pb.rect.right > right_edge) {
            app_drawer_.cat_scroll_x = std::clamp(app_drawer_.cat_scroll_x + (pb.rect.right - right_edge),
                                                  0.0f, lo.cat_max_scroll_x);
            RecomputeAppDrawerLayout();
        }
        return;
    }
}

bool DesktopOverlayController::HandleAppDrawerKeyDown(WPARAM vk, bool from_edit) {
    // Inline category editor mode intercepts Enter / Esc first
    if (app_drawer_.inline_mode != AppDrawerInlineMode::None) {
        if (vk == VK_RETURN) {
            CommitAppDrawerInlineCategoryEdit();
            return true;
        }
        if (vk == VK_ESCAPE) {
            CancelAppDrawerInlineCategoryEdit();
            return true;
        }
        return false;
    }

    if (vk == VK_ESCAPE) {
        if (!app_drawer_.search_query.empty()) {
            app_drawer_.search_query.clear();
            if (popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_)) {
                SetWindowTextW(popup_edit_hwnd_, L"");
            }
            RefreshAppDrawerQuery(true, false);
            QueueVisibleAppDrawerIcons();
            Render();
            return true;
        }
        Dismiss();
        return true;
    }

    if (vk == VK_APPS || (vk == VK_F10 && (GetKeyState(VK_SHIFT) & 0x8000) != 0)) {
        HandleAppDrawerContextMenuKey();
        return true;
    }

    const int total = static_cast<int>(app_drawer_.query.items.size());
    if (vk == VK_RETURN) {
        if (total > 0) {
            const int idx = (app_drawer_.selected_item_idx >= 0 && app_drawer_.selected_item_idx < total)
                                ? app_drawer_.selected_item_idx
                                : 0;
            const model::AppDrawerItem item_copy = app_drawer_.query.items[static_cast<size_t>(idx)];
            LaunchAppDrawerItem(item_copy, /*run_as_admin=*/false);
        }
        return true;
    }

    // When typing inside search box with non-empty text, keep Left/Right for text caret movement!
    if (from_edit && !app_drawer_.search_query.empty() && (vk == VK_LEFT || vk == VK_RIGHT)) {
        return false;
    }

    if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN) {
        if (total <= 0) return true;
        const int cols = std::max(1, app_drawer_.layout.grid_cols);
        int cur = app_drawer_.selected_item_idx;
        if (cur < 0 || cur >= total) {
            cur = 0;
        } else if (vk == VK_RIGHT) {
            cur = std::min(total - 1, cur + 1);
        } else if (vk == VK_LEFT) {
            cur = std::max(0, cur - 1);
        } else if (vk == VK_DOWN) {
            // Find visually below item in layout (respects section row breaks cleanly!)
            const auto& boxes = app_drawer_.layout.items;
            int best = std::min(total - 1, cur + cols);
            const AppDrawerItemBox* cur_box = nullptr;
            for (const auto& b : boxes) {
                if (static_cast<int>(b.item_idx) == cur) { cur_box = &b; break; }
            }
            if (cur_box) {
                float best_dy = 1e9f;
                float best_dx = 1e9f;
                for (const auto& b : boxes) {
                    const float dy = b.content_y - cur_box->content_y;
                    if (dy <= 10.0f) continue;
                    const float dx = std::abs(b.content_x - cur_box->content_x);
                    if (dy < best_dy - 10.0f || (std::abs(dy - best_dy) <= 10.0f && dx < best_dx)) {
                        best_dy = dy;
                        best_dx = dx;
                        best = static_cast<int>(b.item_idx);
                    }
                }
            }
            cur = best;
        } else if (vk == VK_UP) {
            const auto& boxes = app_drawer_.layout.items;
            int best = std::max(0, cur - cols);
            const AppDrawerItemBox* cur_box = nullptr;
            for (const auto& b : boxes) {
                if (static_cast<int>(b.item_idx) == cur) { cur_box = &b; break; }
            }
            if (cur_box) {
                float best_dy = 1e9f;
                float best_dx = 1e9f;
                for (const auto& b : boxes) {
                    const float dy = cur_box->content_y - b.content_y;
                    if (dy <= 10.0f) continue;
                    const float dx = std::abs(b.content_x - cur_box->content_x);
                    if (dy < best_dy - 10.0f || (std::abs(dy - best_dy) <= 10.0f && dx < best_dx)) {
                        best_dy = dy;
                        best_dx = dx;
                        best = static_cast<int>(b.item_idx);
                    }
                }
            }
            cur = best;
        }
        app_drawer_.selected_item_idx = cur;
        EnsureAppDrawerSelectedVisible();
        Render();
        return true;
    }

    return false;
}

void DesktopOverlayController::HandleAppDrawerChar(wchar_t ch) {
    if (ch < 0x20 || ch == 0x7F) return;
    if (popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_)) {
        SetFocus(popup_edit_hwnd_);
        const int len = GetWindowTextLengthW(popup_edit_hwnd_);
        SendMessageW(popup_edit_hwnd_, EM_SETSEL, static_cast<WPARAM>(len), static_cast<LPARAM>(len));
        const wchar_t buf[2] = {ch, 0};
        SendMessageW(popup_edit_hwnd_, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(buf));
    }
}

void DesktopOverlayController::SyncAppDrawerEditChanged(const std::wstring& current) {
    if (app_drawer_.inline_mode != AppDrawerInlineMode::None) {
        if (current != app_drawer_.inline_text) {
            app_drawer_.inline_text = current;
            Render();
        }
        return;
    }
    if (current != app_drawer_.search_query) {
        app_drawer_.search_query = current;
        RefreshAppDrawerQuery(/*reset_scroll=*/true, /*keep_selection=*/false);
        if (!app_drawer_.search_query.empty() && !app_drawer_.query.items.empty()) {
            app_drawer_.selected_item_idx = 0;
        }
        QueueVisibleAppDrawerIcons();
        Render();
    }
}

void DesktopOverlayController::LaunchAppDrawerItem(const model::AppDrawerItem& item, bool run_as_admin) {
    if (app_drawer_.catalog.RecordLaunch(item.raw.app_id, NowUtcSeconds())) {
        NotifyAppDrawerStateChanged();
    }
    const model::AppDrawerRawItem raw_copy = item.raw;
    Dismiss();
    if (callbacks_.on_app_drawer_launch) {
        callbacks_.on_app_drawer_launch(raw_copy, run_as_admin);
    }
}

void DesktopOverlayController::ExecuteAppDrawerMenuCommand(
    int cmd, const model::AppDrawerItem* item,
    const std::vector<std::string>& move_cat_ids,
    const std::string& cat_id) {
    // 1. Dynamic "Move to Category" submenu commands
    if (cmd >= kAppCmdMoveCatBase && item != nullptr) {
        const size_t idx = static_cast<size_t>(cmd - kAppCmdMoveCatBase);
        if (idx < move_cat_ids.size()) {
            if (app_drawer_.catalog.SetManualCategory(item->raw.app_id, move_cat_ids[idx])) {
                NotifyAppDrawerStateChanged();
                RefreshAppDrawerQuery(false, true);
                QueueVisibleAppDrawerIcons();
                if (auto c = app_drawer_.catalog.FindCategory(move_cat_ids[idx])) {
                    SetAppDrawerStatusNotice(L"已移动到「" + c->name + L"」");
                }
                Render();
            }
        }
        return;
    }

    // 2. Sort mode radio commands
    if (cmd >= kAppCmdSortBase && cmd <= kAppCmdSortRecentInstalled) {
        const auto mode = static_cast<model::AppDrawerSortMode>(cmd - kAppCmdSortBase);
        if (app_drawer_.catalog.SetSortMode(mode)) {
            NotifyAppDrawerStateChanged();
            RefreshAppDrawerQuery(true, true);
            QueueVisibleAppDrawerIcons();
            Render();
        }
        return;
    }

    // 3. View mode radio commands
    if (cmd >= kAppCmdViewBase && cmd <= kAppCmdViewGroupedByAlpha) {
        const auto vmode = static_cast<model::AppDrawerViewMode>(cmd - kAppCmdViewBase);
        if (app_drawer_.catalog.SetViewMode(vmode)) {
            NotifyAppDrawerStateChanged();
            RefreshAppDrawerQuery(true, true);
            QueueVisibleAppDrawerIcons();
            Render();
        }
        return;
    }

    switch (cmd) {
    case kAppCmdOpen:
        if (item) LaunchAppDrawerItem(*item, false);
        break;
    case kAppCmdRunAdmin:
        if (item) LaunchAppDrawerItem(*item, true);
        break;
    case kAppCmdOpenLocation:
        if (item) {
            const model::AppDrawerRawItem raw_copy = item->raw;
            Dismiss();
            if (callbacks_.on_app_drawer_open_location) callbacks_.on_app_drawer_open_location(raw_copy);
        }
        break;
    case kAppCmdProperties:
        if (item) {
            const model::AppDrawerRawItem raw_copy = item->raw;
            Dismiss();
            if (callbacks_.on_app_drawer_properties) callbacks_.on_app_drawer_properties(raw_copy);
        }
        break;
    case kAppCmdTogglePinDrawer:
        if (item && app_drawer_.catalog.TogglePinned(item->raw.app_id)) {
            const bool now_pinned = !item->pinned;
            NotifyAppDrawerStateChanged();
            RefreshAppDrawerQuery(false, true);
            QueueVisibleAppDrawerIcons();
            SetAppDrawerStatusNotice(now_pinned ? L"已置顶到抽屉顶部" : L"已取消置顶");
            Render();
        }
        break;
    case kAppCmdTogglePinDock:
        if (item && callbacks_.on_app_drawer_toggle_dock_pin) {
            const bool was_pinned = callbacks_.on_app_drawer_is_pinned_to_dock
                                        ? callbacks_.on_app_drawer_is_pinned_to_dock(item->raw)
                                        : false;
            callbacks_.on_app_drawer_toggle_dock_pin(item->raw, !was_pinned);
            SetAppDrawerStatusNotice(!was_pinned ? L"已固定到 Dock 栏" : L"已从 Dock 取消固定");
            Render();
        }
        break;
    case kAppCmdResetAutoCat:
        if (item && app_drawer_.catalog.ClearManualCategory(item->raw.app_id)) {
            NotifyAppDrawerStateChanged();
            RefreshAppDrawerQuery(false, true);
            QueueVisibleAppDrawerIcons();
            SetAppDrawerStatusNotice(L"已恢复自动分类");
            Render();
        }
        break;
    case kAppCmdMoveToNewCat:
        if (item) {
            BeginAppDrawerInlineCategoryEdit(AppDrawerInlineMode::CreateCategory, {}, item->raw.app_id);
        }
        break;
    case kAppCmdToggleHide:
        if (item && app_drawer_.catalog.SetHidden(item->raw.app_id, !item->hidden)) {
            const bool now_hidden = !item->hidden;
            NotifyAppDrawerStateChanged();
            RefreshAppDrawerQuery(false, false);
            QueueVisibleAppDrawerIcons();
            SetAppDrawerStatusNotice(now_hidden ? L"已隐藏此应用" : L"已取消隐藏");
            Render();
        }
        break;
    case kAppCmdCopyPath:
        if (item) {
            const std::wstring& to_copy = !item->raw.target_path.empty()
                                              ? item->raw.target_path
                                              : item->raw.launch_uri;
            CopyTextToClipboard(to_copy);
            SetAppDrawerStatusNotice(L"已复制路径到剪贴板");
            Render();
        }
        break;
    case kAppCmdNewCat:
        BeginAppDrawerInlineCategoryEdit(AppDrawerInlineMode::CreateCategory);
        break;
    case kAppCmdRenameCat:
        if (model::IsCustomAppDrawerCategory(cat_id)) {
            BeginAppDrawerInlineCategoryEdit(AppDrawerInlineMode::RenameCategory, cat_id);
        }
        break;
    case kAppCmdDeleteCat:
        if (model::IsCustomAppDrawerCategory(cat_id) && app_drawer_.catalog.DeleteCustomCategory(cat_id)) {
            if (app_drawer_.active_category == cat_id) {
                app_drawer_.active_category = std::string(model::kAppCatAll);
                app_drawer_.catalog.SetLastCategory(app_drawer_.active_category);
            }
            NotifyAppDrawerStateChanged();
            RefreshAppDrawerQuery(true, false);
            QueueVisibleAppDrawerIcons();
            SetAppDrawerStatusNotice(L"已删除自定义分类");
            Render();
        }
        break;
    case kAppCmdToggleShowHidden:
        if (app_drawer_.catalog.SetShowHidden(!app_drawer_.catalog.State().show_hidden)) {
            NotifyAppDrawerStateChanged();
            RefreshAppDrawerQuery(false, true);
            QueueVisibleAppDrawerIcons();
            Render();
        }
        break;
    case kAppCmdRefresh:
        app_drawer_.scanning = true;
        app_drawer_.ClearGpuIcons();
        SetAppDrawerStatusNotice(L"正在刷新应用列表…", 3500);
        Render();
        if (callbacks_.on_app_drawer_request_refresh) {
            callbacks_.on_app_drawer_request_refresh();
        }
        break;
    case kAppCmdResetCategories:
        if (app_drawer_.catalog.ResetAllCategories()) {
            app_drawer_.active_category = std::string(model::kAppCatAll);
            app_drawer_.catalog.SetLastCategory(app_drawer_.active_category);
            NotifyAppDrawerStateChanged();
            RefreshAppDrawerQuery(true, false);
            QueueVisibleAppDrawerIcons();
            SetAppDrawerStatusNotice(L"已恢复默认分类");
            Render();
        }
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// High-DPI Offscreen Visual Snapshot Exporter (Acrylic + Real Liquid Glass!)
// ---------------------------------------------------------------------------

bool DesktopOverlayController::SaveAppDrawerSnapshot(
    const wchar_t* path,
    const AppDrawerSnapshotOptions& opts,
    const std::vector<model::AppDrawerRawItem>& apps,
    const model::AppDrawerState& state,
    const std::unordered_map<std::wstring, DecodedAppIcon>* synthetic_icons) {
    if (!path || !*path) return false;
    if (!EnsureRenderDevices() || !d2d_factory_ || !d2d_dc_) return false;

    const float scale = std::clamp(opts.scale, 1.0f, 3.0f);
    const int pad = 28;
    const int w = std::max(440, opts.width);
    const int h = std::max(340, opts.height);
    const int total_dip_w = w + pad * 2;
    const int total_dip_h = h + pad * 2;
    const UINT img_w = static_cast<UINT>(std::lround(static_cast<float>(total_dip_w) * scale));
    const UINT img_h = static_cast<UINT>(std::lround(static_cast<float>(total_dip_h) * scale));

    // Save previous controller state
    const float prev_scale = scale_;
    const bool prev_dark = dark_mode_;
    const bool prev_dock_ink = dock_panel_light_ink_;
    const uint32_t prev_accent = accent_argb_;
    const auto prev_beautify = beautify_settings_;
    const auto prev_host_mat = host_material_;
    const auto* prev_backdrop = backdrop_;
    ID2D1DeviceContext* prev_backdrop_dc = backdrop_owner_dc_;
    const auto prev_kind = active_kind_;
    const bool prev_dcomp = using_dcomp_;

    scale_ = scale;
    dark_mode_ = opts.dark;
    dock_panel_light_ink_ = opts.dark;
    accent_argb_ = opts.accent_argb;
    beautify_settings_.default_material = opts.material;
    beautify_settings_.card_opacity_percent = 82;
    host_material_ = opts.material;
    active_kind_ = OverlayKind::DockAppDrawer;
    using_dcomp_ = true;
    card_w_ = w;
    card_h_ = h;
    card_screen_x_ = pad;
    card_screen_y_ = pad;

    app_drawer_.ClearGpuIcons();
    app_drawer_.snapshot_icons = synthetic_icons;
    app_drawer_.catalog.SetState(state);
    app_drawer_.catalog.SetApps(apps);
    app_drawer_.scanning = opts.scanning;
    app_drawer_.has_loaded_apps = !apps.empty() || !opts.scanning;
    app_drawer_.active_category = opts.active_category.empty() ? std::string(model::kAppCatAll) : opts.active_category;
    app_drawer_.search_query = opts.search_query;
    app_drawer_.inline_mode = opts.inline_editor_open ? opts.inline_mode : AppDrawerInlineMode::None;
    app_drawer_.inline_text = opts.inline_text;
    app_drawer_.hovered_item_idx = opts.hovered_item_idx;
    app_drawer_.selected_item_idx = opts.selected_item_idx;
    app_drawer_.hovered_cat_pill_idx = -1;
    app_drawer_.hovered_control_id.clear();
    app_drawer_.rail_dragging = (opts.active_rail_bubble_key != 0);
    app_drawer_.rail_hovered_key = opts.active_rail_bubble_key;
    app_drawer_.rail_bubble_key = opts.active_rail_bubble_key;
    app_drawer_.rail_bubble_y = -1.0f;
    app_drawer_.cat_scroll_x = 0.0f;
    app_drawer_.scroll_y = opts.scroll_y;
    app_drawer_.status_notice.clear();
    app_drawer_.status_notice_until_ms = 0;

    EnsureAppDrawerTextFormats();
    RefreshAppDrawerQuery(false, false);
    if (opts.selected_item_idx >= 0 &&
        static_cast<size_t>(opts.selected_item_idx) < app_drawer_.query.items.size()) {
        app_drawer_.selected_item_idx = opts.selected_item_idx;
    }
    if (opts.active_rail_bubble_key != 0 && opts.scroll_y <= 0.0f) {
        float jump_y = 0.0f;
        wchar_t resolved = opts.active_rail_bubble_key;
        if (app_drawer_.layout.ResolveRailJumpScrollY(opts.active_rail_bubble_key, app_drawer_.query, jump_y, resolved)) {
            app_drawer_.scroll_y = jump_y;
            RecomputeAppDrawerLayout();
        }
    } else if (opts.scroll_y > 0.0f) {
        app_drawer_.scroll_y = std::clamp(opts.scroll_y, 0.0f, app_drawer_.layout.max_scroll_y);
        RecomputeAppDrawerLayout();
    }

    // Prepare real WallpaperBackdrop on d2d_dc_ so Acrylic snow-grain AND Liquid Glass HLSL refraction render 1:1!
    render::WallpaperBackdrop snap_backdrop;
    const model::WallpaperPreset scene_preset =
        (opts.material == model::CardMaterial::LiquidGlass)
            ? model::WallpaperPreset::Bloom
            : (opts.dark ? model::WallpaperPreset::Dusk : model::WallpaperPreset::Bloom);
    snap_backdrop.LoadForScreen(d2d_dc_.Get(), img_w, img_h, scene_preset, opts.dark);
    snap_backdrop.SetDipMapping(scale, 0.0f, 0.0f);
    backdrop_ = &snap_backdrop;
    backdrop_owner_dc_ = d2d_dc_.Get();

    bool ok = false;
    ComPtr<IWICImagingFactory> wic;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) && wic) {
        // Hardware offscreen GPU bitmap target -> CPU readback staging bitmap (enables real GPU Liquid Glass!)
        D2D1_BITMAP_PROPERTIES1 tgt_props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f * scale, 96.0f * scale);
        ComPtr<ID2D1Bitmap1> gpu_target;
        if (SUCCEEDED(d2d_dc_->CreateBitmap(D2D1::SizeU(img_w, img_h), nullptr, 0, &tgt_props, &gpu_target)) &&
            gpu_target) {
            ComPtr<ID2D1Image> old_target;
            d2d_dc_->GetTarget(&old_target);
            float old_dx = 96.0f, old_dy = 96.0f;
            d2d_dc_->GetDpi(&old_dx, &old_dy);
            d2d_dc_->SetTarget(gpu_target.Get());
            d2d_dc_->SetDpi(96.0f * scale, 96.0f * scale);

            d2d_dc_->BeginDraw();
            const D2D1_RECT_F full_dip = D2D1::RectF(0.0f, 0.0f, static_cast<float>(total_dip_w),
                                                     static_cast<float>(total_dip_h));
            render::WallpaperBackdrop::DrawPresetScene(d2d_factory_.Get(), d2d_dc_.Get(), full_dip,
                                                       scene_preset, opts.dark);
            click_regions_.clear();
            pulse_buttons_.clear();
            DrawMainContent(d2d_dc_.Get(), static_cast<float>(pad), static_cast<float>(pad), true);
            const HRESULT end_hr = d2d_dc_->EndDraw();

            d2d_dc_->SetTarget(old_target.Get());
            d2d_dc_->SetDpi(old_dx, old_dy);

            if (SUCCEEDED(end_hr)) {
                D2D1_BITMAP_PROPERTIES1 cpu_props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                    96.0f * scale, 96.0f * scale);
                ComPtr<ID2D1Bitmap1> cpu_bmp;
                if (SUCCEEDED(d2d_dc_->CreateBitmap(D2D1::SizeU(img_w, img_h), nullptr, 0, &cpu_props, &cpu_bmp)) &&
                    cpu_bmp && SUCCEEDED(cpu_bmp->CopyFromBitmap(nullptr, gpu_target.Get(), nullptr))) {
                    D2D1_MAPPED_RECT mapped{};
                    if (SUCCEEDED(cpu_bmp->Map(D2D1_MAP_OPTIONS_READ, &mapped)) && mapped.bits) {
                        ComPtr<IWICBitmap> wic_bmp;
                        if (SUCCEEDED(wic->CreateBitmapFromMemory(
                                img_w, img_h, GUID_WICPixelFormat32bppPBGRA,
                                mapped.pitch, mapped.pitch * img_h, mapped.bits, &wic_bmp)) && wic_bmp) {
                            ok = SaveWicBitmapToPng(wic.Get(), wic_bmp.Get(), img_w, img_h, path);
                        }
                        cpu_bmp->Unmap();
                    }
                }
            }
        }
    }

    // Restore state cleanly
    app_drawer_.ClearGpuIcons();
    app_drawer_.snapshot_icons = nullptr;
    snap_backdrop.ReleaseDeviceResources();
    backdrop_ = prev_backdrop;
    backdrop_owner_dc_ = prev_backdrop_dc;
    scale_ = prev_scale;
    dark_mode_ = prev_dark;
    dock_panel_light_ink_ = prev_dock_ink;
    accent_argb_ = prev_accent;
    beautify_settings_ = prev_beautify;
    host_material_ = prev_host_mat;
    active_kind_ = prev_kind;
    using_dcomp_ = prev_dcomp;
    return ok;
}

} // namespace pulse::desktop::overlays
