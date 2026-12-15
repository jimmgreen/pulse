#pragma once

#include <dwrite.h>
#include <wrl/client.h>
#include <string_view>

namespace pulse::ui::typography {

inline bool HasDecimalDigits(std::wstring_view text) {
    for (auto ch : text) if (ch >= L'0' && ch <= L'9') return true;
    return false;
}

// Use the selected font's numeric glyph variants; keep its normal letters,
// fallback faces and punctuation instead of switching to a monospace font.
inline void ApplyTabularDigits(IDWriteFactory* factory, IDWriteTextLayout* layout, std::wstring_view text) {
    if (!factory || !layout || !HasDecimalDigits(text)) return;
    using Microsoft::WRL::ComPtr;
    struct Cache { ComPtr<IDWriteFactory> factory; ComPtr<IDWriteTypography> digits; };
    thread_local Cache cache;
    if (cache.factory.Get() != factory) {
        ComPtr<IDWriteTypography> digits;
        if (FAILED(factory->CreateTypography(&digits)) ||
            FAILED(digits->AddFontFeature({DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1}))) return;
        cache.factory = factory;
        cache.digits = digits;
    }
    layout->SetTypography(cache.digits.Get(), {0, static_cast<UINT32>(text.size())});
}

} // namespace pulse::ui::typography
