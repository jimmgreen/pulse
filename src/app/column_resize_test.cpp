#include "../ui/ui_renderer_internal.h"
#include "../common/windows_compat.h"
#include "app_prefs.h"
#include "app_model.h"
#include "media_columns_ui.h"
#include "media_props.h"
#include <algorithm>
#include <climits>
#include <cmath>
#include <filesystem>
#include <fstream>

#include "media_column_menu.h"

namespace pulse::ui {
static bool CheckMediaMenuCommands() {
    namespace mc = app::media_menu;
    app::AppPrefs prefs;
    const std::wstring path = L"C:\\mixed";
    const auto automatic = mc::Profiles(0, 0, true);
    if (automatic.children.size() != 6 || !automatic.children[0].checked ||
        automatic.children[2].command != mc::kProfile + 2) return false;
    prefs.media_views.Select(path, 2);
    if (prefs.media_views.Override(path) != 2) return false;
    auto view = mc::Resolve(prefs, path, 2);
    const auto fields = mc::FieldList(2, view, true);
    const auto music = mc::Build(prefs, path, 2, 0, 0, true, fields);
    auto row = [](const auto& rows, int slot) -> const FluentMenuItem* {
        for (const auto& r : rows) if (r.command == mc::kField + kMediaSlotBase + slot) return &r;
        return nullptr;
    };
    if (!music[1].children[2].checked || !row(music, 0) || row(music, 0)->badge_text.empty() ||
        !row(music, 4) || row(music, 4)->checked) return false;
    mc::Toggle(view, kMediaSlotBase + 4);
    prefs.media_views.Set(path, 2, view);
    if (prefs.media_views.Get(path, 2).fields != 31 || prefs.media_views.Get(path, 3).fields != 7 ||
        prefs.media_views.Get(path + L"2", 2).fields != 15) return false;
    const auto updated = mc::Build(prefs, path, 2, UINT32_MAX, 0, true, fields);
    if (!row(updated, 4) || !row(updated, 4)->checked || !updated.back().enabled ||
        updated.back().command != mc::kMediaReset || music.size() != updated.size()) return false;
    for (size_t i = 0; i < music.size(); ++i) if (music[i].command != updated[i].command) return false;
    prefs.media_views.Set(path, 2, {});
    if (prefs.media_views.Get(path, 2).fields != 15) return false;
    prefs.media_views.Select(path, -1);
    return prefs.media_views.Override(path) == -1 && prefs.media_views.Override(path + L"2") == 0;
}

static bool CheckMediaViewScope() {
    namespace mc = app::media_menu;
    app::AppPrefs prefs, copy;
    const std::wstring first = L"C:\\音乐库\\第一组";
    const std::wstring second = L"C:\\音乐库\\第二组";
    auto& views = prefs.media_views;
    auto quality = mc::PresetLayout(2, 1);
    if (!mc::Checked(quality, kMediaSlotBase + 8) || mc::Checked(quality, kMediaSlotBase + 2)) return false;
    quality.order = MoveMediaField(quality.order, 4, kMediaSlotBase, false);
    if (quality.order.front() != 4) return false;
    views.Set(first, 2, quality);
    views.Set(second, 2, mc::PresetLayout(2, 2));
    views.ToggleScope(first, 2);
    if (views.Get(second, 2) != quality || views.Get(first, 3).fields != 7) return false;
    views.Select(first, 2);
    views.Select(second, -1);
    views.profiles[1].saved[L"我的 | 视图 \"A\""] = quality;
    if (!copy.FromJson(prefs.ToJson()) || copy.media_views.Get(second, 2) != quality ||
        copy.media_views.Override(first) != 2 || copy.media_views.Override(second) != -1 ||
        copy.media_views.profiles[1].saved != views.profiles[1].saved) return false;
    copy.media_views.ToggleScope(first, 2);
    if (copy.media_views.Get(second, 2) != mc::PresetLayout(2, 2)) return false;
    copy.media_views.LoadRecord(L"1F2|9999999999999999|123|4,|C:\\bad");
    return copy.media_views.Get(L"C:\\bad", 2) == quality;
}

static bool CheckMixedModels(const std::filesystem::path& root) {
    const auto folder = std::filesystem::absolute(root / L"mixed");
    std::filesystem::create_directories(folder);
    app::Pane pane;
    auto& tab = pane.view;
    tab.current_path = tab.snapshot_path = folder.wstring();
    auto entries = std::make_shared<std::vector<fs::DirEntry>>();
    for (int count : {2, 10, 0}) {
        auto& e = entries->emplace_back();
        e.name = std::to_wstring(count) + L".obj";
        std::ofstream file(folder / e.name, std::ios::binary);
        for (int i = 0; i < count; ++i) file << "v 1 2 3\n";
        file.close();
        e.size = std::filesystem::file_size(folder / e.name);
    }
    tab.SetSnapshot(entries);
    PaneViewModel vm;
    app::FillPaneViewModel(vm, pane);
    if (vm.media_columns) return false;
    app::MediaViews views;
    views.Select(tab.current_path, 4);
    app::SetMediaColumnsEnabled(true, views);
    app::FillPaneViewModel(vm, pane);
    const auto start = GetTickCount64();
    while (app::media::Pending() && GetTickCount64() - start < 5000) Sleep(10);
    app::media::Cancel(&tab);
    if (vm.media_columns != 4 || !vm.media_cell || vm.media_cell(0, SortColumn::MediaVertices) != L"2" ||
        vm.media_cell(1, SortColumn::MediaVertices) != L"10" ||
        !vm.media_cell(2, SortColumn::MediaVertices).empty()) return false;
    auto sorted = *entries;
    const app::ScopedMediaSortFolder scope(tab.current_path);
    app::SortEntries(sorted, SortColumn::MediaVertices, SortDirection::Desc);
    if (sorted[0].name != L"10.obj" || sorted[2].name != L"0.obj") return false;
    app::SortEntries(sorted, SortColumn::MediaVertices, SortDirection::Asc);
    if (sorted[0].name != L"2.obj" || sorted[2].name != L"0.obj") return false;
    views.Select(tab.current_path, -1);
    app::SetMediaColumnsEnabled(true, views);
    app::FillPaneViewModel(vm, pane);
    return !vm.media_columns && !vm.media_cell;
}

// Exercise the native popup message loop, without moving the system pointer.
static bool CheckMediaMenuInput(FluentMenu& menu, Compositor& compositor) {
    namespace mc = app::media_menu;
    app::AppPrefs prefs;
    const std::wstring path = L"C:\\music";
    const auto fields = mc::FieldList(2, mc::Resolve(prefs, path, 2), true);
    auto rows = [&] { return mc::Build(prefs, path, 2, UINT32_MAX, 0, true, fields); };
    FluentMenuModel model;
    model.SetItems(rows());
    model.Layout(compositor.DwriteFactory(), 1.f);
    struct Probe { FluentMenu* popup; FluentMenuModel* model; };
    static thread_local Probe probe;
    probe = {&menu, &model};
    std::vector<int> toggled;
    int moved = 0, target = 0;
    bool patched = true;
    menu.SetKeepOpenHandler([&](int command) {
        toggled.push_back(command - mc::kField);
        auto view = mc::Resolve(prefs, path, 2);
        mc::Toggle(view, command - mc::kField);
        prefs.media_views.Set(path, 2, view);
        patched &= menu.ReplaceItems(rows(), false);
        return true;
    });
    menu.SetReorderHandler([&](int from, int to) { moved = from; target = to; });
    const auto timer = SetTimer(nullptr, 0, 220, [](HWND, UINT, UINT_PTR id, DWORD) {
        KillTimer(nullptr, id);
        const auto hwnd = probe.popup->MaterialWindow();
        RECT rect{};
        GetClientRect(hwnd, &rect);
        const auto& layout = *probe.model;
        const int margin = (rect.right - layout.WidthPx()) / 2;
        auto at = [&](int row) {
            return MAKELPARAM(rect.right / 2, margin + static_cast<int>(layout.RowTopPx(row) + layout.RowHeightPx(row) / 2));
        };
        for (int row : {2, 3}) {
            SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, at(row));
            SendMessageW(hwnd, WM_LBUTTONUP, 0, at(row));
        }
        SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, at(4));
        SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, at(5));
        SendMessageW(hwnd, WM_LBUTTONUP, 0, at(5));
        probe.popup->DismissImmediately();
    });
    if (timer) {
        menu.TrackPopup({60, 40}, rows());
        KillTimer(nullptr, timer);
    }
    probe = {};
    menu.SetKeepOpenHandler({});
    menu.SetReorderHandler({});
    return timer && patched && toggled == std::vector<int>{fields[0], fields[1]} &&
           moved == fields[2] && target == fields[3];
}

