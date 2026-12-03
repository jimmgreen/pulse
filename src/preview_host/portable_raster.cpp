#include "portable_raster.h"
#include "decode_budget.h"
#include "shared_image_file.h"
#include "wuffs_raster.h"
#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <span>
#include <string_view>

namespace pulse::preview {
namespace {
using Bytes = std::span<const uint8_t>;
constexpr size_t kInputLimit = 96u << 20;
constexpr uint64_t kMaxPixels = 64'000'000;
struct Geometry {
    UINT width = 0, height = 0, out_width = 0, out_height = 0;
    bool Fit(UINT w, UINT h, UINT cap) {
        if (!w || !h || w > 65535 || h > 65535 || uint64_t(w) * h > kMaxPixels) return false;
        width = w; height = h;
        const UINT edge = (std::max)(w, h);
        cap = (std::min)(cap, edge);
        out_width = (std::max)(1u, static_cast<UINT>((uint64_t(w) * cap + edge / 2) / edge));
        out_height = (std::max)(1u, static_cast<UINT>((uint64_t(h) * cap + edge / 2) / edge));
        return true;
    }
    UINT X(UINT x) const { return UINT((2ull * x + 1) * width / (2ull * out_width)); }
    UINT Y(UINT y) const { return UINT((2ull * y + 1) * height / (2ull * out_height)); }
    void Allocate(size_t input, std::vector<uint8_t>& dst) const {
        const size_t output = size_t(out_width) * out_height * 4;
        RequireDecodeMemory(input + 2ull * output + (4u << 20));
        dst.resize(output);
    }
};
bool Space(uint8_t c) { return c == ' ' || (c >= 9 && c <= 13); }
struct Tokens {
    Bytes bytes;
    size_t pos = 0;
    bool Next(std::string_view& s) {
        while (pos < bytes.size()) {
            if (Space(bytes[pos])) { ++pos; continue; }
            if (bytes[pos] != '#') break;
            while (pos < bytes.size() && bytes[pos] != '\r' && bytes[pos] != '\n') ++pos;
        }
        const size_t start = pos;
        while (pos < bytes.size() && !Space(bytes[pos]) && bytes[pos] != '#') {
            if (++pos - start > 64) return false;
        }
        if (pos == start) return false;
        s = {reinterpret_cast<const char*>(bytes.data() + start), pos - start};
        return true;
    }
    bool Uint(UINT& n) {
        std::string_view s;
        if (!Next(s)) return false;
        auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
        return ec == std::errc{} && end == s.data() + s.size();
    }
    bool PlainBit(UINT& n) {
        while (pos < bytes.size()) {
            if (Space(bytes[pos])) { ++pos; continue; }
            if (bytes[pos] != '#') break;
            while (pos < bytes.size() && bytes[pos] != '\n' && bytes[pos] != '\r') ++pos;
        }
        if (pos == bytes.size() || (bytes[pos] != '0' && bytes[pos] != '1')) return false;
        n = bytes[pos++] - '0'; return true;
    }
    bool RasterDelimiter() {
        if (pos >= bytes.size() || !Space(bytes[pos])) return false;
        if (bytes[pos++] == '\r' && pos < bytes.size() && bytes[pos] == '\n') ++pos;
        return true; // Further whitespace or '#' can be real raster samples.
    }
};
uint32_t U32(const uint8_t* p, bool be) {
    if (be) return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
    return uint32_t(p[3]) << 24 | uint32_t(p[2]) << 16 | uint32_t(p[1]) << 8 | p[0];
}
UINT U16(const uint8_t* p, bool be) { return be ? (p[0] << 8) | p[1] : (p[1] << 8) | p[0]; }
uint8_t Srgb(double v) {
    v = std::clamp(v, 0.0, 1.0);
    return static_cast<uint8_t>(std::lround(255.0 * (v <= 0.0031308 ? v * 12.92 : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055)));
}
void Put(uint8_t* dst, const uint8_t* rgb, UINT channels) {
    dst[0] = channels == 1 ? rgb[0] : rgb[2]; dst[1] = channels == 1 ? rgb[0] : rgb[1];
    dst[2] = rgb[0]; dst[3] = 255;
}
bool Netpbm(Bytes b, UINT cap, Geometry& g, std::vector<uint8_t>& dst) {
    if (b.size() < 4 || b[0] != 'P' || !Space(b[2])) return false;
    const char k = static_cast<char>(b[1]);
    const bool floating = k == 'F' || k == 'f';
    if (!floating && (k < '1' || k > '6')) return false;
    Tokens t{b, 2};
    UINT w = 0, h = 0, maxval = 1;
    if (!t.Uint(w) || !t.Uint(h) || !g.Fit(w, h, cap)) return false;
    double scale = 1;
    if (floating) {
        std::string_view s;
        if (!t.Next(s)) return false;
        if (s.starts_with('+')) {
            s.remove_prefix(1);
            if (s.starts_with('-')) return false;
        }
        if (s.empty()) return false;
        const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), scale);
        if (ec != std::errc{} || end != s.data() + s.size() || !std::isfinite(scale) || !scale) return false;
    } else if (k != '1' && k != '4' && (!t.Uint(maxval) || !maxval || maxval > 65535)) return false;
    const UINT channels = k == '3' || k == '6' || k == 'F' ? 3 : 1;
    const auto quantize = [maxval](UINT n) { return static_cast<uint8_t>((n * 255 + maxval / 2) / maxval); };
    if (k >= '1' && k <= '3') {
        // Text encodings have no row stride: validate even samples not retained at preview size.
        if (uint64_t(w) * h * channels > b.size() - t.pos) return false;
        g.Allocate(b.size(), dst);
        for (UINT y = 0, oy = 0; y < h; ++y) {
            const bool keep_row = oy < g.out_height && y == g.Y(oy);
            for (UINT x = 0, ox = 0; x < w; ++x) {
                uint8_t rgb[3]{};
                for (UINT c = 0; c < channels; ++c) {
                    UINT v = 0;
                    if (!(k == '1' ? t.PlainBit(v) : t.Uint(v)) || v > maxval) return false;
                    rgb[c] = k == '1' ? static_cast<uint8_t>(v ? 0 : 255) : quantize(v);
                }
                if (keep_row && ox < g.out_width && x == g.X(ox)) {
                    Put(&dst[4 * (size_t(oy) * g.out_width + ox)], rgb, channels);
                    ++ox;
                }
            }
            if (keep_row) ++oy;
        }
        return true;
    }
    if (!t.RasterDelimiter()) return false;
    const size_t sample = floating ? 4 : maxval > 255 ? 2 : 1;
    const size_t row = k == '4' ? (w + 7) / 8 : size_t(w) * channels * sample;
    if (row * h > b.size() - t.pos) return false;
    g.Allocate(b.size(), dst);
    for (UINT oy = 0; oy < g.out_height; ++oy) {
        const UINT y = floating ? h - 1 - g.Y(oy) : g.Y(oy);
        const auto* line = b.data() + t.pos + row * y;
        for (UINT ox = 0; ox < g.out_width; ++ox) {
            const UINT x = g.X(ox);
            uint8_t rgb[3]{};
            if (k == '4') rgb[0] = line[x / 8] & (0x80 >> (x % 8)) ? 0 : 255;
            else for (UINT c = 0; c < channels; ++c) {
                const auto* p = line + (size_t(x) * channels + c) * sample;
                if (floating) {
                    const float f = std::bit_cast<float>(U32(p, scale > 0));
                    if (!std::isfinite(f)) return false;
                    rgb[c] = Srgb(double(f) * std::fabs(scale));
                } else {
                    const UINT v = sample == 2 ? U16(p, true) : *p;
                    if (v > maxval) return false;
                    rgb[c] = quantize(v);
                }
            }
            Put(&dst[4 * (size_t(oy) * g.out_width + ox)], rgb, channels);
        }
    }
    return true;
}

