// dock_app_drawer.cpp - Dock Applications Drawer inside DesktopOverlayController: one search header with a
// "more" menu, a left category sidebar, a "frequent" row + continuous name-ordered grid (or a best-match
// card while searching), a slim footer, inline category create/rename bar, async icon upload budget
// (<= 12/frame, LRU 256), full keyboard navigation, and native Fluent right-click context menus.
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
constexpr float kHeaderH = 68.0f;
constexpr float kInlineBarH = 42.0f;
constexpr float kFooterH = 36.0f;
constexpr float kSideW = 156.0f;
constexpr float kSideWCompact = 132.0f;
constexpr float kSideRowH = 34.0f;
constexpr float kSideRowGap = 2.0f;
constexpr float kSectionHeaderH = 28.0f;
constexpr float kGridCellH = 106.0f;
constexpr float kFrequentCellH = 112.0f;
constexpr float kGridIcon = 52.0f;
constexpr float kFrequentIcon = 58.0f;
constexpr float kBestIcon = 64.0f;
constexpr float kNewInstallSeconds = 7.0f * 86400.0f;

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
    const float rad = std::max(6.0f, (rc.right - rc.left) * 0.23f);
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


namespace {

bool HasSearchText(std::wstring_view s) noexcept {
    for (wchar_t c : s) {
        if (!std::iswspace(c)) return true;
    }
    return false;
}

std::wstring LowerCopy(std::wstring_view s) {
    std::wstring out(s);
    for (auto& c : out) c = static_cast<wchar_t>(std::towlower(c));
    return out;
}

std::wstring FirstSearchToken(std::wstring_view q) {
    size_t i = 0;
    while (i < q.size() && std::iswspace(q[i])) ++i;
    size_t j = i;
    while (j < q.size() && !std::iswspace(q[j])) ++j;
    return std::wstring(q.substr(i, j - i));
}

// Matched part of the display name for the best-match card: a literal hit of the first search token, or
// the run of Hanzi whose Pinyin initials matched.
void ComputeBestHighlight(const model::AppDrawerItem& item, std::wstring_view query, int& begin, int& len) {
    begin = 0;
    len = 0;
    const std::wstring tok = LowerCopy(FirstSearchToken(query));
    if (tok.empty()) return;
    const std::wstring name = LowerCopy(item.raw.display_name);
    if (const size_t p = name.find(tok); p != std::wstring::npos) {
        begin = static_cast<int>(p);
        len = static_cast<int>(tok.size());
        return;
    }
    std::vector<size_t> pos;
    for (size_t i = 0; i < item.raw.display_name.size(); ++i) {
        const wchar_t c = item.raw.display_name[i];
        if (model::ComputePinyinInitial(c) == 0) continue;
        if (c < 0x2E80) return;
        pos.push_back(i);
    }
    if (pos.empty() || pos.size() != item.pinyin_initials.size()) return;
    const size_t p = item.pinyin_initials.find(tok);
    if (p == std::wstring::npos || p + tok.size() > pos.size()) return;
    begin = static_cast<int>(pos[p]);
    len = static_cast<int>(pos[p + tok.size() - 1] + 1) - begin;
}

} // namespace