struct ColumnResizeUiTest {
    static bool Run(bool media_only = false) {
        const std::filesystem::path root = L"bench_data/column-resize";
        std::filesystem::create_directories(root);
        std::ofstream log(root / L"results.log");
        if (!log) return false;
        bool ok = true;
        auto check = [&](bool pass, const char* message) {
            log << (pass ? "[PASS] " : "[FAIL] ") << message << std::endl; ok &= pass;
        };
        HWND hwnd = CreateWindowExW(0, L"STATIC", L"Column resize", WS_POPUP,
            0, 0, 1200, 700, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        {
            Compositor compositor;
            if (!hwnd || !compositor.Init(hwnd)) { if (hwnd) DestroyWindow(hwnd); return false; }
            MainRenderer renderer; renderer.SetCompositor(&compositor);
            if (media_only) {
                check(CheckMediaMenuCommands(), "menu selection, checkmarks, no-room, reset and per-folder hiding");
                check(CheckMixedModels(root), "manual model profile, worker cells, numeric sorts, unknown last and hide");
                app::AppPrefs prefs, loaded;
                check(CheckMediaViewScope(), "folder, profile, named view and cross-column order persistence");
                const MediaMasks masks{0, 0x201, 0x55, 2};
                for (size_t i = 0; i < masks.size(); ++i) prefs.media_views.profiles[i].common.fields = masks[i];
                auto matches = [&](const MediaMasks& expected) {
                    for (int i = 1; i <= kMediaProfileCount; ++i)
                        if (loaded.media_views.Get({}, i).fields != expected[i - 1]) return false;
                    return true;
                };
                {
                    FluentMenu menu;
                    check(menu.Create(hwnd, &compositor, 1.0f), "create native column menu");
                    if (GetEnvironmentVariableW(L"PULSE_MEDIA_MENU_INPUT", nullptr, 0))
                        check(CheckMediaMenuInput(menu, compositor), "native popup: two live toggles then drag without a third toggle");
                    const app::AppPrefs base;
                    for (int profile : {1, 2, 3, 4}) for (bool advanced : {false, true}) {
                        const auto view = app::media_menu::Resolve(base, L"C:\\music", profile);
                        const auto fields = app::media_menu::FieldList(profile, view, advanced);
                        auto visible = UINT32_MAX & ~kDetailsColumnStatus;
                        if (profile == 3) visible &= ~(1u << static_cast<unsigned>(MainRenderer::ColumnKind::MediaFps));
                        const auto items = app::media_menu::Build(base, L"C:\\music", profile, visible,
                            kMediaSlotBase + 1, advanced, fields);
                        check(!items[1].shortcut.empty(), "profile mode visible alongside flyout arrow");
                        menu.SetTheme(profile == 4, HexColor(0x0078D4));
                        const auto shot = root / (L"menu-" + std::to_wstring(profile) +
                            (advanced ? L"-advanced.png" : L"-quick.png"));
                        check(menu.SaveDebugSnapshot(shot.c_str(), items), "render column menu");
                    }
                }
                const app::FolderSort by_faces{SortColumn::MediaFaces, SortDirection::Desc};
                prefs.folder_sorts.Set(L"C:\\media-test", by_faces);
                check(loaded.FromJson(prefs.ToJson()) && matches(masks) &&
                      loaded.folder_sorts.Find(L"C:\\media-test") == by_faces,
                      "independent masks including zero and model sort survive preferences round trip");
                check(loaded.FromJson(L"{\"media_columns\":true}") && matches(kDefaultMediaMasks),
                      "legacy preferences retain default media columns");
                WindowViewModel settings; settings.settings_open = true; settings.settings_page = 9;
                const auto settings_bounds = D2D1::RectF(0, 0, 1200, 4000);
                const auto layout = MakeSettingsLayout(settings, settings_bounds, 1.0f,
                    renderer.title_bar_height_, renderer.status_height_, &renderer.painter_);
                const auto row = layout.list_style_row[6];
                const auto hit = renderer.HitTest(settings, settings_bounds,
                    (row.left + row.right) * 0.5f, (row.top + row.bottom) * 0.5f);
                check(row.bottom > row.top && hit.region == HitTestResult::SettingsToggle && hit.index == 80,
                      "media settings row hits its dedicated toggle id 80");
                for (float scale : {1.0f, 1.5f, 2.0f}) for (int media : {1, 2, 3, 4})
                for (int width : {540, 1200, 2000}) {
                    renderer.SetScale(scale); compositor.RecreateTextFormats(scale);
                    compositor.Resize(static_cast<UINT>(width * scale), static_cast<UINT>(700 * scale));
                    const auto theme = MakeTheme(media == 4, HexColor(0x0078D4));
                    renderer.UpdateBrushes(theme); renderer.text_background_ = theme.bg;
                    renderer.painter_.BeginFrame(theme, false);
                    PaneViewModel pane; pane.view_mode = ViewMode::Details; pane.media_columns = static_cast<uint8_t>(media);
                    pane.path = L"C:\\media-test";
                    struct Sample { const wchar_t* stem; const wchar_t* ext; const wchar_t* type; };
                    constexpr Sample samples[] = {
                        {L"Photo-", L".jpg", L"JPEG"}, {L"Song-", L".mp3", L"MP3"},
                        {L"Clip-", L".mp4", L"MP4"}, {L"Mesh-", L".obj", L"OBJ"}};
                    const auto& sample = samples[media - 1];
                    for (int item_index = 0; item_index < 5; ++item_index) {
                        ListEntryView entry;
                        entry.name = sample.stem + std::to_wstring(item_index) + sample.ext;
                        entry.type_text = sample.type;
                        entry.date_text = L"2026-11-04";
                        entry.created_text = entry.accessed_text = entry.date_text;
                        entry.size_text = L"1.6 MB";
                        pane.entries.push_back(entry);
                    }
                    check(static_cast<int>(app::media::KindOfName(pane.entries.front().name)) == media,
                          "layout sample matches the selected media profile");
                    pane.media_cell = [media](int row, SortColumn col) -> std::wstring {
                        switch (col) {
                        case SortColumn::MediaTaken: return L"2026-11-04";
                        case SortColumn::MediaDims: return media == 3 ? L"1920 × 1080" : L"4000 × 2242";
                        case SortColumn::MediaCamera: return L"Camera";
                        case SortColumn::MediaTitle: return L"Song " + std::to_wstring(row);
                        case SortColumn::MediaArtist: return L"Artist";
                        case SortColumn::MediaAlbum: return L"Album";
                        case SortColumn::MediaDuration: return L"3:07";
                        case SortColumn::MediaFps: return L"29.97";
                        case SortColumn::MediaVertices: return std::to_wstring(1200 + row);
                        case SortColumn::MediaFaces: return std::to_wstring(2396 + 2 * row);
                        default: return {};
                        }
                    };
                    const auto bounds = D2D1::RectF(0, 0, width * scale, 700 * scale);
                    const auto body = renderer.PaneBodyBounds(pane, bounds);
                    renderer.SetDetailsColumns(0);
                    const auto unchecked = renderer.DetailsColumns(body, pane);
                    check(!unchecked.Has(MainRenderer::ColumnKind::Date) && !unchecked.Has(MainRenderer::ColumnKind::Size),
                          "media layout respects unchecked ordinary columns");
                    pane.media_layout.fields = 0;
                    const auto none = renderer.DetailsColumns(body, pane);
                    check(none.count == 1 && none.kinds[0] == MainRenderer::ColumnKind::Name,
                          "all media fields can be unchecked");
                    const auto fields = MainRenderer::MediaFields(media);
                    for (size_t i = 0; i < fields.size(); ++i) {
                        pane.media_layout.fields = 1u << i;
                        const auto single = renderer.DetailsColumns(body, pane);
                        check(single.count == 2 && single.kinds[1] == fields[i].kind &&
                              MainRenderer::MediaColumnSlot(fields[i].kind, media) == static_cast<int>(i) &&
                              IsMediaSortColumn(MainRenderer::MediaSortColumn(fields[i].kind)) &&
                              !MainRenderer::MediaColumnLabel(fields[i].kind, pane.media_columns).empty(),
                              "individual media field has a header, width slot and sort column");
                    }
                    if (width == 2000) {
                        renderer.SetDetailsColumns(kDetailsColumnsDefault);
                        pane.media_layout = app::media_menu::PresetLayout(media, 0);
                        pane.media_layout.order = MoveMediaField(pane.media_layout.order, 4, kMediaSlotBase, false);
                        const auto moved = renderer.DetailsColumns(body, pane);
                        check(moved.kinds[1] == MainRenderer::ColumnKind::Size &&
                              moved.kinds[2] == fields[0].kind, "ordinary column can move before media fields");
                        pane.media_layout = {};
                    }
                    pane.media_layout.fields = kDefaultMediaSelection;
                    renderer.SetDetailsColumns(kDetailsColumnsAll);
                    const auto before = renderer.DetailsColumns(body, pane);
                    if (width == 2000) {
                        using K = MainRenderer::ColumnKind;
                        check(before.Has(K::MediaVertices) == (media == 4) &&
                              before.Has(K::MediaFaces) == (media == 4) &&
                              before.Has(K::MediaCamera) == (media == 1),
                              "model and photo headers stay in their own profiles");
                    }
                    if (width >= 1200) check(before.Has(MainRenderer::ColumnKind::Date) &&
                        before.Has(MainRenderer::ColumnKind::Created) && before.Has(MainRenderer::ColumnKind::Accessed) &&
                        before.Has(MainRenderer::ColumnKind::Type), "selected ordinary columns survive media layout");
                    for (int divider = 0; divider < before.count - 1; ++divider) {
                        log << "media=" << media << " width=" << width << " scale=" << scale << " divider=" << divider << std::endl;
                        auto resized = pane;
                        resized.media_column_widths[media - 1] = renderer.ResizeMediaColumnDivider(
                            body, pane, divider, before.DividerX(divider) + 12 * scale);
                        resized.details_column_dividers = renderer.ResizeMediaDetailsColumnDivider(
                            body, pane, divider, before.DividerX(divider) + 12 * scale);
                        const auto after = renderer.DetailsColumns(body, resized);
                        check(after.count == before.count && after.kinds == before.kinds,
                              "media resize keeps visible column identity at narrow width and DPI");
                        check(std::abs(after.DividerX(divider) - before.DividerX(divider) - 12 * scale) < 0.1f,
                              "media divider follows pointer using media kind mapping");

                    }
                    pane.media_column_widths[media - 1] = renderer.ResizeMediaColumnDivider(
                        body, pane, 0, before.DividerX(0) + 12 * scale);
                    WindowViewModel vm;
                    auto* dc = compositor.Dc(); dc->BeginDraw(); dc->Clear(theme.bg);
                    renderer.DrawSinglePane(vm, pane, bounds, 0, true, false, theme);
                    check(SUCCEEDED(dc->EndDraw()), "render media columns after resize");
                    const auto shot = root / (L"media-" + std::to_wstring(media) + L"-" +
                        std::to_wstring(width) + L"-" + std::to_wstring(static_cast<int>(scale * 100)) + L".png");
                    check(compositor.SaveSnapshot(shot.c_str()), "save media renderer screenshot");
                }
                DestroyWindow(hwnd);
                return ok;
            }
#ifdef PULSE_WITH_SELFTEST
            for (float scale : {1.0f, 1.5f, 2.0f}) for (bool dark : {false, true}) for (int width : {540, 760}) {
                renderer.SetScale(scale); compositor.RecreateTextFormats(scale);
                compositor.Resize(static_cast<UINT>(width*scale), static_cast<UINT>(700*scale));
                const auto theme = MakeTheme(dark, HexColor(0x0078D4));
                renderer.UpdateBrushes(theme); renderer.text_background_ = theme.bg;
                renderer.icon_cache_.SetDeviceContext(compositor.Dc()); renderer.painter_.BeginFrame(theme, false);
                PaneViewModel pane; pane.view_mode = ViewMode::Details; pane.path = L"C:\\资料";
                pane.header_text = L"列宽拖动：原始 / 向右 / 向左";
                for (const wchar_t* name : {L"季度数据.xlsx", L"Drawing2.dwg", L"设计说明.pdf"}) {
                    ListEntryView entry; entry.name = name; entry.path = pane.path + L"\\" + name;
                    entry.type_text = L"设计文档"; entry.date_text = L"2026-09-27 18:20"; entry.size_text = L"128.5 KB";
                    pane.entries.push_back(entry);
                }
                WindowViewModel vm;
                auto* dc = compositor.Dc(); dc->BeginDraw(); dc->Clear(theme.bg);
                for (int phase = 0; phase < 3; ++phase) {
                    const auto bounds = D2D1::RectF(8*scale, (8+phase*232.0f)*scale, (width-8.0f)*scale, (232+phase*232.0f)*scale);
                    const auto body = renderer.PaneBodyBounds(pane, bounds);
                    const auto initial = renderer.DetailsColumns(body, pane);
                    for (int i = 0; i < initial.count; ++i) {
                        using K = MainRenderer::ColumnKind;
                        const int slot = initial.kinds[i] == K::Date ? 0 : initial.kinds[i] == K::Type ? 1 : initial.kinds[i] == K::Size ? 2 : -1;
                        if (slot >= 0) pane.details_column_dividers[slot] = initial.widths[i] / scale;
                    }
                    const int divider = initial.count >= 3 ? 1 : 0;
                    const float cursor = initial.DividerX(divider) + (phase == 1 ? 60.0f : phase == 2 ? -120.0f : 0.0f)*scale;
                    pane.details_column_dividers = renderer.ResizeDetailsColumnDivider(body, pane.details_column_dividers, divider, cursor);
                    const auto after = renderer.DetailsColumns(body, pane);
                    check(initial.kinds == after.kinds && initial.count == after.count, "measured production columns retain visibility through dragging");
                    renderer.DrawSinglePane(vm, pane, bounds, 0, true, false, theme);
                }
                check(SUCCEEDED(dc->EndDraw()), "render before/after column resize");
                const auto shot = root / (std::to_wstring(width) + L"-" + std::to_wstring(static_cast<int>(scale*100)) + (dark ? L"-dark.png" : L"-light.png"));
                check(compositor.SaveSnapshot(shot.c_str()), "save actual column renderer screenshot");
            }
            const auto old_mode = typography::CurrentTextRenderMode();
            const int old_font = typography::UiFontScalePercent();
            const auto old_language = l10n::preference();
            for (float scale : {1.0f, 1.5f}) for (int font : {100, 125, 90})
            for (const auto mode : {typography::TextRenderMode::Auto, typography::TextRenderMode::Sharp, typography::TextRenderMode::Smooth})
            for (const wchar_t* language : {L"en-US", L"zh-CN"}) {
                const std::wstring sample = L"2026-12-30 23:59 XLSX 路径 final-report.xlsx";
                (void)renderer.CellTextWidth(sample);
                (void)renderer.CellTextWidth(sample, true);
                (void)renderer.AutoColumnWidths();
                check(!renderer.cell_text_widths_.empty(), "prewarm real independent list text cache");
                typography::SetUiFontScale(font); typography::SetTextRenderMode(mode); l10n::SetLanguage(language);
                renderer.SetScale(scale); compositor.RecreateTextFormats(scale);
                renderer.InvalidateTypography();
                check(renderer.cell_text_widths_.empty() && renderer.auto_widths_scale_ < 0,
                      "production typography invalidation clears both independent list caches");
                MainRenderer fresh; fresh.SetCompositor(&compositor); fresh.SetScale(scale);
                const auto a = renderer.AutoColumnWidths(), b = fresh.AutoColumnWidths();
                auto close = [](float left, float right) { return std::abs(left - right) < 0.1f; };
                check(close(renderer.CellTextWidth(sample), fresh.CellTextWidth(sample)) &&
                      close(renderer.CellTextWidth(sample, true), fresh.CellTextWidth(sample, true)) &&
                      close(a.date, b.date) && close(a.type, b.type) && close(a.size, b.size) &&
                      close(a.created, b.created) && close(a.accessed, b.accessed),
                      "warmed renderer matches fresh baseline after same-DPI font backend language changes");
                if (!((font == 125 && mode == typography::TextRenderMode::Auto && std::wstring_view(language) == L"en-US") ||
                      (font == 90 && mode == typography::TextRenderMode::Smooth && std::wstring_view(language) == L"zh-CN"))) continue;
                for (bool dark : {false, true}) {
                    compositor.Resize(static_cast<UINT>(760 * scale), static_cast<UINT>(320 * scale));
                    const auto theme = MakeTheme(dark, HexColor(0x0078D4));
                    renderer.UpdateBrushes(theme); renderer.text_background_ = theme.bg;
                    renderer.painter_.BeginFrame(theme, false);
                    PaneViewModel pane; pane.view_mode = ViewMode::Details; pane.is_search = true;
                    pane.path = L"C:\\private-typography-fixture";
                    pane.header_text = L"Typography cache regression";
                    ListEntryView entry; entry.name = L"final-report-季度数据.xlsx";
                    entry.path = pane.path + L"\\a-long-parent-folder\\another-parent\\" + entry.name;
                    entry.type_text = L"Excel document"; entry.date_text = L"2026-12-30 23:59"; entry.size_text = L"1023.9 KB";
                    pane.entries.push_back(entry);
                    WindowViewModel vm;
                    auto* dc = compositor.Dc(); dc->BeginDraw(); dc->Clear(theme.bg);
                    renderer.DrawSinglePane(vm, pane, {8 * scale, 8 * scale, 752 * scale, 312 * scale}, 0, true, false, theme);
                    check(SUCCEEDED(dc->EndDraw()), "draw resized typography with real path metadata layout");
                    const auto shot = root / (L"typography-" + std::to_wstring(font) + L"-" +
                        std::to_wstring(static_cast<int>(scale * 100)) + (dark ? L"-dark.png" : L"-light.png"));
                    check(compositor.SaveSnapshot(shot.c_str()), "save real typography layout screenshot");
                }
            }
            // Type chip labels sit centered in every text rendering mode. User report:
            // with Text rendering set to Sharp / Smooth (DirectWrite) the extension was
            // drawn against the chip's left edge; Auto (LumaText) centered it.
            {
                typography::SetUiFontScale(100);
                for (float scale : {1.0f, 1.5f}) {
                    float auto_cy = -1.0f;
                    for (const auto mode : {typography::TextRenderMode::Auto, typography::TextRenderMode::Sharp,
                                            typography::TextRenderMode::Smooth}) {
                        typography::SetTextRenderMode(mode);
                        renderer.SetScale(scale); compositor.RecreateTextFormats(scale);
                        renderer.InvalidateTypography();
                        compositor.Resize(static_cast<UINT>(200 * scale), static_cast<UINT>(100 * scale));
                        const auto theme = MakeTheme(false, HexColor(0x0078D4));
                        renderer.UpdateBrushes(theme); renderer.text_background_ = theme.bg;
                        const std::wstring chip = L"DWG";
                        const float origin = std::round(40.0f * scale);
                        const auto box = D2D1::RectF(origin, origin,
                            origin + (renderer.TypeChipWidthDip(chip) - kTypeChipGapDip) * scale,
                            origin + 17.0f * scale);
                        auto* dc = compositor.Dc(); dc->BeginDraw(); dc->Clear(theme.bg);
                        renderer.DrawTypeChipLabel(dc, chip, box, HexColor(0x202020), theme.bg);
                        check(SUCCEEDED(dc->EndDraw()), "draw a type chip label");
                        ComPtr<ID2D1Image> image;
                        dc->GetTarget(&image);
                        ComPtr<ID2D1Bitmap1> target, readback;
                        HRESULT hr = image->QueryInterface(__uuidof(ID2D1Bitmap1), reinterpret_cast<void**>(&target.p));
                        if (SUCCEEDED(hr)) {
                            auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                target->GetPixelFormat(), 96, 96);
                            hr = dc->CreateBitmap(target->GetPixelSize(), nullptr, 0, &props, &readback);
                        }
                        if (SUCCEEDED(hr)) hr = readback->CopyFromBitmap(nullptr, target.get(), nullptr);
                        D2D1_MAPPED_RECT mapped{};
                        if (SUCCEEDED(hr)) hr = readback->Map(D2D1_MAP_OPTIONS_READ, &mapped);
                        check(SUCCEEDED(hr), "read type chip label pixels");
                        if (FAILED(hr)) continue;
                        // Ink = anything that is not the cleared background, searched a few
                        // pixels beyond the box so a label outside it would still be seen.
                        const uint32_t bg = reinterpret_cast<const uint32_t*>(mapped.bits)[0];
                        // Blended backgrounds may round by a step or two; only real ink counts.
                        const auto differs = [](uint32_t a, uint32_t b) {
                            for (int shift = 0; shift < 24; shift += 8) {
                                const int ca = static_cast<int>((a >> shift) & 0xFF), cb = static_cast<int>((b >> shift) & 0xFF);
                                if (std::abs(ca - cb) > 24) return true;
                            }
                            return false;
                        };
                        int min_x = INT_MAX, max_x = -1, min_y = INT_MAX, max_y = -1;
                        const int x0 = static_cast<int>(box.left - 6 * scale), x1 = static_cast<int>(box.right + 6 * scale);
                        const int y0 = static_cast<int>(box.top - 6 * scale), y1 = static_cast<int>(box.bottom + 6 * scale);
                        for (int y = y0; y < y1; ++y) {
                            const auto* row = reinterpret_cast<const uint32_t*>(mapped.bits + static_cast<size_t>(y) * mapped.pitch);
                            for (int x = x0; x < x1; ++x) {
                                if (!differs(row[x], bg)) continue;
                                min_x = std::min(min_x, x); max_x = std::max(max_x, x);
                                min_y = std::min(min_y, y); max_y = std::max(max_y, y);
                            }
                        }
                        readback->Unmap();
                        const bool found = max_x >= 0;
                        const float ink_cx = (static_cast<float>(min_x) + static_cast<float>(max_x) + 1.0f) * 0.5f;
                        const float ink_cy = (static_cast<float>(min_y) + static_cast<float>(max_y) + 1.0f) * 0.5f;
                        const float box_cx = (box.left + box.right) * 0.5f;
                        log << "[INFO] chip mode=" << static_cast<int>(mode) << " scale=" << scale
                            << " ink_x=" << min_x << ".." << max_x << " ink_y=" << min_y << ".." << max_y
                            << " box_x=" << box.left << ".." << box.right << std::endl;
                        check(found && std::abs(ink_cx - box_cx) <= 1.5f * scale,
                              "type chip label is centered horizontally in every text rendering mode");
                        if (mode == typography::TextRenderMode::Auto) auto_cy = found ? ink_cy : -1.0f;
                        else check(found && auto_cy >= 0.0f && std::abs(ink_cy - auto_cy) <= 1.5f * scale,
                                   "type chip label sits at the same height as with LumaText");
                    }
                }
            }
            typography::SetUiFontScale(old_font); typography::SetTextRenderMode(old_mode);
            l10n::SetLanguage(l10n::LanguageId(old_language));
#endif
        }
        DestroyWindow(hwnd); return ok;
    }
};
}
namespace pulse::app {
bool RunMediaColumnResizeCapture() {
    return ui::ColumnResizeUiTest::Run(true);
}
#ifdef PULSE_WITH_SELFTEST
bool RunColumnResizeUiTest() {
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(hr)) return false;
    compat::EnableDpiAwareness(); l10n::Initialize(GetModuleHandleW(nullptr), L"zh-CN");
    const bool ok = ui::ColumnResizeUiTest::Run();
    CoUninitialize(); return ok;
}
#endif
}
