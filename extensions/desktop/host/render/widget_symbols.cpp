#include "host/render/widget_symbols.h"

#include "host/render/vector_glyphs.h"

namespace pulse::desktop::render {
namespace {

// 24-unit grid. Shapes are filled with the non-zero rule, so a knocked-out detail is a sub-path wound the
// other way round (outer shapes clockwise on screen, holes counter-clockwise).
struct SymbolPart {
    const char* d;
    bool fill;
    float stroke; // view units, when not filled
};
struct Symbol {
    wchar_t glyph;
    const SymbolPart* parts;
    int count;
};

// arrow.down.circle.fill
constexpr SymbolPart kDownload[] = {
    {"M12 2.5a9.5 9.5 0 1 1 0 19a9.5 9.5 0 1 1 0-19z"
     "M10.85 6.9V12.3H8.55L12 16.75 15.45 12.3H13.15V6.9z", true, 0}};
// clock.fill
constexpr SymbolPart kClock[] = {
    {"M12 2.5a9.5 9.5 0 1 1 0 19a9.5 9.5 0 1 1 0-19z"
     "M11.05 6.4V12.95H16.3V11.05H12.95V6.4z", true, 0}};
// trash.fill
constexpr SymbolPart kTrash[] = {
    {"M9.3 4.7V3.9a1.2 1.2 0 0 1 1.2-1.2h3a1.2 1.2 0 0 1 1.2 1.2v.8z", true, 0},
    {"M4.4 4.7h15.2a1 1 0 0 1 1 1v.2a1 1 0 0 1-1 1H4.4a1 1 0 0 1-1-1v-.2a1 1 0 0 1 1-1z", true, 0},
    {"M5.3 8.1h13.4l-.95 11.4a2 2 0 0 1-2 1.8H8.25a2 2 0 0 1-2-1.8z"
     "M9 10.4v7.9h1.4v-7.9z"
     "M13.6 10.4v7.9h1.4v-7.9z", true, 0}};
// tray.fill
constexpr SymbolPart kTray[] = {
    {"M5.15 6.25a1.9 1.9 0 0 1 1.8-1.3h10.1a1.9 1.9 0 0 1 1.8 1.3L21 12.6V18a2.1 2.1 0 0 1-2.1 2.1H5.1A2.1 2.1 0 0 1 3 18v-5.4z"
     "M5.25 12.45H8.9a3.1 3.1 0 0 0 6.2 0h3.65L16.95 6.9H7.05z", true, 0}};
// laptopcomputer (the screen solid, the display knocked out, a rounded base)
constexpr SymbolPart kLaptop[] = {
    {"M6.4 4.5h11.2a2 2 0 0 1 2 2v8.3H4.4V6.5a2 2 0 0 1 2-2z"
     "M6.5 6.6v6.1h11V6.6z", true, 0},
    {"M2 15.9h20v.9a2.1 2.1 0 0 1-2.1 2.1H4.1A2.1 2.1 0 0 1 2 16.8z", true, 0}};
// folder.fill
constexpr SymbolPart kFolder[] = {
    {"M4.5 4.5h4.4a2 2 0 0 1 1.55.74L11.5 6.5h8a2 2 0 0 1 2 2v9a2 2 0 0 1-2 2h-15a2 2 0 0 1-2-2v-11a2 2 0 0 1 2-2z", true, 0}};
// doc.fill
constexpr SymbolPart kDoc[] = {
    {"M7 2.5h6.4L19 8.1v11.4a2 2 0 0 1-2 2H7a2 2 0 0 1-2-2v-15a2 2 0 0 1 2-2z"
     "M13 3.6v3.9a1.1 1.1 0 0 0 1.1 1.1H18z", true, 0}};
// music.note
constexpr SymbolPart kMusic[] = {
    {"M9.4 17.6V6.6a1 1 0 0 1 .78-.98l8.1-1.8a1 1 0 0 1 1.22.98V15.4h-1.9V7.05L11.3 8.5v9.1z", true, 0},
    {"M10.9 17.4a3 2.5 0 1 1-6 0a3 2.5 0 1 1 6 0z", true, 0},
    {"M19.5 15.3a3 2.5 0 1 1-6 0a3 2.5 0 1 1 6 0z", true, 0}};

constexpr Symbol kSymbols[] = {
    {L'\xE896', kDownload, 1}, {L'\xE81C', kClock, 1}, {L'\xE74D', kTrash, 3}, {L'\xE7B8', kTray, 1},
    {L'\xE7F8', kLaptop, 2},   {L'\xE8B7', kFolder, 1}, {L'\xE8A5', kDoc, 1},  {L'\xE8D6', kMusic, 3},
};

} // namespace

bool DrawWidgetSymbol(ID2D1DeviceContext* dc, wchar_t glyph, const D2D1_RECT_F& box, float size, ID2D1Brush* brush) {
    if (!dc || !brush) return false;
    for (const auto& s : kSymbols) {
        if (s.glyph != glyph) continue;
        const float cx = (box.left + box.right) * 0.5f, cy = (box.top + box.bottom) * 0.5f;
        const D2D1_RECT_F sq{cx - size * 0.5f, cy - size * 0.5f, cx + size * 0.5f, cy + size * 0.5f};
        for (int i = 0; i < s.count; ++i) DrawSvgPath(dc, s.parts[i].d, sq, 24.0f, brush, s.parts[i].fill, s.parts[i].stroke);
        return true;
    }
    return false;
}

} // namespace pulse::desktop::render
