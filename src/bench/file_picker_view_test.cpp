// The open dialog's own chrome: the title strip and the footer. The address
// row, sidebar and list are the main window's renderer and are tested there;
// the live window runs with pulse.exe --picker-live file|folder|image.
//
//   pulse_file_picker_view_test.exe [out_dir]
//       Checks layout and hit tests at 100%, 150% and 200% for every mode and
//       writes footer PNGs in light, dark and high contrast to out_dir
//       (default build\file-picker-visual).
//   pulse_file_picker_view_test.exe --jump-paths [out_dir]
//       Compares native and display paths in the real jump panel.
//   pulse_file_picker_view_test.exe --selection [out_dir]
//       Checks the production Pulse-selection band and writes its DPI/theme matrix.
//   pulse_file_picker_view_test.exe --save-draft [out_dir]
//       Checks naming suggestions and live/final conflicts in the production footer.

#include "../common/windows_compat.h"
#include "../common/localization.h"
#include "../ui/folder_picker_view.h"
#include "../ui/empty_state_layout.h"
#include "../ui/glass_adaptive_ink.h"

#include <cmath>
#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>

using namespace pulse::ui;

namespace {

int g_failures = 0;

void Check(bool ok, const char* what, float scale, int mode) {
    if (!ok) ++g_failures;
    if (!ok || scale == 1.0f)
        std::printf("[%s] %s (scale %.1f, mode %d)\n", ok ? "PASS" : "FAIL", what, scale, mode);
}

bool Inside(const D2D1_RECT_F& inner, const D2D1_RECT_F& outer) {
    return inner.left >= outer.left - 0.5f && inner.right <= outer.right + 0.5f &&
           inner.top >= outer.top - 0.5f && inner.bottom <= outer.bottom + 0.5f;
}

bool Overlaps(const D2D1_RECT_F& a, const D2D1_RECT_F& b) {
    return a.left < b.right - 0.5f && b.left < a.right - 0.5f &&
           a.top < b.bottom - 0.5f && b.top < a.bottom - 0.5f;
}

float CenterX(const D2D1_RECT_F& r) { return (r.left + r.right) * 0.5f; }
float CenterY(const D2D1_RECT_F& r) { return (r.top + r.bottom) * 0.5f; }

FolderPickerChrome MakeChrome(PickerMode mode) {
    FolderPickerChrome c;
    c.mode = mode;
    c.title = mode == PickerMode::File ? L"打开" : mode == PickerMode::Image ? L"选择背景图片" : L"选择文件夹";
    c.filename_label = L"文件名(N):";
    c.filter_text = L"文本文档 (*.txt; *.md)";
    c.primary_text = mode == PickerMode::Folder ? L"选择文件夹" : L"打开";
    c.cancel_text = L"取消";
    c.summary = L"将选择：C:\\Users\\Example\\Documents\\季度报告\\2026 第三季度.docx";
    c.primary_enabled = true;
    c.hosted_edit = false;
    c.filename_text = L"2026 第三季度销售报告（最终版）.docx";
    return c;
}

void CheckLayout(fluent::Painter& painter, float scale, PickerMode mode) {
    const int m = static_cast<int>(mode);
    const FolderPickerChrome chrome = MakeChrome(mode);
    for (const float w_dip : {640.0f, 1000.0f, 1600.0f}) {
        const float w = w_dip * scale, h = 640.0f * scale;
        const FolderPickerChromeLayout l = LayoutPickerChrome(w, h, chrome, painter, scale);
        const D2D1_RECT_F client = D2D1::RectF(0, 0, w, h);
        Check(std::abs((l.title.bottom - l.title.top) - kPickerTitleDip * scale) < 0.5f,
              "title strip is 40 DIP", scale, m);
        Check(std::abs((l.footer.bottom - l.footer.top) - PickerFooterDip(mode, chrome.overwrite_pending) * scale) < 0.5f,
              "footer height matches what the renderer reserves", scale, m);
        Check(l.footer.bottom == h && l.footer.right == w, "footer spans the bottom edge", scale, m);
        Check(Inside(l.close, l.title) && l.close.right == w, "close sits in the title's corner", scale, m);
        Check(Inside(l.primary, l.footer) && Inside(l.cancel, l.footer),
              "buttons stay inside the footer", scale, m);
        Check(l.cancel.right <= l.primary.left && l.primary.right <= w - 15.0f * scale,
              "cancel then primary, right aligned", scale, m);
        Check(l.primary.right - l.primary.left >= 120.0f * scale - 0.5f &&
              l.cancel.right - l.cancel.left >= 120.0f * scale - 0.5f,
              "buttons keep the 120 DIP minimum", scale, m);
        Check(l.summary.right <= l.cancel.left, "the summary never runs under the buttons", scale, m);
        if (mode == PickerMode::Folder) {
            Check(Inside(l.filename, l.footer) && l.filename.right > l.filename.left && l.filter.right <= l.filter.left && !Overlaps(l.filename, l.primary),
                  "folder name field fits footer without type field or button overlap", scale, m);
        } else {
            Check(Inside(l.filename, l.footer) && Inside(l.filter, l.footer),
                  "name and type fields stay inside the footer", scale, m);
            Check(l.filename_label.right <= l.filename.left && l.filename.right <= l.filter.left,
                  "label, name, type in one row", scale, m);
            Check(!Overlaps(l.filename, l.primary) && !Overlaps(l.filter, l.primary) &&
                  !Overlaps(l.filter, l.cancel),
                  "the field row sits above the button row", scale, m);
            Check(l.filename.right - l.filename.left >= (l.filter.right - l.filter.left) * 0.9f,
                  "the name field gets the most room", scale, m);
            Check(std::abs((l.filename.bottom - l.filename.top) - 34.0f * scale) < 0.5f,
                  "fields are 34 DIP tall", scale, m);
        }
        Check(Inside(l.primary, client), "everything fits the window", scale, m);

        // Hits land on the control under the pointer and nowhere else.
        Check(HitTestPickerChrome(l, chrome, CenterX(l.close), CenterY(l.close)) == kPickClose,
              "close hit", scale, m);
        Check(HitTestPickerChrome(l, chrome, CenterX(l.primary), CenterY(l.primary)) == kPickPrimary,
              "primary hit", scale, m);
        Check(HitTestPickerChrome(l, chrome, CenterX(l.cancel), CenterY(l.cancel)) == kPickCancel,
              "cancel hit", scale, m);
        Check(HitTestPickerChrome(l, chrome, w * 0.5f, h * 0.5f) == kPickNone,
              "the middle of the window belongs to the shared renderer", scale, m);
        Check(HitTestPickerChrome(l, chrome, 60.0f * scale, CenterY(l.title)) == kPickNone,
              "the title text is a drag area", scale, m);
        FolderPickerChrome disabled = chrome;
        auto split = chrome;
        split.primary_drop_down = true;
        const auto split_layout = LayoutPickerChrome(w,h,split,painter,scale);
        Check(HitTestPickerChrome(split_layout,split,split_layout.primary.right-5*scale,CenterY(split_layout.primary))==kPickPrimaryDropDown,
              "Open split arrow has independent hit target",scale,m);
        Check(HitTestPickerChrome(split_layout,split,split_layout.primary.left+5*scale,CenterY(split_layout.primary))==kPickPrimary,
              "Open split main segment retains acceptance",scale,m);
        split.primary_enabled=false;
        Check(HitTestPickerChrome(split_layout,split,split_layout.primary.right-5*scale,CenterY(split_layout.primary))==kPickNone,
              "disabled Open split arrow ignores clicks",scale,m);
        disabled.primary_enabled = false;
        Check(HitTestPickerChrome(l, disabled, CenterX(l.primary), CenterY(l.primary)) == kPickNone,
              "a disabled primary ignores clicks", scale, m);
        if (mode != PickerMode::Folder) {
            Check(HitTestPickerChrome(l, chrome, CenterX(l.filename), CenterY(l.filename)) == kPickFilename,
                  "name field hit", scale, m);
            Check(HitTestPickerChrome(l, chrome, CenterX(l.filename_label), CenterY(l.filename_label)) == kPickFilename,
                  "the label focuses the name field", scale, m);
            Check(HitTestPickerChrome(l, chrome, CenterX(l.filter), CenterY(l.filter)) == kPickFilter,
                  "type list hit", scale, m);
        }
    }
}

bool RenderFooter(Compositor& compositor, fluent::Painter& painter, float scale, PickerMode mode,
                  int theme_index, const std::wstring& out, float filter_turn = 0.0f) {
    const int width = static_cast<int>(1000.0f * scale);
    const int height = static_cast<int>((kPickerTitleDip + 120.0f + PickerFooterDip(mode)) * scale);
    compositor.Resize(width, height);
    FolderPickerChrome chrome = MakeChrome(mode);
    chrome.filter_turn = filter_turn;
    chrome.hover = kPickCancel;
    chrome.focus = kPickPrimary;
    chrome.show_focus = true;
    const FolderPickerChromeLayout layout = LayoutPickerChrome(
        static_cast<float>(width), static_cast<float>(height), chrome, painter, scale);
    const bool hc = theme_index == 2;
    const Theme theme = hc ? MakeHighContrastTheme() : MakeTheme(theme_index == 1, HexColor(0x0078D4));
    auto* dc = compositor.Dc();
    dc->BeginDraw();
    dc->Clear(theme.bg);
    painter.BeginFrame(theme, hc);
    DrawPickerChrome(compositor, painter, theme, chrome, layout, hc);
    if (FAILED(dc->EndDraw())) return false;
    return compositor.SaveSnapshot(out.c_str());
}

// The jump-bar chrome (HTML 跳转条): program title, open folders, target line, conflict.
bool RenderShowcase(Compositor& compositor, fluent::Painter& painter, float scale, int theme_index,
                    bool overwrite, const std::wstring& out, bool jump = false, bool open = false, bool multi = false) {
    const int width = static_cast<int>(1000.0f * scale), height = static_cast<int>(640.0f * scale);
    compositor.Resize(width, height);
    FolderPickerChrome c = MakeChrome(PickerMode::Save);
    c.title = L"另存为";
    c.app_name = L"Microsoft Word";
    c.primary_text = L"保存";
    c.filter_text = L"Word 文档 (*.docx)";
    c.strip_top = kPickerTitleDip + 46.0f;
    c.strip_left = 0.0f;
    c.band_left = 208.0f;
    c.band_top = 166.0f;
    c.context_top = 126.0f; c.context_left = 212.0f; c.context_right = 870.0f;
    c.strip_caption = L"去往";
    c.open_folders = {{L"季度报告", L"Pulse", L"D:\\工作\\季度报告", true}, {L"设计稿-v3", L"Pulse", L"D:\\设计\\设计稿-v3"},
                      {L"下载", L"Pulse", L"C:\\Users\\SS\\Downloads"},{L"季度数据核对", L"资源管理器", L"E:\\财务\\2026\\季度数据核对", false, true}};
    c.last_location = {L"文档", L"Word 上次", L"C:\\Users\\SS\\Documents"};
    c.undo_jump_text = L"回到 文档";
    c.new_folder_text = L"新建文件夹";
    c.new_folder_key = L"Ctrl+Shift+N";
    c.summary_lead = L"将保存到：";
    c.summary_folder = L"D:\\工作\\季度报告\\";
    c.summary_leaf = L"2026 第三季度销售报告（最终版）.docx";
    c.hover = kPickOpenFolderBase + 1;
    c.more_options_text = L"更多选项";
    {   // HTML wordOptions(): two file properties and the program's check box.
        PickerOptionChip author{601, L"SS"}; author.property = true; author.label = L"作者";
        PickerOptionChip tags{602, L"添加标签"}; tags.property = tags.add = true; tags.label = L"标签";
        c.options = {author, tags, {603, L"保存缩略图", true, true}};
    }
    {   // HTML fchips: the program's type and 全部文件.
        PickerOptionChip word{kPickContextFilterBase, L"Word 文档"}; word.checked = true; word.label = L"*.docx";
        PickerOptionChip all{kPickContextFilterBase + 1, L"所有文件"}; all.label = L"*.*";
        c.context_filters = {word, all};
    }
    if (open) {  // HTML 打开: Photoshop, no recent file cards since v2.
        c.options.clear();
        c.context_filters[0].text = L"图片和 PSD"; c.context_filters[0].label = L"*.psd;*.png;*.jpg";
        c.mode = PickerMode::File;
        c.title = L"打开"; c.app_name = L"Adobe Photoshop"; c.primary_text = L"打开";
        c.filter_text = L"所有格式 (*.PSD;*.PNG;*.JPG…)";
        c.summary_lead = L"将选择：";
        c.summary_folder = L"D:\\设计\\设计稿-v3\\导出\\";
        c.summary_leaf = L"首页-深色.png";
        c.filename_text = L"首页-深色.png";
        c.undo_jump_text.clear();
    }
    if (multi) {  // HTML 多选: WeChat open, three files picked from the list.
        c.mode = PickerMode::File;
        c.title = L"打开"; c.app_name = L"微信"; c.primary_text = L"发送 (3)";
        c.filter_text = L"所有文件 (*.*)";
        c.options.clear(); c.undo_jump_text.clear();
        c.last_location.source = L"微信 上次";
        PickerOptionChip all{kPickContextFilterBase, L"所有文件"}; all.checked = true; all.label = L"*.*";
        c.context_filters = {all};
        c.selected_names = {L"区域销售明细.xlsx", L"汇报.pptx", L"季度报告-签字版.pdf"};
        c.filename_label = L"已选 3 项";
        c.selection_summary = L"3 个文件 · 9.4 MB";
        c.selection_hint = L"Ctrl 或 Shift 点击继续添加";
        c.summary_lead.clear(); c.summary_folder.clear(); c.summary_leaf.clear();
    }
    if (overwrite) {
        c.overwrite_pending = true;
        c.notice = L"目标名称已存在 2026 第三季度销售报告（最终版）.docx";
        c.overwrite_back_text = L"返回修改";
        c.rename_text = L"改名保存";
        c.primary_text = L"替换";
        c.hover = kPickNone;
    }
    const auto layout = LayoutPickerChrome(static_cast<float>(width), static_cast<float>(height), c, painter, scale);
    Check(layout.open_chips.size() >= 3 && layout.strip.left == 0.0f,
          "strip spans full width and fits three open folders at 1000 DIP", scale, 0);
    Check(HitTestPickerChrome(layout, c, (layout.open_chips[1].left + layout.open_chips[1].right) / 2,
                              (layout.open_chips[1].top + layout.open_chips[1].bottom) / 2) == kPickOpenFolderBase + 1,
          "open folder chip hit", scale, 0);
    Check(HitTestPickerChrome(layout, c, (layout.new_folder.left + layout.new_folder.right) / 2,
                              (layout.new_folder.top + layout.new_folder.bottom) / 2) == kPickNewFolder, "new folder hit", scale, 0);
    Check(!Overlaps(layout.undo_jump, layout.new_folder) && !Overlaps(layout.last_location, layout.undo_jump),
          "strip items do not overlap", scale, 0);
    const bool hc = theme_index == 2;
    const Theme theme = hc ? MakeHighContrastTheme() : MakeTheme(theme_index == 1, HexColor(0x527D70));
    auto* dc = compositor.Dc();
    dc->BeginDraw();
    dc->Clear(theme.bg);
    painter.BeginFrame(theme, hc);
    // Stand-ins for what the shared renderer draws: the address row and the panes.
    const float s = scale;
    painter.FillRoundedRect(D2D1::RectF(0, kPickerTitleDip * s, static_cast<float>(width), layout.footer.top), 0, theme.surface_sheet);
    painter.FillRoundedRect(D2D1::RectF(150 * s, 46 * s, 700 * s, 80 * s), 6 * s, theme.surface_card);
    painter.DrawText(L"数据 (D:)  ›  工作  ›  季度报告", D2D1::RectF(164 * s, 46 * s, 690 * s, 80 * s), compositor.TextFormat(), theme.text);
    painter.FillRoundedRect(D2D1::RectF(220 * s, layout.strip.bottom + 6 * s, 990 * s, layout.footer.top - 8 * s), 6 * s, theme.surface_card);
    DrawPickerChrome(compositor, painter, theme, c, layout, hc);
    if (jump) {
        // HTML 输入跳转: "jd" typed in the address row.
        PickerJumpPanel p;
        p.open = true;
        p.query = L"季度";
        p.titles[kJumpOpen] = L"已打开"; p.titles[kJumpRecent] = L"Microsoft Word 最近使用";
        p.titles[kJumpFavorite] = L"收藏夹"; p.titles[kJumpEverywhere] = L"全盘"; p.titles[kJumpBest] = L"最佳匹配";
        p.hints[0] = L"选择"; p.hints[1] = L"进入"; p.hints[2] = L"补全路径"; p.hints[3] = L"直接保存到这里"; p.hints[4] = L"返回";
        p.foot_note = L"支持拼音首字母 · 路径片段";
        p.action_folder = L"跳到这里 ↵"; p.action_file = L"填入并打开 ↵";
        p.rows = {
            {kJumpOpen, L"季度报告", L"D:\\工作\\季度报告", L"Pulse 标签", L"Alt+1"},
            {kJumpOpen, L"季度数据核对", L"E:\\财务\\2026\\季度数据核对", L"资源管理器", L"Alt+4", true},
            {kJumpRecent, L"季度报告\\2026 Q2", L"D:\\工作\\季度报告\\2026 Q2", L"7 月 3 日"},
            {kJumpEverywhere, L"季度报告备份", L"E:\\备份\\2025\\季度报告备份", L"文件夹"},
            {kJumpEverywhere, L"2025 第四季度销售报告.docx", L"D:\\归档\\2025\\2025 第四季度销售报告.docx", L"同类文件", L"", false, true},
            {kJumpCreate, L"在 季度报告 中新建文件夹“季度”", L"D:\\工作\\季度报告\\季度", L"", L"Ctrl+Shift+Enter"},
        };
        p.rows[2].forgettable = true;  // this program's own history: removable
        p.hover = 2; p.forget_hover = 2;
        const auto anchor = D2D1::RectF(150 * s, 46 * s, 700 * s, 80 * s);
        const auto jl = LayoutPickerJump(p, anchor, static_cast<float>(width), layout.footer.top - 8 * s, s);
        Check(jl.rows.size() == p.rows.size() && jl.panel.bottom <= layout.footer.top, "jump panel fits six rows above the footer", scale, 0);
        Check(HitTestPickerJump(jl, (jl.rows[3].left + jl.rows[3].right) / 2, (jl.rows[3].top + jl.rows[3].bottom) / 2) == 3, "jump row hit", scale, 0);
        Check(jl.forgets.size() == jl.rows.size() && jl.forgets[2].right > jl.forgets[2].left &&
              jl.forgets[0].right <= jl.forgets[0].left && jl.forgets[3].right <= jl.forgets[3].left,
              "only forgettable rows get a remove button", scale, 0);
        Check(jl.forgets[2].left >= jl.rows[2].left && jl.forgets[2].right <= jl.rows[2].right &&
              jl.forgets[2].top >= jl.rows[2].top && jl.forgets[2].bottom <= jl.rows[2].bottom,
              "remove button inside its row", scale, 0);
        Check(HitTestPickerJumpForget(p.rows, jl, CenterX(jl.forgets[2]), CenterY(jl.forgets[2])) == 2 &&
              HitTestPickerJumpForget(p.rows, jl, CenterX(jl.rows[3]), CenterY(jl.rows[3])) == -1,
              "remove button hit only on its button", scale, 0);
        // The closest name lifted into 最佳匹配: its own header comes first; the
        // extra header may push the last rows below the fold, never past the footer.
        PickerJumpPanel best = p;
        best.rows[0].group = kJumpBest;
        const auto bl = LayoutPickerJump(best, anchor, static_cast<float>(width), layout.footer.top - 8 * s, s);
        Check(bl.headers.size() >= 2 && bl.headers.front().first == kJumpBest && bl.headers[1].first == kJumpOpen &&
              bl.rows.size() >= 3 && bl.panel.bottom <= layout.footer.top && bl.forgets.size() == bl.rows.size(),
              "best match leads with its own header", scale, 0);
        DrawPickerJump(compositor, painter, theme, best, bl, hc);
    }
    if (FAILED(dc->EndDraw())) return false;
    return compositor.SaveSnapshot(out.c_str());
}

void CheckJumpPaths(Compositor& compositor, const std::wstring& output) {
    PickerJumpPanel panel;
    panel.open = true;
    panel.selected = -1;
    panel.hover = 2;
    panel.titles[kJumpOpen] = pulse::l10n::Get(pulse::l10n::StringId::PickerOpenFolders);
    panel.titles[kJumpRecent] = pulse::l10n::Get(pulse::l10n::StringId::Recent);
    panel.hints[0] = L"选择"; panel.hints[1] = L"进入"; panel.hints[2] = L"补全路径"; panel.hints[4] = L"返回";
    panel.rows = {
        {kJumpOpen, L"下载", LR"(\\?\C:\Users\SS\Downloads)"},
        {kJumpOpen, L"桌面", LR"(\??\C:\Users\SS\Desktop)"},
        {kJumpOpen, L"D:\\", LR"(\\?\D:\)"},
        {kJumpOpen, LR"(\\?\UNC\server\共享)", LR"(\\?\UNC\server\共享)"},
        {kJumpOpen, L"施工图", LR"(\\?\UNC\server\共享\工程项目\施工图)"},
        {kJumpRecent, L"清单.xlsx", LR"(\??\unc\server\共享\归档\清单.xlsx)", {}, {}, false, true},
    };
    PickerJumpPanel plain = panel;
    plain.rows[0].path = LR"(C:\Users\SS\Downloads)";
    plain.rows[1].path = LR"(C:\Users\SS\Desktop)";
    plain.rows[2].path = L"D:\\";
    plain.rows[3].name = plain.rows[3].path = LR"(\\server\共享)";
    plain.rows[4].path = LR"(\\server\共享\工程项目\施工图)";
    plain.rows[5].path = LR"(\\server\共享\归档\清单.xlsx)";
    const std::wstring suffix = L"\\" + std::wstring(280, L'长');
    panel.rows[4].path += suffix;
    plain.rows[4].path += suffix;
    for (float scale : {1.0f, 1.5f, 2.0f}) {
        const int width = static_cast<int>((scale == 1.5f ? 360 : 540) * scale);
        const int height = static_cast<int>(420 * scale);
        compositor.Resize(width, height);
        compositor.RecreateTextFormats(scale);
        fluent::Painter painter(&compositor);
        painter.SetScale(scale);
        const bool hc = scale == 2.0f;
        const Theme theme = hc ? MakeHighContrastTheme() : MakeTheme(scale == 1.0f, HexColor(0x0078D4));
        const auto layout = LayoutPickerJump(panel, D2D1::RectF(12 * scale, 0, width - 12 * scale, 8 * scale),
                                             static_cast<float>(width), height - 8 * scale, scale);
        Check(layout.rows.size() == panel.rows.size() && layout.rows.back().bottom > layout.rows.back().top,
              "all jump paths fit the test viewport", scale, 0);
        auto render = [&](const PickerJumpPanel& model, std::vector<uint32_t>& pixels) {
            auto* dc = compositor.Dc();
            dc->BeginDraw();
            dc->Clear(theme.bg);
            painter.BeginFrame(theme, hc);
            DrawPickerJump(compositor, painter, theme, model, layout, hc);
            RECT region{0, 0, width, height};
            return SUCCEEDED(dc->EndDraw()) && compositor.ReadPixels(region, pixels) && !pixels.empty();
        };
        std::vector<uint32_t> expected, actual;
        const bool drawn = render(plain, expected) && render(panel, actual);
        Check(drawn && expected == actual, "extended and ordinary jump paths render identical pixels", scale, 0);
        const auto png = output + L"\\jump-paths-" + std::to_wstring(static_cast<int>(100 * scale)) + L".png";
        Check(compositor.SaveSnapshot(png.c_str()), "jump paths screenshot saved", scale, 0);
        Check(panel.rows[2].path == LR"(\\?\D:\)" && panel.rows[3].path == LR"(\\?\UNC\server\共享)" &&
              panel.rows[4].path.ends_with(suffix), "rendering preserves navigation targets", scale, 0);
    }
}

void CheckPulseSelection(Compositor& compositor, const std::wstring& output) {
    const auto visible = [](const D2D1_RECT_F& r) { return r.right > r.left && r.bottom > r.top; };
    for (const float scale : {1.0f, 1.5f, 2.0f}) {
        compositor.RecreateTextFormats(scale);
        fluent::Painter painter(&compositor);
        painter.SetScale(scale);
        for (const float width : {420.0f, 640.0f, 1120.0f}) for (int variant = 0; variant < 6; ++variant) {
            std::printf("SELECTION_CASE width=%.0f dpi=%.0f variant=%d\n", width, scale * 100, variant);
            auto c = MakeChrome(PickerMode::File);
            c.strip_top = kPickerTitleDip + 46.0f;
            c.strip_caption = L"已打开的文件夹";
            c.open_folders = {{L"设计稿", L"Pulse 标签页", L"C:\\Design"},
                {L"素材库", L"资源管理器窗口", L"C:\\Assets"}};
            c.pulse_caption = L"Pulse 主窗口里选中的";
            c.pulse_folder = L"导出-社媒尺寸";
            c.pulse_use_text = variant == 1 ? L"使用" : L"全部加入";
            c.pulse_use_primary = variant == 1;
            c.pulse_selection_enabled = variant != 4;
            const int count = variant == 0 ? 0 : variant == 1 ? 1 : variant >= 3 && variant <= 4 ? 24 : 3;
            for (int i = 0; i < count; ++i) {
                const auto name = variant == 5
                    ? L"超长文件名用于检查省略和折叠而非挤压操作按钮-" + std::to_wstring(i) + L".png"
                    : L"图" + std::to_wstring(i) + (i % 2 ? L".psd" : L".png");
                c.pulse_selection.push_back({name, L"C:\\Design\\" + name, i % 2 == 0});
            }
            c.context_top = c.strip_top + kPickerStripDip + (count ? kPickerPulseSelectionDip : 0.0f);
            c.context_right = width - 12.0f;
            c.context_filters = {{kPickContextFilterBase, L"PNG"}, {kPickContextFilterBase + 1, L"修改时间"}};
            c.focus = kPickPulseUse;
            c.show_focus = true;
            const auto l = LayoutPickerChrome(width * scale, 640 * scale, c, painter, scale);
            const auto client = D2D1::RectF(0, 0, width * scale, 640 * scale);
            const auto hit = [&](const D2D1_RECT_F& r) {
                return HitTestPickerChrome(l, c, CenterX(r), CenterY(r));
            };
            if (!count) {
                Check(!visible(l.pulse_band) && !visible(l.pulse_logo) && !visible(l.pulse_card) &&
                    !visible(l.pulse_use) && !visible(l.pulse_more) && l.pulse_items.empty(),
                    "empty selection has no band, controls or stale item rectangles", scale, variant);
                Check(hit(D2D1::RectF(20 * scale, l.strip.bottom + scale, 21 * scale, l.strip.bottom + 2 * scale)) == kPickNone,
                    "empty band leaves no selection hit target", scale, variant);
            } else {
                const auto cap_w = [&](const std::wstring& s) {
                    return s.empty() ? 0.0f : std::max(0.0f, painter.MeasureButtonWidth(L"", {}, false, s) - 34.0f * scale);
                };
                const float expected_use_w = 9.0f * scale + cap_w(c.pulse_use_text) + 6.0f * scale +
                    (cap_w(L"Alt 0") + 10.0f * scale) + 9.0f * scale;
                Check(visible(l.pulse_band) && Inside(l.pulse_band, client) &&
                    std::abs(l.pulse_band.top - l.strip.bottom) < 0.5f &&
                    std::abs(l.pulse_band.bottom - l.pulse_band.top - kPickerPulseSelectionDip * scale) < 0.5f,
                    "selection band occupies its reserved row below open folders", scale, variant);
                Check(visible(l.pulse_logo) && visible(l.pulse_card) && Inside(l.pulse_logo, l.pulse_band) &&
                    Inside(l.pulse_card, l.pulse_band) && l.pulse_logo.right + 7.5f * scale <= l.pulse_card.left,
                    "Pulse logo sits outside the compact selection card on the left", scale, variant);
                Check(visible(l.pulse_use) && Inside(l.pulse_use, l.pulse_card) &&
                    std::abs((l.pulse_use.bottom - l.pulse_use.top) - 26.0f * scale) < 0.5f &&
                    l.pulse_use.right - l.pulse_use.left + 0.5f >= expected_use_w,
                    "compact 26 DIP use action and Alt 0 remain fully visible inside card at every width", scale, variant);
                Check(Inside(l.pulse_caption, l.pulse_card) && !Overlaps(l.pulse_caption, l.pulse_use),
                    "selection caption stays inside card and clear of use action", scale, variant);
                Check(hit(l.pulse_use) == (c.pulse_selection_enabled ? kPickPulseUse : kPickNone),
                    "use action hit respects whole-band enable state", scale, variant);
                Check(l.pulse_items.size() == c.pulse_selection.size(),
                    "selection layout preserves every source model index", scale, variant);
                size_t shown = 0;
                bool folded = false;
                std::vector<D2D1_RECT_F> controls{l.pulse_caption, l.pulse_use};
                for (size_t i = 0; i < l.pulse_items.size(); ++i) {
                    const auto& r = l.pulse_items[i];
                    if (!visible(r)) {
                        folded = true;
                        Check(r.left == 0 && r.top == 0 && r.right == 0 && r.bottom == 0,
                            "folded selection item has no stale clickable area", scale, variant);
                        continue;
                    }
                    ++shown;
                    Check(!folded && Inside(r, l.pulse_card),
                        "visible selection items form an ordered prefix inside card", scale, variant);
                    const int expected = c.pulse_selection_enabled && c.pulse_selection[i].enabled
                        ? kPickPulseFileBase + static_cast<int>(i) : kPickNone;
                    Check(hit(r) == expected, "file hit preserves model index and rejects disabled items", scale, variant);
                    controls.push_back(r);
                }
                const size_t hidden = c.pulse_selection.size() - shown;
                Check(visible(l.pulse_more) == (hidden != 0), "More appears exactly when items are folded", scale, variant);
                if (hidden) {
                    const float expected_more_w = cap_w(l.pulse_more_text) + 28.0f * scale;
                    Check(Inside(l.pulse_more, l.pulse_card) && l.pulse_more.right <= l.pulse_use.left - 5 * scale &&
                        l.pulse_more.right - l.pulse_more.left + 0.5f >= expected_more_w,
                        "folded More label and arrow fit inside card without covering use", scale, variant);
                    Check(l.pulse_more_text == pulse::l10n::Get(pulse::l10n::StringId::More) + L" " + std::to_wstring(hidden),
                        "More count includes every folded source item", scale, variant);
                    Check(hit(l.pulse_more) == (c.pulse_selection_enabled ? kPickPulseMore : kPickNone),
                        "More hit respects whole-band enable state", scale, variant);
                    controls.push_back(l.pulse_more);
                }
                if (count == 24) Check(hidden > 0, "many selections exercise folding at every width", scale, variant);
                if (width == 1120 && count <= 3 && variant != 5) {
                    Check(shown == c.pulse_selection.size(), "few short selections remain inline when space permits", scale, variant);
                    Check(l.pulse_card.right < l.pulse_band.right - 80.0f * scale,
                        "compact selection card hugs content instead of spanning full width", scale, variant);
                }
                for (size_t i = 0; i < controls.size(); ++i) for (size_t j = i + 1; j < controls.size(); ++j)
                    Check(!Overlaps(controls[i], controls[j]), "selection caption, files, More and use never overlap", scale, variant);
                for (const auto& filter : l.context_filters) if (visible(filter))
                    Check(!Overlaps(l.pulse_band, filter), "selection row does not overlap following filter controls", scale, variant);
                Check(!Overlaps(l.pulse_band, l.footer), "selection row does not overlap footer", scale, variant);
            }
            for (int theme_index = 0; theme_index < 3; ++theme_index) {
                const bool hc = theme_index == 2;
                const auto theme = hc ? MakeHighContrastTheme() : MakeTheme(theme_index == 1, HexColor(0x527D70));
                compositor.Resize(static_cast<int>(width * scale), static_cast<int>(640 * scale));
                auto* dc = compositor.Dc();
                dc->BeginDraw(); dc->Clear(theme.bg); painter.BeginFrame(theme, hc);
                DrawPickerChrome(compositor, painter, theme, c, l, hc);
                Check(SUCCEEDED(dc->EndDraw()), "production selection chrome renders in theme", scale, variant);
                const auto path = output + L"\\selection-" + std::to_wstring(static_cast<int>(width)) + L"-" +
                    std::to_wstring(static_cast<int>(scale * 100)) + L"-" + std::to_wstring(variant) + L"-" +
                    std::to_wstring(theme_index) + L".png";
                Check(compositor.SaveSnapshot(path.c_str()), "selection snapshot saved for visual review", scale, variant);
            }
        }
    }
}

void CheckSaveDraft(Compositor& compositor, const std::wstring& output) {
    const auto visible = [](const D2D1_RECT_F& r) { return r.right > r.left && r.bottom > r.top; };
    for (const float scale : {1.0f, 1.5f, 2.0f}) {
        compositor.RecreateTextFormats(scale);
        fluent::Painter painter(&compositor);
        painter.SetScale(scale);
        for (const float width : {420.0f, 640.0f, 1120.0f}) for (int variant = 0; variant < 8; ++variant) {
            std::printf("SAVE_DRAFT_CASE width=%.0f dpi=%.0f variant=%d\n", width, scale * 100, variant);
            auto c = MakeChrome(PickerMode::Save);
            c.title = L"另存为"; c.primary_text = L"保存";
            c.filename_text = L"banner-v3.png";
            c.format_note = L"PNG supports lossless compression and transparency. Full explanation remains available on hover.";
            c.save_format_notice = L"按输入的 .png 改用 PNG（带透明度的图像格式）";
            c.live_conflict = variant == 3 || variant == 4 || variant == 6;
            c.overwrite_pending = variant == 4;
            c.save_actions_enabled = variant != 4 && variant != 6;
            c.primary_enabled = variant != 5 && variant != 6;
            c.live_conflict_text = L"banner-v3-这是一个很长的已有文件名.png 已存在 · 2.4 MB · 今天 11:40";
            c.live_rename_text = L"改名保存"; c.live_save_text = L"替换";
            c.rename_text = L"改名保存"; c.overwrite_back_text = L"返回修改";
            if (c.overwrite_pending) { c.notice = c.live_conflict_text; c.primary_text = L"替换"; }
            if (variant == 5) {
                c.filename_text = L"banner<invalid>.png";
                c.summary_warning = L"文件名不能包含以下字符：\\ / : * ? \" < > |";
                c.summary_warning_error = true;
            }
            const int count = variant == 0 ? 0 : variant == 1 ? 1 : variant == 7 ? 8 : 4;
            const wchar_t* actions[] = {L"版本 +1", L"加日期", L"存为副本", L"撤销", L"原文件名", L"去掉副本", L"加日期和时间", L"加文件夹名"};
            if (variant == 7) {
                c.strip_top = kPickerTitleDip + 46.0f;
                c.strip_caption = L"已打开的文件夹";
                for (int i = 0; i < 12; ++i)
                    c.open_folders.push_back({L"项目资料 " + std::to_wstring(i + 1), L"Pulse", L"D:\\资料"});
            }
            const wchar_t* names[] = {L"banner-v4.png · 版本 +1", L"banner_2026-11-25.png · 加日期",
                L"banner.png · 原名", L"banner-长名称用于检查建议的折叠而非覆盖操作区.png"};
            for (int i = 0; i < count; ++i)
                c.save_suggestions.push_back({kPickSaveSuggestionBase + i, variant == 7 ? actions[i] : names[i]});
            if (variant >= 2) {
                c.formats = {{L"PNG", 0}, {L"JPEG", 1}, {L"WebP", 2}, {L"任意格式", 3, true}};
                c.format_count = 4; c.format_selected = 0;
            }
            if (variant == 3 || variant == 4 || variant == 6)
                c.options = {{501, L"UTF-8", false, false, true, true, L"编码"}};
            if (variant == 2 && width >= 1120.0f) {
                // Two long names and a short type note: the names take the
                // empty row instead of being cut at 240 DIP.
                auto wide = c;
                wide.format_note = L"[\u6587\u4EF6](*.zip); \u00B7 .zip";
                const std::wstring name = L"\u5DE5\u7A0B\u9879\u76EE\u8D44\u6599\u6C47\u603B\u6E05\u5355\uFF08\u53D8\u66F4\u540E\uFF09_v2.zip \u00B7 \u7248\u672C +1";
                wide.save_suggestions = {{kPickSaveSuggestionBase, name}, {kPickSaveSuggestionBase + 1, name}};
                const auto wl = LayoutPickerChrome(width * scale, 640 * scale, wide, painter, scale);
                const float full = painter.MeasureButtonWidth(name) + 12.0f * scale;
                for (const auto& r : wl.suggestion_items)
                    Check(r.right - r.left + 0.5f >= full && Inside(r, wl.suggestions), "long suggestions use the free row for their full name", scale, variant);
                Check(visible(wl.format_note) && !Overlaps(wl.format_note, wl.suggestion_items[1]) &&
                    std::abs(wl.format_note.right - wl.suggestions.right) < 0.5f, "short type note keeps the right end of the row", scale, variant);
            }
            const auto l = LayoutPickerChrome(width * scale, 640 * scale, c, painter, scale);
            const auto client = D2D1::RectF(0, 0, width * scale, 640 * scale);
            Check(Inside(l.footer, client) && std::abs(l.footer.bottom - l.footer.top - scale *
                PickerFooterDip(PickerMode::Save, c.live_conflict || c.overwrite_pending,
                    !c.options.empty(), !c.formats.empty(), true)) < 0.5f,
                "save draft reserves suggestions and exactly one conflict row", scale, variant);
            std::vector<D2D1_RECT_F> rows{l.filename, l.primary, l.cancel, l.summary};
            for (const auto& r : {l.formats, l.options, l.suggestions, l.conflict}) if (visible(r)) rows.push_back(r);
            for (size_t i = 0; i < rows.size(); ++i) {
                Check(Inside(rows[i], l.footer), "save draft row stays in footer", scale, variant);
                for (size_t j = i + 1; j < rows.size(); ++j)
                    Check(!Overlaps(rows[i], rows[j]), "save name, formats, options, suggestions, banner and actions do not overlap", scale, variant);
            }
            const auto check_hit = [&](const D2D1_RECT_F& r, int id, bool enabled) {
                Check(visible(r), "save draft action retains visible geometry", scale, variant);
                const int expected = enabled ? id : kPickNone;
                for (const auto& p : {D2D1::Point2F(CenterX(r), CenterY(r)),
                        D2D1::Point2F(r.left + scale, r.top + scale),
                        D2D1::Point2F(r.right - scale, r.bottom - scale)})
                    Check(HitTestPickerChrome(l, c, p.x, p.y) == expected,
                        "save draft center and inset corners honor hit and disabled state", scale, variant);
                Check(HitTestPickerChrome(l, c, r.left - scale, CenterY(r)) != id &&
                    HitTestPickerChrome(l, c, r.right + scale, CenterY(r)) != id,
                    "save draft action does not capture outside horizontal boundaries", scale, variant);
            };
            check_hit(l.primary, kPickPrimary, c.primary_enabled);
            check_hit(l.cancel, kPickCancel, true);
            if (variant == 7) {
                Check(l.open_chips.size() == 12 && l.open_scroll_max > 0 &&
                    !Overlaps(l.open_folder_menu, l.open_scroll_left), "all open folders retained beside menu", scale, variant);
                check_hit(l.open_folder_menu, kPickOpenFolderMenu, true);
                for (const auto& chip : l.open_chips) {
                    const auto edge = l.open_viewport.right;
                    if (chip.left + scale < edge && chip.right > edge + scale)
                        Check(HitTestPickerChrome(l, c, chip.left + scale, CenterY(chip)) == kPickNone,
                            "hidden edge chip cannot be clicked", scale, variant);
                }
            }
            Check(l.suggestion_items.size() == c.save_suggestions.size(), "suggestions keep model-indexed rectangles", scale, variant);
            size_t shown = 0; bool folded = false;
            std::vector<D2D1_RECT_F> suggestions;
            if (visible(l.format_note)) {
                Check(Inside(l.format_note, l.footer), "format note stays in existing suggestion row", scale, variant);
                Check(HitTestPickerChrome(l, c, CenterX(l.format_note), CenterY(l.format_note)) == kPickFormatNote,
                    "format note has full-tooltip hit target", scale, variant);
                Check(!Overlaps(l.format_note, l.filename) && !Overlaps(l.format_note, l.primary) && !Overlaps(l.format_note, l.conflict),
                    "format explanation does not overlap name, save or conflict", scale, variant);
            }
            for (size_t i = 0; i < l.suggestion_items.size(); ++i) {
                const auto& r = l.suggestion_items[i];
                if (!visible(r)) {
                    folded = true;
                    Check(r.left == 0 && r.top == 0 && r.right == 0 && r.bottom == 0,
                        "folded naming suggestion has no stale hit rectangle", scale, variant);
                    continue;
                }
                ++shown;
                Check(!folded && Inside(r, l.suggestions), "visible suggestions remain ordered in their own row", scale, variant);
                check_hit(r, kPickSaveSuggestionBase + static_cast<int>(i), c.save_actions_enabled);
                Check(!visible(l.format_note) || !Overlaps(r, l.format_note), "naming buttons do not overlap format explanation", scale, variant);
                suggestions.push_back(r);
            }
            Check(visible(l.suggestions) == (count != 0) && visible(l.suggestions_more) == (shown < static_cast<size_t>(count)),
                "empty suggestions disappear and More matches actual folding", scale, variant);
            if (visible(l.suggestions_more)) {
                Check(Inside(l.suggestions_more, l.suggestions) && l.suggestions_more.right - l.suggestions_more.left + 0.5f >=
                    painter.MeasureButtonWidth(pulse::l10n::Get(pulse::l10n::StringId::More), {}, true),
                    "suggestions More retains its complete label and arrow", scale, variant);
                check_hit(l.suggestions_more, kPickSaveSuggestionsMore, c.save_actions_enabled);
                suggestions.push_back(l.suggestions_more);
            }
            if (width == 420 && count == 4) Check(shown < 4, "narrow four-suggestion case actually exercises More", scale, variant);
            if (width == 1120) Check(shown == std::min<size_t>(4, count), "wide naming row preserves all four suggestions", scale, variant);
            for (size_t i = 0; i < suggestions.size(); ++i) for (size_t j = i + 1; j < suggestions.size(); ++j)
                Check(!Overlaps(suggestions[i], suggestions[j]), "naming suggestions never overlap More or each other", scale, variant);
            Check(visible(l.conflict) == (c.live_conflict || c.overwrite_pending), "conflict banner appears only for conflict states", scale, variant);
            if (c.live_conflict && !c.overwrite_pending) {
                for (const auto& action : {l.live_rename, l.live_save})
                    Check(Inside(action, l.conflict) && !Overlaps(action, l.conflict_text),
                        "live banner text yields to complete action buttons", scale, variant);
                Check(!Overlaps(l.live_rename, l.live_save) && l.conflict_text.right >= l.conflict_text.left,
                    "live conflict actions stay separate with bounded text", scale, variant);
                Check(l.live_rename.right - l.live_rename.left + 0.5f >= painter.MeasureButtonWidth(c.live_rename_text) &&
                    l.live_save.right - l.live_save.left + 0.5f >= painter.MeasureButtonWidth(c.live_save_text),
                    "live conflict button labels fit even when banner text elides", scale, variant);
                check_hit(l.live_rename, kPickLiveRename, c.save_actions_enabled);
                check_hit(l.live_save, kPickLiveSave, c.save_actions_enabled);
                Check(!visible(l.rename) && !visible(l.overwrite_back) && !visible(l.overwrite_replace),
                    "live conflict does not leave final-overwrite action geometry", scale, variant);
            } else Check(!visible(l.live_rename) && !visible(l.live_save),
                "non-live and final overwrite states have no stale live actions", scale, variant);
            if (c.overwrite_pending) {
                Check(Inside(l.rename, l.conflict) && Inside(l.overwrite_back, l.conflict) &&
                    !Overlaps(l.rename, l.overwrite_back) && !Overlaps(l.conflict_text, l.rename) &&
                    !Overlaps(l.conflict_text, l.overwrite_back), "final overwrite retains distinct banner actions", scale, variant);
                check_hit(l.rename, kPickRename, true); check_hit(l.overwrite_back, kPickOverwriteBack, true);
            }
            for (int theme_index = 0; theme_index < 3; ++theme_index) {
                const bool hc = theme_index == 2;
                const auto theme = hc ? MakeHighContrastTheme() : MakeTheme(theme_index == 1, HexColor(0x527D70));
                compositor.Resize(static_cast<int>(width * scale), static_cast<int>(640 * scale));
                auto* dc = compositor.Dc(); dc->BeginDraw(); dc->Clear(theme.bg); painter.BeginFrame(theme, hc);
                DrawPickerChrome(compositor, painter, theme, c, l, hc);
                Check(SUCCEEDED(dc->EndDraw()), "production save draft renders in theme", scale, variant);
                const auto path = output + L"\\save-draft-" + std::to_wstring(static_cast<int>(width)) + L"-" +
                    std::to_wstring(static_cast<int>(scale * 100)) + L"-" + std::to_wstring(variant) + L"-" +
                    std::to_wstring(theme_index) + L".png";
                Check(compositor.SaveSnapshot(path.c_str()), "save draft snapshot saved for visual review", scale, variant);
            }
        }
    }
}

} // namespace

