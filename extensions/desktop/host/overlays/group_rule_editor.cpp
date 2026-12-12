#include "group_rule_editor.h"
#include "desktop_panel_style.h"
#include "../../../../src/common/localization.h"

#include <commctrl.h>
#include <uxtheme.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cwctype>
#include <utility>

namespace pulse::desktop::overlays {
namespace {

using Id = l10n::StringId;
using Strings = std::vector<std::wstring>;
constexpr std::array kLabels{
    Id::DesktopRuleExtensions, Id::DesktopRuleStartsWith, Id::DesktopRuleContains,
    Id::DesktopRuleEndsWith, Id::DesktopRuleExcludes, Id::DesktopRulePriority
};
constexpr std::array kCriteria{
    &model::GroupRule::extensions, &model::GroupRule::name_prefixes, &model::GroupRule::name_contains,
    &model::GroupRule::name_suffixes, &model::GroupRule::name_excludes
};
constexpr int kFirstEdit = 101;
constexpr int kList = 110;
constexpr int kStatus = 111;
constexpr UINT_PTR kPreviewTimer = 1;
constexpr wchar_t kClassName[] = L"Pulse.Desktop.GroupRuleEditor";
constexpr DWORD kWindowStyle = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
constexpr DWORD kExStyle = WS_EX_TOOLWINDOW | WS_EX_CONTROLPARENT;

std::wstring Join(const Strings& tokens) {
    std::wstring result;
    for (const auto& token : tokens) {
        if (!result.empty()) result += L", ";
        result += token;
    }
    return result;
}

bool ParseList(std::wstring_view text, bool extensions, Strings& out) {
    out.clear();
    while (!text.empty()) {
        const auto end = text.find_first_of(extensions ? L",;，；、 \t\r\n" : L",;，；、\r\n");
        auto token = text.substr(0, end);
        text.remove_prefix(end == text.npos ? text.size() : end + 1);
        while (!token.empty() && std::iswspace(token.front())) token.remove_prefix(1);
        while (!token.empty() && std::iswspace(token.back())) token.remove_suffix(1);
        if (token.empty()) continue;
        std::wstring value;
        if (extensions) {
            if (token.starts_with(L"*.")) token.remove_prefix(2);
            else if (token.starts_with(L'.')) token.remove_prefix(1);
            if (token.empty() || token.find_first_of(L"./\\:*?\"<>|") != token.npos) return false;
            value = L".";
            for (wchar_t ch : token) value += static_cast<wchar_t>(std::towlower(ch));
        } else {
            value = token;
        }
        if (std::none_of(out.begin(), out.end(), [&](const auto& s) {
                return CompareStringOrdinal(s.c_str(), -1, value.c_str(), -1, TRUE) == CSTR_EQUAL;
            })) out.push_back(std::move(value));
    }
    return true;
}

std::wstring ReadText(HWND control) {
    std::wstring text(static_cast<size_t>(GetWindowTextLengthW(control)) + 1, L'\0');
    const auto n = GetWindowTextW(control, text.data(), static_cast<int>(text.size()));
    text.resize(static_cast<size_t>(n));
    return text;
}

} // namespace

struct GroupRuleEditor::Panel {
    const model::DesktopModelState& state;
    const std::string id;
    Apply apply;
    HWND hwnd = nullptr;
    std::array<HWND, kLabels.size()> edits{};
    std::array<std::wstring, kLabels.size()> initial{};
    std::array<RECT, kLabels.size()> fields{};
    HWND list = nullptr;
    HWND status = nullptr;
    HWND accept = nullptr;
    HWND cancel = nullptr;
    HFONT font = nullptr;
    DesktopPanelStyle style;
    RECT list_card{};
    bool ready = false;
    bool invalid = false;
    bool composing = false;
    int scroll = 0;
    int max_scroll = 0;
    struct Line {
        std::wstring name;
        std::wstring destination;
        std::wstring note;
        bool conflict;
    };
    std::vector<Line> lines;

