#pragma once

#include "compound_file.h"
#include "excel_number.h"
#include <array>
#include <map>
#include <set>
#include <vector>

namespace pulse::preview::xls {

// BIFF8 addresses fonts by index with a reserved slot at 4. XF palette
// entries can be redefined later in the workbook globals stream.
struct Font {
    std::wstring face;
    unsigned size = 0, flags = 0, color = 0;
    bool bold = false;
};
struct Format {
    unsigned font = 0, number = 0, align = 0, flags = 0, fill = 0, borders = 0;
    std::array<unsigned, 4> colors{};
};

struct SheetStyles {
    std::vector<Font> fonts;
    std::vector<Format> formats;
    std::map<unsigned, std::wstring> custom;
    std::array<unsigned, 64> palette = {
        0, 0xffffff, 0xff0000, 0x00ff00, 0x0000ff, 0xffff00, 0xff00ff, 0x00ffff,
        0, 0xffffff, 0xff0000, 0x00ff00, 0x0000ff, 0xffff00, 0xff00ff, 0x00ffff,
        0x800000, 0x008000, 0x000080, 0x808000, 0x800080, 0x008080, 0xc0c0c0, 0x808080,
        0x9999ff, 0x993366, 0xffffcc, 0xccffff, 0x660066, 0xff8080, 0x0066cc, 0xccccff,
        0x000080, 0xff00ff, 0xffff00, 0x00ffff, 0x800080, 0x800000, 0x008080, 0x0000ff,
        0x00ccff, 0xccffff, 0xccffcc, 0xffff99, 0x99ccff, 0xff99cc, 0xcc99ff, 0xffcc99,
        0x3366ff, 0x33cccc, 0x99cc00, 0xffcc00, 0xff9900, 0xff6600, 0x666699, 0x969696,
        0x003366, 0x339966, 0x003300, 0x333300, 0x993300, 0x993366, 0x333399, 0x333333
    };
    std::map<size_t, unsigned> heights;
    std::array<unsigned, 256> widths{};
    std::vector<std::array<unsigned, 4>> merges;
    unsigned frozen_cols = 0, frozen_rows = 0;
    bool frozen = false, date1904 = false;

    void Global(const std::vector<uint8_t>& s, unsigned record, size_t b, size_t length) {
        if (record == 0x0022 && length >= 2) date1904 = CfbU16(s, b) == 1;
        if (record == 0x0092 && length >= 2) {
            const size_t n = (std::min)({size_t{56}, static_cast<size_t>(CfbU16(s, b)), (length - 2) / 4});
            for (size_t i = 0; i < n; ++i) {
                const size_t off = b + 2 + 4 * i;
                palette[8 + i] = (s[off] << 16) | (s[off + 1] << 8) | s[off + 2];
            }
        }
        if (record == 0x0031 && fonts.size() < 1024) {
            if (fonts.size() == 4) fonts.emplace_back();
            auto& f = fonts.emplace_back();
            if (length < 16) return;
            f.size = CfbU16(s, b) / 2;
            f.bold = CfbU16(s, b + 6) >= 600;
            f.flags = ((s[b + 2] & 2) ? 1u : 0u) | (s[b + 10] ? 2u : 0u) | ((s[b + 2] & 8) ? 4u : 0u);
            f.color = CfbU16(s, b + 4);
            const size_t count = s[b + 14], step = 1 + (s[b + 15] & 1);
            if (count <= 63 && count * step <= length - 16) {
                for (size_t i = 0; i < count; ++i) {
                    const size_t at = b + 16 + i * step;
                    const auto c = static_cast<wchar_t>(step == 1 ? s[at] : CfbU16(s, at));
                    if (c >= 32 && c != L'\\') f.face += c;
                }
            }
        }
        if (record == 0x00e0 && formats.size() < 4096) {
            auto& xf = formats.emplace_back();
            if (length < 20) return;
            xf.font = CfbU16(s, b);
            xf.number = CfbU16(s, b + 2);
            const auto align = s[b + 6] & 7;
            xf.align = align == 6 ? 2u : align <= 3 ? align : 0u;
            const auto vertical = (s[b + 6] >> 4) & 7;
            xf.flags = (s[b + 6] & 8) | (vertical == 0 ? 16 : vertical == 2 ? 32 : 0);
            const auto first = CfbU32(s, b + 10), second = CfbU32(s, b + 14);
            // BIFF uses left, right, top, bottom. The viewer uses clockwise order.
            static constexpr unsigned line[] = {0, 1, 2, 5, 6, 3, 4, 6, 5, 5, 5, 5, 5, 5, 0, 0};
            xf.borders = line[first & 15] | (line[(first >> 8) & 15] << 4) |
                         (line[(first >> 4) & 15] << 8) | (line[(first >> 12) & 15] << 12);
            xf.colors = {(first >> 16) & 127u, second & 127u, (first >> 23) & 127u, (second >> 7) & 127u};
            if (second >> 26) xf.fill = s[b + 18] & 127;
        }
    }

