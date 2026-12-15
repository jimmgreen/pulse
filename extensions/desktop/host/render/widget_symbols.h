// widget_symbols.h - The widgets' own icons in the manner of SF Symbols' ".fill" set: solid, round shapes
// with details knocked out (a clock's hands, a trash can's grooves), instead of the desktop layer's thin
// Fluent outlines (vector_glyphs.h), which stay for menus, group headers and the rest of the UI.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1_1.h>

namespace pulse::desktop::render {

// Draws the filled symbol for a Fluent code point (the names the tiles already use: E896 下载, E81C 最近,
// E74D 回收站, E7B8 暂存区, E7F8 此电脑, E8B7 文件夹, E8A5 文件, E8D6 音乐) as a size x size square centred
// in `box`. False when the code point has no filled symbol, so the caller can fall back.
bool DrawWidgetSymbol(ID2D1DeviceContext* dc, wchar_t glyph, const D2D1_RECT_F& box, float size, ID2D1Brush* brush);

} // namespace pulse::desktop::render
