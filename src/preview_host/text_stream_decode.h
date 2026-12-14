#pragma once

#include "utf32_text.h"
#include <algorithm>
#include <cstring>
#include <emmintrin.h>
#include <span>
#include <string>

namespace pulse::preview::text_stream {

using Encoding = ipc::PreviewTextEncoding;
using Bytes = std::span<const uint8_t>;
constexpr size_t kTextPreviewChars = 12000;

inline Encoding Detect(Bytes bytes, size_t& bom) {
    const auto utf32 = Utf32Bom(bytes);
    if (utf32 != Encoding::Unknown) {
        bom = 4;
        return utf32;
    }
    if (bytes.size() >= 2) {
        bom = 2;
        if (bytes[0] == 0xFF && bytes[1] == 0xFE) return Encoding::Utf16Le;
        if (bytes[0] == 0xFE && bytes[1] == 0xFF) return Encoding::Utf16Be;
    }
    if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) {
        bom = 3;
        return Encoding::Utf8Bom;
    }
    bom = 0;
    return Encoding::Utf8;
}

inline size_t UnitWidth(Encoding enc) {
    if (enc == Encoding::Utf32Le || enc == Encoding::Utf32Be) return 4;
    if (enc == Encoding::Utf16Le || enc == Encoding::Utf16Be) return 2;
    return 1;
}

inline wchar_t Read16(const uint8_t* p, Encoding enc) {
    return static_cast<wchar_t>(enc == Encoding::Utf16Le ? p[0] | (p[1] << 8) : (p[0] << 8) | p[1]);
}

inline bool HighSurrogate(wchar_t c) { return c >= 0xD800 && c <= 0xDBFF; }

inline size_t CompletePrefix(Bytes bytes, Encoding enc) {
    size_t n = bytes.size();
    const size_t width = UnitWidth(enc);
    if (width > 1) {
        n -= n % width;
        if (width == 2 && n && HighSurrogate(Read16(bytes.data() + n - 2, enc))) n -= 2;
        return n;
    }
    if (!n || bytes.back() < 0x80) return n;
    if (enc == Encoding::Ansi && GetACP() != CP_UTF8) {
        // A trailing DBCS lead byte belongs to the next slice.
        size_t pos = 0;
        while (pos < n) {
            if (bytes[pos] >= 0x80 && IsDBCSLeadByteEx(CP_ACP, bytes[pos])) {
                if (pos + 1 == n) return pos;
                ++pos;
            }
            ++pos;
        }
        return n;
    }
    size_t lead = n - 1;
    while (lead && (bytes[lead] & 0xC0u) == 0x80u) --lead;
    const uint8_t c = bytes[lead];
    const size_t needed = c >= 0xC2 && c <= 0xDF ? 2 :
        c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 1;
    return n - lead < needed ? lead : n;
}

// Scan only code-unit boundaries. A 0x0A inside a CJK character is not a newline.
// This is also the index-only path for requests that jump over unread chunks.
inline size_t SliceSize(Bytes bytes, Encoding enc, bool paragraph) {
    const size_t step = UnitWidth(enc);
    const size_t end = bytes.size() - bytes.size() % step;
    const size_t min_cut = paragraph ? end / 4 : end / 2;
    auto matches = [&](size_t pos, uint8_t c) {
        if (step == 1) return bytes[pos] == c;
        if (step == 2) return Read16(bytes.data() + pos, enc) == c;
        return bytes[pos + 1] == 0 && bytes[pos + 2] == 0 &&
            (enc == Encoding::Utf32Le ? bytes[pos] == c && bytes[pos + 3] == 0 :
                                        bytes[pos + 3] == c && bytes[pos] == 0);
    };
    size_t last_line = 0;
    for (size_t i = end; i >= step && i >= min_cut; i -= step) {
        if (!matches(i - step, '\n')) continue;
        if (!paragraph || (i >= 2 * step && matches(i - 2 * step, '\n')) ||
            (i >= 3 * step && matches(i - 2 * step, '\r') && matches(i - 3 * step, '\n'))) return i;
        if (!last_line) last_line = i;
    }
    return last_line ? last_line : CompletePrefix(bytes, enc);
}

