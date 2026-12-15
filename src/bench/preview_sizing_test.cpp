// Quick Look size presets and the image header probe (quick_preview_sizing.h).
#include "../ui/quick_preview_sizing.h"
#include <cstdio>
#include <cstring>
#include <vector>

using namespace pulse::ui;

namespace {
int failures = 0, passes = 0;
void Check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "[PASS]" : "[FAIL]", what);
    (ok ? passes : failures)++;
}
int W(const RECT& r) { return r.right - r.left; }
int H(const RECT& r) { return r.bottom - r.top; }
bool SameRect(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}
bool Inside(const RECT& r, const RECT& work) {
    return r.left >= work.left && r.top >= work.top && r.right <= work.right && r.bottom <= work.bottom;
}

PreviewSizeInput Base(PreviewSizeMode mode) {
    PreviewSizeInput in;
    in.mode = mode;
    in.work = RECT{0, 0, 2560, 1392};   // 2560x1440 minus a 48 px taskbar
    in.centre = POINT{1280, 696};
    in.chrome_h = 120;
    in.scale = 1.5f;
    return in;
}

void Put24(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 3; ++i) p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFu);
}

void Push16Be(std::vector<uint8_t>& v, uint32_t x) { v.push_back(uint8_t(x >> 8)); v.push_back(uint8_t(x)); }

std::vector<uint8_t> Jpeg(uint32_t w, uint32_t h, int orientation) {
    std::vector<uint8_t> v{0xFF, 0xD8};
    if (orientation) {
        // APP1 Exif, big-endian TIFF, IFD0 with one Orientation entry.
        std::vector<uint8_t> tiff{'M', 'M', 0, 42, 0, 0, 0, 8, 0, 1,
                                  0x01, 0x12, 0, 3, 0, 0, 0, 1, 0, uint8_t(orientation), 0, 0,
                                  0, 0, 0, 0};
        v.push_back(0xFF); v.push_back(0xE1);
        Push16Be(v, static_cast<uint32_t>(2 + 6 + tiff.size()));
        for (char c : {'E', 'x', 'i', 'f'}) v.push_back(uint8_t(c));
        v.push_back(0); v.push_back(0);
        v.insert(v.end(), tiff.begin(), tiff.end());
    }
    v.push_back(0xFF); v.push_back(0xDB); Push16Be(v, 4); v.push_back(0); v.push_back(0);  // DQT stub
    v.push_back(0xFF); v.push_back(0xC2); Push16Be(v, 11); v.push_back(8);
    Push16Be(v, h); Push16Be(v, w);
    v.push_back(3); v.push_back(0); v.push_back(0); v.push_back(0);
    return v;
}
} // namespace

