#pragma once

#include "../../../../src/ui/FluentTokens.h"
#include "../../../../src/ui/edit_host.h"
#include "../../../../src/ui/typography.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace pulse::desktop::overlays {

// The two modeless desktop panels use native child controls over a GDI surface.
// Keep their shape, state colors and input behavior tied to Pulse's theme.
class DesktopPanelStyle {
public:
    static constexpr int kInset = 16;
    static constexpr int kGap = 8;
    static constexpr int kRow = 32;
    static constexpr int kCardInset = 5;

    ui::Theme theme{};
    UINT dpi = 96;
    bool dark = false;

    void Reset(HWND window, bool use_dark, uint32_t accent_argb = 0xFF4CC2FFu) {
        owner_ = window;
        dark = use_dark;
        dpi = GetDpiForWindow(window);
        if (!dpi) dpi = 96;
        theme = ui::IsHighContrast() ? ui::MakeHighContrastTheme()
                                     : ui::MakeTheme(dark, ui::HexColor(accent_argb & 0xffffffu));
        ui::UpdateWindowTheme(window, dark);
        const DWORD corners = DWMWCP_ROUND;
        DwmSetWindowAttribute(window, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
    }

    int Px(int dip) const noexcept { return MulDiv(dip, static_cast<int>(dpi), 96); }
    HFONT CreateFontHandle() const {
        return ui::typography::CreateEditFont(static_cast<float>(dpi) / 96.f, 13.f);
    }
    static HWND CreateEdit(HWND parent, const wchar_t* text = L"") {
        if (HWND edit = ui::CreateChildEdit(parent, text)) return edit;
        // Hosts without a supportedOS manifest reject layered child controls.
        // A regular EDIT also works on these non-composited windows.
        return CreateWindowExW(0, L"EDIT", text, WS_CHILD | WS_CLIPSIBLINGS | WS_TABSTOP | ES_AUTOHSCROLL,
                               0, 0, 0, 0, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    }

    COLORREF Ink(D2D1_COLOR_F color) const noexcept {
        const auto solid = ui::MixColor(theme.surface_sheet, color, color.a);
        return RGB(std::lround(255 * solid.r), std::lround(255 * solid.g), std::lround(255 * solid.b));
    }
    COLORREF Surface() const noexcept { return Ink(theme.surface_sheet); }
    COLORREF Card() const noexcept { return Ink(theme.surface_card); }
    HBRUSH StaticColors(HDC dc, COLORREF foreground, COLORREF background) const noexcept {
        SetTextColor(dc, foreground);
        SetBkColor(dc, background);
        SetDCBrushColor(dc, background);
        return static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    }
    HBRUSH EditColors(HDC dc) const noexcept {
        return ui::EditBackBrush(StaticColors(dc, ui::EditTextColor(dark), ui::EditBackColor(dark)));
    }

    void Background(HDC dc, const RECT& r) const noexcept {
        SetDCBrushColor(dc, Surface());
        FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    }
    void CardFrame(HDC dc, const RECT& r) const noexcept {
        Rounded(dc, r, Card(), Ink(theme.stroke_card));
    }
    void Input(HDC dc, const RECT& r, HWND control) const noexcept {
        if (!control || !IsWindowVisible(control)) return;
        const bool enabled = IsWindowEnabled(control) != FALSE;
        const bool focused = enabled && Within(control, GetFocus());
        const bool hovered = enabled && Within(control, hot_);
        const COLORREF edge = Ink(focused ? theme.accent : hovered ? theme.text_secondary : theme.stroke_input_bottom);
        const COLORREF fill = enabled ? ui::EditBackColor(dark) : Ink(theme.fill_input_disabled);
        Rounded(dc, r, fill, edge, focused ? FocusWidth() : 1);
    }

    void Button(const DRAWITEMSTRUCT& draw, HFONT font, bool primary) const {
        const HDC dc = draw.hDC;
        const int saved = SaveDC(dc);
        const auto control = draw.hwndItem;
        const bool disabled = (draw.itemState & ODS_DISABLED) || !IsWindowEnabled(control);
        const bool pressed = (draw.itemState & ODS_SELECTED) != 0;
        const bool hovered = hot_ == control || (draw.itemState & ODS_HOTLIGHT) != 0;
        const bool focused = !disabled && (draw.itemState & ODS_FOCUS) != 0;
        COLORREF fill = Card(), edge = Ink(theme.stroke_card), text = Ink(theme.text);
        if (disabled) {
            fill = Ink(theme.fill_input_disabled);
            text = Ink(theme.text_disabled);
        } else if (primary) {
            fill = edge = Ink(pressed ? theme.accent_pressed : hovered ? theme.accent_hover : theme.accent);
            text = Ink(theme.accent_text);
        } else if (pressed || hovered) {
            fill = Ink(pressed ? theme.fill_pressed : theme.fill_hover);
            edge = Ink(theme.stroke_input_bottom);
        }
        RECT r = draw.rcItem;
        Background(dc, r);
        if (focused) {
            Rounded(dc, r, Surface(), Ink(theme.text), FocusWidth());
            const int inset = FocusWidth() + Px(1);
            InflateRect(&r, -inset, -inset);
        }
        Rounded(dc, r, fill, edge);
        std::wstring label(static_cast<size_t>(GetWindowTextLengthW(control)) + 1, L'\0');
        const int length = GetWindowTextW(control, label.data(), static_cast<int>(label.size()));
        SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, text);
        InflateRect(&r, -Px(4), 0);
        DrawTextW(dc, label.c_str(), length, &r, DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        RestoreDC(dc, saved);
    }

    // Button hover is not consistently reported by BS_OWNERDRAW. Track the
    // actual child and its nested combo edit without repainting on every move.
    void Track(HWND child, UINT msg) noexcept {
        if (msg == WM_MOUSEMOVE && hot_ != child) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, child, 0};
            if (!TrackMouseEvent(&tme)) return;
            if (hot_) InvalidateRect(hot_, nullptr, FALSE);
            hot_ = child;
        } else if ((msg == WM_MOUSELEAVE || msg == WM_NCDESTROY) && hot_ == child) {
            hot_ = nullptr;
        } else if (msg != WM_SETFOCUS && msg != WM_KILLFOCUS && msg != WM_ENABLE) {
            return;
        }
        if (msg != WM_NCDESTROY) InvalidateRect(child, nullptr, FALSE);
        if (owner_) InvalidateRect(owner_, nullptr, FALSE);
    }

private:
    HWND owner_ = nullptr;
    HWND hot_ = nullptr;

