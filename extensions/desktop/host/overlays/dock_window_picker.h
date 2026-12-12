// Native search and scroll controls for the explicitly opened Dock window list.
#pragma once
#include "host/overlays/dock_window_preview.h"
#include "../../../../src/common/localization.h"

#include <commctrl.h>
#include <uxtheme.h>

#include <algorithm>
#include <cmath>

namespace pulse::desktop::overlays {

struct DockPreviewPalette {
    bool dark;
    COLORREF background = dark ? RGB(0x24, 0x24, 0x26) : RGB(0xF4, 0xF4, 0xF5);
    COLORREF highlight = dark ? RGB(0x3A, 0x3A, 0x3D) : RGB(0xE2, 0xE3, 0xE6);
    COLORREF ink = dark ? RGB(0xF2, 0xF2, 0xF2) : RGB(0x1A, 0x1A, 0x1C);
    COLORREF muted = dark ? RGB(0xA8, 0xA8, 0xAD) : RGB(0x60, 0x60, 0x66);
    COLORREF field = dark ? RGB(0x1A, 0x1A, 0x1C) : RGB(0xE9, 0xE9, 0xEC);
};

class DockWindowPicker {
public:
    DockWindowPicker() = default;
    DockWindowPicker(const DockWindowPicker&) = delete;
    DockWindowPicker& operator=(const DockWindowPicker&) = delete;
    ~DockWindowPicker() { if (font_) DeleteObject(font_); }

    RECT Layout(const DockWindowPreviewRequest& r) {
        scale_ = r.scale;
        palette_ = DockPreviewPalette{r.dark};
        accent_ = RGB(r.accent_argb >> 16, r.accent_argb >> 8, r.accent_argb);
        const RECT& area = r.work_screen;
        const RECT& icon = r.icon_screen;
        const int margin = Px(8), gap = Px(10);
        const int width = std::min<int>(Px(440), area.right - area.left - 2 * margin);
        const int available = area.bottom - area.top - 2 * margin;
        const int row = Px(32), header = Px(76);
        const int rows = std::min<int>({10, static_cast<int>(r.windows.size()), (available - header) / row});
        if (width < Px(96) || rows < 1) return {};
        const int height = header + rows * row;
        const int x = r.dock_edge == 1 ? icon.right + gap : r.dock_edge == 2 ? icon.left - gap - width
                                                                              : (icon.left + icon.right - width) / 2;
        const int y = r.dock_edge == 0 ? icon.top - gap - height : (icon.top + icon.bottom - height) / 2;
        const LONG left = std::clamp<LONG>(x, area.left + margin, area.right - margin - width);
        const LONG top = std::clamp<LONG>(y, area.top + margin, area.bottom - margin - height);
        field_ = {Px(12), Px(30), width - Px(12), Px(60)};
        results_ = {Px(8), header - Px(8), width - Px(8), height - Px(8)};
        return {left, top, left + width, top + height};
    }

    bool Open(HWND parent, const DockWindowPreviewRequest& r, const std::vector<std::wstring>& titles) {
        if (!edit_) edit_ = Create(parent, L"EDIT", ES_AUTOHSCROLL, kEdit);
        if (!list_) list_ = Create(parent, L"LISTBOX", WS_VSCROLL | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS |
                                                      LBS_NOINTEGRALHEIGHT, kList);
        if (!edit_ || !list_) return false;
        NONCLIENTMETRICSW ncm{sizeof(ncm)};
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
        ncm.lfMessageFont.lfHeight = -Px(14);
        HFONT next = CreateFontIndirectW(&ncm.lfMessageFont);
        for (HWND child : {edit_, list_}) {
            SetWindowTheme(child, r.dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
            SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(next), FALSE);
        }
        if (font_) DeleteObject(font_);
        font_ = next;
        SetWindowTextW(edit_, L"");
        SendMessageW(list_, LB_SETITEMHEIGHT, 0, Px(32));
        MoveWindow(edit_, field_.left + Px(8), field_.top + Px(6), field_.right - field_.left - Px(16), Px(20), FALSE);
        MoveWindow(list_, results_.left, results_.top, results_.right - results_.left, results_.bottom - results_.top, FALSE);
        ShowWindow(edit_, SW_SHOWNOACTIVATE);
        Filter(r.windows, titles);
        return true;
    }