void CheckSelectionFooter(Compositor& compositor) {
    for (bool dark : {false, true}) for (float scale : {1.0f, 1.25f, 1.5f, 2.0f}) {
        compositor.RecreateTextFormats(scale);
        auto theme = MakeTheme(dark, HexColor(0x527D70)); fluent::Painter painter(&compositor); painter.SetScale(scale);
        for (float width : {420.0f, 680.0f, 1000.0f, 1440.0f}) for (int count : {0, 1, 2, 20}) {
            auto c = MakeChrome(PickerMode::File);
            c.selected_names.clear(); c.selected_sources.clear();
            for (int i = 0; i < count; ++i) {
                c.selected_names.push_back(L"same-long-report-name-" + std::to_wstring(i) + L".txt");
                c.selected_sources.push_back(i % 2 ? L"暂存托盘" : L"父目录名称很长"); c.selected_from_tray.push_back(i % 2 != 0);
            }
            const auto l = LayoutPickerChrome(width * scale, 640 * scale, c, painter, scale);
            compositor.Resize(static_cast<int>(width * scale), static_cast<int>(640 * scale));
            auto* dc = compositor.Dc(); dc->BeginDraw(); dc->Clear(theme.bg); painter.BeginFrame(theme, false);
            DrawPickerChrome(compositor, painter, theme, c, l, false);
            Check(SUCCEEDED(dc->EndDraw()), "production selection footer renders without errors", scale, count);
            const auto hit = [&](const auto& rect) { return HitTestPickerChrome(l, c, (rect.left + rect.right) / 2, (rect.top + rect.bottom) / 2); };
            if (!count) { Check(l.selection_tags.empty() && l.selection_clear.right == 0 && l.selection_more.right == 0, "empty selection has no stale footer controls", scale, count); continue; }
            Check(Inside(l.selection_clear, l.filename) && hit(l.selection_clear) == kPickClearSelection,
                "clear remains visible and clickable at every width and DPI", scale, count);
            float last = l.filename.left;
            for (size_t i = 0; i < l.selection_tags.size(); ++i) {
                const auto& tag = l.selection_tags[i];
                Check(Inside(tag,l.filename) && tag.left >= last && tag.right <= l.selection_clear.left,
                    "source chips never overlap clear or one another",scale,count);
                auto remove = tag; remove.left = remove.right - 24 * scale;
                Check(hit(remove) == kPickRemoveSelectionBase + static_cast<int>(i), "remove target keeps original selected index",scale,count);
                last = tag.right;
            }
            if (l.selection_tags.size() < static_cast<size_t>(count)) {
                Check(l.selection_more.right > l.selection_more.left && Inside(l.selection_more,l.filename) &&
                    l.selection_more.left >= last && l.selection_more.right <= l.selection_clear.left && hit(l.selection_more)==kPickSelectionMore,
                    "folded selections stay reachable through nonoverlapping More",scale,count);
            } else Check(l.selection_more.right == 0,"no unnecessary More for fully visible selection",scale,count);
        }
    }
}

