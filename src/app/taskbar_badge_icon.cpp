#include "taskbar_badge_icon.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace pulse {
namespace {

// Shapes in sixteenths of the icon edge.
struct Shape {
    enum Kind : uint8_t { Circle, Segment, Rect, Triangle, Frame } kind;
    float a = 0, b = 0, c = 0, d = 0, e = 0, f = 0;  // per kind, see Inside()
    uint32_t rgb = 0;
};
Shape Circle(float cx, float cy, float r, uint32_t rgb) { return {Shape::Circle, cx, cy, r, 0, 0, 0, rgb}; }
Shape Segment(float x0, float y0, float x1, float y1, float half, uint32_t rgb) { return {Shape::Segment, x0, y0, x1, y1, half, 0, rgb}; }
Shape Rect(float x0, float y0, float x1, float y1, uint32_t rgb) { return {Shape::Rect, x0, y0, x1, y1, 0, 0, rgb}; }
Shape Triangle(float x0, float y0, float x1, float y1, float x2, float y2, uint32_t rgb) { return {Shape::Triangle, x0, y0, x1, y1, x2, y2, rgb}; }
Shape Frame(float x0, float y0, float x1, float y1, float width, uint32_t rgb) { return {Shape::Frame, x0, y0, x1, y1, width, 0, rgb}; }

bool Inside(const Shape& s, float x, float y) {
    switch (s.kind) {
    case Shape::Circle: return (x - s.a) * (x - s.a) + (y - s.b) * (y - s.b) <= s.c * s.c;
    case Shape::Segment: {
        const float vx = s.c - s.a, vy = s.d - s.b;
        const float len = vx * vx + vy * vy;
        const float t = len > 0 ? std::clamp(((x - s.a) * vx + (y - s.b) * vy) / len, 0.0f, 1.0f) : 0.0f;
        const float dx = x - (s.a + t * vx), dy = y - (s.b + t * vy);
        return dx * dx + dy * dy <= s.e * s.e;
    }
    case Shape::Rect: return x >= s.a && x <= s.c && y >= s.b && y <= s.d;
    case Shape::Triangle: {
        const auto side = [&](float ax, float ay, float bx, float by) { return (bx - ax) * (y - ay) - (by - ay) * (x - ax); };
        const float d0 = side(s.a, s.b, s.c, s.d), d1 = side(s.c, s.d, s.e, s.f), d2 = side(s.e, s.f, s.a, s.b);
        return (d0 >= 0 && d1 >= 0 && d2 >= 0) || (d0 <= 0 && d1 <= 0 && d2 <= 0);
    }
    case Shape::Frame:
        return x >= s.a && x <= s.c && y >= s.b && y <= s.d &&
               !(x > s.a + s.e && x < s.c - s.e && y > s.b + s.e && y < s.d - s.e);
    }
    return false;
}

HICON Render(const std::vector<Shape>& shapes, int size) {
    if (size <= 0 || shapes.empty()) return nullptr;
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = size;
    bi.bV5Height = -size;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(screen, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (!color || !bits) {
        if (color) DeleteObject(color);
        return nullptr;
    }
    constexpr int kGrid = 4;  // 16 samples per pixel
    const float unit = 16.0f / static_cast<float>(size);
    auto* px = static_cast<uint32_t*>(bits);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            // Premultiplied "over" of the layers, per sample, averaged.
            float r = 0, g = 0, b = 0, a = 0;
            for (int sy = 0; sy < kGrid; ++sy) {
                for (int sx = 0; sx < kGrid; ++sx) {
                    const float ux = (x + (sx + 0.5f) / kGrid) * unit, uy = (y + (sy + 0.5f) / kGrid) * unit;
                    uint32_t top = 0;
                    bool hit = false;
                    for (const auto& shape : shapes)
                        if (Inside(shape, ux, uy)) { top = shape.rgb; hit = true; }
                    if (!hit) continue;
                    r += (top >> 16) & 0xFF; g += (top >> 8) & 0xFF; b += top & 0xFF; a += 255.0f;
                }
            }
            constexpr float n = kGrid * kGrid;
            const auto ch = [&](float v) { return static_cast<uint32_t>(std::lround(std::clamp(v / n, 0.0f, 255.0f))); };
            const uint32_t alpha = ch(a);
            px[y * size + x] = alpha ? (alpha << 24) | (ch(r) << 16) | (ch(g) << 8) | ch(b) : 0;
        }
    }
    std::vector<BYTE> zeros(static_cast<size_t>(((size + 15) / 16) * 2 * size), 0);
    HBITMAP mask = CreateBitmap(size, size, 1, 1, zeros.data());
    ICONINFO info{TRUE, 0, 0, mask, color};
    HICON icon = mask ? CreateIconIndirect(&info) : nullptr;
    if (mask) DeleteObject(mask);
    DeleteObject(color);
    return icon;
}