    void Focus() const { SetFocus(edit_); }
    void Hide() {
        if (edit_) ShowWindow(edit_, SW_HIDE);
        if (list_) {
            ShowWindow(list_, SW_HIDE);
            SendMessageW(list_, LB_RESETCONTENT, 0, 0);
        }
        composing_ = false;
    }

    HWND Selection() const { return WindowAt(SendMessageW(list_, LB_GETCURSEL, 0, 0)); }

    // Keep the actual HWND for each match. Titles may repeat, and filtering changes every row number.
    void Filter(const std::vector<HWND>& windows, const std::vector<std::wstring>& titles, HWND keep = nullptr) {
        std::wstring query(static_cast<size_t>(GetWindowTextLengthW(edit_)) + 1, L'\0');
        query.resize(static_cast<size_t>(GetWindowTextW(edit_, query.data(), static_cast<int>(query.size()))));
        // A window updating its title (e.g. a download) must not reset the user's scroll position.
        const HWND first = keep ? WindowAt(SendMessageW(list_, LB_GETTOPINDEX, 0, 0)) : nullptr;
        SendMessageW(list_, WM_SETREDRAW, FALSE, 0);
        SendMessageW(list_, LB_RESETCONTENT, 0, 0);
        int selected = 0, top = -1;
        for (size_t i = 0; i < windows.size(); ++i) {
            const auto& title = titles[i];
            if (!query.empty() && FindStringOrdinal(FIND_FROMSTART, title.c_str(), -1, query.c_str(), -1, TRUE) < 0)
                continue;
            const auto row = SendMessageW(list_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(title.c_str()));
            if (row < 0) continue;
            SendMessageW(list_, LB_SETITEMDATA, row, reinterpret_cast<LPARAM>(windows[i]));
            if (windows[i] == keep) selected = static_cast<int>(row);
            if (windows[i] == first) top = static_cast<int>(row);
        }
        count_ = static_cast<size_t>(SendMessageW(list_, LB_GETCOUNT, 0, 0));
        if (count_) SendMessageW(list_, LB_SETCURSEL, selected, 0);
        if (top >= 0) SendMessageW(list_, LB_SETTOPINDEX, top, 0);
        SendMessageW(list_, WM_SETREDRAW, TRUE, 0);
        ShowWindow(list_, count_ ? SW_SHOWNOACTIVATE : SW_HIDE);
        InvalidateRect(list_, nullptr, TRUE);
        InvalidateRect(GetParent(list_), nullptr, FALSE);
    }

    LRESULT ControlColor(HDC dc, HWND child) const {
        const COLORREF bg = child == edit_ ? palette_.field : palette_.background;
        SetTextColor(dc, palette_.ink);
        SetBkColor(dc, bg);
        SetDCBrushColor(dc, bg);
        return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
    }

