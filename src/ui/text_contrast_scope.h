#pragma once

#include "GlassTokens.h"

namespace pulse::ui {
inline bool TextOptimizationBaselineForTest() noexcept {
#ifdef PULSE_WITH_SELFTEST
    static const bool baseline = [] {
        wchar_t value[4]{};
        return GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", nullptr, 0) > 0 &&
            GetEnvironmentVariableW(L"PULSE_TEST_TEXT_BASELINE", value, ARRAYSIZE(value)) == 1 && value[0] == L'1';
    }();
    return baseline;
#else
    return false;
#endif
}
} // namespace pulse::ui