// Uncompressed single-element RGB DPX only. Do not render unsupported packing,
// signed channels, multiple elements or unknown colour encodings as if they were RGB.
bool Dpx(Bytes b, UINT cap, Geometry& g, std::vector<uint8_t>& dst) {
    if (b.size() < 1664) return false;
    const bool be = std::memcmp(b.data(), "SDPX", 4) == 0;
    if (!be && std::memcmp(b.data(), "XPDS", 4) != 0) return false;
    const auto d = [&](size_t at) { return U32(b.data() + at, be); };
    const auto s = [&](size_t at) { return U16(b.data() + at, be); };
    const UINT orient = s(768), bits = b[803], packing = s(804), transfer = b[801];
    if (orient > 3 || s(770) != 1 || d(780) != 0 || b[800] != 50 || s(806) != 0 ||
        !(bits == 10 ? (packing == 1 || packing == 2) : ((bits == 8 || bits == 16) && !packing))) return false;
    // Preserve video-coded samples; apply the linear or printing-density curve only when declared.
    if (!(transfer == 0 || transfer == 1 || transfer == 2 || transfer == 6 || transfer == 255)) return false;
    if (!g.Fit(d(772), d(776), cap)) return false;
    const UINT off = d(808) != 0 && d(808) != UINT32_MAX ? d(808) : d(4);
    if (off < 1664 || off > b.size()) return false;
    const size_t raw = size_t(g.width) * (bits == 10 ? 4 : bits == 16 ? 6 : 3);
    const size_t pad = d(812) == UINT32_MAX ? 0 : d(812);
    size_t row = raw + pad;
    if (!pad && (raw % 4) && b.size() - off == ((raw + 3) & ~size_t(3)) * g.height)
        row = (raw + 3) & ~size_t(3);
    if (row > (b.size() - off) / g.height) return false;
    const UINT maxval = (1u << bits) - 1;
    // Quantization is shared across all output pixels; even 16-bit inputs need only a 64 KiB LUT.
    g.Allocate(b.size(), dst);
    std::vector<uint8_t> lut(maxval + 1);
    const double black = std::pow(10., (95. - 685.) / 300.);
    for (UINT i = 0; i <= maxval; ++i) {
        const double v = double(i) / maxval;
        lut[i] = transfer == 1 ? Srgb((std::pow(10., (1023. * v - 685.) / 300.) - black) / (1. - black)) :
            transfer == 2 ? Srgb(v) : static_cast<uint8_t>((i * 255 + maxval / 2) / maxval);
    }
    for (UINT oy = 0; oy < g.out_height; ++oy) {
        const UINT y = orient & 2 ? g.height - 1 - g.Y(oy) : g.Y(oy);
        const auto* line = b.data() + off + y * row;
        for (UINT ox = 0; ox < g.out_width; ++ox) {
            const UINT x = orient & 1 ? g.width - 1 - g.X(ox) : g.X(ox);
            uint8_t rgb[3]{};
            if (bits == 10) {
                const UINT word = U32(line + x * 4, be) >> (packing == 1 ? 2 : 0);
                for (UINT c = 0; c < 3; ++c) rgb[c] = lut[(word >> ((2 - c) * 10)) & 1023];
            } else for (UINT c = 0; c < 3; ++c) {
                const UINT n = x * 3 + c;
                rgb[c] = lut[bits == 16 ? U16(line + n * 2, be) : line[n]];
            }
            Put(&dst[4 * (size_t(oy) * g.out_width + ox)], rgb, 3);
        }
    }
    return true;
}
} // namespace