int AppDrawerLayout::HitTestItem(float card_x, float card_y, float scroll_y) const noexcept {
    if (!PtInRectF(grid_viewport, card_x, card_y)) return -1;
    const float cy = (card_y - grid_viewport.top) + scroll_y;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& box = items[i];
        if (card_x >= box.content_x && card_x < box.content_x + box.w &&
            cy >= box.content_y && cy < box.content_y + box.h) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int AppDrawerLayout::HitTestSideRow(float card_x, float card_y) const noexcept {
    if (!PtInRectF(side_rect, card_x, card_y)) return -1;
    for (size_t i = 0; i < side_rows.size(); ++i) {
        // Scrolled category rows are clipped above the pinned "+ 新建分类" row.
        if (!side_rows[i].is_add && card_y >= side_separator_y) continue;
        if (PtInRectF(side_rows[i].rect, card_x, card_y)) return static_cast<int>(i);
    }
    return -1;
}

int AppDrawerLayout::HitTestBestButton(float card_x, float card_y, float scroll_y) const noexcept {
    if (!best.present || !PtInRectF(grid_viewport, card_x, card_y)) return 0;
    const float cy = (card_y - grid_viewport.top) + scroll_y;
    auto hit = [&](const D2D1_RECT_F& r) {
        return card_x >= r.left && card_x < r.right && cy >= r.top && cy < r.bottom;
    };
    if (hit(best.admin_btn)) return 1;
    if (hit(best.location_btn)) return 2;
    if (hit(best.open_btn)) return 3;
    return 0;
}

float AppDrawerLayout::SectionContentY(std::string_view section_id) const noexcept {
    for (const auto& sb : sections) {
        if (sb.id == section_id) return sb.content_y;
    }
    return -1.0f;
}

AppDrawerLayout ComputeAppDrawerLayout(const model::AppDrawerCatalog& catalog,
                                       const model::AppDrawerQueryResult& query,
                                       const AppDrawerLayoutInput& in,
                                       IDWriteFactory* dwrite,
                                       IDWriteTextFormat* small_fmt) {
    AppDrawerLayout lo;
    lo.card_w = std::max(in.card_w, 320);
    lo.card_h = std::max(in.card_h, 280);
    const float w = static_cast<float>(lo.card_w);
    const float h = static_cast<float>(lo.card_h);
    lo.compact = w < 560.0f;
    const auto& state = catalog.State();
    const bool tabs = state.view_mode == model::AppDrawerViewMode::CategoryTabs;
    const bool searching = HasSearchText(in.search_query);

    // Header: search field + "more" button
    lo.header_h = kHeaderH;
    lo.more_btn_rect = D2D1::RectF(w - kPadX - 40.0f, 14.0f, w - kPadX, 54.0f);
    lo.search_rect = D2D1::RectF(kPadX, 14.0f, lo.more_btn_rect.left - 10.0f, 54.0f);
    lo.search_esc_rect = D2D1::RectF(lo.search_rect.right - 10.0f - 32.0f, 24.0f, lo.search_rect.right - 10.0f, 44.0f);
    lo.search_clear_rect = D2D1::RectF(lo.search_esc_rect.left - 6.0f - 22.0f, 25.0f,
                                       lo.search_esc_rect.left - 6.0f, 47.0f);
    lo.search_edit_rect = D2D1::RectF(lo.search_rect.left + 38.0f, 21.0f, lo.search_clear_rect.left - 6.0f, 47.0f);

    lo.body_top = kHeaderH;
    lo.inline_editor_open = in.inline_editor_open;
    if (lo.inline_editor_open) {
        lo.inline_bar_rect = D2D1::RectF(kPadX, kHeaderH + 4.0f, w - kPadX, kHeaderH + 4.0f + kInlineBarH);
        const auto& bar = lo.inline_bar_rect;
        lo.inline_cancel_rect = D2D1::RectF(bar.right - 8.0f - 52.0f, bar.top + 7.0f, bar.right - 8.0f, bar.bottom - 7.0f);
        lo.inline_ok_rect = D2D1::RectF(lo.inline_cancel_rect.left - 6.0f - 52.0f, bar.top + 7.0f,
                                        lo.inline_cancel_rect.left - 6.0f, bar.bottom - 7.0f);
        lo.inline_edit_rect = D2D1::RectF(bar.left + 92.0f, bar.top + 6.0f, lo.inline_ok_rect.left - 8.0f, bar.bottom - 6.0f);
        lo.body_top = bar.bottom + 4.0f;
    }
    lo.footer_rect = D2D1::RectF(0.0f, h - kFooterH, w, h);

    // Left category sidebar
    lo.side_w = lo.compact ? kSideWCompact : kSideW;
    lo.side_rect = D2D1::RectF(0.0f, lo.body_top, lo.side_w, lo.footer_rect.top);
    const std::string eff_cat = (in.active_category.empty() || in.active_category == model::kAppCatPinned)
                                    ? std::string(model::kAppCatAll)
                                    : in.active_category;
    const std::string highlighted = tabs ? eff_cat : std::string(model::kAppCatAll);
    {
        const auto cats = catalog.Categories(false);
        const float row_pitch = kSideRowH + kSideRowGap;
        const float rows_n = static_cast<float>(cats.size() + 1);
        // "+ 新建分类" stays pinned at the bottom of the sidebar; only the category list above it scrolls.
        const float add_bottom = lo.side_rect.bottom - 8.0f;
        const float add_top = add_bottom - kSideRowH;
        lo.side_separator_y = add_top - 6.0f;
        lo.side_content_h = 8.0f + rows_n * row_pitch + 4.0f;
        const float side_vh = std::max(1.0f, lo.side_separator_y - lo.side_rect.top);
        lo.side_max_scroll_y = std::max(0.0f, lo.side_content_h - side_vh);
        const float sscroll = std::clamp(in.side_scroll_y, 0.0f, lo.side_max_scroll_y);

        float y = lo.body_top + 8.0f - sscroll;
        auto push_row = [&](std::string id, std::wstring label, wchar_t glyph, bool custom, bool is_add) {
            AppDrawerSideRow row;
            row.active = !is_add && id == highlighted;
            row.id = std::move(id);
            row.label = std::move(label);
            row.glyph = glyph;
            row.custom = custom;
            row.is_add = is_add;
            row.rect = D2D1::RectF(10.0f, y, lo.side_w - 8.0f, y + kSideRowH);
            lo.side_rows.push_back(std::move(row));
            y += row_pitch;
        };
        push_row(std::string(model::kAppCatAll), L"全部", L'\xE71D', false, false);
        for (const auto& c : cats) {
            push_row(c.id, c.name, c.glyph, !c.builtin, false);
        }
        y = add_top;
        push_row({}, L"新建分类", L'\xE710', false, true);
    }

    // Scrolling content area & footer link
    const float ax0 = lo.side_w + 14.0f;
    const float ax1 = w - 18.0f;
    const float aw = std::max(120.0f, ax1 - ax0);
    const int cols = std::clamp(static_cast<int>(std::floor(aw / 80.0f)), 3, 6);
    lo.grid_cols = cols;
    lo.content_left = ax0;
    lo.content_right = ax1;
    lo.cell_w = aw / static_cast<float>(cols);
    lo.cell_h = kGridCellH;
    lo.grid_viewport = D2D1::RectF(lo.side_w + 1.0f, lo.body_top, w, lo.footer_rect.top);

    const size_t hidden_n = catalog.HiddenCount();
    if (hidden_n > 0) {
        const std::wstring link = L"隐藏的应用 (" + std::to_wstring(hidden_n) + L")";
        const float tw = MeasureLabelWidth(link, 12.0f, dwrite, small_fmt);
        lo.footer_hidden_chip_rect = D2D1::RectF(w - kPadX - tw - 16.0f, lo.footer_rect.top + 6.0f,
                                                 w - kPadX, lo.footer_rect.bottom - 6.0f);
    }

    const float vp_h = std::max(1.0f, lo.grid_viewport.bottom - lo.grid_viewport.top);
    if (query.items.empty()) {
        lo.empty_search = searching;
        const float cx = (lo.grid_viewport.left + lo.grid_viewport.right) * 0.5f;
        const float cy = (lo.grid_viewport.top + lo.grid_viewport.bottom) * 0.5f;
        if (searching) {
            lo.empty_action_rect = D2D1::RectF(cx - 46.0f, cy + 48.0f, cx + 46.0f, cy + 76.0f);
        }
        lo.content_h = 0.0f;
        lo.max_scroll_y = 0.0f;
        return lo;
    }

    float y = 6.0f;
    auto add_section = [&](std::string id, std::wstring title, std::wstring count_text, std::wstring hint,
                           wchar_t glyph) -> size_t {
        AppDrawerSectionBox sb;
        sb.id = std::move(id);
        sb.title = std::move(title);
        sb.count_text = std::move(count_text);
        sb.hint = std::move(hint);
        sb.glyph = glyph;
        sb.content_y = y;
        sb.height = kSectionHeaderH;
        lo.sections.push_back(std::move(sb));
        y += kSectionHeaderH + 4.0f;
        return lo.sections.size() - 1;
    };
    auto add_grid = [&](size_t sec_idx, const std::vector<size_t>& idxs, size_t first) {
        int n = 0;
        for (size_t k = first; k < idxs.size(); ++k, ++n) {
            AppDrawerItemBox box;
            box.item_idx = idxs[k];
            box.section_idx = sec_idx;
            box.kind = AppDrawerBoxKind::Grid;
            box.row_in_section = n / cols;
            box.col = n % cols;
            box.content_x = ax0 + static_cast<float>(box.col) * lo.cell_w;
            box.content_y = y + static_cast<float>(box.row_in_section) * kGridCellH;
            box.w = lo.cell_w;
            box.h = kGridCellH;
            box.icon_size = kGridIcon;
            box.icon_top = 10.0f;
            box.label_top = 68.0f;
            box.label_h = 30.0f;
            lo.items.push_back(box);
        }
        const int rows = (n + cols - 1) / cols;
        y += static_cast<float>(rows) * kGridCellH;
    };
    auto count_text = [](size_t n) { return std::to_wstring(n) + L" 个"; };

    const bool best_mode = searching && query.sections.size() == 1 && !query.sections[0].item_indices.empty();
    if (best_mode) {
        const auto& idxs = query.sections[0].item_indices;
        add_section("best", L"最佳匹配", {}, {}, 0);

        AppDrawerBestCard& bc = lo.best;
        bc.present = true;
        bc.show_enter_hint = !lo.compact;
        const float bx0 = ax0;
        const float bx1 = ax1;
        const float text_left = bx0 + 16.0f + kBestIcon + 14.0f;
        const float by = y;
        bc.icon_rect = D2D1::RectF(bx0 + 16.0f, by + 16.0f, bx0 + 16.0f + kBestIcon, by + 16.0f + kBestIcon);
        bc.name_rect = D2D1::RectF(text_left, by + 18.0f, bx1 - 16.0f, by + 42.0f);
        bc.sub_rect = D2D1::RectF(text_left, by + 44.0f, bx1 - 16.0f, by + 62.0f);

        constexpr float kBtnH = 30.0f;
        constexpr float kBtnGap = 8.0f;
        float admin_w = MeasureLabelWidth(L"以管理员身份运行", 12.0f, dwrite, small_fmt) + 28.0f;
        float loc_w = MeasureLabelWidth(L"打开文件位置", 12.0f, dwrite, small_fmt) + 28.0f;
        float open_w = MeasureLabelWidth(L"打开", 12.0f, dwrite, small_fmt) + 28.0f + (bc.show_enter_hint ? 46.0f : 0.0f);
        const float total_w = admin_w + loc_w + open_w + 2.0f * kBtnGap;
        float btn_left = text_left;
        float btn_top = by + 70.0f;
        float card_h = 116.0f;
        if (total_w > (bx1 - 16.0f) - text_left) {
            btn_left = bx0 + 16.0f;
            btn_top = bc.icon_rect.bottom + 12.0f;
            card_h = (btn_top - by) + kBtnH + 16.0f;
            const float avail = (bx1 - 16.0f) - btn_left;
            if (total_w > avail) {
                const float f = std::max(0.5f, (avail - 2.0f * kBtnGap) / (total_w - 2.0f * kBtnGap));
                admin_w *= f;
                loc_w *= f;
                open_w *= f;
            }
        }
        bc.admin_btn = D2D1::RectF(btn_left, btn_top, btn_left + admin_w, btn_top + kBtnH);
        bc.location_btn = D2D1::RectF(bc.admin_btn.right + kBtnGap, btn_top, bc.admin_btn.right + kBtnGap + loc_w, btn_top + kBtnH);
        bc.open_btn = D2D1::RectF(bc.location_btn.right + kBtnGap, btn_top, bc.location_btn.right + kBtnGap + open_w, btn_top + kBtnH);
        bc.rect = D2D1::RectF(bx0, by, bx1, by + card_h);
        if (idxs[0] < query.items.size()) {
            ComputeBestHighlight(query.items[idxs[0]], in.search_query, bc.highlight_begin, bc.highlight_len);
        }

        AppDrawerItemBox box;
        box.item_idx = idxs[0];
        box.section_idx = lo.sections.size() - 1;
        box.kind = AppDrawerBoxKind::Best;
        box.content_x = bx0;
        box.content_y = by;
        box.w = bx1 - bx0;
        box.h = card_h;
        box.icon_size = kBestIcon;
        lo.items.push_back(box);
        y = by + card_h + 14.0f;

        if (idxs.size() > 1) {
            const size_t sec = add_section("others", L"其他结果", count_text(idxs.size() - 1), {}, 0);
            add_grid(sec, idxs, 1);
        }
    } else if (tabs && !searching) {
        const auto& sec0 = query.sections.empty() ? model::AppDrawerSection{} : query.sections[0];
        const bool is_all = (sec0.id == "all");
        if (is_all && !query.frequent_indices.empty()) {
            const size_t fsec = add_section("frequent", L"常用", {}, L"固定的在前，其余按使用习惯", 0);
            const size_t n = std::min<size_t>(query.frequent_indices.size(), static_cast<size_t>(cols));
            for (size_t k = 0; k < n; ++k) {
                AppDrawerItemBox box;
                box.item_idx = query.frequent_indices[k];
                box.section_idx = fsec;
                box.kind = AppDrawerBoxKind::Frequent;
                box.row_in_section = 0;
                box.col = static_cast<int>(k);
                box.content_x = ax0 + static_cast<float>(k) * lo.cell_w;
                box.content_y = y;
                box.w = lo.cell_w;
                box.h = kFrequentCellH;
                box.icon_size = kFrequentIcon;
                box.icon_top = 10.0f;
                box.label_top = 74.0f;
                box.label_h = 30.0f;
                lo.items.push_back(box);
            }
            y += kFrequentCellH + 12.0f;
        }
        std::wstring hint;
        if (state.sort_mode != model::AppDrawerSortMode::Smart) {
            hint = std::wstring(model::AppDrawerSortModeLabel(state.sort_mode));
        } else if (!is_all) {
            hint = L"按使用习惯排序";
        }
        wchar_t glyph = 0;
        if (!is_all) {
            if (auto cat = catalog.FindCategory(eff_cat)) glyph = cat->glyph;
        }
        const size_t sec = add_section(sec0.id.empty() ? "all" : sec0.id, sec0.title.empty() ? L"全部应用" : sec0.title,
                                       count_text(sec0.item_indices.size()), hint, glyph);
        add_grid(sec, sec0.item_indices, 0);
    } else {
        for (const auto& qs : query.sections) {
            if (qs.item_indices.empty()) continue;
            if (!lo.sections.empty()) y += 8.0f;
            const size_t sec = add_section(qs.id, qs.title, count_text(qs.item_indices.size()), {},
                                           SectionGlyphFor(catalog, qs));
            add_grid(sec, qs.item_indices, 0);
        }
    }

    lo.content_h = y + 12.0f;
    lo.max_scroll_y = std::max(0.0f, lo.content_h - vp_h);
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

    // App labels wrap to two lines; the line cap and the ellipsis are applied by the drawer itself.
    mk(body_family, 11.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER,
       DWRITE_PARAGRAPH_ALIGNMENT_NEAR, true, false, app_drawer_.fmt_app_label);
    if (app_drawer_.fmt_app_label) {
        app_drawer_.fmt_app_label->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, 14.5f, 11.4f);
    }
    mk(body_family, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true, app_drawer_.fmt_pill);
    mk(body_family, 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true, app_drawer_.fmt_pill_bold);
    mk(body_family, 12.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true, app_drawer_.fmt_side);
    mk(body_family, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true, app_drawer_.fmt_side_bold);
    mk(body_family, 11.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true, app_drawer_.fmt_hint);
    mk(body_family, 11.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true, app_drawer_.fmt_hint_right);
    mk(display_family, 17.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true, app_drawer_.fmt_best_name);
    mk(body_family, 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true, app_drawer_.fmt_btn);
    mk(body_family, 10.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, false, app_drawer_.fmt_kbd);
    mk(display_family, 20.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, false, app_drawer_.fmt_badge_initial);
    mk(body_family, 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true, app_drawer_.fmt_section);
    mk(body_family, 13.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING,
       DWRITE_PARAGRAPH_ALIGNMENT_CENTER, false, true, app_drawer_.fmt_search_cue);
}