int main() {
    {   // 适应内容: a landscape photo fills up to 90% of the work area, keeps its shape.
        auto in = Base(PreviewSizeMode::Fit);
        in.content_w = 4032; in.content_h = 3024;
        const RECT r = PreviewWindowRect(in);
        Check(Inside(r, in.work), "fit: inside the work area");
        Check(H(r) <= 1392 * 0.9 + 1 && H(r) >= 1392 * 0.9 - 2, "fit: a tall-enough photo uses 90% of the height");
        const double aspect = double(W(r)) / double(H(r) - in.chrome_h);
        Check(aspect > 1.32 && aspect < 1.35, "fit: the content area keeps 4:3");
    }
    {   // A small picture is shown at its real pixels, not blown up.
        auto in = Base(PreviewSizeMode::Fit);
        in.content_w = 900; in.content_h = 700;
        const RECT r = PreviewWindowRect(in);
        Check(W(r) == 900 && H(r) == 820, "fit: small content at real pixels");
    }
    {   // A tiny icon still gets the minimum window (480 x 320 DIP).
        auto in = Base(PreviewSizeMode::Fit);
        in.content_w = 32; in.content_h = 32;
        const RECT r = PreviewWindowRect(in);
        Check(W(r) == 720 && H(r) == 480, "fit: minimum size in DIP");
    }
    {   // A portrait photo is limited by the height.
        auto in = Base(PreviewSizeMode::Fit);
        in.content_w = 3024; in.content_h = 4032;
        const RECT r = PreviewWindowRect(in);
        Check(W(r) < H(r) && Inside(r, in.work), "fit: portrait window");
    }
    {   // No content size (documents, a picture not probed yet): 标准.
        auto in = Base(PreviewSizeMode::Fit);
        const RECT r = PreviewWindowRect(in);
        Check(W(r) == 1792 && H(r) == 974, "fit without content = standard 70%");
    }
    {
        const RECT r = PreviewWindowRect(Base(PreviewSizeMode::Large));
        Check(W(r) == 2253 && H(r) == 1225, "large: 88% of the work area");
        const RECT m = PreviewWindowRect(Base(PreviewSizeMode::Maximized));
        Check(W(m) == 2560 && H(m) == 1392, "maximized: the work area");
    }
    {   // A remembered (dragged) size wins over the preset and stays on screen.
        auto in = Base(PreviewSizeMode::Large);
        in.remembered_w = 1500; in.remembered_h = 1000;
        in.centre = POINT{2500, 1350};
        const RECT r = PreviewWindowRect(in);
        Check(W(r) == 1500 && H(r) == 1000 && Inside(r, in.work), "remembered size, pushed inside the work area");
    }
    {   // A secondary monitor left of the primary (negative coordinates).
        auto in = Base(PreviewSizeMode::Standard);
        in.work = RECT{-1920, 0, 0, 1040};
        in.centre = POINT{-960, 520};
        const RECT r = PreviewWindowRect(in);
        Check(Inside(r, in.work) && W(r) == 1344, "standard on a negative-coordinate monitor");
        in.work = RECT{0, 0, 0, 0};
        const RECT none = PreviewWindowRect(in);
        Check(W(none) == 0, "empty work area gives an empty rect");
    }
    {   // CascadePreviewRect keeps newly opened previews visible beside pinned ones.
        const RECT work{0, 0, 1920, 1040};
        const RECT base{460, 170, 1460, 870};
        const RECT untouched = CascadePreviewRect(base, work, {}, 1.0f);
        Check(SameRect(base, untouched),
              "cascade: untouched when no pinned preview exists");
        const RECT shifted1 = CascadePreviewRect(base, work, {base}, 1.0f);
        Check(Inside(shifted1, work) && W(shifted1) == W(base) && H(shifted1) == H(base) &&
              (shifted1.left != base.left || shifted1.top != base.top),
              "cascade: nudges away from a pinned window at the same origin");
        const RECT shifted2 = CascadePreviewRect(base, work, {base, shifted1}, 1.0f);
        Check(Inside(shifted2, work) &&
              (shifted2.left != base.left || shifted2.top != base.top) &&
              (shifted2.left != shifted1.left || shifted2.top != shifted1.top),
              "cascade: avoids multiple stacked pinned windows");
        const RECT corner{920, 340, 1920, 1040};
        const RECT wrapped = CascadePreviewRect(corner, work, {corner}, 1.0f);
        Check(Inside(wrapped, work) && (wrapped.left != corner.left || wrapped.top != corner.top),
              "cascade: wraps inside work area near bottom-right corner");
        const RECT full = work;
        const RECT full_out = CascadePreviewRect(full, work, {full}, 1.0f);
        Check(SameRect(full, full_out),
              "cascade: full work-area preview stays anchored");
    }

    {
        auto in = Base(PreviewSizeMode::Fit);
        in.scale = 1.25f;
        auto chrome = [](int width) { return width < 1125 ? 200 : 150; };
        in.content_w = 1124;
        in.content_h = 600;
        const RECT narrow = PreviewWindowRectWithChrome(in, chrome);
        Check(W(narrow) == 1124 && H(narrow) == 800, "fit: target below DPI-scaled breakpoint reserves second row");
        in.content_w = 1125;
        const RECT wide = PreviewWindowRectWithChrome(in, chrome);
        Check(W(wide) == 1125 && H(wide) == 750, "fit: exact breakpoint uses single row");
        in.content_w = 2000;
        in.content_h = 2200;
        const RECT shrunk = PreviewWindowRectWithChrome(in, chrome);
        Check(W(shrunk) < 1125 && std::abs(W(shrunk) * 1.1 - (H(shrunk) - 200)) < 1.5,
              "fit: height-constrained target retains picture aspect after wrapping");
        in.remembered_w = 1100;
        in.remembered_h = 777;
        const RECT kept = PreviewWindowRectWithChrome(in, chrome);
        Check(W(kept) == 1100 && H(kept) == 777, "fit: remembered size wins over wrapping");
    }

    uint32_t w = 0, h = 0;
    {
        const uint8_t png[24] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 13,
                                 'I', 'H', 'D', 'R', 0, 0, 0x0F, 0xC0, 0, 0, 0x0B, 0xD0};
        Check(ProbeImageSize(png, sizeof(png), w, h) && w == 4032 && h == 3024, "png");
        Check(!ProbeImageSize(png, 20, w, h), "png: truncated header");
    }
    {
        const uint8_t gif[10] = {'G', 'I', 'F', '8', '9', 'a', 0x40, 0x01, 0xF0, 0x00};
        Check(ProbeImageSize(gif, sizeof(gif), w, h) && w == 320 && h == 240, "gif");
    }
    {
        uint8_t bmp[26] = {'B', 'M'};
        bmp[14] = 40; bmp[18] = 0x20; bmp[19] = 0x03;  // 800
        const int32_t top_down = -600;
        std::memcpy(bmp + 22, &top_down, 4);
        Check(ProbeImageSize(bmp, sizeof(bmp), w, h) && w == 800 && h == 600, "bmp (top-down)");
    }
    {
        uint8_t webp[30] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P', 'V', 'P', '8', 'X'};
        Put24(webp + 24, 1919);
        Put24(webp + 27, 1079);
        Check(ProbeImageSize(webp, sizeof(webp), w, h) && w == 1920 && h == 1080, "webp VP8X");
        uint8_t lossy[30] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P', 'V', 'P', '8', ' '};
        lossy[23] = 0x9D; lossy[24] = 0x01; lossy[25] = 0x2A;
        lossy[26] = 0x80; lossy[27] = 0x02; lossy[28] = 0xE0; lossy[29] = 0x01;
        Check(ProbeImageSize(lossy, sizeof(lossy), w, h) && w == 640 && h == 480, "webp VP8");
    }
    {
        auto plain = Jpeg(4000, 3000, 0);
        Check(ProbeImageSize(plain.data(), plain.size(), w, h) && w == 4000 && h == 3000, "jpeg");
        auto upright = Jpeg(4000, 3000, 1);
        Check(ProbeImageSize(upright.data(), upright.size(), w, h) && w == 4000 && h == 3000, "jpeg orientation 1");
        auto turned = Jpeg(4000, 3000, 6);
        Check(ProbeImageSize(turned.data(), turned.size(), w, h) && w == 3000 && h == 4000, "jpeg orientation 6 swaps");
        Check(!ProbeImageSize(turned.data(), turned.size() - 6, w, h), "jpeg: frame header cut off");
        const uint8_t junk[8] = {0xFF, 0xD8, 0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
        Check(!ProbeImageSize(junk, sizeof(junk), w, h), "jpeg: garbage after SOI");
        const uint8_t text[12] = {'h', 'e', 'l', 'l', 'o', ' ', 'w', 'o', 'r', 'l', 'd', '!'};
        Check(!ProbeImageSize(text, sizeof(text), w, h), "not an image");
        Check(!ProbeImageSize(nullptr, 0, w, h), "null buffer");
    }
    {
        uint8_t psd[26] = {'8', 'B', 'P', 'S', 0, 1};
        psd[13] = 3; psd[16] = 4; psd[17] = 56; psd[20] = 7; psd[21] = 128;
        Check(ProbeImageSize(psd, sizeof(psd), w, h) && w == 1920 && h == 1080, "PSD canvas");
        psd[5] = 2;
        Check(ProbeImageSize(psd, sizeof(psd), w, h) && w == 1920 && h == 1080, "PSB canvas");
        Check(!ProbeImageSize(psd, 21, w, h), "truncated PSD");
    }
    {
        uint8_t tiff[] = {'M', 'M', 0, 42, 0, 0, 0, 8, 0, 3,
            1, 0, 0, 4, 0, 0, 0, 1, 0, 0, 4, 0,
            1, 1, 0, 3, 0, 0, 0, 1, 3, 0, 0, 0,
            1, 18, 0, 3, 0, 0, 0, 1, 0, 8, 0, 0,
            0, 0, 0, 0};
        Check(ProbeImageSize(tiff, sizeof(tiff), w, h, true) && w == 768 && h == 1024,
              "big-endian TIFF uses orientation and inline SHORT/LONG dimensions");
        Check(!ProbeImageSize(tiff, sizeof(tiff), w, h), "TIFF-structured RAW is not sized from its thumbnail IFD");
        Check(!ProbeImageSize(tiff, 36, w, h, true), "incomplete IFD cannot hide a later orientation tag");
        tiff[17] = 2;
        Check(!ProbeImageSize(tiff, sizeof(tiff), w, h, true), "TIFF offset is not an inline dimension");
    }
    std::printf("%d passed, %d failed\n", passes, failures);
    return failures ? 1 : 0;
}