bool DecodePortableRaster(const std::wstring& path, std::wstring_view ext, UINT cap, std::vector<uint8_t>& pixels,
        UINT& width, UINT& height, UINT& stride, UINT& source_width, UINT& source_height) {
    SharedImageFile file;
    LARGE_INTEGER length{};
    if (!cap || cap > ipc::kPreviewMaxPixelSize || FAILED(file.Open(path)) ||
        !GetFileSizeEx(file.Get(), &length) || length.QuadPart < 4 ||
        uint64_t(length.QuadPart) > kInputLimit) return false;
    const auto size = static_cast<DWORD>(length.QuadPart);
    RequireDecodeMemory(size + (4ull << 20));
    std::vector<uint8_t> input(size), output;
    DWORD read = 0;
    if (!ReadFile(file.Get(), input.data(), size, &read, nullptr) || read != size) return false;
    if (ext == L".tga" || ext == L".wbmp" || ext == L".qoi")
        return DecodeWuffsRaster(input, ext, cap, pixels, width, height, stride, source_width, source_height);
    Geometry g;
    const bool ok = ext == L".dpx" ? Dpx(input, cap, g, output) : Netpbm(input, cap, g, output);
    if (!ok) return false;
    pixels.swap(output); width = g.out_width; height = g.out_height; stride = width * 4;
    source_width = g.width; source_height = g.height;
    return true;
}
} // namespace pulse::preview
