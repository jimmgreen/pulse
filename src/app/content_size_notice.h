#pragma once
#include "../common/localization.h"
#include <cstdint>
#include <cwchar>
#include <string>

namespace pulse::app {
// This is a coverage warning, not a failed search. Keep valid rows available.
inline std::wstring ContentSizeLimitNotice(uint64_t files) {
    if (!files) return {};
    wchar_t text[160]{};
    swprintf_s(text, l10n::Get(l10n::StringId::ContentSkippedOversizeFormat).c_str(),
               static_cast<unsigned long long>(files));
    return text;
}
} // namespace pulse::app