void DesktopOverlayController::RefreshAppDrawerQuery(bool reset_scroll, bool keep_selection) {
    std::wstring prev_selected_id;
    AppDrawerBoxKind prev_kind = AppDrawerBoxKind::Grid;
    if (keep_selection && app_drawer_.selected_box >= 0 &&
        static_cast<size_t>(app_drawer_.selected_box) < app_drawer_.layout.items.size()) {
        const auto& sb = app_drawer_.layout.items[static_cast<size_t>(app_drawer_.selected_box)];
        if (sb.item_idx < app_drawer_.query.items.size()) {
            prev_selected_id = app_drawer_.query.items[sb.item_idx].raw.app_id;
            prev_kind = sb.kind;
        }
    }

    // The old "已固定" tab is gone (pinned apps lead the 常用 row); also drop categories that no longer exist.
    if (app_drawer_.active_category == model::kAppCatPinned) {
        app_drawer_.active_category = std::string(model::kAppCatAll);
    } else if (app_drawer_.active_category != model::kAppCatAll &&
               !app_drawer_.catalog.FindCategory(app_drawer_.active_category).has_value()) {
        app_drawer_.active_category = std::string(model::kAppCatAll);
    }

    app_drawer_.query = app_drawer_.catalog.QueryDrawer(app_drawer_.active_category, app_drawer_.search_query, 0);
    if (reset_scroll) {
        app_drawer_.scroll_y = 0.0f;
    }

    app_drawer_.selected_box = -1;
    app_drawer_.hovered_box = -1;
    RecomputeAppDrawerLayout();

    if (!prev_selected_id.empty()) {
        int any_match = -1;
        for (size_t i = 0; i < app_drawer_.layout.items.size(); ++i) {
            const auto& box = app_drawer_.layout.items[i];
            if (box.item_idx >= app_drawer_.query.items.size() ||
                app_drawer_.query.items[box.item_idx].raw.app_id != prev_selected_id) {
                continue;
            }
            if (box.kind == prev_kind) {
                any_match = static_cast<int>(i);
                break;
            }
            if (any_match < 0) any_match = static_cast<int>(i);
        }
        app_drawer_.selected_box = any_match;
    }

    // The "正在运行" sub line is resolved once per query change, not per frame.
    app_drawer_.best_running = false;
    if (callbacks_.on_app_drawer_is_running && app_drawer_.layout.best.present) {
        for (const auto& box : app_drawer_.layout.items) {
            if (box.kind == AppDrawerBoxKind::Best && box.item_idx < app_drawer_.query.items.size()) {
                app_drawer_.best_running = callbacks_.on_app_drawer_is_running(app_drawer_.query.items[box.item_idx].raw);
                break;
            }
        }
    }
}