int wmain(int argc, wchar_t** argv) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    pulse::compat::EnableDpiAwareness();
    pulse::l10n::Initialize(GetModuleHandleW(nullptr), L"zh-CN");
    const bool jump_paths_only = argc > 1 && std::wstring_view(argv[1]) == L"--jump-paths";
    const bool options_only = argc > 1 && std::wstring_view(argv[1]) == L"--options";
    const bool formats_only = argc > 1 && std::wstring_view(argv[1]) == L"--formats";
    const bool footer_only = argc > 1 && std::wstring_view(argv[1]) == L"--selection-footer";
    const bool selection_only = argc > 1 && std::wstring_view(argv[1]) == L"--selection";
    const bool save_draft_only = argc > 1 && std::wstring_view(argv[1]) == L"--save-draft";
    const bool labels_only=argc>1 && std::wstring_view(argv[1])==L"--labels";
    const std::wstring output = (labels_only || options_only || formats_only || selection_only || save_draft_only || jump_paths_only) ? (argc>2 ? argv[2] : L"bench_data\\picker-label-layout") : argc > 1 ? argv[1] : L"build\\file-picker-visual";
    CreateDirectoryW(output.c_str(), nullptr);
    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = DefWindowProcW;
    wc.lpszClassName = L"PulsePickerChromeTest";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 900, 600,
                                nullptr, nullptr, wc.hInstance, nullptr);
    int written = 0;
    {
        Compositor compositor;
        if (!compositor.Init(hwnd)) return 2;
        if (jump_paths_only) {
            CheckJumpPaths(compositor, output);
            compositor.Shutdown(); DestroyWindow(hwnd); CoUninitialize();
            std::printf("JUMP_PATH_FAILURES=%d\n", g_failures);
            return g_failures ? 1 : 0;
        }
        if (save_draft_only) {
            CheckSaveDraft(compositor, output);
            compositor.Shutdown(); DestroyWindow(hwnd); CoUninitialize();
            std::printf("SAVE_DRAFT_FAILURES=%d\n", g_failures);
            return g_failures ? 1 : 0;
        }
        if (footer_only) {
            CheckSelectionFooter(compositor);
            compositor.Shutdown(); DestroyWindow(hwnd); CoUninitialize();
            std::printf("SELECTION_FOOTER_FAILURES=%d\n", g_failures); return g_failures ? 1 : 0;
        }
        if (selection_only) {
            CheckPulseSelection(compositor, output);
            compositor.Shutdown(); DestroyWindow(hwnd); CoUninitialize();
            std::printf("SELECTION_FAILURES=%d\n", g_failures);
            return g_failures ? 1 : 0;
        }
        if (formats_only) {
            for (float scale : {1.0f, 1.5f, 2.0f}) {
                compositor.RecreateTextFormats(scale);
                fluent::Painter painter(&compositor);
                painter.SetScale(scale);
                for (float pane_height : {0.0f, 20.0f, 78.0f, 120.0f, 220.0f, 280.0f, 500.0f}) {
                    const auto bounds = D2D1::RectF(20 * scale, 40 * scale, 400 * scale, (40 + pane_height) * scale);
                    const auto empty = MakePaneEmptyLayout(bounds, scale, true);
                    Check(Inside(empty.title, bounds) && Inside(empty.art, bounds) && !Overlaps(empty.title, empty.art),
                        "short picker empty pane retains title without artwork clipping", scale, 0);
                    Check((!empty.show_message || Inside(empty.message, bounds)) && (!empty.show_action || Inside(empty.action, bounds)),
                        "empty pane explanation and action remain inside content", scale, 0);
                }
                for (float width : {420.0f, 640.0f, 1120.0f}) for (int variant = 0; variant < 6; ++variant) {
                    auto c = MakeChrome(PickerMode::Save);
                    c.title = L"另存为";
                    c.primary_text = L"保存";
                    c.formats = {{L"PNG", 0}, {L"JPEG", 1}, {L"JPEG 2000", 2}, {L"TIFF", 3}, {L"任意格式", 4, true}};
                    c.format_selected = 2;
                    if (variant == 1) {
                        c.formats[0].text = L"Encapsulated PostScript with preview";
                        c.formats[1].text = L"Encapsulated PostScript without preview";
                        c.format_count = 23;
                    }
                    if (variant == 2) {
                        c.options = {{501, L"UTF-8", false, false, true, true, L"编码"}};
                        c.overwrite_pending = true;
                        c.overwrite_back_text = L"返回修改";
                        c.rename_text = L"改名保存";
                        c.notice = L"目标文件已存在";
                    }
                    if (variant == 3) { c.formats.resize(1); c.format_selected = 0; c.filter_static = true; }
                    if (variant == 4) { c.formats[0].text = L"A very long caller-specific document format name"; c.format_selected = 0; c.format_count = 23; }
                    if (variant == 5) { c.formats = {{L"任意格式", 0, true}}; c.format_selected = 0; c.filter_static = true; }
                    if (c.filter_static) c.format_static_text = variant == 5 ? L"任意格式 · 按文件名中的扩展名" : L"PNG · .png";
                    const auto l = LayoutPickerChrome(width * scale, 640 * scale, c, painter, scale);
                    Check(l.filename.right - l.filename.left >= 159 * scale,
                        "inline formats retain at least 160 DIP for filename editing", scale, variant);
                    Check(std::abs(CenterY(l.formats) - CenterY(l.filename)) < 0.5f && Inside(l.formats, l.footer) &&
                        l.formats.left >= l.filename.right + 7 * scale && !Overlaps(l.formats, l.filename),
                        "filename and formats share one aligned non-overlapping row", scale, variant);
                    Check(std::abs(l.footer.bottom - l.footer.top - (100.0f + (c.options.empty() ? 0.0f : 38.0f) +
                        (c.overwrite_pending ? 44.0f : 0.0f)) * scale) < 0.5f,
                        "formats no longer reserve an extra footer row", scale, variant);
                    Check(!Overlaps(l.formats, l.options) && !Overlaps(l.formats, l.conflict) && !Overlaps(l.formats, l.primary),
                        "format row clears custom options, overwrite banner and primary", scale, variant);
                    if (c.format_selected >= 0 && static_cast<size_t>(c.format_selected) < l.format_segments.size()) {
                        const auto r = l.format_segments[c.format_selected];
                        Check(r.right > r.left || (l.format_compact && l.format_more_text == (c.filter_static ? c.format_static_text : c.formats[c.format_selected].text)),
                            "current format stays visible as segment or compact selector", scale, variant);
                    }
                    for (size_t i = 0; i < l.format_segments.size(); ++i) {
                        const auto r = l.format_segments[i];
                        if (r.right <= r.left) continue;
                        Check(Inside(r, l.formats) && r.right - r.left >= painter.MeasureButtonWidth(c.formats[i].text),
                            "visible format keeps full label width inside track", scale, variant);
                        Check(HitTestPickerChrome(l, c, CenterX(r), CenterY(r)) == (c.filter_static ? kPickFormatNote : kPickFormatBase + static_cast<int>(i)),
                            "format hit preserves model index; one type is static", scale, variant);
                    }
                    if (l.format_more.right > l.format_more.left) {
                        const auto visible = static_cast<size_t>(std::count_if(l.format_segments.begin(), l.format_segments.end(),
                            [](const auto& r) { return r.right > r.left; }));
                        const size_t count = c.format_count ? c.format_count : c.formats.size();
                        Check(l.format_compact ? l.format_more_text == (c.filter_static ? c.format_static_text : c.formats[c.format_selected].text) :
                            l.format_more_text == pulse::l10n::Get(pulse::l10n::StringId::More) + L" " + std::to_wstring(count - visible),
                            "compact selector names current format; More counts all folded formats", scale, variant);
                        Check(HitTestPickerChrome(l, c, CenterX(l.format_more), CenterY(l.format_more)) == (c.filter_static ? kPickFormatNote : kPickFilter),
                            "More uses existing searchable format menu action", scale, variant);
                        const auto any = l.format_segments.back();
                        if (any.right > any.left && c.formats.back().any)
                            Check(any.left >= l.format_more.right, "any format stays to right of More", scale, variant);
                    }
                    for (int theme_index = 0; theme_index < 3; ++theme_index) {
                        const bool hc = theme_index == 2;
                        const auto theme = hc ? MakeHighContrastTheme() : MakeTheme(theme_index == 1, HexColor(0x527D70));
                        compositor.Resize(static_cast<int>(width * scale), static_cast<int>(640 * scale));
                        auto* dc = compositor.Dc(); dc->BeginDraw(); dc->Clear(theme.bg); painter.BeginFrame(theme, hc);
                        DrawPickerChrome(compositor, painter, theme, c, l, hc);
                        Check(SUCCEEDED(dc->EndDraw()), "format footer renders", scale, variant);
                        const auto path = output + L"\\formats-" + std::to_wstring(static_cast<int>(width)) + L"-" +
                            std::to_wstring(static_cast<int>(scale * 100)) + L"-" + std::to_wstring(variant) + L"-" + std::to_wstring(theme_index) + L".png";
                        Check(compositor.SaveSnapshot(path.c_str()), "format footer snapshot saved", scale, variant);
                    }
                }
            }
            compositor.Shutdown(); DestroyWindow(hwnd); CoUninitialize();
            std::printf("FORMAT_FAILURES=%d\n", g_failures);
            return g_failures ? 1 : 0;
        }
        if(labels_only) {
            for(float scale:{1.0f,1.5f,2.0f}) {
                compositor.RecreateTextFormats(scale);fluent::Painter painter(&compositor);painter.SetScale(scale);
                for(float width:{640.0f,1000.0f}) {
                    auto chrome=MakeChrome(PickerMode::File);chrome.primary_text=std::wstring(1024,L'W');chrome.filename_label=std::wstring(1024,L'F');
                    const auto layout=LayoutPickerChrome(width*scale,640*scale,chrome,painter,scale);
                    Check(Inside(layout.primary,layout.footer) && Inside(layout.cancel,layout.footer) && !Overlaps(layout.primary,layout.cancel),"long caller button label stays in bounded button without overlap",scale,2);
                    Check(layout.filename.right>layout.filename.left && Inside(layout.filename,layout.footer) && !Overlaps(layout.filename_label,layout.filename) && !Overlaps(layout.filename,layout.filter),"long caller filename label preserves input and filter widths",scale,2);
                    auto overwrite = chrome;
                    overwrite.overwrite_pending = true;
                    overwrite.overwrite_back_text = L"Back to editing";
                    overwrite.rename_text = L"Save with another name";
                    const auto confirm = LayoutPickerChrome(width * scale, 640 * scale, overwrite, painter, scale);
                    Check(std::abs(confirm.footer.bottom - confirm.footer.top - PickerFooterDip(PickerMode::File, true) * scale) < 0.5f,
                        "inline overwrite footer adds its banner row", scale, 2);
                    const D2D1_RECT_F buttons[] = {confirm.overwrite_back, confirm.rename, confirm.cancel, confirm.primary};
                    for (int i = 0; i < 4; ++i) {
                        Check(Inside(buttons[i], confirm.footer) && buttons[i].right > buttons[i].left &&
                            !Overlaps(buttons[i], confirm.summary) && !Overlaps(buttons[i], confirm.filename),
                            "overwrite actions stay inside footer clear of fields and hint", scale, 2);
                        for (int j = i + 1; j < 4; ++j)
                            Check(!Overlaps(buttons[i], buttons[j]), "overwrite actions do not overlap", scale, 2);
                    }
                    Check(HitTestPickerChrome(confirm, overwrite, (confirm.rename.left + confirm.rename.right) / 2,
                        (confirm.rename.top + confirm.rename.bottom) / 2) == kPickRename,
                        "rename action has its own hit target", scale, 2);
                    for(bool dark:{false,true}) {
                        compositor.Resize(static_cast<int>(width*scale),static_cast<int>(640*scale));
                        auto* dc=compositor.Dc();const auto theme=MakeTheme(dark,HexColor(0x0078D4));dc->BeginDraw();dc->Clear(theme.bg);painter.BeginFrame(theme,false);
                        DrawPickerChrome(compositor,painter,theme,chrome,layout,false);
                        Check(dc->EndDraw()==S_OK,"long labels render with end ellipsis",scale,2);
                        const auto name=output+L"\\labels-"+std::to_wstring(static_cast<int>(width))+L"-"+std::to_wstring(static_cast<int>(scale*100))+(dark ? L"-dark.png" : L"-light.png");
                        Check(compositor.SaveSnapshot(name.c_str()),"label layout screenshot saved for visual review",scale,2);
                    }
                }
            }
            compositor.Shutdown();DestroyWindow(hwnd);CoUninitialize();return g_failures ? 1 : 0;
        }
        if (options_only) {
            for (const float scale : {1.0f, 1.5f, 2.0f}) {
                compositor.RecreateTextFormats(scale);
                fluent::Painter painter(&compositor);
                painter.SetScale(scale);
                for (const float width : {420.0f, 640.0f, 1000.0f}) for (int t = 0; t < 3; ++t) {
                    PickerJumpPanel jump;
                    jump.open = true;
                    for (int i = 0; i < 20; ++i) jump.rows.push_back({kJumpOpen, L"Folder", L"C:\\Folder"});
                    jump.selected = 19;
                    const auto jl = LayoutPickerJump(jump, D2D1::RectF(10 * scale, 40 * scale, 300 * scale, 80 * scale), width * scale, 330 * scale, scale);
                    Check(jl.rows.size() == 20 && jl.rows[19].bottom > jl.rows[19].top,
                        "keyboard selection remains visible beyond first page", scale, 2);
                    Check(jl.panel.bottom <= 330 * scale, "short jump panel stays above footer", scale, 2);
                    Check(HitTestPickerJump(jl, CenterX(jl.rows[19]), CenterY(jl.rows[19])) == 19,
                        "scrolled jump hit preserves model index", scale, 2);
                    auto c = MakeChrome(PickerMode::File);
                    c.more_options_text = L"更多选项";
                    c.footer_tool = {506, L"工具", false, false, true, true};
                    c.options = {{501, L"只读", true, true}, {502, L"UTF-8", false, false, true, true, L"编码(E):"},
                        {503, L"作者 张三"}, {504, L"标签 添加"}, {505, L"扩展属性"}};
                    c.selected_names = {L"报告.docx", L"预算.xlsx", L"截图.png"};
                    c.strip_top = 86; c.strip_caption = L"已打开";
                    c.open_folders = {{L"报告", L"", L"C:\\Reports"}, {L"设计", L"", L"C:\\Design"}, {L"下载", L"", L"C:\\Downloads"}};
                    c.context_top = 126; c.context_left = 212; c.context_right = width - 130;
                    c.new_folder_text = L"新建文件夹"; c.undo_jump_text = L"回到 文档";
                    c.context_filters = {{601, L"全部文件"}, {602, L"图片"}};
                    c.band_left = 208; c.band_top = 166;
                    c.selection_summary = L"3 个文件 · 9.4 MB";
                    c.selection_hint = L"Ctrl 或 Shift 点击继续添加";
                    const auto l = LayoutPickerChrome(width * scale, 640 * scale, c, painter, scale);
                    if (l.footer_tool.right > l.footer_tool.left) {
                        Check(l.summary.right < l.footer_tool.left && l.footer_tool.right < l.cancel.left, "footer tool separates summary and cancel", scale, 2);
                        Check(HitTestPickerChrome(l, c, CenterX(l.footer_tool), CenterY(l.footer_tool)) == 506, "footer tool retains host hit", scale, 2);
                    } else Check(width < 640, "footer tool only hides when narrow", scale, 2);
                    if (l.option_chips.size() > 1) {
                        Check(l.option_labels[1].right < l.option_buttons[1].left, "combo label remains outside dropdown", scale, 2);
                        Check(HitTestPickerChrome(l, c, CenterX(l.option_labels[1]), CenterY(l.option_labels[1])) == 502, "combo label retains whole-chip hit", scale, 2);
                    }
                    for (size_t i = 0; i < l.open_keycaps.size(); ++i) {
                        const auto& key = l.open_keycaps[i];
                        Check(Inside(key, l.open_chips[i]) && key.right - key.left + 0.01f >= painter.MeasureBadgeWidth(L"Alt " + std::to_wstring(i + 1)),
                              "each folder keycap fits full Alt digit label", scale, 2);
                        if (Inside(key, l.open_viewport) || width >= 640.0f)
                            Check(HitTestPickerChrome(l, c, CenterX(key), CenterY(key)) == kPickOpenFolderBase + static_cast<int>(i),
                                  "full keycap retains folder chip hit id", scale, 2);
                    }
                    Check(Inside(l.more_options_badge, l.more_options) && Inside(l.more_options_label, l.more_options) &&
                          !Overlaps(l.more_options_badge, l.more_options_label), "more count badge has separate nonoverlapping label slot", scale, 2);
                    Check(HitTestPickerChrome(l, c, CenterX(l.more_options_badge), CenterY(l.more_options_badge)) == kPickMoreOptions,
                          "count badge retains more-options click target", scale, 2);
                    const auto ctx = D2D1::RectF(212 * scale, 126 * scale, (width - 130) * scale, 166 * scale);
                    for (const auto& button : {l.new_folder, l.undo_jump}) if (button.right > button.left)
                        Check(Inside(button, ctx) && !Overlaps(button, l.strip), "context action stays in body not jump strip", scale, 2);
                    for (size_t i = 0; i < l.context_filters.size(); ++i) {
                        if (l.context_filters[i].right <= l.context_filters[i].left) continue;  // folded or no room
                        // Filter chips draw with SmallFormat (caption face) plus 18 DIP horizontal padding.
                        const float caption_pill_min = std::max(0.0f, painter.MeasureButtonWidth(L"", {}, false, c.context_filters[i].text) - 16.0f * scale);
                        Check(caption_pill_min <= l.context_filters[i].right - l.context_filters[i].left + 0.01f,
                              "short context labels have full unellipsized text width", scale, 2);
                        Check(Inside(l.context_filters[i], ctx) && !Overlaps(l.context_filters[i], l.strip),
                              "context filter stays inside narrow body bounds", scale, 2);
                        Check(HitTestPickerChrome(l, c, CenterX(l.context_filters[i]), CenterY(l.context_filters[i])) == c.context_filters[i].id,
                              "context filter hit returns control id", scale, 2);
                    }
                    if (width == 1000) Check(l.context_filters.size() == 2 && l.context_filters[1].right > l.context_filters[1].left &&
                        l.new_folder.right > l.new_folder.left,
                        "wide context displays creation and both filters", scale, 2);
                    Check(l.strip.left == 0 && l.strip.bottom <= ctx.top + 0.01f,
                          "full width strip precedes body context", scale, 2);
                    Check(l.option_chips.size() <= 4, "options cap at four", scale, 2);
                    Check(Inside(l.more_options, l.options), "overflow stays in option row", scale, 2);
                    Check(HitTestPickerChrome(l, c, CenterX(l.more_options), CenterY(l.more_options)) == kPickMoreOptions,
                        "overflow hit opens more options", scale, 2);
                    Check(!Overlaps(l.options, l.filename) && !Overlaps(l.options, l.primary), "options clear filename and actions", scale, 2);
                    for (size_t i = 0; i < l.option_chips.size(); ++i) {
                        Check(Inside(l.option_chips[i], l.options), "option chip stays in row", scale, 2);
                        Check(HitTestPickerChrome(l, c, CenterX(l.option_chips[i]), CenterY(l.option_chips[i])) == c.options[i].id,
                            "option hit returns host control id", scale, 2);
                    }
                    compositor.Resize(static_cast<UINT>(width * scale), static_cast<UINT>(640 * scale));
                    const auto theme = t == 2 ? MakeHighContrastTheme() : MakeTheme(t == 1, HexColor(0x527D70));
                    auto* dc = compositor.Dc(); dc->BeginDraw(); dc->Clear(theme.bg); painter.BeginFrame(theme, t == 2);
                    DrawPickerChrome(compositor, painter, theme, c, l, t == 2);
                    Check(SUCCEEDED(dc->EndDraw()), "options and tray render", scale, 2);
                    const auto file = output + L"\\options-" + std::to_wstring(static_cast<int>(width)) + L"-" +
                        std::to_wstring(static_cast<int>(scale * 100)) + L"-" + std::to_wstring(t) + L".png";
                    Check(compositor.SaveSnapshot(file.c_str()), "options screenshot saved", scale, 2);
                    auto folder = c; folder.mode = PickerMode::Folder; folder.context_filters = {{603, L"只看文件夹", false, true}};
                    folder.undo_jump_text.clear(); folder.new_folder_text.clear();
                    const auto folder_layout = LayoutPickerChrome(width * scale, 640 * scale, folder, painter, scale);
                    if (width >= 640) Check(folder_layout.context_filters.size() == 1 &&
                        HitTestPickerChrome(folder_layout, folder, CenterX(folder_layout.context_filters[0]), CenterY(folder_layout.context_filters[0])) == 603,
                        "folder-only chip retains its supplied control identity", scale, 2);
                    dc->BeginDraw(); dc->Clear(theme.bg); painter.BeginFrame(theme, t == 2);
                    DrawPickerChrome(compositor, painter, theme, folder, folder_layout, t == 2);
                    Check(SUCCEEDED(dc->EndDraw()), "folder-only chip reuses vector folder and toggle control", scale, 2);
                    Check(compositor.SaveSnapshot((file + L"-folder.png").c_str()), "folder-only screenshot saved", scale, 2);
                    auto clash = c;
                    clash.overwrite_pending = true; clash.overwrite_replace_text = L"替换";
                    clash.rename_text = L"保存为 报告（最终版）(2).docx"; clash.primary_text = L"保存"; clash.primary_enabled = false;
                    clash.notice = L"季度报告里已有同名文件 · 昨天 18:02 · 1.3 MB";
                    const auto clash_layout = LayoutPickerChrome(width * scale, 640 * scale, clash, painter, scale);
                    Check(Inside(clash_layout.overwrite_replace, clash_layout.conflict) && Inside(clash_layout.rename, clash_layout.conflict) &&
                          !Overlaps(clash_layout.rename, clash_layout.overwrite_replace), "candidate rename and replace fit conflict banner", scale, 2);
                    Check(HitTestPickerChrome(clash_layout, clash, CenterX(clash_layout.overwrite_replace), CenterY(clash_layout.overwrite_replace)) == kPickOverwriteReplace &&
                          HitTestPickerChrome(clash_layout, clash, CenterX(clash_layout.primary), CenterY(clash_layout.primary)) == kPickNone,
                          "banner replacement is independent from disabled Save", scale, 2);
                    dc->BeginDraw(); dc->Clear(theme.bg); painter.BeginFrame(theme, t == 2);
                    DrawPickerChrome(compositor, painter, theme, clash, clash_layout, t == 2);
                    Check(SUCCEEDED(dc->EndDraw()), "HTML conflict actions render", scale, 2);
                    Check(compositor.SaveSnapshot((file + L"-clash.png").c_str()), "HTML conflict screenshot saved", scale, 2);
                    auto notice_chrome = c;
                    notice_chrome.auto_jump_notice = L"已跳到 Pulse 当前文件夹 季度报告";
                    const auto notice_layout = LayoutPickerChrome(width * scale, 640 * scale, notice_chrome, painter, scale);
                    if (width == 1000) {
                        Check(notice_layout.auto_jump_notice.right > notice_layout.auto_jump_notice.left &&
                              Inside(notice_layout.undo_jump, notice_layout.auto_jump_notice), "auto-jump explanation contains undo action", scale, 2);
                        Check(HitTestPickerChrome(notice_layout, notice_chrome, CenterX(notice_layout.undo_jump), CenterY(notice_layout.undo_jump)) == kPickUndoJump,
                              "auto-jump infobar undo keeps original hit", scale, 2);
                    }
                    Check(notice_layout.auto_jump_notice.top == 166 * scale &&
                          notice_layout.auto_jump_notice.bottom - notice_layout.auto_jump_notice.top == kPickerAutoJumpNoticeDip * scale &&
                          !Overlaps(notice_layout.auto_jump_notice, notice_layout.new_folder),
                          "independent auto-jump band sits in the pane without toolbar overlap", scale, 2);
                    dc->BeginDraw(); dc->Clear(theme.bg); painter.BeginFrame(theme, t == 2);
                    DrawPickerChrome(compositor, painter, theme, notice_chrome, notice_layout, t == 2);
                    Check(SUCCEEDED(dc->EndDraw()), "auto-jump explanation and selection summary render", scale, 2);
                    Check(compositor.SaveSnapshot((file + L"-notice.png").c_str()), "auto-jump screenshot saved", scale, 2);
                    PickerJumpPanel indexed;
                    indexed.open = true; indexed.query = L"季度";
                    indexed.index_notice = L"全盘索引服务未连接，正在使用用户索引：只搜索桌面、文档和下载。";
                    indexed.index_action_text = L"了解索引服务";
                    indexed.titles[kJumpOpen] = L"已打开";
                    indexed.titles[kJumpEverywhere] = L"用户文件夹";
                    indexed.group_details[kJumpOpen] = L"1";
                    indexed.group_details[kJumpEverywhere] = L"共 2 个 · 20 ms";
                    indexed.rows = {{kJumpOpen, L"季度报告", L"D:\\报告"}, {kJumpEverywhere, L"季度总结", L"D:\\总结"}};
                    const auto index_layout = LayoutPickerJump(indexed, D2D1::RectF(10 * scale, 40 * scale, (width - 10) * scale, 80 * scale),
                        width * scale, 490 * scale, scale);
                    Check(index_layout.index_notice.bottom <= index_layout.rows[0].top && index_layout.panel.bottom <= 490 * scale,
                          "index explanation reserves space without covering result rows", scale, 2);
                    Check(HitTestPickerJump(index_layout, CenterX(index_layout.index_action), CenterY(index_layout.index_action)) == kPickerJumpIndexInfoHit,
                          "index learn action has distinct hit", scale, 2);
                    dc->BeginDraw(); dc->Clear(theme.bg); painter.BeginFrame(theme, t == 2);
                    DrawPickerJump(compositor, painter, theme, indexed, index_layout, t == 2);
                    Check(SUCCEEDED(dc->EndDraw()), "index notice and supplied result statistics render", scale, 2);
                    Check(compositor.SaveSnapshot((file + L"-index.png").c_str()), "index explanation screenshot saved", scale, 2);
                    indexed.index_notice.clear(); indexed.index_action_text.clear(); indexed.group_details[kJumpEverywhere].clear();
                    const auto unknown = LayoutPickerJump(indexed, D2D1::RectF(10 * scale, 40 * scale, (width - 10) * scale, 80 * scale), width * scale, 490 * scale, scale);
                    Check(unknown.index_notice.right == unknown.index_notice.left && unknown.index_action.right == unknown.index_action.left,
                          "unknown index state has no fabricated notice or action", scale, 2);
                }
            }
            compositor.Shutdown(); DestroyWindow(hwnd); CoUninitialize();
            std::printf("options failures=%d\n", g_failures);
            return g_failures ? 1 : 0;
        }
        const wchar_t* theme_names[] = {L"light", L"dark", L"hc"};
        const wchar_t* mode_names[] = {L"folder", L"image", L"file"};
        for (const float scale : {1.0f, 1.5f, 2.0f}) {
            compositor.RecreateTextFormats(scale);
            fluent::Painter painter(&compositor);
            painter.SetScale(scale);
            if (scale == 1.5f) {
                for (const float turn : {0.5f, 1.0f}) {
                    const auto out = output + (turn < 1.0f ? L"\\filter_turning.png" : L"\\filter_open.png");
                    if (!RenderFooter(compositor, painter, scale, PickerMode::Image, 0, out, turn)) ++g_failures;
                    else ++written;
                }
            }
            if (scale == 1.5f) {
                const wchar_t* names[] = {L"light", L"dark", L"hc"};
                // Overflowing open-folder strip: mouse-wheel / chevron horizontal scrolling.
                for (int t = 0; t < 2; ++t) {
                    const int sw = static_cast<int>(900.0f * scale), sh = static_cast<int>(300.0f * scale);
                    compositor.Resize(sw, sh);
                    FolderPickerChrome sc = MakeChrome(PickerMode::Save);
                    sc.strip_top = kPickerTitleDip + 46.0f;
                    sc.strip_left = 0.0f;
                    sc.strip_caption = L"已打开";
                    sc.new_folder_text = L"新建文件夹";
                    sc.open_folders.clear();
                    for (int k = 0; k < 12; ++k) {
                        sc.open_folders.push_back({L"项目目录-" + std::to_wstring(k + 1), L"", L"D:\\Work\\Project" + std::to_wstring(k + 1), k == 10});
                    }
                    const auto l0 = LayoutPickerChrome(static_cast<float>(sw), static_cast<float>(sh), sc, painter, scale);
                    Check(l0.open_scroll_max > 100.0f && l0.open_chips.size() == 12 && l0.open_keycaps.size() == 9,
                          "overflowing open strip computes scroll range and keeps 12 chips with 9 keycaps", scale, t);
                    Check(l0.open_scroll_left.right > l0.open_scroll_left.left &&
                          l0.open_scroll_right.right > l0.open_scroll_right.left &&
                          !Overlaps(l0.open_scroll_left, l0.open_viewport) &&
                          !Overlaps(l0.open_scroll_right, l0.open_viewport),
                          "scroll chevron buttons flank open_viewport cleanly", scale, t);
                    Check(HitTestPickerChrome(l0, sc, CenterX(l0.open_scroll_left), CenterY(l0.open_scroll_left)) == kPickNone &&
                          HitTestPickerChrome(l0, sc, CenterX(l0.open_scroll_right), CenterY(l0.open_scroll_right)) == kPickOpenScrollRight,
                          "at scroll=0 left chevron is disabled and right chevron is actionable", scale, t);
                    sc.open_scroll = l0.open_scroll_max;
                    const auto l1 = LayoutPickerChrome(static_cast<float>(sw), static_cast<float>(sh), sc, painter, scale);
                    Check(HitTestPickerChrome(l1, sc, CenterX(l1.open_scroll_left), CenterY(l1.open_scroll_left)) == kPickOpenScrollLeft &&
                          HitTestPickerChrome(l1, sc, CenterX(l1.open_scroll_right), CenterY(l1.open_scroll_right)) == kPickNone,
                          "at scroll=max left chevron is actionable and right chevron is disabled", scale, t);
                    Check(HitTestPickerChrome(l1, sc, CenterX(l1.open_chips[11]), CenterY(l1.open_chips[11])) == kPickOpenFolderBase + 11 &&
                          HitTestPickerChrome(l1, sc, CenterX(l1.open_chips[0]), CenterY(l1.open_chips[0])) != kPickOpenFolderBase,
                          "scrolled strip exposes chip 12 inside viewport and clips off-screen chip 1", scale, t);
                    sc.open_scroll = l0.open_scroll_max * 0.55f;
                    const auto lmid = LayoutPickerChrome(static_cast<float>(sw), static_cast<float>(sh), sc, painter, scale);
                    const Theme stheme = MakeTheme(t == 1, HexColor(0x527D70));
                    auto* sdc = compositor.Dc();
                    sdc->BeginDraw();
                    sdc->Clear(stheme.surface_sheet);
                    painter.BeginFrame(stheme, false);
                    DrawPickerChrome(compositor, painter, stheme, sc, lmid, false);
                    const std::wstring strip_out = output + L"\\strip_scroll_" + names[t] + L".png";
                    if (SUCCEEDED(sdc->EndDraw()) &&
                        compositor.SaveSnapshot(strip_out.c_str())) {
                        ++written;
                    } else {
                        ++g_failures;
                    }
                }
                for (int t = 0; t < 2; ++t) {
                    const auto open = output + L"\\jump_" + names[t] + L"_open.png";
                    if (!RenderShowcase(compositor, painter, scale, t, false, open, false, true)) ++g_failures;
                    else ++written;
                }
                for (int t = 0; t < 3; ++t) {
                    const auto multi = output + L"\\jump_" + names[t] + L"_multi.png";
                    if (!RenderShowcase(compositor, painter, scale, t, false, multi, false, false, true)) ++g_failures;
                    else ++written;
                }
                for (int t = 0; t < 3; ++t) {
                    const auto panel = output + L"\\jump_" + names[t] + L"_panel.png";
                    if (!RenderShowcase(compositor, painter, scale, t, false, panel, true)) ++g_failures;
                    else ++written;
                }
                for (int t = 0; t < 3; ++t) for (const bool overwrite : {false, true}) {
                    const auto out = output + L"\\jump_" + names[t] + (overwrite ? L"_conflict" : L"") + L".png";
                    if (!RenderShowcase(compositor, painter, scale, t, overwrite, out)) ++g_failures;
                    else ++written;
                }
            }
            for (const PickerMode mode : {PickerMode::Folder, PickerMode::Image, PickerMode::File}) {
                CheckLayout(painter, scale, mode);
                if (scale == 2.0f) continue;
                for (int t = 0; t < 3; ++t) {
                    const std::wstring out = output + L"\\chrome_" + mode_names[static_cast<int>(mode)] +
                        L"_" + theme_names[t] + (scale > 1.0f ? L"_150" : L"") + L".png";
                    const bool ok = RenderFooter(compositor, painter, scale, mode, t, out);
                    if (!ok) ++g_failures;
                    else ++written;
                }
            }
        }
        {
            // Frosted Liquid Glass split-backdrop 2D adaptive contrast & visual verification
            // matching the Weixin Open File split dark/bright scenario.
            constexpr float gscale = 1.5f;
            constexpr float gw_dip = 900.0f, gh_dip = 600.0f;
            const UINT gw_px = static_cast<UINT>(gw_dip * gscale);
            const UINT gh_px = static_cast<UINT>(gh_dip * gscale);
            fluent::Painter painter(&compositor);
            compositor.Resize(gw_px, gh_px);
            compositor.RecreateTextFormats(gscale);
            painter.SetScale(gscale);

            uint32_t split_grid[256]{};
            for (int y = 0; y < 16; ++y) {
                for (int x = 0; x < 16; ++x) {
                    uint8_t r = 0, g = 0, b = 0;
                    if (x < 7 && y < 9) {
                        r = 244; g = 245; b = 247; // Bright white window top-left
                    } else if (x < 7) {
                        r = 42; g = 46; b = 52;    // Dark slate bottom-left under sidebar & 文件名(N):
                    } else if (y >= 4 && y <= 11 && x >= 8 && x <= 12) {
                        r = 74; g = 148; b = 114;  // Muted green accent blur behind center
                    } else {
                        r = 56; g = 60; b = 66;    // Dark charcoal right side
                    }
                    split_grid[y * 16 + x] = (0xFFu << 24) | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
                }
            }
            AdaptiveGlassInkField adaptive;
            const RECT full_rc{0, 0, static_cast<LONG>(gw_px), static_cast<LONG>(gh_px)};
            const GlassOpticalModel opt_model{1.78f, D2D1::ColorF(0.08f, 0.09f, 0.12f, 0.28f), 2, true};
            adaptive.Update(split_grid, 16, full_rc, full_rc, opt_model, 100u, true, false);

            auto gc = MakeChrome(PickerMode::File);
            gc.app_name = L"Weixin";
            gc.title = L"选择文件";
            gc.strip_caption = L"已打开的文件夹";
            gc.strip_top = 80.0f;
            gc.strip_right = gw_dip;
            gc.open_folders = {
                {L"Desktop", L"", L"C:\\Users\\SS\\Desktop", true, false},
                {L"Downloads", L"Explorer", L"C:\\Users\\SS\\Downloads", false, true}
            };
            gc.new_folder_text = L"新建文件夹";
            gc.new_folder_key = L"Ctrl+Shift+N";
            gc.context_top = 128.0f;
            gc.context_left = 190.0f;
            gc.context_right = 760.0f;
            gc.filter_tools_visible = true;
            gc.preview_toggle_visible = true;
            gc.context_filters = {
                {kPickContextFilterBase + 0, L"全部", false, true, true, false, {}, false, false, 34},
                {kPickContextFilterBase + 1, L"文档", false, false, true, false, {}, false, false, 2},
                {kPickContextFilterBase + 2, L"压缩包", false, false, true, false, {}, false, false, 1},
                {kPickContextFilterBase + 3, L"其他", false, false, true, false, {}, false, false, 31},
                {kPickContextFilterBase + 4, L"时间", false, false, true, true, {}, false, false, -1}
            };
            gc.filter_text = L"All Files";
            gc.filter_static = true;
            gc.primary_enabled = false;
            gc.primary_text = L"打开";
            gc.cancel_text = L"取消";
            gc.filename_text = L"输入文件名，或从上方选择";
            gc.summary.clear();
            gc.frame_title_alpha = 0.0f;
            gc.frame_sheet_alpha = 0.0f;
            D2D1_COLOR_F fn_scrim{};
            gc.adaptive_ink = &adaptive;
            gc.adaptive_hint_light = false;
            gc.optical_glass = true;
            gc.out_filename_scrim = &fn_scrim;

            const auto gl = LayoutPickerChrome(static_cast<float>(gw_px), static_cast<float>(gh_px), gc, painter, gscale);
            const Theme gtheme = MakeTheme(false, HexColor(0x0078D4));
            auto* gdc = compositor.Dc();
            gdc->BeginDraw();
            gdc->Clear(D2D1::ColorF(0, 0, 0, 1));
            painter.BeginFrame(gtheme, false);
            for (int y = 0; y < 16; ++y) {
                for (int x = 0; x < 16; ++x) {
                    const uint32_t px = split_grid[y * 16 + x];
                    const float r = ((px >> 16) & 255u) / 255.0f;
                    const float g = ((px >> 8) & 255u) / 255.0f;
                    const float b = (px & 255u) / 255.0f;
                    painter.FillRoundedRect(
                        D2D1::RectF(x * static_cast<float>(gw_px) / 16.0f, y * static_cast<float>(gh_px) / 16.0f,
                                    (x + 1) * static_cast<float>(gw_px) / 16.0f, (y + 1) * static_cast<float>(gh_px) / 16.0f),
                        0.0f, D2D1::ColorF(r, g, b, 1.0f));
                }
            }
            painter.SetGlassMode(true);
            DrawPickerChrome(compositor, painter, gtheme, gc, gl, false);
            const bool drew_split = SUCCEEDED(gdc->EndDraw());
            CreateDirectoryW(L"bench_data", nullptr);
            const bool saved_split = compositor.SaveSnapshot(L"bench_data\\picker-glass-split-adaptive.png");
            if (saved_split) ++written;

            const auto top_left_ink = adaptive.ResolveText({45, 6, 160, 32}, {gw_dip, gh_dip},
                AdaptiveInkRole::Primary, gtheme.accent, false);
            const auto top_right_ink = adaptive.ResolveText({gw_dip - 46, 6, gw_dip - 4, 32}, {gw_dip, gh_dip},
                AdaptiveInkRole::Primary, gtheme.accent, false);
            const auto bot_left_ink = adaptive.ResolveText({16, gh_dip - 72, 110, gh_dip - 42}, {gw_dip, gh_dip},
                AdaptiveInkRole::Secondary, gtheme.accent, false);
            Check(adaptive.Valid() && !top_left_ink.light_ink && top_right_ink.light_ink &&
                  bot_left_ink.light_ink && drew_split && saved_split,
                  "frosted Liquid Glass picker chrome adapts opposite 2D polarity across split corners",
                  gscale, 9);
        }
        compositor.Shutdown();
    }
    DestroyWindow(hwnd);
    std::printf("chrome PNGs written=%d failures=%d\n", written, g_failures);
    CoUninitialize();
    return g_failures ? 1 : 0;
}