    Panel(const model::DesktopModelState& s, size_t i, Apply cb)
        : state(s), id(s.groups[i].id), apply(std::move(cb)) {
        const auto& rule = s.groups[i].rule;
        for (size_t j = 0; j < kCriteria.size(); ++j) initial[j] = Join(rule.*kCriteria[j]);
        initial.back() = std::to_wstring(rule.priority);
    }
    ~Panel() {
        if (hwnd) DestroyWindow(hwnd);
        if (font) DeleteObject(font);
    }
    int Px(int dip) const noexcept { return style.Px(dip); }
    size_t Index() const {
        for (size_t i = 0; i < state.groups.size(); ++i) {
            if (state.groups[i].id == id && state.groups[i].mapped_folder_path.empty()) return i;
        }
        return state.groups.size();
    }

    // Only changed fields replace model values. A refresh, a quick-filter edit,
    // or a legacy criterion containing a literal separator must survive Apply.
    bool ReadRule(model::GroupRule& rule) const {
        for (size_t i = 0; i < kCriteria.size(); ++i) {
            const auto value = ReadText(edits[i]);
            if (value != initial[i] && !ParseList(value, i == 0, rule.*kCriteria[i])) return false;
        }
        const auto priority = ReadText(edits.back());
        if (priority != initial.back()) {
            rule.priority = 0;
            for (wchar_t ch : priority) {
                if (ch < L'0' || ch > L'9') return false;
                rule.priority = rule.priority * 10 + (ch - L'0');
                if (rule.priority > model::kMaxGroupRulePriority) return false;
            }
        }
        return true;
    }

    void Refresh(bool commit = false) {
        KillTimer(hwnd, kPreviewTimer);
        const size_t i = Index();
        if (i == state.groups.size()) {
            DestroyWindow(hwnd);
            return;
        }
        auto rule = state.groups[i].rule;
        invalid = !ReadRule(rule);
        if (commit && !invalid) {
            const bool changed = rule != state.groups[i].rule;
            const auto group_id = id;
            auto callback = std::move(apply);
            DestroyWindow(hwnd);
            if (changed) callback(group_id, rule);
            return;
        }
        EnableWindow(accept, !invalid);
        lines.clear();
        std::wstring summary;
        if (invalid) {
            summary = l10n::Get(Id::DesktopRuleInvalid);
        } else {
            const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            const auto preview = model::PreviewGroupRule(state, i, rule, now);
            summary = l10n::Get(Id::DesktopRulePreview) + L"     " +
                      l10n::Get(Id::DesktopRuleAssigned) + L" " + std::to_wstring(preview.assigned) + L"   ·   " +
                      l10n::Get(Id::DesktopRuleConflict) + L" " + std::to_wstring(preview.conflicts) + L"   ·   " +
                      l10n::Get(Id::DesktopRuleManual) + L" " + std::to_wstring(preview.manual);
            const auto title = [&](size_t index) {
                const auto& group = state.groups[index];
                return group.title.empty() ? std::wstring(group.id.begin(), group.id.end()) : group.title;
            };
            // Retain display strings, never indices into the host's replaceable item vector.
            lines.reserve(preview.items.size());
            for (const auto& row : preview.items) {
                Line line{state.items[row.item_index].name,
                          row.destination ? title(*row.destination) : l10n::Get(Id::DesktopRuleLoose),
                          {}, row.conflict.has_value()};
                if (row.manual_override) line.note = l10n::Get(Id::DesktopRuleManual);
                if (row.conflict) {
                    line.note = l10n::Get(Id::DesktopRuleConflict);
                    if (row.destination == i) line.note += L" · " + title(*row.conflict);
                }
                lines.push_back(std::move(line));
            }
            if (lines.empty()) lines.push_back({l10n::Get(Id::DesktopRuleEmpty), {}, {}, false});
        }
        SetWindowTextW(status, summary.c_str());
        RECT status_rect{};
        GetClientRect(status, &status_rect);
        if (status_rect.right > 1 && status_rect.bottom != TextHeight(status, status_rect.right)) Layout();
        SendMessageW(list, LB_SETCOUNT, lines.size(), 0);
        InvalidateRect(list, nullptr, TRUE);
        InvalidateRect(status, nullptr, TRUE);
    }

