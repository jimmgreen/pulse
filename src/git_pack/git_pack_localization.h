#pragma once
#include "../common/localization.h"

namespace pulse::git_pack {
// The packaged code has its own /MT statics. String resources are supplied by
// the matching main program; initialize that resource handle once across all
// command workers and window sessions in the package.
inline void SelectLanguage(DWORD value) {
    const auto locale = value >= static_cast<DWORD>(l10n::Language::ZhCN) &&
                        value <= static_cast<DWORD>(l10n::Language::ZhTW)
        ? static_cast<l10n::Language>(value) : l10n::Language::System;
    const auto preference = l10n::LanguageId(locale);
    static const bool initialized = (l10n::Initialize(GetModuleHandleW(nullptr), preference), true);
    (void)initialized;
    l10n::SetLanguage(preference);
}
} // namespace pulse::git_pack