    void Geometry(const std::vector<uint8_t>& s, unsigned record, size_t b, size_t length) {
        if (record == 0x007d && length >= 6) {
            const auto size = CfbU16(s, b + 4);
            const auto end = CfbU16(s, b + 2);
            for (unsigned col = CfbU16(s, b); col <= end && col < widths.size(); ++col)
                widths[col] = (size * 10u + 128) / 256;
        } else if (record == 0x0208 && length >= 8) {
            const unsigned height = CfbU16(s, b + 6);
            if (height && height <= 8200) heights[CfbU16(s, b)] = height / 2;
        } else if (record == 0x00e5 && length >= 2) {
            const size_t count = (std::min<size_t>)(CfbU16(s, b), (length - 2) / 8);
            for (size_t i = 0; i < count && merges.size() < 2048; ++i) {
                const auto at = b + 2 + i * 8;
                const auto r0 = CfbU16(s, at), r1 = CfbU16(s, at + 2);
                const auto c0 = CfbU16(s, at + 4), c1 = CfbU16(s, at + 6);
                if (r0 <= r1 && c0 <= c1 && c1 < 256)
                    merges.push_back({r0, c0, r1, c1});
            }
        } else if (record == 0x023e && length >= 2) frozen = (s[b] & 8) != 0;
        else if (record == 0x0041 && length >= 8) {
            frozen_cols = CfbU16(s, b);
            frozen_rows = CfbU16(s, b + 2);
        }
    }

    std::wstring Number(const std::wstring& raw, unsigned id) const {
        if (id >= formats.size() || !formats[id].number) return raw;
        const auto fmt = formats[id].number;
        const auto it = custom.find(fmt);
        return excel::FormatNumber(raw, it == custom.end() ? excel::BuiltinFormat(fmt) : it->second, date1904);
    }

    std::wstring Color(unsigned id) const {
        if (id >= palette.size()) return L"00000000";
        wchar_t rgb[9];
        swprintf_s(rgb, L"FF%06X", palette[id]);
        return rgb;
    }

    bool Run(std::wstring& out, std::set<unsigned>& defined, size_t row, size_t first, size_t last,
             unsigned index) const {
        if (index >= formats.size()) return false;
        const auto& xf = formats[index];
        static const Font fallback;
        const auto& font = xf.font < fonts.size() ? fonts[xf.font] : fallback;
        const auto id = std::to_wstring(index);
        if (defined.insert(index).second) {
            out += L"Y\t" + id + L'\t' + std::to_wstring(font.size) + L'\t' + std::to_wstring(xf.flags | font.flags)
                + L'\t' + std::to_wstring(xf.borders);
            for (auto color : xf.colors) out += L'\t' + Color(color);
            out += L'\t' + font.face + L'\n';
        }
        const auto prefix = L"\t" + std::to_wstring(row) + L'\t';
        out += L"B" + prefix + std::to_wstring(first) + L'\t' + std::to_wstring(last) + L'\t' + id + L'\n';
        const bool ink = font.color && font.color < palette.size();
        if (xf.fill || ink || xf.align) {
            for (size_t col = first; col <= last; ++col) {
                const auto key = prefix + std::to_wstring(col) + L'\t';
                if (xf.fill) out += L"F" + key + Color(xf.fill) + L'\n';
                if (ink) out += L"K" + key + Color(font.color) + L'\n';
                if (xf.align) out += L"A" + key + std::to_wstring(xf.align) + L'\n';
            }
        }
        return font.bold;
    }
};

} // namespace pulse::preview::xls