    void UpdateTheme() {
        const bool dark = state.settings.dark_mode;
        style.Reset(hwnd, dark, state.settings.accent_argb);
        if (list) SetWindowTheme(list, dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    }

    void UpdateFont(UINT new_dpi) {
        style.dpi = new_dpi ? new_dpi : 96;
        const HFONT previous = font;
        font = style.CreateFontHandle();
        for (HWND child = GetWindow(hwnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
            SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        }
        SendMessageW(list, LB_SETITEMHEIGHT, 0, Px(27));
        if (previous) DeleteObject(previous);
    }

    bool Controls() {
        auto child = [&](const wchar_t* cls, Id label, DWORD style, int code) {
            return CreateWindowExW(0, cls, l10n::Get(label).c_str(), WS_CHILD | WS_VISIBLE | style,
                0, 0, 1, 1, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(code)), GetModuleHandleW(nullptr), nullptr);
        };
        const size_t index = Index();
        if (index == state.groups.size()) return false;
        if (!child(L"STATIC", Id::DesktopRuleHelp, SS_NOPREFIX, 201) ||
            !child(L"STATIC", state.groups[index].rule.fallback_catch_all ? Id::DesktopRuleFallback : Id::DesktopRuleBasic,
                   SS_NOPREFIX, 202) || !child(L"STATIC", Id::DesktopRulePriorityHint, SS_NOPREFIX, 203)) return false;
        for (size_t i = 0; i < edits.size(); ++i) {
            if (!child(L"STATIC", kLabels[i], SS_NOPREFIX, 210 + static_cast<int>(i))) return false;
            const HWND edit = edits[i] = DesktopPanelStyle::CreateEdit(hwnd, initial[i].c_str());
            if (!edit || !SetWindowSubclass(edit, ControlProc, 1, reinterpret_cast<DWORD_PTR>(this))) return false;
            SetWindowLongPtrW(edit, GWLP_ID, kFirstEdit + static_cast<int>(i));
            SendMessageW(edit, EM_SETLIMITTEXT, i == edits.size() - 1 ? 8 : 8192, 0);
            ShowWindow(edit, SW_SHOWNA);
        }
        status = child(L"STATIC", Id::DesktopRulePreview, SS_NOPREFIX, kStatus);
        list = child(L"LISTBOX", Id::DesktopRulePreview, WS_TABSTOP | WS_VSCROLL | LBS_NODATA |
                     LBS_OWNERDRAWFIXED | LBS_NOINTEGRALHEIGHT | LBS_NOSEL, kList);
        cancel = child(L"BUTTON", Id::Cancel, WS_TABSTOP | BS_OWNERDRAW, IDCANCEL);
        accept = child(L"BUTTON", Id::Apply, WS_TABSTOP | BS_OWNERDRAW, IDOK);
        if (!status || !list || !cancel || !accept) return false;
        for (HWND item : {list, cancel, accept}) {
            if (!SetWindowSubclass(item, ControlProc, 1, reinterpret_cast<DWORD_PTR>(this))) return false;
        }
        UpdateTheme();
        UpdateFont(GetDpiForWindow(hwnd));
        ready = true;
        Refresh();
        return true;
    }

    void Position(const RECT& anchor) {
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromRect(&anchor, MONITOR_DEFAULTTONEAREST), &mi);
        const RECT work = mi.rcWork;
        RECT frame{0, 0, Px(588), Px(484)};
        AdjustWindowRectExForDpi(&frame, kWindowStyle, FALSE, kExStyle, style.dpi);
        const LONG width = std::min(frame.right - frame.left, work.right - work.left);
        const LONG height = std::min(frame.bottom - frame.top, work.bottom - work.top);
        const LONG left = std::clamp(anchor.left, work.left, work.right - width);
        const LONG top = std::clamp(anchor.top, work.top, work.bottom - height);
        SetWindowPos(hwnd, nullptr, left, top, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
    }

    int TextHeight(HWND label, int width) const {
        HDC dc = GetDC(label);
        if (!dc) return Px(20);
        const auto previous = SelectObject(dc, font);
        const auto text = ReadText(label);
        RECT r{0, 0, width, 0};
        DrawTextW(dc, text.c_str(), -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, previous);
        ReleaseDC(label, dc);
        return std::max(Px(20), static_cast<int>(r.bottom) + Px(2));
    }

    void Layout() {
        RECT client{};
        GetClientRect(hwnd, &client);
        const int width = client.right;
        const int height = client.bottom;
        const bool narrow = width < Px(480);
        const int inset = Px(narrow ? 12 : DesktopPanelStyle::kInset);
        const int row = Px(DesktopPanelStyle::kRow);
        const int gap = Px(DesktopPanelStyle::kGap);
        const int text_width = width - inset * 2;
        const int help_height = TextHeight(GetDlgItem(hwnd, 201), text_width);
        const int basic_height = TextHeight(GetDlgItem(hwnd, 202), text_width);
        const int hint_height = TextHeight(GetDlgItem(hwnd, 203), text_width);
        const int status_height = TextHeight(status, text_width);
        const int first_row = Px(18) + help_height + basic_height;
        const int hint_y = first_row + Px(180);
        const int status_y = hint_y + hint_height + Px(5);
        const int list_y = status_y + status_height + Px(6);
        const int content = std::max(height, list_y + Px(130));
        max_scroll = content - height;
        scroll = std::clamp(scroll, 0, max_scroll);
        SCROLLINFO info{sizeof(info), SIF_RANGE | SIF_POS | SIF_PAGE, 0, content - 1,
                        static_cast<UINT>(height), scroll, 0};
        SetScrollInfo(hwnd, SB_VERT, &info, TRUE);
        RECT adjusted{};
        GetClientRect(hwnd, &adjusted);
        if (adjusted.right != width) return; // adding a scroll bar triggered a nested WM_SIZE
        auto place = [&](HWND ctl, int x, int y, int w, int h) {
            MoveWindow(ctl, x, y - scroll, w, h, TRUE);
        };
        place(GetDlgItem(hwnd, 201), inset, Px(12), text_width, help_height);
        place(GetDlgItem(hwnd, 202), inset, Px(12) + help_height, text_width, basic_height);
        const int column = (text_width - Px(16)) / 2;
        const int line = ui::EditLineHeight(edits.front(), font, Px(28));
        for (size_t i = 0; i < edits.size(); ++i) {
            const int x = inset + (static_cast<int>(i) % 2) * (column + Px(16));
            const int y = first_row + Px(60 * (static_cast<int>(i) / 2));
            place(GetDlgItem(hwnd, 210 + static_cast<int>(i)), x, y, column, Px(20));
            fields[i] = RECT{x, y + Px(20) - scroll, x + column, y + Px(20) + row - scroll};
            place(edits[i], x + gap, y + Px(20) + (row - line) / 2, column - 2 * gap, line);
        }
        place(GetDlgItem(hwnd, 203), inset, hint_y, text_width, hint_height);
        place(status, inset, status_y, text_width, status_height);
        const int button_top = content - Px(DesktopPanelStyle::kInset) - row;
        const int list_bottom = button_top - 2 * gap;
        const int pad = Px(DesktopPanelStyle::kCardInset);
        list_card = RECT{inset, list_y - scroll, width - inset, list_bottom - scroll};
        place(list, inset + pad, list_y + pad, text_width - 2 * pad, list_bottom - list_y - 2 * pad);
        const int button_width = std::min(Px(106), (text_width - gap) / 2);
        place(cancel, width - inset - 2 * button_width - gap, button_top, button_width, row);
        place(accept, width - inset - button_width, button_top, button_width, row);
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void Draw(const DRAWITEMSTRUCT& draw) const {
        if (draw.hwndItem != list) {
            style.Button(draw, font, draw.hwndItem == accept);
            return;
        }
        const auto& theme = style.theme;
        const HDC dc = draw.hDC;
        const int saved = SaveDC(dc);
        SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        RECT area = draw.rcItem;
        const auto text = [&](const std::wstring& s, RECT r, D2D1_COLOR_F c, UINT align = DT_LEFT) {
            SetTextColor(dc, style.Ink(c));
            DrawTextW(dc, s.c_str(), -1, &r, align | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        };
        SetDCBrushColor(dc, style.Card());
        FillRect(dc, &area, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        if (draw.itemID < lines.size()) {
            const auto& line = lines[draw.itemID];
            InflateRect(&area, -Px(DesktopPanelStyle::kGap), 0);
            const auto available = area.right - area.left;
            RECT name = area;
            if (!line.destination.empty()) {
                RECT target = area;
                target.left += available * 39 / 100;
                name.right = target.left - Px(6);
                if (!line.note.empty()) {
                    RECT note = area;
                    note.left += available * 68 / 100;
                    target.right = note.left - Px(6);
                    text(line.note, note, line.conflict ? theme.warning : theme.text_secondary, DT_RIGHT);
                }
                text(L"→  " + line.destination, target, theme.text);
            }
            text(line.name, name, theme.text);
        }
        if (draw.itemState & ODS_FOCUS) {
            InflateRect(&area, -Px(3), -Px(3));
            DrawFocusRect(dc, &area);
        }
        RestoreDC(dc, saved);
    }

    void Paint(HDC dc) const {
        RECT bounds{};
        GetClientRect(hwnd, &bounds);
        style.Background(dc, bounds);
        style.CardFrame(dc, list_card);
        for (size_t i = 0; i < fields.size(); ++i) {
            style.Input(dc, fields[i], edits[i]);
        }
    }

    void ScrollTo(int y) {
        const int next = std::clamp(y, 0, max_scroll);
        if (scroll != next) {
            scroll = next;
            Layout();
        }
    }

    static LRESULT CALLBACK ControlProc(HWND control, UINT msg, WPARAM w, LPARAM l,
                                         UINT_PTR, DWORD_PTR data) {
        auto& self = *reinterpret_cast<Panel*>(data);
        self.style.Track(control, msg);
        if (msg == WM_IME_STARTCOMPOSITION) self.composing = true;
        if (msg == WM_IME_ENDCOMPOSITION || msg == WM_KILLFOCUS) self.composing = false;
        if (msg == WM_SETFOCUS && self.max_scroll > 0) {
            RECT r{};
            GetWindowRect(control, &r);
            MapWindowPoints(nullptr, self.hwnd, reinterpret_cast<POINT*>(&r), 2);
            RECT client{};
            GetClientRect(self.hwnd, &client);
            if (r.bottom > client.bottom) self.ScrollTo(self.scroll + r.bottom - client.bottom + self.Px(12));
            else if (r.top < 0) self.ScrollTo(self.scroll + r.top - self.Px(28));
        }
        if (!self.composing && msg == WM_KEYDOWN) {
            if (w == VK_RETURN || w == VK_ESCAPE) {
                SendMessageW(self.hwnd, WM_COMMAND, w == VK_ESCAPE || control == self.cancel ? IDCANCEL : IDOK, 0);
                return 0;
            }
            if (w == VK_TAB) {
                SetFocus(GetNextDlgTabItem(self.hwnd, control, GetKeyState(VK_SHIFT) < 0));
                return 0;
            }
            if (w == 'A' && GetKeyState(VK_CONTROL) < 0 && GetDlgCtrlID(control) >= kFirstEdit &&
                GetDlgCtrlID(control) < kList) {
                SendMessageW(control, EM_SETSEL, 0, -1);
                return 0;
            }
        }
        if (!self.composing && msg == WM_CHAR && (w == VK_TAB || w == VK_RETURN || w == VK_ESCAPE)) return 0;
        return DefSubclassProc(control, msg, w, l);
    }

    static LRESULT CALLBACK Proc(HWND window, UINT msg, WPARAM w, LPARAM l) {
        auto* p = reinterpret_cast<Panel*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            p = static_cast<Panel*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
            p->hwnd = window;
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(p));
        }
        if (!p) return DefWindowProcW(window, msg, w, l);
        switch (msg) {
        case WM_NCDESTROY:
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            p->ready = false;
            p->hwnd = nullptr;
            p->apply = {};
            std::vector<Line>().swap(p->lines);
            break;
        case WM_SIZE:
            if (p->ready && w != SIZE_MINIMIZED) p->Layout();
            return 0;
        case WM_DPICHANGED:
            if (p->ready) {
                p->UpdateFont(HIWORD(w));
                p->Position(*reinterpret_cast<RECT*>(l));
                p->Layout();
            }
            return 0;
        case WM_ACTIVATE:
            if (p->ready && LOWORD(w) != WA_INACTIVE) {
                p->UpdateTheme();
                p->Refresh();
                if (p->hwnd) RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
            }
            return 0;
        case WM_VSCROLL:
            switch (LOWORD(w)) {
            case SB_LINEUP: p->ScrollTo(p->scroll - p->Px(24)); break;
            case SB_LINEDOWN: p->ScrollTo(p->scroll + p->Px(24)); break;
            case SB_PAGEUP: p->ScrollTo(p->scroll - p->Px(120)); break;
            case SB_PAGEDOWN: p->ScrollTo(p->scroll + p->Px(120)); break;
            case SB_THUMBTRACK: p->ScrollTo(HIWORD(w)); break;
            }
            return 0;
        case WM_MOUSEWHEEL:
            p->ScrollTo(p->scroll - MulDiv(GET_WHEEL_DELTA_WPARAM(w), p->Px(48), WHEEL_DELTA));
            return 0;
        case WM_COMMAND:
            if (!p->ready) break;
            if (LOWORD(w) == IDCANCEL) DestroyWindow(window);
            else if (LOWORD(w) == IDOK) p->Refresh(true);
            else if (HIWORD(w) == EN_CHANGE) {
                if (!SetTimer(window, kPreviewTimer, 90, nullptr)) p->Refresh();
            }
            return 0;
        case WM_TIMER:
            if (w == kPreviewTimer && p->ready) p->Refresh();
            return 0;
        case WM_CTLCOLOREDIT:
            return reinterpret_cast<LRESULT>(p->style.EditColors(reinterpret_cast<HDC>(w)));
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORLISTBOX: {
            const auto dc = reinterpret_cast<HDC>(w);
            const auto code = GetDlgCtrlID(reinterpret_cast<HWND>(l));
            const auto& theme = p->style.theme;
            const auto bg = msg == WM_CTLCOLORLISTBOX ? p->style.Card() : p->style.Surface();
            const auto fg = code == kStatus && p->invalid ? theme.warning :
                (code == 202 || code == 203 ? theme.text_secondary : theme.text);
            return reinterpret_cast<LRESULT>(p->style.StaticColors(dc, p->style.Ink(fg), bg));
        }
        case WM_DRAWITEM:
            p->Draw(*reinterpret_cast<DRAWITEMSTRUCT*>(l));
            return TRUE;
        case WM_ERASEBKGND:
            return 1;
        case WM_PRINTCLIENT:
            p->Paint(reinterpret_cast<HDC>(w));
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(window, &ps);
            p->Paint(dc);
            EndPaint(window, &ps);
            return 0;
        }
        }
        return DefWindowProcW(window, msg, w, l);
    }
};

GroupRuleEditor::GroupRuleEditor() = default;
GroupRuleEditor::~GroupRuleEditor() = default;

HWND GroupRuleEditor::Window() const noexcept { return panel_ ? panel_->hwnd : nullptr; }
void GroupRuleEditor::Close() noexcept { panel_.reset(); }

bool GroupRuleEditor::Open(HWND owner, const RECT& anchor_screen, const model::DesktopModelState& state,
                           size_t group_index, Apply apply) {
    if (!IsWindow(owner) || !apply || group_index >= state.groups.size() ||
        !state.groups[group_index].mapped_folder_path.empty()) return false;
    if (Window() && &panel_->state == &state && panel_->id == state.groups[group_index].id) {
        SetForegroundWindow(Window());
        return true;
    }
    Close();
    WNDCLASSW wc{};
    wc.lpfnWndProc = Panel::Proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClassName;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    auto panel = std::make_unique<Panel>(state, group_index, std::move(apply));
    const auto title = l10n::Get(Id::DesktopRuleAdvanced) + L"   ·   " + state.groups[group_index].title;
    if (!CreateWindowExW(kExStyle, kClassName, title.c_str(), kWindowStyle, anchor_screen.left,
                         anchor_screen.top, 1, 1, owner, nullptr, wc.hInstance, panel.get()) ||
        !panel->Controls()) return false;
    panel_ = std::move(panel);
    panel_->Position(anchor_screen);
    ShowWindow(Window(), SW_SHOWNORMAL);
    SetForegroundWindow(Window());
    SetFocus(panel_->edits.front());
    SendMessageW(panel_->edits.front(), EM_SETSEL, 0, -1);
    return true;
}

} // namespace pulse::desktop::overlays