void DesktopOverlayController::RecomputeAppDrawerLayout() {
    EnsureAppDrawerTextFormats();
    AppDrawerLayoutInput in;
    in.card_w = card_w_ > 0 ? card_w_ : 700;
    in.card_h = card_h_ > 0 ? card_h_ : 560;
    in.active_category = app_drawer_.active_category;
    in.search_query = app_drawer_.search_query;
    in.inline_editor_open = (app_drawer_.inline_mode != AppDrawerInlineMode::None);
    in.scroll_y = app_drawer_.scroll_y;
    in.side_scroll_y = app_drawer_.side_scroll_y;

    app_drawer_.layout = ComputeAppDrawerLayout(
        app_drawer_.catalog, app_drawer_.query, in, dwrite_.Get(), app_drawer_.fmt_pill.Get());
    app_drawer_.side_scroll_y = std::clamp(app_drawer_.side_scroll_y, 0.0f, app_drawer_.layout.side_max_scroll_y);
    app_drawer_.scroll_y = std::clamp(app_drawer_.scroll_y, 0.0f, app_drawer_.layout.max_scroll_y);
    const int box_n = static_cast<int>(app_drawer_.layout.items.size());
    if (app_drawer_.selected_box >= box_n) app_drawer_.selected_box = -1;
    if (app_drawer_.hovered_box >= box_n) app_drawer_.hovered_box = -1;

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
                          L"搜索应用，支持拼音首字母（如 wx）",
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
    app_drawer_.side_scroll_y = 0.0f;
    app_drawer_.selected_box = -1;
    app_drawer_.hovered_box = -1;
    app_drawer_.hovered_side_idx = -1;
    app_drawer_.best_running = false;
    app_drawer_.hovered_control_id.clear();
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
        const uint32_t want_px = static_cast<uint32_t>(std::clamp(static_cast<int>(std::ceil(64.0f * scale_)), 64, 128));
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
// Rendering
// ---------------------------------------------------------------------------

void DesktopOverlayController::DrawDockAppDrawer(ID2D1DeviceContext* dc, float ox, float oy) {
    EnsureAppDrawerTextFormats();
    RecomputeAppDrawerLayout();

    const auto& lo = app_drawer_.layout;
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
    const uint32_t card_hot_bg = dark_mode_ ? 0x1AFFFFFFu : 0xBCFFFFFFu;
    const uint32_t kbd_bg = dark_mode_ ? 0x16FFFFFFu : 0x10000000u;
    const uint32_t side_active_bg = dark_mode_ ? 0x2AFFFFFFu : 0xF0FFFFFFu;

    auto off_rect = [&](const D2D1_RECT_F& r) {
        return D2D1::RectF(ox + r.left, oy + r.top, ox + r.right, oy + r.bottom);
    };
    auto fill_rr = [&](const D2D1_RECT_F& r, float rad, uint32_t argb, float opacity = 1.0f) {
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), Brush(dc, argb, opacity));
    };
    auto draw_glyph = [&](wchar_t g, const D2D1_RECT_F& r, IDWriteTextFormat* fmt, uint32_t argb, float opacity = 1.0f) {
        const wchar_t s[2] = {g, 0};
        dc->DrawText(s, 1, fmt, r, Brush(dc, argb, opacity));
    };
    auto draw_text = [&](std::wstring_view t, const D2D1_RECT_F& r, IDWriteTextFormat* fmt, uint32_t argb,
                         float opacity = 1.0f) {
        if (t.empty() || !fmt) return;
        dc->DrawText(t.data(), static_cast<UINT32>(t.size()), fmt, r, Brush(dc, argb, opacity),
                     D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    auto draw_kbd = [&](const D2D1_RECT_F& r, std::wstring_view t) {
        fill_rr(r, 6.0f, kbd_bg);
        StrokeCrispRR(dc, r, 6.0f, Brush(dc, ctrl_border), 1.0f);
        if (!t.empty()) {
            dc->DrawText(t.data(), static_cast<UINT32>(t.size()), app_drawer_.fmt_kbd.Get(), r, Brush(dc, sec));
        }
    };

    // -----------------------------------------------------------------------
    // 1. Header: one search field + "more" button
    // -----------------------------------------------------------------------
    const bool search_focused = (app_drawer_.inline_mode == AppDrawerInlineMode::None) &&
                                (!popup_edit_hwnd_ || GetFocus() == popup_edit_hwnd_ || !app_drawer_.search_query.empty());
    {
        const D2D1_RECT_F sr = off_rect(lo.search_rect);
        const float srad = 14.0f;
        fill_rr(sr, srad, input_bg);
        StrokeCrispRR(dc, sr, srad,
                      Brush(dc, search_focused ? accent_fill : input_border, search_focused ? 0.80f : 1.0f),
                      search_focused ? 1.5f : 1.0f);

        draw_glyph(L'\xE721', D2D1::RectF(sr.left + 12.0f, sr.top, sr.left + 32.0f, sr.bottom),
                   fmt_fluent_12_.Get(), search_focused ? accent_text : sec);

        // Search text / cue when the hosted child EDIT is not painting live (e.g. offscreen snapshot)
        const bool hosted_edit_live =
            (dc == d2d_dc_.Get() && app_drawer_.inline_mode == AppDrawerInlineMode::None &&
             popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_) &&
             (GetWindowLongPtrW(popup_edit_hwnd_, GWL_STYLE) & WS_VISIBLE) != 0);
        if (!hosted_edit_live) {
            const D2D1_RECT_F tr = off_rect(lo.search_edit_rect);
            if (app_drawer_.search_query.empty()) {
                draw_text(L"搜索应用，支持拼音首字母（如 wx）", tr, app_drawer_.fmt_search_cue.Get(), mut);
            } else {
                draw_text(app_drawer_.search_query, tr, app_drawer_.fmt_search_cue.Get(), pri);
            }
        }

        if (!app_drawer_.search_query.empty()) {
            const D2D1_RECT_F cr = off_rect(lo.search_clear_rect);
            const bool hot = (app_drawer_.hovered_control_id == "clear");
            fill_rr(cr, 11.0f, hot ? (dark_mode_ ? 0x32FFFFFFu : 0x20000000u) : kbd_bg);
            draw_glyph(L'\xE711', cr, fmt_fluent_12_.Get(), hot ? pri : sec);
        }
        draw_kbd(off_rect(lo.search_esc_rect), L"Esc");
    }
    {
        const D2D1_RECT_F br = off_rect(lo.more_btn_rect);
        const bool hot = (app_drawer_.hovered_control_id == "more");
        fill_rr(br, 14.0f, hot ? ctrl_hot : ctrl_bg);
        StrokeCrispRR(dc, br, 14.0f, Brush(dc, ctrl_border), 1.0f);
        draw_glyph(L'\xE712', br, fmt_fluent_15_.Get(), pri);
    }

    // -----------------------------------------------------------------------
    // 2. Inline category editor bar
    // -----------------------------------------------------------------------
    if (lo.inline_editor_open) {
        const D2D1_RECT_F bar = off_rect(lo.inline_bar_rect);
        fill_rr(bar, 10.0f, accent_fill, dark_mode_ ? 0.14f : 0.10f);
        StrokeCrispRR(dc, bar, 10.0f, Brush(dc, accent_fill, 0.45f), 1.0f);

        draw_glyph(app_drawer_.inline_mode == AppDrawerInlineMode::RenameCategory ? L'\xE8AC' : L'\xE8EC',
                   D2D1::RectF(bar.left + 10.0f, bar.top, bar.left + 26.0f, bar.bottom),
                   fmt_fluent_12_.Get(), accent_text);
        const wchar_t* mode_txt = (app_drawer_.inline_mode == AppDrawerInlineMode::RenameCategory)
                                      ? L"重命名" : L"新建分类";
        draw_text(mode_txt, D2D1::RectF(bar.left + 28.0f, bar.top, bar.left + 86.0f, bar.bottom),
                  app_drawer_.fmt_pill_bold.Get(), pri);

        const D2D1_RECT_F er = off_rect(lo.inline_edit_rect);
        fill_rr(er, 8.0f, dark_mode_ ? 0x260F141Eu : 0xF2FFFFFFu);
        StrokeCrispRR(dc, er, 8.0f, Brush(dc, accent_fill, 0.82f), 1.25f);

        const bool hosted_inline_live =
            (dc == d2d_dc_.Get() && popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_) &&
             (GetWindowLongPtrW(popup_edit_hwnd_, GWL_STYLE) & WS_VISIBLE) != 0);
        if (!hosted_inline_live) {
            const D2D1_RECT_F tr = D2D1::RectF(er.left + 8.0f, er.top, er.right - 8.0f, er.bottom);
            if (app_drawer_.inline_text.empty()) {
                draw_text(app_drawer_.inline_mode == AppDrawerInlineMode::RenameCategory ? L"输入分类名称…"
                                                                                         : L"输入新分类名称…",
                          tr, app_drawer_.fmt_search_cue.Get(), mut);
            } else {
                draw_text(app_drawer_.inline_text, tr, app_drawer_.fmt_search_cue.Get(), pri);
                const float tw = MeasureLabelWidth(app_drawer_.inline_text, 13.0f, dwrite_.Get(),
                                                   app_drawer_.fmt_search_cue.Get());
                const float caret_x = std::min(tr.right - 2.0f, tr.left + tw + 1.0f);
                dc->DrawLine(D2D1::Point2F(caret_x, er.top + 5.0f), D2D1::Point2F(caret_x, er.bottom - 5.0f),
                             Brush(dc, accent_text), 1.5f);
            }
        }
        {
            const D2D1_RECT_F okr = off_rect(lo.inline_ok_rect);
            const bool hot = (app_drawer_.hovered_control_id == "inline-ok");
            fill_rr(okr, 8.0f, hot ? BlendTowardWhite(accent_fill, 0.10f) : accent_fill);
            dc->DrawText(L"确定", 2, fmt_small_center_.Get(), okr, Brush(dc, accent_on_fill));
        }
        {
            const D2D1_RECT_F ccr = off_rect(lo.inline_cancel_rect);
            const bool hot = (app_drawer_.hovered_control_id == "inline-cancel");
            fill_rr(ccr, 8.0f, hot ? ctrl_hot : ctrl_bg);
            StrokeCrispRR(dc, ccr, 8.0f, Brush(dc, ctrl_border), 1.0f);
            dc->DrawText(L"取消", 2, fmt_small_center_.Get(), ccr, Brush(dc, pri));
        }
    }

    // Header hairline
    {
        const float y = std::round(oy + lo.header_h) - 0.5f;
        dc->DrawLine(D2D1::Point2F(ox, y), D2D1::Point2F(ox + w, y), Brush(dc, divider), 1.0f);
    }

    // -----------------------------------------------------------------------
    // 3. Category sidebar
    // -----------------------------------------------------------------------
    {
        const D2D1_RECT_F side = off_rect(lo.side_rect);
        const D2D1_RECT_F side_list = D2D1::RectF(side.left, side.top, side.right,
                                                  std::min(side.bottom, std::round(oy + lo.side_separator_y)));
        dc->PushAxisAlignedClip(side_list, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        bool list_clip_active = true;
        for (size_t i = 0; i < lo.side_rows.size(); ++i) {
            const auto& row = lo.side_rows[i];
            if (row.is_add && list_clip_active) {
                dc->PopAxisAlignedClip();
                list_clip_active = false;
            }
            const D2D1_RECT_F rr = off_rect(row.rect);
            if (rr.bottom < side.top || rr.top > side.bottom) continue;
            const bool hot = (static_cast<int>(i) == app_drawer_.hovered_side_idx);
            const bool add_open = row.is_add && app_drawer_.inline_mode == AppDrawerInlineMode::CreateCategory;
            if (row.active) {
                fill_rr(rr, 10.0f, side_active_bg);
                StrokeCrispRR(dc, rr, 10.0f, Brush(dc, ctrl_border), 1.0f);
            } else if (hot || add_open) {
                fill_rr(rr, 10.0f, ctrl_bg);
            }
            const uint32_t glyph_fg = (row.active || row.is_add) ? accent_text : sec;
            draw_glyph(row.glyph, D2D1::RectF(rr.left + 10.0f, rr.top, rr.left + 28.0f, rr.bottom),
                       fmt_fluent_12_.Get(), glyph_fg);
            draw_text(row.label, D2D1::RectF(rr.left + 36.0f, rr.top, rr.right - 8.0f, rr.bottom),
                      row.active ? app_drawer_.fmt_side_bold.Get() : app_drawer_.fmt_side.Get(),
                      row.is_add ? sec : pri);
        }
        if (list_clip_active) dc->PopAxisAlignedClip();

        const float sy = std::round(oy + lo.side_separator_y) + 0.5f;
        if (sy > side.top && sy < side.bottom) {
            dc->DrawLine(D2D1::Point2F(ox + 14.0f, sy), D2D1::Point2F(ox + lo.side_w - 12.0f, sy),
                         Brush(dc, divider), 1.0f);
        }
        const float vx = std::round(ox + lo.side_w) + 0.5f;
        dc->DrawLine(D2D1::Point2F(vx, side.top), D2D1::Point2F(vx, side.bottom), Brush(dc, divider), 1.0f);
    }

    // -----------------------------------------------------------------------
    // 4. Scrolling content (or empty / loading state)
    // -----------------------------------------------------------------------
    const D2D1_RECT_F vp = off_rect(lo.grid_viewport);
    dc->PushAxisAlignedClip(vp, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    const auto& qry = app_drawer_.query;

    if (qry.items.empty()) {
        const float cx = (vp.left + vp.right) * 0.5f;
        const float cy = (vp.top + vp.bottom) * 0.5f;
        const D2D1_RECT_F circle = D2D1::RectF(cx - 26.0f, cy - 64.0f, cx + 26.0f, cy - 12.0f);
        fill_rr(circle, 26.0f, accent_fill, dark_mode_ ? 0.16f : 0.12f);
        draw_glyph(app_drawer_.scanning ? L'\xE71D' : (lo.empty_search ? L'\xE721' : L'\xE8EC'), circle,
                   fmt_fluent_20_.Get(), accent_text);

        std::wstring title;
        std::wstring sub;
        if (app_drawer_.scanning && !app_drawer_.has_loaded_apps) {
            title = L"正在扫描应用程序…";
            sub = L"正在后台加载已安装的桌面与应用商店程序";
        } else if (lo.empty_search) {
            title = L"没有找到 “" + app_drawer_.search_query + L"”";
            sub = L"试试输入拼音首字母，如 wx、vsc";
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
        draw_text(title, D2D1::RectF(vp.left + 20.0f, cy - 4.0f, vp.right - 20.0f, cy + 20.0f),
                  center_title ? center_title.Get() : fmt_title_.Get(), pri);
        draw_text(sub, D2D1::RectF(vp.left + 20.0f, cy + 18.0f, vp.right - 20.0f, cy + 36.0f),
                  fmt_small_center_.Get(), sec);

        if (lo.empty_search && lo.empty_action_rect.right > lo.empty_action_rect.left) {
            const D2D1_RECT_F er = off_rect(lo.empty_action_rect);
            const bool hot = (app_drawer_.hovered_control_id == "empty-clear");
            fill_rr(er, 14.0f, hot ? BlendTowardWhite(accent_fill, 0.10f) : accent_fill);
            dc->DrawText(L"清空搜索", 4, fmt_small_center_.Get(), er, Brush(dc, accent_on_fill));
        }
    } else {
        const float scroll_y = app_drawer_.scroll_y;
        const float vp_h = vp.bottom - vp.top;
        const float dy = vp.top - scroll_y; // content-space Y -> screen Y
        const int64_t now_utc = NowUtcSeconds();

        auto draw_icon = [&](const model::AppDrawerItem& item, const D2D1_RECT_F& icon_rc, float opacity) {
            const float sz = icon_rc.right - icon_rc.left;
            if (ID2D1Bitmap* bmp = GetOrUploadAppDrawerIcon(dc, item.raw.app_id)) {
                const D2D1_SIZE_F bsz = bmp->GetSize();
                D2D1_RECT_F draw_rc = icon_rc;
                if (bsz.width > 0.0f && bsz.height > 0.0f) {
                    const float ratio = std::min(sz / bsz.width, sz / bsz.height);
                    const float bw = bsz.width * ratio;
                    const float bh = bsz.height * ratio;
                    draw_rc = D2D1::RectF(icon_rc.left + (sz - bw) * 0.5f, icon_rc.top + (sz - bh) * 0.5f,
                                          icon_rc.left + (sz + bw) * 0.5f, icon_rc.top + (sz + bh) * 0.5f);
                }
                dc->DrawBitmap(bmp, draw_rc, opacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else {
                DrawFallbackSquircleIcon(dc, icon_rc, item, app_drawer_.fmt_badge_initial.Get(), opacity);
            }
        };
        auto draw_new_dot = [&](const model::AppDrawerItem& item, const D2D1_RECT_F& icon_rc) {
            const int64_t inst = item.raw.installed_utc;
            if (inst <= 0 || now_utc - inst > static_cast<int64_t>(kNewInstallSeconds)) return;
            const D2D1_POINT_2F c = D2D1::Point2F(icon_rc.right - 2.0f, icon_rc.top + 3.0f);
            dc->FillEllipse(D2D1::Ellipse(c, 6.5f, 6.5f), Brush(dc, dark_mode_ ? 0xC8202531u : 0xD8F4F6FAu));
            dc->FillEllipse(D2D1::Ellipse(c, 4.5f, 4.5f), Brush(dc, accent_fill));
        };
        // Two-line centred label: wraps, and ellipsizes the second line instead of the first.
        auto draw_label = [&](const std::wstring& text, const D2D1_RECT_F& r, uint32_t argb, float opacity) {
            IDWriteTextFormat* fmt = app_drawer_.fmt_app_label.Get();
            if (!dwrite_ || !fmt || text.empty()) return;
            const float lw = std::max(8.0f, r.right - r.left);
            auto make = [&](const std::wstring& s) {
                ComPtr<IDWriteTextLayout> l;
                dwrite_->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), fmt, lw, 200.0f, &l);
                return l;
            };
            auto lines_of = [](IDWriteTextLayout* l) -> UINT32 {
                DWRITE_TEXT_METRICS m{};
                return SUCCEEDED(l->GetMetrics(&m)) ? m.lineCount : 1u;
            };
            ComPtr<IDWriteTextLayout> layout = make(text);
            if (!layout) return;
            if (lines_of(layout.Get()) > 2) {
                size_t lo_n = 1;
                size_t hi_n = text.size();
                while (lo_n < hi_n) {
                    const size_t mid = (lo_n + hi_n + 1) / 2;
                    auto cand = make(TrimWhitespace(std::wstring_view(text).substr(0, mid)) + L"…");
                    if (cand && lines_of(cand.Get()) <= 2) lo_n = mid; else hi_n = mid - 1;
                }
                if (auto fit = make(TrimWhitespace(std::wstring_view(text).substr(0, lo_n)) + L"…")) {
                    layout = fit;
                }
            }
            dc->DrawTextLayout(D2D1::Point2F(r.left, r.top), layout.Get(), Brush(dc, argb, opacity),
                               D2D1_DRAW_TEXT_OPTIONS_CLIP);
        };

        // Section headers
        for (const auto& sb : lo.sections) {
            const float sy = dy + sb.content_y;
            if (sy + sb.height < vp.top - 8.0f || sy > vp.bottom + 8.0f) continue;
            float tx = ox + lo.content_left;
            if (sb.glyph != 0) {
                draw_glyph(sb.glyph, D2D1::RectF(tx, sy, tx + 16.0f, sy + sb.height), fmt_fluent_12_.Get(), accent_text);
                tx += 22.0f;
            }
            const float tw = MeasureLabelWidth(sb.title, 13.5f, dwrite_.Get(), app_drawer_.fmt_section.Get());
            draw_text(sb.title, D2D1::RectF(tx, sy, tx + tw + 6.0f, sy + sb.height), app_drawer_.fmt_section.Get(), pri);
            tx += tw + 10.0f;
            if (!sb.count_text.empty()) {
                const float cw = MeasureLabelWidth(sb.count_text, 11.5f, dwrite_.Get(), app_drawer_.fmt_hint.Get());
                draw_text(sb.count_text, D2D1::RectF(tx, sy, tx + cw + 6.0f, sy + sb.height), app_drawer_.fmt_hint.Get(), mut);
                tx += cw + 10.0f;
            }
            if (!sb.hint.empty() && ox + lo.content_right - tx > 40.0f) {
                draw_text(sb.hint, D2D1::RectF(tx, sy, ox + lo.content_right, sy + sb.height),
                          app_drawer_.fmt_hint_right.Get(), mut);
            }
        }

        // Grid cells and the 常用 row
        for (size_t bi = 0; bi < lo.items.size(); ++bi) {
            const auto& box = lo.items[bi];
            if (box.kind == AppDrawerBoxKind::Best || box.item_idx >= qry.items.size()) continue;
            const float top = dy + box.content_y;
            if (top + box.h < vp.top - 4.0f || top > vp.bottom + 4.0f) continue;

            const auto& item = qry.items[box.item_idx];
            const bool is_hot = static_cast<int>(bi) == app_drawer_.hovered_box;
            const bool is_sel = static_cast<int>(bi) == app_drawer_.selected_box;
            const D2D1_RECT_F cell = D2D1::RectF(ox + box.content_x + 2.0f, top + 2.0f,
                                                 ox + box.content_x + box.w - 2.0f, top + box.h - 2.0f);
            if (is_sel) {
                fill_rr(cell, 12.0f, accent_fill, dark_mode_ ? 0.22f : 0.15f);
                StrokeCrispRR(dc, cell, 12.0f, Brush(dc, accent_fill, 0.55f), 1.0f);
            } else if (is_hot) {
                fill_rr(cell, 12.0f, card_hot_bg);
            }

            const float opacity = item.hidden ? 0.52f : 1.0f;
            const float isz = box.icon_size;
            const float ix = std::round(ox + box.content_x + (box.w - isz) * 0.5f);
            const float iy = std::round(top + box.icon_top);
            const D2D1_RECT_F icon_rc = D2D1::RectF(ix, iy, ix + isz, iy + isz);
            draw_icon(item, icon_rc, opacity);
            draw_new_dot(item, icon_rc);

            if (item.hidden) {
                const D2D1_RECT_F hrc = D2D1::RectF(cell.left + 6.0f, cell.top + 6.0f, cell.left + 22.0f, cell.top + 22.0f);
                fill_rr(hrc, 8.0f, dark_mode_ ? 0x30FFFFFFu : 0x1A000000u);
                draw_glyph(L'\xED1A', hrc, fmt_fluent_12_.Get(), sec);
            }

            draw_label(item.raw.display_name,
                       D2D1::RectF(ox + box.content_x + 5.0f, top + box.label_top,
                                   ox + box.content_x + box.w - 5.0f, top + box.label_top + box.label_h),
                       pri, opacity);
        }

        // Best-match card
        if (lo.best.present) {
            const auto& bc = lo.best;
            int best_box = -1;
            for (size_t bi = 0; bi < lo.items.size(); ++bi) {
                if (lo.items[bi].kind == AppDrawerBoxKind::Best) { best_box = static_cast<int>(bi); break; }
            }
            const float ctop = dy + bc.rect.top;
            if (best_box >= 0 && ctop + (bc.rect.bottom - bc.rect.top) > vp.top - 4.0f && ctop < vp.bottom + 4.0f) {
                const auto& item = qry.items[lo.items[static_cast<size_t>(best_box)].item_idx];
                const bool sel = app_drawer_.selected_box == best_box;
                const D2D1_RECT_F card = D2D1::RectF(ox + bc.rect.left, ctop, ox + bc.rect.right,
                                                     ctop + (bc.rect.bottom - bc.rect.top));
                fill_rr(card, 16.0f, dark_mode_ ? 0x1EFFFFFFu : 0xD0FFFFFFu);
                StrokeCrispRR(dc, card, 16.0f, Brush(dc, sel ? accent_fill : ctrl_border, sel ? 0.75f : 1.0f),
                              sel ? 1.5f : 1.0f);

                const D2D1_RECT_F icon_rc = D2D1::RectF(std::round(ox + bc.icon_rect.left), std::round(dy + bc.icon_rect.top),
                                                        std::round(ox + bc.icon_rect.right), std::round(dy + bc.icon_rect.bottom));
                draw_icon(item, icon_rc, 1.0f);
                draw_new_dot(item, icon_rc);

                const D2D1_RECT_F nr = D2D1::RectF(ox + bc.name_rect.left, dy + bc.name_rect.top,
                                                   ox + bc.name_rect.right, dy + bc.name_rect.bottom);
                const std::wstring& nm = item.raw.display_name;
                ComPtr<IDWriteTextLayout> nl;
                if (dwrite_ && app_drawer_.fmt_best_name) {
                    dwrite_->CreateTextLayout(nm.c_str(), static_cast<UINT32>(nm.size()), app_drawer_.fmt_best_name.Get(),
                                              std::max(8.0f, nr.right - nr.left), nr.bottom - nr.top, &nl);
                }
                if (nl) {
                    if (bc.highlight_len > 0 && static_cast<size_t>(bc.highlight_begin + bc.highlight_len) <= nm.size()) {
                        ComPtr<ID2D1SolidColorBrush> hb;
                        dc->CreateSolidColorBrush(ArgbToColorF(accent_text), &hb);
                        if (hb) {
                            nl->SetDrawingEffect(hb.Get(), DWRITE_TEXT_RANGE{static_cast<UINT32>(bc.highlight_begin),
                                                                             static_cast<UINT32>(bc.highlight_len)});
                        }
                    }
                    dc->DrawTextLayout(D2D1::Point2F(nr.left, nr.top), nl.Get(), Brush(dc, pri),
                                       D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }

                std::wstring sub;
                if (auto cat = app_drawer_.catalog.FindCategory(item.category_id)) sub = cat->name;
                if (app_drawer_.best_running) sub += (sub.empty() ? L"正在运行" : L" · 正在运行");
                draw_text(sub, D2D1::RectF(ox + bc.sub_rect.left, dy + bc.sub_rect.top,
                                           ox + bc.sub_rect.right, dy + bc.sub_rect.bottom),
                          app_drawer_.fmt_hint.Get(), sec);

                auto draw_btn = [&](const D2D1_RECT_F& r, const wchar_t* label, bool primary, const char* id) {
                    const D2D1_RECT_F br = D2D1::RectF(ox + r.left, dy + r.top, ox + r.right, dy + r.bottom);
                    const bool hot = (app_drawer_.hovered_control_id == id);
                    if (primary) {
                        fill_rr(br, 8.0f, hot ? BlendTowardWhite(accent_fill, 0.10f) : accent_fill);
                    } else {
                        fill_rr(br, 8.0f, hot ? ctrl_hot : ctrl_bg);
                        StrokeCrispRR(dc, br, 8.0f, Brush(dc, ctrl_border), 1.0f);
                    }
                    const uint32_t fg = primary ? accent_on_fill : pri;
                    D2D1_RECT_F tr = br;
                    if (primary && bc.show_enter_hint) {
                        const D2D1_RECT_F kr = D2D1::RectF(br.right - 46.0f, br.top + 6.0f, br.right - 8.0f, br.bottom - 6.0f);
                        fill_rr(kr, 5.0f, accent_on_fill, 0.20f);
                        dc->DrawText(L"Enter", 5, app_drawer_.fmt_kbd.Get(), kr, Brush(dc, fg));
                        tr.right = br.right - 44.0f;
                    }
                    dc->DrawText(label, static_cast<UINT32>(std::wcslen(label)), app_drawer_.fmt_btn.Get(), tr,
                                 Brush(dc, fg), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                };
                draw_btn(bc.admin_btn, L"以管理员身份运行", false, "best-admin");
                draw_btn(bc.location_btn, L"打开文件位置", false, "best-location");
                draw_btn(bc.open_btn, L"打开", true, "best-open");
            }
        }

        // Thin scrollbar
        if (lo.max_scroll_y > 1.0f) {
            const float track_h = std::max(24.0f, vp_h - 12.0f);
            const float thumb_h = std::clamp(track_h * (vp_h / std::max(vp_h, lo.content_h)), 28.0f, track_h);
            const float t = scroll_y / lo.max_scroll_y;
            const float ty = vp.top + 6.0f + (track_h - thumb_h) * t;
            fill_rr(D2D1::RectF(vp.right - 5.0f, ty, vp.right - 2.0f, ty + thumb_h), 1.5f,
                    dark_mode_ ? 0x44FFFFFFu : 0x36000000u);
        }
    }

    dc->PopAxisAlignedClip();

    // -----------------------------------------------------------------------
    // 5. Slim footer: status on the left, hidden-apps link on the right
    // -----------------------------------------------------------------------
    {
        const float fy = std::round(oy + lo.footer_rect.top) - 0.5f;
        dc->DrawLine(D2D1::Point2F(ox, fy), D2D1::Point2F(ox + w, fy), Brush(dc, divider), 1.0f);

        const D2D1_RECT_F fr = off_rect(lo.footer_rect);
        const uint64_t now_ms = GetTickCount64();
        const bool notice = !app_drawer_.status_notice.empty() && now_ms < app_drawer_.status_notice_until_ms;
        std::wstring left_status;
        if (notice) {
            left_status = app_drawer_.status_notice;
        } else if (app_drawer_.scanning) {
            left_status = L"正在刷新应用列表…";
        } else if (lo.empty_search || !app_drawer_.search_query.empty()) {
            left_status = std::to_wstring(app_drawer_.query.total_visible) + L" 个结果";
        } else {
            left_status = std::to_wstring(app_drawer_.query.total_visible) + L" 个应用";
        }

        const bool has_link = lo.footer_hidden_chip_rect.right > lo.footer_hidden_chip_rect.left;
        const float text_right = has_link ? ox + lo.footer_hidden_chip_rect.left - 8.0f : fr.right - kPadX;
        draw_text(left_status, D2D1::RectF(fr.left + kPadX + 2.0f, fr.top, std::max(fr.left + 80.0f, text_right), fr.bottom),
                  app_drawer_.fmt_hint.Get(), notice ? accent_text : sec);

        if (has_link) {
            const D2D1_RECT_F cr = off_rect(lo.footer_hidden_chip_rect);
            const bool hot = (app_drawer_.hovered_control_id == "footer-hidden");
            if (hot) fill_rr(cr, 8.0f, ctrl_bg);
            const std::wstring link = L"隐藏的应用 (" + std::to_wstring(app_drawer_.catalog.HiddenCount()) + L")";
            draw_text(link, D2D1::RectF(cr.left + 8.0f, cr.top, cr.right - 8.0f, cr.bottom),
                      app_drawer_.fmt_hint_right.Get(), accent_text);
        }
    }
}

// ---------------------------------------------------------------------------
// Input & Interaction
// ---------------------------------------------------------------------------

void DesktopOverlayController::HandleAppDrawerMouseMove(int card_x, int card_y) {
    const float fx = static_cast<float>(card_x);
    const float fy = static_cast<float>(card_y);
    const auto& lo = app_drawer_.layout;

    int new_box = lo.HitTestItem(fx, fy, app_drawer_.scroll_y);
    const int new_side = lo.HitTestSideRow(fx, fy);
    std::string new_ctrl;
    if (PtInRectF(lo.more_btn_rect, fx, fy)) {
        new_ctrl = "more";
    } else if (!app_drawer_.search_query.empty() && PtInRectF(lo.search_clear_rect, fx, fy)) {
        new_ctrl = "clear";
    } else if (lo.inline_editor_open && PtInRectF(lo.inline_ok_rect, fx, fy)) {
        new_ctrl = "inline-ok";
    } else if (lo.inline_editor_open && PtInRectF(lo.inline_cancel_rect, fx, fy)) {
        new_ctrl = "inline-cancel";
    } else if (lo.empty_search && PtInRectF(lo.empty_action_rect, fx, fy)) {
        new_ctrl = "empty-clear";
    } else if (PtInRectF(lo.footer_hidden_chip_rect, fx, fy)) {
        new_ctrl = "footer-hidden";
    } else {
        switch (lo.HitTestBestButton(fx, fy, app_drawer_.scroll_y)) {
        case 1: new_ctrl = "best-admin"; break;
        case 2: new_ctrl = "best-location"; break;
        case 3: new_ctrl = "best-open"; break;
        default: break;
        }
    }

    if (new_box != app_drawer_.hovered_box || new_side != app_drawer_.hovered_side_idx ||
        new_ctrl != app_drawer_.hovered_control_id) {
        app_drawer_.hovered_box = new_box;
        app_drawer_.hovered_side_idx = new_side;
        app_drawer_.hovered_control_id = std::move(new_ctrl);
        Render();
    }
}

void DesktopOverlayController::HandleAppDrawerLeftDown(int card_x, int card_y) {
    const float fx = static_cast<float>(card_x);
    const float fy = static_cast<float>(card_y);
    const auto lo = app_drawer_.layout; // snapshot copy before mutations

    auto clear_search_text = [&]() {
        app_drawer_.search_query.clear();
        if (app_drawer_.inline_mode == AppDrawerInlineMode::None && popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_)) {
            SetWindowTextW(popup_edit_hwnd_, L"");
        }
    };

    // 1. Search clear button
    if (!app_drawer_.search_query.empty() && PtInRectF(lo.search_clear_rect, fx, fy)) {
        clear_search_text();
        if (popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_) && app_drawer_.inline_mode == AppDrawerInlineMode::None) {
            SetFocus(popup_edit_hwnd_);
        }
        RefreshAppDrawerQuery(true, false);
        QueueVisibleAppDrawerIcons();
        Render();
        return;
    }

    // 2. Search field focus
    if (PtInRectF(lo.search_rect, fx, fy)) {
        if (app_drawer_.inline_mode != AppDrawerInlineMode::None) {
            CancelAppDrawerInlineCategoryEdit();
        } else if (popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_)) {
            SetFocus(popup_edit_hwnd_);
        }
        return;
    }

    // 3. "more" button -> sort / view / manage menu
    if (PtInRectF(lo.more_btn_rect, fx, fy)) {
        POINT anchor{ToPx(card_screen_x_ + static_cast<int>(std::lround(lo.more_btn_rect.left))),
                     ToPx(card_screen_y_ + static_cast<int>(std::lround(lo.more_btn_rect.bottom + 4.0f)))};
        const int cmd = TrackOverlayFluentMenu(
            anchor, BuildAppDrawerEmptyMenu(app_drawer_.catalog.State(), app_drawer_.catalog.HiddenCount()));
        if (cmd != kAppCmdNone) {
            ExecuteAppDrawerMenuCommand(cmd, nullptr, {}, {});
        }
        return;
    }

    // 4. Inline category editor controls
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

    // 5. Footer "隐藏的应用 (N)" link
    if (PtInRectF(lo.footer_hidden_chip_rect, fx, fy)) {
        ExecuteAppDrawerMenuCommand(kAppCmdToggleShowHidden, nullptr, {}, {});
        return;
    }

    // 6. Sidebar rows
    const int side_idx = lo.HitTestSideRow(fx, fy);
    if (side_idx >= 0 && static_cast<size_t>(side_idx) < lo.side_rows.size()) {
        const auto& row = lo.side_rows[static_cast<size_t>(side_idx)];
        if (row.is_add) {
            if (app_drawer_.inline_mode == AppDrawerInlineMode::CreateCategory) {
                CancelAppDrawerInlineCategoryEdit();
            } else {
                BeginAppDrawerInlineCategoryEdit(AppDrawerInlineMode::CreateCategory);
            }
            return;
        }
        const std::string chosen = row.id;
        if (!app_drawer_.search_query.empty()) {
            clear_search_text();
        }
        const auto view_mode = app_drawer_.catalog.State().view_mode;
        if (view_mode == model::AppDrawerViewMode::GroupedByAlpha) {
            if (app_drawer_.catalog.SetViewMode(model::AppDrawerViewMode::CategoryTabs)) {
                NotifyAppDrawerStateChanged();
            }
        }
        const bool grouped_cat = view_mode == model::AppDrawerViewMode::GroupedByCat;
        if (!grouped_cat) {
            app_drawer_.active_category = chosen;
            if (app_drawer_.catalog.SetLastCategory(chosen)) {
                NotifyAppDrawerStateChanged();
            }
        }
        RefreshAppDrawerQuery(true, false);
        if (grouped_cat && chosen != model::kAppCatAll) {
            const float sy = app_drawer_.layout.SectionContentY("cat:" + chosen);
            if (sy >= 0.0f) {
                app_drawer_.scroll_y = std::clamp(sy - 6.0f, 0.0f, app_drawer_.layout.max_scroll_y);
                RecomputeAppDrawerLayout();
            }
        }
        EnsureAppDrawerCategoryVisible(chosen);
        QueueVisibleAppDrawerIcons();
        Render();
        return;
    }

    // 7. Empty-search "清空搜索" button
    if (lo.empty_search && PtInRectF(lo.empty_action_rect, fx, fy)) {
        clear_search_text();
        if (popup_edit_hwnd_ && IsWindow(popup_edit_hwnd_) && app_drawer_.inline_mode == AppDrawerInlineMode::None) {
            SetFocus(popup_edit_hwnd_);
        }
        RefreshAppDrawerQuery(true, false);
        QueueVisibleAppDrawerIcons();
        Render();
        return;
    }

    // 8. Best-match card buttons
    const int btn = lo.HitTestBestButton(fx, fy, app_drawer_.scroll_y);
    if (btn != 0) {
        for (const auto& box : lo.items) {
            if (box.kind != AppDrawerBoxKind::Best || box.item_idx >= app_drawer_.query.items.size()) continue;
            const model::AppDrawerItem item_copy = app_drawer_.query.items[box.item_idx];
            if (btn == 2) {
                ExecuteAppDrawerMenuCommand(kAppCmdOpenLocation, &item_copy, {}, {});
            } else {
                LaunchAppDrawerItem(item_copy, /*run_as_admin=*/btn == 1);
            }
            return;
        }
    }

    // 9. App cell / best card click -> launch + record usage + dismiss
    const int hit = lo.HitTestItem(fx, fy, app_drawer_.scroll_y);
    if (hit >= 0 && static_cast<size_t>(hit) < lo.items.size()) {
        const size_t item_idx = lo.items[static_cast<size_t>(hit)].item_idx;
        if (item_idx < app_drawer_.query.items.size()) {
            const model::AppDrawerItem item_copy = app_drawer_.query.items[item_idx];
            LaunchAppDrawerItem(item_copy, /*run_as_admin=*/false);
        }
    }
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
    const int hit = lo.HitTestItem(fx, fy, app_drawer_.scroll_y);
    if (hit >= 0 && static_cast<size_t>(hit) < lo.items.size() &&
        lo.items[static_cast<size_t>(hit)].item_idx < app_drawer_.query.items.size()) {
        app_drawer_.selected_box = hit;
        Render();
        const model::AppDrawerItem item_copy = app_drawer_.query.items[lo.items[static_cast<size_t>(hit)].item_idx];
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

    // 2. Sidebar category right-click
    const int side_idx = lo.HitTestSideRow(fx, fy);
    if (side_idx >= 0 && static_cast<size_t>(side_idx) < lo.side_rows.size() &&
        !lo.side_rows[static_cast<size_t>(side_idx)].is_add) {
        const std::string cat_id = lo.side_rows[static_cast<size_t>(side_idx)].id;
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
    const auto& lo = app_drawer_.layout;
    if (app_drawer_.selected_box >= 0 && static_cast<size_t>(app_drawer_.selected_box) < lo.items.size()) {
        const auto& box = lo.items[static_cast<size_t>(app_drawer_.selected_box)];
        const int cx = static_cast<int>(std::lround(box.content_x + box.w * 0.5f));
        const int cy = static_cast<int>(std::lround(lo.grid_viewport.top + box.content_y - app_drawer_.scroll_y + box.h * 0.5f));
        HandleAppDrawerRightClick(cx, cy);
        return;
    }
    HandleAppDrawerRightClick(card_w_ / 2, card_h_ / 2);
}

void DesktopOverlayController::HandleAppDrawerMouseWheel(int delta, bool horizontal, int card_x, int card_y) {
    if (horizontal) return;
    const float fx = static_cast<float>(card_x);
    const float fy = static_cast<float>(card_y);
    const auto& lo = app_drawer_.layout;

    if (PtInRectF(lo.side_rect, fx, fy)) {
        if (lo.side_max_scroll_y > 0.0f) {
            const float next = std::clamp(app_drawer_.side_scroll_y - static_cast<float>(delta) * 0.55f,
                                          0.0f, lo.side_max_scroll_y);
            if (std::abs(next - app_drawer_.side_scroll_y) > 0.5f) {
                app_drawer_.side_scroll_y = next;
                RecomputeAppDrawerLayout();
                Render();
            }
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
    const auto& lo = app_drawer_.layout;
    if (app_drawer_.selected_box < 0 || static_cast<size_t>(app_drawer_.selected_box) >= lo.items.size()) return;
    const auto& box = lo.items[static_cast<size_t>(app_drawer_.selected_box)];
    const float vp_h = std::max(1.0f, lo.grid_viewport.bottom - lo.grid_viewport.top);
    if (box.content_y < app_drawer_.scroll_y) {
        // Reaching a section's first row brings its header back into view.
        float target = box.content_y - 8.0f;
        if (box.row_in_section == 0 && box.section_idx < lo.sections.size()) {
            target = lo.sections[box.section_idx].content_y - 6.0f;
        }
        app_drawer_.scroll_y = std::max(0.0f, target);
    } else if (box.content_y + box.h > app_drawer_.scroll_y + vp_h) {
        app_drawer_.scroll_y = std::clamp(box.content_y + box.h - vp_h + 8.0f, 0.0f, lo.max_scroll_y);
    }
    RecomputeAppDrawerLayout();
    QueueVisibleAppDrawerIcons();
}

void DesktopOverlayController::EnsureAppDrawerCategoryVisible(std::string_view cat_id) {
    const auto& lo = app_drawer_.layout;
    if (lo.side_max_scroll_y <= 0.0f) return;
    for (const auto& row : lo.side_rows) {
        if (row.id != cat_id) continue;
        const float top_edge = lo.side_rect.top + 4.0f;
        const float bottom_edge = lo.side_separator_y - 4.0f;
        if (row.rect.top < top_edge) {
            app_drawer_.side_scroll_y -= (top_edge - row.rect.top);
            RecomputeAppDrawerLayout();
        } else if (row.rect.bottom > bottom_edge) {
            app_drawer_.side_scroll_y += (row.rect.bottom - bottom_edge);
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

    const auto& boxes = app_drawer_.layout.items;
    const int total = static_cast<int>(boxes.size());
    if (vk == VK_RETURN) {
        if (total > 0) {
            const int idx = (app_drawer_.selected_box >= 0 && app_drawer_.selected_box < total) ? app_drawer_.selected_box : 0;
            const size_t item_idx = boxes[static_cast<size_t>(idx)].item_idx;
            if (item_idx < app_drawer_.query.items.size()) {
                const model::AppDrawerItem item_copy = app_drawer_.query.items[item_idx];
                LaunchAppDrawerItem(item_copy, /*run_as_admin=*/false);
            }
        }
        return true;
    }

    // Typing inside the search box: keep Left/Right for the text caret.
    if (from_edit && !app_drawer_.search_query.empty() && (vk == VK_LEFT || vk == VK_RIGHT)) {
        return false;
    }

    if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN) {
        if (total <= 0) return true;
        int cur = app_drawer_.selected_box;
        if (cur < 0 || cur >= total) {
            cur = 0;
        } else if (vk == VK_RIGHT) {
            cur = std::min(total - 1, cur + 1);
        } else if (vk == VK_LEFT) {
            cur = std::max(0, cur - 1);
        } else {
            // Nearest box in the row above/below, then the closest column.
            const float sign = (vk == VK_DOWN) ? 1.0f : -1.0f;
            const auto& cb = boxes[static_cast<size_t>(cur)];
            float best_dy = 1e9f;
            float best_dx = 1e9f;
            int best = cur;
            for (int i = 0; i < total; ++i) {
                const auto& b = boxes[static_cast<size_t>(i)];
                const float dy = (b.content_y - cb.content_y) * sign;
                if (dy <= 10.0f) continue;
                const float dx = std::abs((b.content_x + b.w * 0.5f) - (cb.content_x + cb.w * 0.5f));
                if (dy < best_dy - 10.0f || (std::abs(dy - best_dy) <= 10.0f && dx < best_dx)) {
                    best_dy = dy;
                    best_dx = dx;
                    best = i;
                }
            }
            cur = best;
        }
        app_drawer_.selected_box = cur;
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
        if (!app_drawer_.search_query.empty() && !app_drawer_.layout.items.empty()) {
            app_drawer_.selected_box = 0;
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
    app_drawer_.hovered_box = -1;
    app_drawer_.selected_box = -1;
    app_drawer_.hovered_side_idx = -1;
    app_drawer_.hovered_control_id.clear();
    app_drawer_.side_scroll_y = 0.0f;
    app_drawer_.scroll_y = opts.scroll_y;
    app_drawer_.status_notice.clear();
    app_drawer_.status_notice_until_ms = 0;

    EnsureAppDrawerTextFormats();
    RefreshAppDrawerQuery(false, false);
    app_drawer_.best_running = opts.best_running;
    if (opts.selected_box >= 0 &&
        static_cast<size_t>(opts.selected_box) < app_drawer_.layout.items.size()) {
        app_drawer_.selected_box = opts.selected_box;
    }
    if (opts.hovered_box >= 0 &&
        static_cast<size_t>(opts.hovered_box) < app_drawer_.layout.items.size()) {
        app_drawer_.hovered_box = opts.hovered_box;
    }
    if (opts.scroll_y > 0.0f) {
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

