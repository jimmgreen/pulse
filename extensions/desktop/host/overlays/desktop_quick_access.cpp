#include "desktop_quick_access.h"
#include "../../../../src/common/localization.h"
#include "desktop_panel_style.h"
#include <commctrl.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <algorithm>
#include <chrono>
#include <unordered_set>

namespace pulse::desktop::overlays {
namespace {
using Id = l10n::StringId;
constexpr wchar_t kClass[] = L"Pulse.Desktop.QuickAccess";
constexpr int kFilter = 7101, kScope = 7102, kList = 7103, kAdd = 7104, kName = 7105, kRemove = 7106;
std::wstring Text(HWND control) {
    std::wstring text(GetWindowTextLengthW(control) + 1, L'\0');
    text.resize(GetWindowTextW(control, text.data(), static_cast<int>(text.size())));
    return text;
}
std::wstring FileName(const std::wstring& path) { return path.substr(path.find_last_of(L"\\/") + 1); }
std::wstring PathKey(std::wstring path) {
    std::replace(path.begin(), path.end(), L'/', L'\\');
    while (path.size() > 3 && path.back() == L'\\') path.pop_back();
    CharLowerBuffW(path.data(), static_cast<DWORD>(path.size()));
    return path;
}
bool Contains(const std::wstring& text, const std::wstring& q) {
    return q.empty() || (!text.empty() && FindNLSStringEx(LOCALE_NAME_USER_DEFAULT,
        FIND_FROMSTART | NORM_IGNORECASE | NORM_IGNOREWIDTH, text.c_str(), -1, q.c_str(), -1, nullptr, nullptr, nullptr, 0) >= 0);
}
}

struct DesktopQuickAccess::Panel {
    HWND hwnd{}, search{}, scope{}, list{}, name{}, add{}, remove{}, hint{};
    HWND before{}, project_input{};
    HFONT font{};
    DesktopPanelStyle style;
    RECT scope_field{}, search_field{}, project_field{}, file_card{};
    HWND composing{};
    bool dragging{}, pending_filter{}, rebuilding{}, searching{};
    int hot_row = -1;
    QuickActions actions;
    struct Row {
        std::wstring path, name;
        int section;
    };
    std::vector<model::DesktopProject> projects;
    std::vector<Row> files;
    std::vector<std::wstring> scopes;
    std::vector<std::vector<size_t>> scope_rows;
    std::vector<size_t> matches;
    std::wstring detail_text; // backing storage for the virtual list's parent-directory column
    size_t desktop_rows = 0;
    int project_start = 0, active_scope = 0;

    int Px(int dip) const { return style.Px(dip); }

    ~Panel() {
        if (hwnd) DestroyWindow(hwnd);
        if (font) DeleteObject(font);
    }

    void Hide(bool restore) {
        if (!hwnd) return;
        KillTimer(hwnd, kFilter);
        ShowWindow(hwnd, SW_HIDE);
        PostMessageW(hwnd, WM_APP + 31, 0, 0);
        if (restore && IsWindow(before)) SetForegroundWindow(before);
    }

    void AddRow(std::wstring path, std::wstring label, int section) {
        scope_rows[section].push_back(files.size());
        files.push_back({std::move(path), std::move(label), section});
    }

    void Build(const model::DesktopModelState& state, std::vector<QuickFile> tray) {
        scopes = {l10n::Get(Id::DesktopQuickAll), l10n::Get(Id::DesktopQuickTray), l10n::Get(Id::DesktopRuleLoose)};
        for (const auto& g : state.groups) scopes.push_back(g.title);
        scope_rows.resize(scopes.size());
        files.reserve(state.items.size() + tray.size());
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        for (const auto& it : state.items) {
            if (it.hidden_by_mapped_group || it.path.empty()) continue;
            auto group = model::ClassifyItemToGroup(it, state.groups, now);
            const int idx = group ? 3 + static_cast<int>(*group) : 2;
            AddRow(it.path, it.name.empty() ? FileName(it.path) : it.name, idx);
        }
        for (auto& item : tray) {
            if (item.path.empty()) continue;
            if (item.name.empty()) item.name = FileName(item.path);
            AddRow(std::move(item.path), std::move(item.name), 1);
        }
        desktop_rows = files.size();
        project_start = static_cast<int>(scopes.size());
        projects = state.projects;
    }

    int Scope() const { return static_cast<int>(SendMessageW(scope, CB_GETCURSEL, 0, 0)); }

    bool InProject() const {
        return active_scope >= project_start && active_scope - project_start < static_cast<int>(projects.size());
    }

    const std::wstring& Section(int index) const {
        return index >= project_start ? projects[index - project_start].name : scopes[index];
    }