inline bool Decode(Bytes bytes, Encoding& enc, bool cut, size_t limit,
                   std::wstring& text, size_t& consumed) {
    text.clear();
    consumed = bytes.size();
    if (bytes.empty()) return true;
    if (UnitWidth(enc) == 4) {
        consumed = AppendUtf32Slice(bytes, enc, cut, text, limit);
    } else if (UnitWidth(enc) == 2) {
        size_t units = (std::min)(bytes.size() / 2, limit);
        if (units && units < bytes.size() / 2 &&
            HighSurrogate(Read16(bytes.data() + 2 * (units - 1), enc))) --units;
        text.resize(units);
        if (enc == Encoding::Utf16Le) {
            std::memcpy(text.data(), bytes.data(), units * sizeof(wchar_t));
        } else {
            for (size_t i = 0; i < units; ++i) text[i] = Read16(bytes.data() + 2 * i, enc);
        }
        consumed = 2 * units;
        if (!cut && bytes.size() == consumed + 1 && units < limit) {
            text.push_back(L'\uFFFD');
            ++consumed;
        }
    } else {
        const char* raw = reinterpret_cast<const char*>(bytes.data());
        UINT cp = enc == Encoding::Ansi ? CP_ACP : CP_UTF8;
        // Each source byte produces at most one UTF-16 code unit. Decode once,
        // retaining strict UTF-8 validation before falling back to the system page.
        text.resize(bytes.size());
        auto convert = [&] {
            return MultiByteToWideChar(cp, cp == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0, raw,
                static_cast<int>(bytes.size()), text.data(), static_cast<int>(text.size()));
        };
        int chars = convert();
        if (chars <= 0 && cp == CP_UTF8) {
            cp = CP_ACP;
            enc = Encoding::Ansi;
            chars = convert();
        }
        if (chars <= 0) return false;
        text.resize(static_cast<size_t>(chars));
        if (text.size() > limit) {
            text.resize(limit);
            if (!text.empty() && HighSurrogate(text.back())) text.pop_back();
            // Count before replacing controls: U+FFFD takes three UTF-8 bytes,
            // while the original control took one.
            const int used = static_cast<size_t>(chars) == bytes.size() ? static_cast<int>(text.size()) :
                WideCharToMultiByte(cp, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
            if (used <= 0 || static_cast<size_t>(used) > bytes.size()) return false;
            consumed = static_cast<size_t>(used);
        }
    }
    size_t i = 0;
    if (UnitWidth(enc) != 2) {
        // Only raw UTF-16 input may need surrogate repair. In the converted
        // streams replace controls eight code units at a time.
        for (; i + 8 <= text.size(); i += 8) {
            auto* p = reinterpret_cast<__m128i*>(text.data() + i);
            const auto v = _mm_loadu_si128(p);
            const auto low = _mm_cmpeq_epi16(_mm_subs_epu16(v, _mm_set1_epi16(31)), _mm_setzero_si128());
            if (!_mm_movemask_epi8(low)) continue;
            const auto allowed = _mm_or_si128(_mm_cmpeq_epi16(v, _mm_set1_epi16(13)),
                _mm_or_si128(_mm_cmpeq_epi16(v, _mm_set1_epi16(9)), _mm_cmpeq_epi16(v, _mm_set1_epi16(10))));
            const auto replace = _mm_andnot_si128(allowed, low);
            if (_mm_movemask_epi8(replace))
                _mm_storeu_si128(p, _mm_or_si128(_mm_andnot_si128(replace, v),
                                                  _mm_and_si128(replace, _mm_set1_epi16(-3))));
        }
    }
    for (; i < text.size(); ++i) {
        const auto c = text[i];
        if (c < 0x20 && c != L'\r' && c != L'\n' && c != L'\t') text[i] = L'\uFFFD';
        if (c >= 0xD800 && c <= 0xDFFF) {
            if (HighSurrogate(c) && i + 1 < text.size() && text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF)
                ++i;
            else text[i] = L'\uFFFD';
        }
    }
    return true;
}

} // namespace pulse::preview::text_stream