constexpr uint32_t kWhite = 0xFFFFFF;
constexpr uint32_t kInk = 0x1B1B1B;

}  // namespace

bool TaskbarUsesLightTheme() {
    DWORD light = 0, size = sizeof(light);
    return RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                        L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size) == ERROR_SUCCESS && light;
}

HICON MakeTaskbarBadgeIcon(app::TaskbarBadge badge, uint32_t ring_rgb, int size) {
    using app::TaskbarBadge;
    if (badge == TaskbarBadge::None) return nullptr;
    // Centre (10.5, 10.5): the same corner as the window's identity dot, a little larger.
    constexpr float cx = 10.5f, cy = 10.5f;
    uint32_t fill = 0x2F6FE0;
    switch (badge) {
    case TaskbarBadge::Copy: fill = 0x2F6FE0; break;
    case TaskbarBadge::Delete: fill = 0xD64545; break;
    case TaskbarBadge::Attention: fill = 0xE8A317; break;
    case TaskbarBadge::Done: fill = 0x1FA77A; break;
    case TaskbarBadge::Failed: fill = 0xD64545; break;
    case TaskbarBadge::None: break;
    }
    std::vector<Shape> shapes{Circle(cx, cy, 5.5f, ring_rgb), Circle(cx, cy, 4.6f, fill)};
    switch (badge) {
    case TaskbarBadge::Copy:  // an arrow to the right
        shapes.push_back(Segment(8.0f, 10.5f, 12.7f, 10.5f, 0.62f, kWhite));
        shapes.push_back(Segment(10.9f, 8.7f, 12.7f, 10.5f, 0.62f, kWhite));
        shapes.push_back(Segment(10.9f, 12.3f, 12.7f, 10.5f, 0.62f, kWhite));
        break;
    case TaskbarBadge::Delete:  // a bin: lid and body
        shapes.push_back(Segment(8.3f, 8.55f, 12.7f, 8.55f, 0.5f, kWhite));
        shapes.push_back(Rect(9.85f, 7.45f, 11.15f, 8.3f, kWhite));
        shapes.push_back(Rect(8.95f, 9.35f, 12.05f, 12.9f, kWhite));
        break;
    case TaskbarBadge::Attention:  // "!"
        shapes.push_back(Segment(10.5f, 7.9f, 10.5f, 10.9f, 0.72f, kInk));
        shapes.push_back(Circle(10.5f, 12.95f, 0.8f, kInk));
        break;
    case TaskbarBadge::Done:  // a check
        shapes.push_back(Segment(8.3f, 10.6f, 9.95f, 12.25f, 0.68f, kWhite));
        shapes.push_back(Segment(9.95f, 12.25f, 12.85f, 8.9f, 0.68f, kWhite));
        break;
    case TaskbarBadge::Failed:  // a cross
        shapes.push_back(Segment(8.85f, 8.85f, 12.15f, 12.15f, 0.68f, kWhite));
        shapes.push_back(Segment(12.15f, 8.85f, 8.85f, 12.15f, 0.68f, kWhite));
        break;
    case TaskbarBadge::None: break;
    }
    return Render(shapes, size);
}

HICON MakeThumbButtonIcon(ThumbGlyph glyph, bool light_glyph, int size) {
    const uint32_t ink = light_glyph ? kWhite : kInk;
    std::vector<Shape> shapes;
    switch (glyph) {
    case ThumbGlyph::Pause:
        shapes.push_back(Rect(4.4f, 3.2f, 6.8f, 12.8f, ink));
        shapes.push_back(Rect(9.2f, 3.2f, 11.6f, 12.8f, ink));
        break;
    case ThumbGlyph::Resume:
        shapes.push_back(Triangle(4.8f, 3.0f, 4.8f, 13.0f, 12.9f, 8.0f, ink));
        break;
    case ThumbGlyph::Show:  // a small card with its progress line
        shapes.push_back(Frame(2.0f, 3.2f, 14.0f, 12.8f, 1.2f, ink));
        shapes.push_back(Rect(4.3f, 8.6f, 9.6f, 10.4f, ink));
        break;
    case ThumbGlyph::Cancel:
        shapes.push_back(Segment(4.2f, 4.2f, 11.8f, 11.8f, 0.85f, ink));
        shapes.push_back(Segment(11.8f, 4.2f, 4.2f, 11.8f, 0.85f, ink));
        break;
    }
    return Render(shapes, size);
}

}  // namespace pulse