    std::wstring_view Detail(const Row& row) const {
        if (InProject()) {
            const std::wstring_view path(row.path);
            const size_t end = path.find_last_not_of(L"\\/");
            const size_t slash = path.find_last_of(L"\\/", end);
            if (slash != path.npos) {
                const bool drive_root = slash == 2 && path[1] == L':';
                return path.substr(0, slash + (drive_root || !slash ? 1 : 0));
            }
        }
        return Section(row.section);
    }

    // Unfiltered rows stay in source order, or use the membership index built during classification.
    size_t ScopeCount() const { return active_scope ? scope_rows[active_scope].size() : files.size(); }
    size_t ScopeIndex(size_t row) const { return active_scope ? scope_rows[active_scope][row] : row; }
    size_t Count() const { return searching ? matches.size() : ScopeCount(); }

    const Row* At(size_t row) const {
        if (row >= Count()) return nullptr;
        return &files[searching ? matches[row] : ScopeIndex(row)];
    }

    void RebuildProjects(int select) {
        rebuilding = true;
        searching = false;
        active_scope = 0;
        files.resize(desktop_rows);
        scopes.resize(project_start);
        scope_rows.resize(project_start);
        SendMessageW(scope, CB_RESETCONTENT, 0, 0);
        SendMessageW(name, CB_RESETCONTENT, 0, 0);
        for (const auto& project : projects) {
            SendMessageW(name, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(project.name.c_str()));
            const int idx = static_cast<int>(scopes.size());
            scopes.push_back(l10n::Get(Id::DesktopProjects) + L" · " + project.name);
            scope_rows.emplace_back().reserve(project.paths.size());
            for (const auto& path : project.paths) AddRow(path, FileName(path), idx);
        }
        for (const auto& label : scopes) SendMessageW(scope, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        SendMessageW(scope, CB_SETCURSEL, select >= 0 && select < static_cast<int>(scopes.size()) ? select : 0, 0);
        if (GetWindowTextLengthW(search)) SetWindowTextW(search, L"");
        rebuilding = false;
        InvalidateRect(scope, nullptr, FALSE);
        InvalidateRect(name, nullptr, FALSE);
        InvalidateRect(project_input, nullptr, TRUE);
        Filter();
    }

    void UpdateActions() const {
        if (!add || !remove || rebuilding) return;
        const bool selected = ListView_GetSelectedCount(list) > 0;
        EnableWindow(add, selected);
        EnableWindow(remove, InProject() && (selected || projects[active_scope - project_start].paths.empty()));
    }

    void ScheduleFilter() {
        if (rebuilding) return;
        pending_filter = true;
        if (composing == search) return;
        if (ScopeCount() > 1000 && SetTimer(hwnd, kFilter, 70, nullptr)) return;
        Filter();
    }

    void Filter() {
        KillTimer(hwnd, kFilter);
        pending_filter = false;
        hot_row = -1;
        const int selected = Scope();
        active_scope = selected > 0 && selected < static_cast<int>(scopes.size()) ? selected : 0;
        const auto q = Text(search);
        matches.clear();
        searching = !q.empty();
        if (searching) {
            // Each section title is searched once, regardless of how many files share it.
            std::vector<bool> sections(scopes.size());
            const size_t first = active_scope ? static_cast<size_t>(active_scope) : 1;
            const size_t end = active_scope ? first + 1 : scopes.size();
            for (size_t i = first; i < end; ++i) sections[i] = Contains(Section(static_cast<int>(i)), q);
            const size_t count = ScopeCount();
            for (size_t row = 0; row < count; ++row) {
                const size_t index = ScopeIndex(row);
                const auto& entry = files[index];
                if (sections[entry.section] || Contains(entry.name, q) || Contains(entry.path, q)) matches.push_back(index);
            }
        }
        ListView_SetItemCountEx(list, static_cast<int>(Count()), 0);
        ListView_SetItemState(list, -1, 0, LVIS_FOCUSED | LVIS_SELECTED);
        if (Count()) {
            ListView_SetItemState(list, 0, LVIS_FOCUSED | LVIS_SELECTED, LVIS_FOCUSED | LVIS_SELECTED);
            ListView_EnsureVisible(list, 0, FALSE);
        } else if (GetFocus() == list) {
            SetFocus(search);
        }
        InvalidateRect(list, nullptr, TRUE);
        SetWindowTextW(hint, l10n::Get(Count() ? Id::DesktopQuickHelp :
                                       searching ? Id::DesktopGroupFilterNoMatch : Id::DesktopQuickEmpty).c_str());
        ShowWindow(remove, InProject() ? SW_SHOWNA : SW_HIDE);
        SetWindowTextW(remove, l10n::Get(InProject() && projects[active_scope - project_start].paths.empty()
                                       ? Id::DesktopProjectDelete : Id::DesktopProjectRemove).c_str());
        UpdateActions();
        Layout();
    }

    std::vector<std::wstring> Selection() const {
        std::vector<std::wstring> paths;
        for (int i = -1; (i = ListView_GetNextItem(list, i, LVNI_SELECTED)) >= 0;) {
            if (const auto* row = At(static_cast<size_t>(i))) paths.push_back(row->path);
        }
        return paths;
    }

    void ChangeProject(bool deleting, std::vector<std::wstring> paths) {
        auto target = Text(name);
        const auto first = target.find_first_not_of(L" \t\r\n");
        if (first != std::wstring::npos) target = target.substr(first, target.find_last_not_of(L" \t\r\n") - first + 1);
        else target.clear();
        int idx = Scope() - project_start;
        const bool project = idx >= 0 && idx < static_cast<int>(projects.size());
        Id label = Id::DesktopProjectAdd;
        if (deleting) {
            if (!project) return;
            auto& entries = projects[idx].paths;
            if (entries.empty()) {
                projects.erase(projects.begin() + idx);
                idx = -project_start;
                label = Id::DesktopProjectDelete;
            } else {
                if (paths.empty()) return;
                std::unordered_set<std::wstring> remove_paths(paths.begin(), paths.end());
                std::erase_if(entries, [&](const auto& path) { return remove_paths.contains(path); });
                label = Id::DesktopProjectRemove;
            }
        } else {
            if (paths.empty()) return;
            if (target.empty() && project) target = projects[idx].name;
            if (target.empty()) { SetFocus(name); SendMessageW(name, CB_SHOWDROPDOWN, TRUE, 0); return; }
            auto match = std::find_if(projects.begin(), projects.end(), [&](const auto& p) {
                return _wcsicmp(p.name.c_str(), target.c_str()) == 0;
            });
            idx = static_cast<int>(match - projects.begin());
            if (match == projects.end()) {
                projects.push_back({target, {}});
                label = Id::DesktopProjectNew;
            }
            auto& entries = projects[idx].paths;
            const auto old = entries.size();
            std::unordered_set<std::wstring> seen;
            for (const auto& path : entries) seen.insert(PathKey(path));
            for (auto& path : paths) if (!path.empty() && seen.insert(PathKey(path)).second) entries.push_back(std::move(path));
            if (old == entries.size()) return;
        }
        if (actions.update) actions.update(projects, l10n::Get(label));
        RebuildProjects(project_start + idx);
    }

    void Activate(bool preview) {
        const auto* first = At(static_cast<size_t>(ListView_GetNextItem(list, -1, LVNI_SELECTED)));
        if (!first) return;
        const auto path = first->path;
        auto action = preview ? actions.preview : actions.open;
        Hide(false);
        if (action) action(path);
    }

    void Layout() {
        if (!hint || !list || !font) return;
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int margin = Px(DesktopPanelStyle::kInset), gap = Px(DesktopPanelStyle::kGap);
        const int width = std::max(1, static_cast<int>(rc.right) - 2 * margin);
        const int row = Px(DesktopPanelStyle::kRow), card_pad = Px(DesktopPanelStyle::kCardInset);
        const bool narrow = width < Px(570);
        const int sw = narrow ? width : std::min(Px(205), width / 3);
        const int top = margin + (row + gap) * (narrow ? 2 : 1);
        const int bottom = rc.bottom - margin - row - (narrow && InProject() ? row + gap : 0);
        const int hint_h = Px(23);
        const int list_h = std::max(row + 2 * card_pad, bottom - top - 2 * gap - hint_h);
        const int remove_w = InProject() && !narrow ? Px(170) + gap : 0;
        const int add_w = std::min(Px(142), width / 2);
        const auto place = [](HWND child, int x, int y, int w, int h) {
            SetWindowPos(child, nullptr, x, y, std::max(1, w), h, SWP_NOZORDER | SWP_NOACTIVATE);
        };
        const auto combo = [&](HWND child, const RECT& field) {
            RECT face{};
            GetWindowRect(child, &face);
            const int pad = Px(4);
            const int dy = std::max(0, (row - static_cast<int>(face.bottom - face.top)) / 2);
            place(child, field.left + pad, field.top + dy, field.right - field.left - 2 * pad, Px(256));
        };
        scope_field = {margin, margin, margin + sw, margin + row};
        combo(scope, scope_field);
        const int sx = margin + (narrow ? 0 : sw + gap), sy = margin + (narrow ? row + gap : 0);
        search_field = {sx, sy, margin + width, sy + row};
        const int line = ui::EditLineHeight(search, font, row);
        place(search, sx + Px(10), sy + (row - line) / 2, search_field.right - sx - Px(20), line);
        file_card = {margin, top, margin + width, top + list_h};
        place(list, margin + card_pad, top + card_pad, width - 2 * card_pad, list_h - 2 * card_pad);
        RECT inner{};
        GetClientRect(list, &inner);
        const int room = std::max(10L, inner.right - 2);
        ListView_SetColumnWidth(list, 0, room * 62 / 100);
        ListView_SetColumnWidth(list, 1, room - room * 62 / 100);
        ShowWindow(list, Count() ? SW_SHOWNA : SW_HIDE);
        if (Count()) place(hint, margin, top + list_h + gap, width, hint_h);
        else place(hint, margin + gap, top + (list_h - hint_h) / 2, width - 2 * gap, hint_h);
        project_field = {margin, bottom, margin + width - add_w - gap - remove_w, bottom + row};
        combo(name, project_field);
        place(add, margin + width - add_w - remove_w, bottom, add_w, row);
        if (InProject()) {
            place(remove, narrow ? margin : margin + width - remove_w + gap,
                  narrow ? bottom + row + gap : bottom, narrow ? width : remove_w - gap, row);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        InvalidateRect(hint, nullptr, TRUE);
    }

    void ApplyFont() {
        HFONT old = font;
        font = style.CreateFontHandle();
        for (HWND child : {scope, search, list, name, add, remove, hint}) {
            SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        }
        for (HWND child : {scope, name}) {
            SendMessageW(child, CB_SETITEMHEIGHT, 0, Px(28));
            SendMessageW(child, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), Px(20));
        }
        if (old) DeleteObject(old);
        Layout();
    }

    void Paint(HDC dc) const {
        RECT client{};
        GetClientRect(hwnd, &client);
        style.Background(dc, client);
        style.Input(dc, scope_field, scope);
        style.Input(dc, search_field, search);
        style.Input(dc, project_field, name);
        style.CardFrame(dc, file_card);
    }

    void DrawItem(const DRAWITEMSTRUCT& draw) const {
        if (draw.hwndItem == add || draw.hwndItem == remove) {
            style.Button(draw, font, draw.hwndItem == add);
            return;
        }
        const auto& theme = style.theme;
        const auto dc = draw.hDC;
        const int saved = SaveDC(dc);
        SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        const auto fill = [&](const RECT& r, COLORREF color) {
            SetDCBrushColor(dc, color);
            FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        };
        const auto label = [&](std::wstring_view text, const RECT& r, COLORREF color, UINT trim = DT_END_ELLIPSIS) {
            RECT bounds = r;
            SetTextColor(dc, color);
            DrawTextW(dc, text.data(), static_cast<int>(text.size()), &bounds, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | trim);
        };
        RECT r = draw.rcItem;
        if (draw.hwndItem == list) {
            fill(r, style.Card());
            if (const auto* entry = At(draw.itemID)) {
                const bool selected = (draw.itemState & ODS_SELECTED) != 0;
                const bool focus = (draw.itemState & ODS_FOCUS) && GetFocus() == list;
                const bool hot = static_cast<int>(draw.itemID) == hot_row;
                if (selected || hot || focus) {
                    RECT face = r;
                    InflateRect(&face, -1, -1);
                    const auto color = selected ? theme.fill_selected : theme.fill_hover;
                    SelectObject(dc, GetStockObject(DC_BRUSH));
                    SelectObject(dc, GetStockObject(DC_PEN));
                    SetDCBrushColor(dc, style.Ink(color));
                    SetDCPenColor(dc, style.Ink(focus ? theme.accent : color));
                    RoundRect(dc, face.left, face.top, face.right, face.bottom, Px(10), Px(10));
                    if (selected) {
                        fill({face.left + Px(2), face.top + Px(6), face.left + Px(5), face.bottom - Px(6)},
                             style.Ink(theme.accent));
                    }
                }
                const int split = r.left + ListView_GetColumnWidth(list, 0);
                label(entry->name, {r.left + Px(12), r.top, split - Px(6), r.bottom}, style.Ink(theme.text));
                label(Detail(*entry), {split + Px(6), r.top, r.right - Px(8), r.bottom},
                      style.Ink(theme.text_secondary), InProject() ? DT_PATH_ELLIPSIS : DT_END_ELLIPSIS);
            }
        } else if (draw.CtlType == ODT_COMBOBOX) {
            const bool field = (draw.itemState & ODS_COMBOBOXEDIT) != 0;
            const bool selected = !field && (draw.itemState & ODS_SELECTED);
            fill(r, field ? ui::EditBackColor(style.dark) : selected ? style.Ink(theme.fill_selected) : style.Card());
            InflateRect(&r, -Px(field ? 3 : 8), 0);
            if (draw.hwndItem == scope && draw.itemID < scopes.size()) {
                label(scopes[draw.itemID], r, style.Ink(theme.text));
            } else if (draw.hwndItem == name && draw.itemID < projects.size()) {
                label(projects[draw.itemID].name, r, style.Ink(theme.text));
            }
        }
        RestoreDC(dc, saved);
    }

    // Keep the native combo box, drop list and EDIT for focus, hit testing, IME and accessibility.
    // Paint the closed face inside the shared field border, including on hosts without themed controls.
    void PaintField(HWND control, HDC dc, bool print_children) const {
        const bool combo = control == scope || control == name;
        const int saved = SaveDC(dc);
        RECT r{}, edit{};
        GetClientRect(control, &r);
        if (control == name && project_input) {
            GetWindowRect(project_input, &edit);
            MapWindowPoints(nullptr, name, reinterpret_cast<POINT*>(&edit), 2);
            ExcludeClipRect(dc, edit.left, edit.top, edit.right, edit.bottom);
        }
        FillRect(dc, &r, style.EditColors(dc));
        SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        const COLORREF text = ui::EditTextColor(style.dark);
        const COLORREF secondary = ui::IsHighContrast() ? text : style.Ink(style.theme.text_secondary);
        const auto label = [&](const std::wstring& value, COLORREF color) {
            SetTextColor(dc, color);
            DrawTextW(dc, value.c_str(), -1, &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        };
        if (combo) {
            const LONG x = r.right - Px(10), y = r.bottom / 2;
            const int half = Px(4);
            const POINT points[] = {{x - half, y - half / 2}, {x, y + half / 2}, {x + half, y - half / 2}};
            if (HPEN pen = CreatePen(PS_SOLID, std::max(1, Px(1)), text)) {
                auto previous = SelectObject(dc, pen);
                Polyline(dc, points, 3);
                SelectObject(dc, previous);
                DeleteObject(pen);
            }
            if (control == scope) {
                const int index = Scope();
                r.left += Px(6);
                r.right -= Px(24);
                if (static_cast<size_t>(index) < scopes.size()) label(scopes[index], text);
            }
        } else {
            r.left += LOWORD(SendMessageW(control, EM_GETMARGINS, 0, 0));
            r.left += Px(2);
            label(l10n::Get(control == search ? Id::DesktopQuickSearch : Id::DesktopProjectHint), secondary);
        }
        RestoreDC(dc, saved);
        if (print_children && !IsRectEmpty(&edit)) {
            const int old = SaveDC(dc);
            IntersectClipRect(dc, edit.left, edit.top, edit.right, edit.bottom);
            OffsetViewportOrgEx(dc, edit.left, edit.top, nullptr);
            SendMessageW(project_input, WM_PRINT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT | PRF_ERASEBKGND);
            RestoreDC(dc, old);
        }
    }

    void HotRow(int index) {
        if (index == hot_row) return;
        if (hot_row >= 0) ListView_RedrawItems(list, hot_row, hot_row);
        hot_row = index;
        if (hot_row >= 0) ListView_RedrawItems(list, hot_row, hot_row);
    }

    static LRESULT CALLBACK Child(HWND child, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
        auto& p = *reinterpret_cast<Panel*>(data);
        p.style.Track(child, msg);
        if (msg == WM_PAINT || msg == WM_PRINT || msg == WM_PRINTCLIENT) {
            const bool face = child == p.scope || child == p.name;
            const bool cue = (child == p.search || child == p.project_input) && p.composing != child &&
                             GetWindowTextLengthW(child) == 0;
            if (face || cue) {
                PAINTSTRUCT ps{};
                const HDC dc = msg == WM_PAINT ? BeginPaint(child, &ps) : reinterpret_cast<HDC>(wp);
                if (dc) p.PaintField(child, dc, msg == WM_PRINT && (lp & PRF_CHILDREN));
                if (msg == WM_PAINT) EndPaint(child, &ps);
                return 0;
            }
        }
        if (msg == WM_IME_STARTCOMPOSITION) {
            InvalidateRect(child, nullptr, TRUE);
            p.composing = child;
            if (child == p.search) KillTimer(p.hwnd, kFilter);
        }
        if (child == p.composing && (msg == WM_IME_ENDCOMPOSITION || msg == WM_KILLFOCUS)) {
            const LRESULT handled = DefSubclassProc(child, msg, wp, lp);
            p.composing = nullptr;
            InvalidateRect(child, nullptr, TRUE);
            if (child == p.search && p.pending_filter) p.Filter();
            return handled;
        }
        if (child == p.list) {
            if (msg == WM_MOUSEMOVE) {
                LVHITTESTINFO point{};
                point.pt = {static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
                p.HotRow(ListView_HitTest(child, &point));
            } else if (msg == WM_MOUSELEAVE || msg == WM_MOUSEWHEEL || msg == WM_VSCROLL) {
                p.HotRow(-1);
            }
        }
        if (child == p.search && msg == WM_KILLFOCUS && p.pending_filter) p.Filter();
        if (!p.composing && msg == WM_KEYDOWN) {
            const bool project_edit = IsChild(p.name, child) != FALSE;
            const HWND combo = project_edit ? p.name : child;
            if ((combo == p.name || combo == p.scope) && (wp == VK_RETURN || wp == VK_ESCAPE) &&
                SendMessageW(combo, CB_GETDROPPEDSTATE, 0, 0)) {
                return DefSubclassProc(child, msg, wp, lp);
            }
            if (wp == VK_ESCAPE) { p.Hide(true); return 0; }
            if (p.pending_filter && (wp == VK_RETURN || wp == VK_UP || wp == VK_DOWN || wp == VK_TAB)) p.Filter();
            if (wp == VK_RETURN) {
                if (combo == p.name || child == p.add) p.ChangeProject(false, p.Selection());
                else if (child == p.remove) p.ChangeProject(true, p.Selection());
                else if (child == p.scope) SetFocus(p.Count() ? p.list : p.search);
                else p.Activate(false);
                return 0;
            }
            if (wp == VK_SPACE && child == p.list) { p.Activate(true); return 0; }
            if (wp == 'A' && GetKeyState(VK_CONTROL) < 0) {
                if (child == p.list) {
                    ListView_SetItemState(child, -1, LVIS_SELECTED, LVIS_SELECTED);
                    return 0;
                }
                if (child == p.search || project_edit) {
                    SendMessageW(child, EM_SETSEL, 0, -1);
                    return 0;
                }
            }
            if (child == p.search && (wp == VK_UP || wp == VK_DOWN)) {
                if (!p.Count()) return 0;
                SetFocus(p.list);
                return SendMessageW(p.list, WM_KEYDOWN, wp, lp);
            }
            if (wp == VK_TAB) {
                SetFocus(GetNextDlgTabItem(p.hwnd, combo, GetKeyState(VK_SHIFT) < 0));
                return 0;
            }
        }
        if (!p.composing && msg == WM_CHAR && (wp == VK_RETURN || wp == VK_TAB || wp == VK_ESCAPE)) return 0;
        return DefSubclassProc(child, msg, wp, lp);
    }

    bool Init() {
        auto make = [&](const wchar_t* cls, DWORD flags, int id, const wchar_t* title = L"") {
            return CreateWindowExW(0, cls, title, WS_CHILD | WS_VISIBLE | WS_TABSTOP | flags, 0, 0, 1, 1,
                                   hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
        };
        constexpr DWORD combo_flags = WS_VSCROLL | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS;
        scope = make(L"COMBOBOX", combo_flags | CBS_DROPDOWNLIST, kScope);
        search = DesktopPanelStyle::CreateEdit(hwnd);
        if (!search) return false;
        SetWindowLongPtrW(search, GWLP_ID, kFilter);
        ShowWindow(search, SW_SHOWNA);
        list = make(WC_LISTVIEWW, LVS_REPORT | LVS_OWNERDATA | LVS_SHOWSELALWAYS | LVS_NOCOLUMNHEADER | LVS_OWNERDRAWFIXED, kList);
        name = make(L"COMBOBOX", combo_flags | CBS_DROPDOWN | CBS_AUTOHSCROLL, kName);
        add = make(L"BUTTON", BS_OWNERDRAW, kAdd, l10n::Get(Id::DesktopProjectAdd).c_str());
        remove = make(L"BUTTON", BS_OWNERDRAW, kRemove);
        hint = make(L"STATIC", SS_CENTER | SS_CENTERIMAGE | SS_ENDELLIPSIS | SS_NOPREFIX, 0);
        if (!scope || !search || !list || !name || !add || !remove || !hint) return false;
        SetWindowLongPtrW(hint, GWL_STYLE, GetWindowLongPtrW(hint, GWL_STYLE) & ~WS_TABSTOP);
        for (HWND child : {scope, search, list, name, add, remove})
            SetWindowSubclass(child, Child, 1, reinterpret_cast<DWORD_PTR>(this));
        COMBOBOXINFO box{sizeof(box)};
        if (!GetComboBoxInfo(name, &box) || !box.hwndItem) return false;
        project_input = box.hwndItem;
        if (!SetWindowSubclass(project_input, Child, 1, reinterpret_cast<DWORD_PTR>(this))) return false;
        SendMessageW(search, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(l10n::Get(Id::DesktopQuickSearch).c_str()));
        SendMessageW(name, CB_LIMITTEXT, 40, 0);
        SendMessageW(name, CB_SETCUEBANNER, 0, reinterpret_cast<LPARAM>(l10n::Get(Id::DesktopProjectHint).c_str()));
        SendMessageW(list, CCM_SETUNICODEFORMAT, TRUE, 0);
        ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
        LVCOLUMNW col{};
        col.mask = LVCF_WIDTH;
        col.cx = 100;
        ListView_InsertColumn(list, 0, &col);
        ListView_InsertColumn(list, 1, &col);
        for (HWND child : {scope, list, name}) SetWindowTheme(child, style.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
        ListView_SetBkColor(list, style.Card());
        ListView_SetTextBkColor(list, style.Card());
        ListView_SetTextColor(list, style.Ink(style.theme.text));
        DragAcceptFiles(hwnd, TRUE);
        ApplyFont();
        return true;
    }

    static LRESULT CALLBACK Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* p = reinterpret_cast<Panel*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            p = static_cast<Panel*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(p));
            p->hwnd = h;
        }
        if (!p) return DefWindowProcW(h, msg, wp, lp);
        switch (msg) {
        case WM_NCDESTROY:
            SetWindowLongPtrW(h, GWLP_USERDATA, 0);
            p->hwnd = nullptr;
            break;
        case WM_APP + 31:
            // A snapshot can contain thousands of paths. Release it after the current
            // list-view notification and any nested drag loop have returned.
            if (!IsWindowVisible(h) && !p->dragging) {
                p->active_scope = 0;
                p->searching = p->pending_filter = false;
                p->matches.clear();
                p->files.clear();
                p->projects.clear();
                p->scope_rows.clear();
                p->scopes.clear();
                ListView_SetItemCountEx(p->list, 0, 0);
            }
            return 0;
        case WM_CLOSE: p->Hide(true); return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE && !p->dragging) p->Hide(false);
            break;
        case WM_ERASEBKGND: return TRUE;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            const HDC dc = BeginPaint(h, &ps);
            p->Paint(dc);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_PRINTCLIENT:
            p->Paint(reinterpret_cast<HDC>(wp));
            return 0;
        case WM_MEASUREITEM: {
            auto& measure = *reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
            if (measure.CtlType != ODT_LISTVIEW && measure.CtlType != ODT_COMBOBOX) break;
            measure.itemHeight = static_cast<UINT>(p->Px(measure.CtlType == ODT_LISTVIEW ? DesktopPanelStyle::kRow : 28));
            return TRUE;
        }
        case WM_DRAWITEM:
            p->DrawItem(*reinterpret_cast<DRAWITEMSTRUCT*>(lp));
            return TRUE;
        case WM_CTLCOLORLISTBOX:
            return reinterpret_cast<LRESULT>(p->style.StaticColors(reinterpret_cast<HDC>(wp),
                p->style.Ink(p->style.theme.text), p->style.Card()));
        case WM_CTLCOLORSTATIC:
            if (reinterpret_cast<HWND>(lp) == p->hint) {
                return reinterpret_cast<LRESULT>(p->style.StaticColors(reinterpret_cast<HDC>(wp),
                    p->style.Ink(p->style.theme.text_secondary), p->Count() ? p->style.Surface() : p->style.Card()));
            }
            [[fallthrough]];
        case WM_CTLCOLOREDIT:
            return reinterpret_cast<LRESULT>(p->style.EditColors(reinterpret_cast<HDC>(wp)));
        case WM_DPICHANGED: {
            p->style.dpi = HIWORD(wp);
            const auto r = reinterpret_cast<RECT*>(lp);
            SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER);
            p->ApplyFont();
            return 0;
        }
        case WM_SIZE: p->Layout(); break;
        case WM_TIMER:
            if (wp == kFilter && p->pending_filter && !p->composing) p->Filter();
            return 0;
        case WM_COMMAND:
            if (LOWORD(wp) == kScope || LOWORD(wp) == kName) {
                if (HIWORD(wp) == CBN_SELCHANGE || HIWORD(wp) == CBN_CLOSEUP || HIWORD(wp) == CBN_EDITCHANGE) {
                    InvalidateRect(LOWORD(wp) == kName ? p->name : p->scope, nullptr, FALSE);
                    if (LOWORD(wp) == kName && p->project_input) InvalidateRect(p->project_input, nullptr, FALSE);
                }
                if (LOWORD(wp) == kScope && HIWORD(wp) == CBN_SELCHANGE) p->Filter();
            } else if (LOWORD(wp) == kFilter && HIWORD(wp) == EN_CHANGE) {
                InvalidateRect(p->search, nullptr, FALSE);
                p->ScheduleFilter();
            } else if ((LOWORD(wp) == kAdd || LOWORD(wp) == kRemove) && HIWORD(wp) == BN_CLICKED) {
                p->ChangeProject(LOWORD(wp) == kRemove, p->Selection());
            }
            break;
        case WM_DROPFILES: {
            HDROP drop = reinterpret_cast<HDROP>(wp);
            const UINT n = DragQueryFileW(drop, 0xffffffffu, nullptr, 0);
            std::vector<std::wstring> paths;
            for (UINT i = 0; i < n; ++i) {
                std::wstring path(DragQueryFileW(drop, i, nullptr, 0) + 1, L'\0');
                path.resize(DragQueryFileW(drop, i, path.data(), static_cast<UINT>(path.size())));
                if (!path.empty()) paths.push_back(std::move(path));
            }
            DragFinish(drop);
            p->ChangeProject(false, std::move(paths));
            return 0;
        }
        case WM_NOTIFY: {
            const auto& header = *reinterpret_cast<NMHDR*>(lp);
            if (header.hwndFrom != p->list) break;
            if (header.code == LVN_GETDISPINFOW) {
                auto& it = reinterpret_cast<NMLVDISPINFOW*>(lp)->item;
                if (const auto* row = p->At(static_cast<size_t>(it.iItem)); (it.mask & LVIF_TEXT) && row) {
                    if (it.iSubItem == 1 && p->InProject()) {
                        p->detail_text.assign(p->Detail(*row));
                        it.pszText = p->detail_text.data();
                    } else {
                        const auto& value = it.iSubItem == 0 ? row->name : p->Section(row->section);
                        it.pszText = const_cast<wchar_t*>(value.c_str());
                    }
                }
                return 0;
            }
            if (header.code == LVN_ITEMCHANGED || header.code == LVN_ODSTATECHANGED) p->UpdateActions();
            if (header.code == NM_DBLCLK && reinterpret_cast<NMITEMACTIVATE*>(lp)->iItem >= 0) p->Activate(false);
            if (header.code == LVN_BEGINDRAG) {
                auto paths = p->Selection();
                if (!paths.empty() && p->actions.drag) {
                    p->dragging = true;
                    p->Hide(false);
                    p->actions.drag(paths);
                    p->dragging = false;
                    PostMessageW(h, WM_APP + 31, 0, 0);
                }
            }
            break;
        }
        }
        return DefWindowProcW(h, msg, wp, lp);
    }
};

DesktopQuickAccess::DesktopQuickAccess() = default;
DesktopQuickAccess::~DesktopQuickAccess() = default;
void DesktopQuickAccess::Close() noexcept {
    if (panel_ && !panel_->dragging) panel_.reset();
}
HWND DesktopQuickAccess::Window() const noexcept { return panel_ ? panel_->hwnd : nullptr; }

bool DesktopQuickAccess::Open(HWND owner, const model::DesktopModelState& state, std::vector<QuickFile> tray,
                              QuickActions actions, int project) {
    if (panel_ && panel_->dragging) return false;
    if (Window() && IsWindowVisible(Window())) {
        panel_->Hide(true);
        return true;
    }
    Close();
    INITCOMMONCONTROLSEX init{sizeof(init), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&init);
    WNDCLASSW cls{};
    cls.lpfnWndProc = Panel::Proc;
    cls.lpszClassName = kClass;
    cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cls.hInstance = GetModuleHandleW(nullptr);
    if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    auto view = std::make_unique<Panel>();
    view->before = GetForegroundWindow();
    view->actions = std::move(actions);
    view->Build(state, std::move(tray));
    POINT cursor{};
    GetCursorPos(&cursor);
    MONITORINFO monitor{sizeof(monitor)};
    if (!GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST), &monitor)) return false;
    const RECT r = monitor.rcWork;
    const HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_CONTROLPARENT, kClass,
        l10n::Get(Id::DesktopQuickAccess).c_str(), WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN,
        r.left, r.top, 10, 10, owner, nullptr, cls.hInstance, view.get());
    if (!window) return false;
    view->style.Reset(window, state.settings.dark_mode, state.settings.accent_argb);
    const LONG width = std::min<LONG>(view->Px(670), r.right - r.left - 12);
    const LONG height = std::min<LONG>(view->Px(474), r.bottom - r.top - 12);
    SetWindowPos(window, HWND_TOPMOST, r.left + (r.right - r.left - width) / 2, r.top + (r.bottom - r.top - height) / 2,
                 width, height, SWP_NOACTIVATE);
    if (!view->Init()) return false;
    view->RebuildProjects(project < 0 ? 0 : view->project_start + project);
    panel_ = std::move(view);
    ShowWindow(window, SW_SHOW);
    SetForegroundWindow(window);
    SetFocus(panel_->search);
    return true;
}
} // namespace pulse::desktop::overlays
