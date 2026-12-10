#pragma once
#include "dialog_glass_link.h"
#include "edit_host.h"
#include <cmath>

namespace pulse::ui::dialog_field {
// Only expressly hosted EDITs are passed in. Do not change arbitrary child
// windows, system dialogs, option lists, or a dialog's mouse/IME procedures.
inline HBRUSH Matte(HWND edit, HDC dc) {
    const auto ink = reinterpret_cast<UINT_PTR>(GetPropW(edit,L"Pulse.DialogFieldInk"));
    return ink && SetEditRasterMatte(edit,dc,static_cast<COLORREF>(ink-1)) ?
        static_cast<HBRUSH>(GetStockObject(DC_BRUSH)) : nullptr;
}
inline void DrawIfOptical(Compositor& compositor, HWND edit, IDWriteTextFormat* format,
                          D2D1_COLOR_F ink, bool optical, bool preparing_hidden_parent = false) {
    if (!edit) return;
    const bool visible = preparing_hidden_parent
        ? (GetWindowLongPtrW(edit, GWL_STYLE) & WS_VISIBLE) != 0 : IsWindowVisible(edit) != FALSE;
    const bool paint = optical && visible && IsWindowEnabled(edit);
    if (!paint) RemovePropW(edit,L"Pulse.DialogFieldFailed");
    const bool active = paint && !GetPropW(edit,L"Pulse.DialogFieldFailed");
    if (!SetChildEditParentPainted(edit,active) || !active) return;
    RECT r{}; GetClientRect(edit,&r); MapWindowPoints(edit,compositor.Hwnd(),reinterpret_cast<POINT*>(&r),2);
    if (r.right<=r.left || r.bottom<=r.top) return;
    const auto rgb = RGB(std::lround(ink.r*255),std::lround(ink.g*255),std::lround(ink.b*255));
    if (!SetPropW(edit,L"Pulse.DialogFieldInk",reinterpret_cast<HANDLE>(static_cast<UINT_PTR>(rgb)+1))) {
        SetChildEditParentPainted(edit,false);
        return;
    }
    const bool ok=DrawPulsePaintedChildEdit(compositor,format,ink,D2D1::ColorF(0,0,0,0),edit,
        D2D1::RectF(static_cast<float>(r.left),static_cast<float>(r.top),static_cast<float>(r.right),static_cast<float>(r.bottom)));
    RemovePropW(edit,L"Pulse.DialogFieldInk");
    if (!ok) {
        // USER can skip the native raster while the picker parent is still
        // hidden. Do not turn that provisional failure into a session fallback.
        if (!preparing_hidden_parent)
            SetPropW(edit,L"Pulse.DialogFieldFailed",reinterpret_cast<HANDLE>(1));
        SetChildEditParentPainted(edit,false);
    }
}
inline void Draw(Compositor& compositor, HWND edit, IDWriteTextFormat* format, D2D1_COLOR_F ink) {
    DrawIfOptical(compositor, edit, format, ink, dialog_glass::HasOpticalPixels(compositor.Hwnd()));
}
}