    static bool Within(HWND control, HWND child) noexcept {
        return child && (child == control || IsChild(control, child));
    }
    int FocusWidth() const noexcept {
        return std::max(1, Px(static_cast<int>(std::lround(theme.focus_ring))));
    }
    void Rounded(HDC dc, RECT r, COLORREF fill, COLORREF edge, int stroke = 1) const noexcept {
        if (IsRectEmpty(&r)) return;
        const auto old_brush = SelectObject(dc, GetStockObject(DC_BRUSH));
        const auto old_pen = SelectObject(dc, GetStockObject(DC_PEN));
        const int radius = Px(static_cast<int>(std::lround(theme.radius_control)));
        SetDCPenColor(dc, edge);
        SetDCBrushColor(dc, stroke > 1 ? edge : fill);
        RoundRect(dc, r.left, r.top, r.right, r.bottom, 2 * radius, 2 * radius);
        if (stroke > 1) {
            InflateRect(&r, -stroke, -stroke);
            const int inner = 2 * std::max(1, radius - stroke);
            SetDCPenColor(dc, fill);
            SetDCBrushColor(dc, fill);
            RoundRect(dc, r.left, r.top, r.right, r.bottom, inner, inner);
        }
        SelectObject(dc, old_pen);
        SelectObject(dc, old_brush);
    }
};

} // namespace pulse::desktop::overlays