    void Paint(HDC dc, size_t total) const {
        RECT heading{field_.left, Px(4), field_.right, field_.top};
        SetTextColor(dc, palette_.muted);
        const auto count = std::to_wstring(count_) + L" / " + std::to_wstring(total);
        DrawTextW(dc, count.c_str(), -1, &heading, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
        SIZE size{};
        GetTextExtentPoint32W(dc, count.c_str(), static_cast<int>(count.size()), &size);
        heading.right -= size.cx + Px(8);
        DrawTextW(dc, l10n::Get(l10n::StringId::DesktopDockSearchWindows).c_str(), -1, &heading,
                  DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        SetDCBrushColor(dc, palette_.field);
        FillRect(dc, &field_, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        RECT line = field_;
        line.top = line.bottom - Px(2);
        SetDCBrushColor(dc, accent_);
        FillRect(dc, &line, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        if (!count_) {
            RECT empty = results_;
            DrawTextW(dc, l10n::Get(l10n::StringId::DesktopDockNoMatchingWindows).c_str(), -1, &empty,
                      DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
    }

    void DrawRow(const DRAWITEMSTRUCT& item) const {
        if (item.itemID == static_cast<UINT>(-1)) return;
        const auto len = SendMessageW(list_, LB_GETTEXTLEN, item.itemID, 0);
        if (len < 0) return;
        std::wstring title(static_cast<size_t>(len) + 1, L'\0');
        SendMessageW(list_, LB_GETTEXT, item.itemID, reinterpret_cast<LPARAM>(title.data()));
        const bool selected = (item.itemState & ODS_SELECTED) != 0;
        HDC dc = item.hDC;
        const int saved = SaveDC(dc);
        RECT r = item.rcItem;
        SetDCBrushColor(dc, selected ? palette_.highlight : palette_.background);
        FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        if (selected) {
            const RECT mark{r.left, r.top + Px(6), r.left + Px(3), r.bottom - Px(6)};
            SetDCBrushColor(dc, accent_);
            FillRect(dc, &mark, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        }
        r.left += Px(12);
        r.right -= Px(8);
        SetTextColor(dc, palette_.ink);
        SetBkMode(dc, TRANSPARENT);
        DrawTextW(dc, title.c_str(), -1, &r, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        RestoreDC(dc, saved);
    }

    static constexpr int kEdit = 101, kList = 102;

private:
    HWND edit_ = nullptr, list_ = nullptr;
    HFONT font_ = nullptr;
    float scale_ = 1.0f;
    RECT field_{}, results_{};
    size_t count_ = 0;
    bool composing_ = false;
    COLORREF accent_ = 0;
    DockPreviewPalette palette_{true};

    int Px(int dip) const { return static_cast<int>(std::lround(static_cast<float>(dip) * scale_)); }

    HWND WindowAt(LRESULT row) const {
        if (row == LB_ERR) return nullptr;
        const LRESULT data = SendMessageW(list_, LB_GETITEMDATA, row, 0);
        return data != LB_ERR ? reinterpret_cast<HWND>(data) : nullptr;
    }

    HWND Create(HWND parent, const wchar_t* type, DWORD style, INT_PTR id) {
        HWND child = CreateWindowExW(0, type, L"", WS_CHILD | style, 0, 0, 0, 0, parent,
                                     reinterpret_cast<HMENU>(id), GetModuleHandleW(nullptr), nullptr);
        if (child && !SetWindowSubclass(child, ControlProc, 1, reinterpret_cast<DWORD_PTR>(this))) {
            DestroyWindow(child);
            return nullptr;
        }
        return child;
    }

    static LRESULT CALLBACK ControlProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR ref) {
        auto& self = *reinterpret_cast<DockWindowPicker*>(ref);
        if (msg == WM_IME_STARTCOMPOSITION) self.composing_ = true;
        if (msg == WM_IME_ENDCOMPOSITION) self.composing_ = false;
        if (h == self.edit_ && msg == WM_MOUSEWHEEL)
            return SendMessageW(self.list_, msg, wp, lp);
        if (msg == WM_KEYDOWN && !self.composing_) {
            if (wp == VK_RETURN || wp == VK_ESCAPE)
                return SendMessageW(GetParent(h), WM_COMMAND, wp == VK_RETURN ? IDOK : IDCANCEL, 0);
            if (h == self.edit_ && (wp == VK_UP || wp == VK_DOWN || wp == VK_PRIOR || wp == VK_NEXT))
                return SendMessageW(self.list_, WM_KEYDOWN, wp, lp);
        }
        if (msg == WM_CHAR && (wp == VK_RETURN || wp == VK_ESCAPE)) return 0;
        if (h == self.list_ && msg == WM_LBUTTONUP) {
            const auto result = DefSubclassProc(h, msg, wp, lp);
            const auto hit = SendMessageW(h, LB_ITEMFROMPOINT, 0, lp);
            RECT row{};
            const POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            if (!HIWORD(hit) && SendMessageW(h, LB_GETITEMRECT, LOWORD(hit), reinterpret_cast<LPARAM>(&row)) != LB_ERR &&
                PtInRect(&row, pt) && SendMessageW(h, LB_GETCURSEL, 0, 0) == LOWORD(hit))
                SendMessageW(GetParent(h), WM_COMMAND, IDOK, 0);
            return result;
        }
        return DefSubclassProc(h, msg, wp, lp);
    }
};

} // namespace pulse::desktop::overlays
