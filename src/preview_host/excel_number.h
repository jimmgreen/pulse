#pragma once

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <string>

namespace pulse::preview::excel {

inline std::wstring BuiltinFormat(unsigned id) {
    switch (id) {
    case 1: return L"0";
    case 2: return L"0.00";
    case 3: return L"#,##0";
    case 4: return L"#,##0.00";
    case 9: return L"0%";
    case 10: return L"0.00%";
    case 11: return L"0.00E+00";
    case 14: return L"yyyy-mm-dd";
    case 15: case 16: case 17: return L"yyyy-mm-dd";
    case 18: case 19: return L"hh:mm:ss";
    case 20: case 21: return L"hh:mm:ss";
    case 22: return L"yyyy-mm-dd hh:mm";
    case 37: case 38: return L"#,##0";
    case 39: case 40: return L"#,##0.00";
    case 45: case 46: case 47: return L"hh:mm:ss";
    case 49: return L"@";
    default: return {};
    }
}

// Formats a cell's cached numeric value with the parts of its number format
// that matter for reading: grouping, decimals, percent, dates and times.
inline std::wstring FormatNumber(const std::wstring& raw, const std::wstring& format, bool date1904,
                          double* numeric = nullptr) {
    wchar_t* end = nullptr;
    const double value = std::wcstod(raw.c_str(), &end);
    if (!end || *end || !std::isfinite(value)) return raw;
    if (numeric) *numeric = value;
    std::wstring f = format;
    const size_t section = f.find(L';');
    if (section != std::wstring::npos) f.resize(section);
    // Strip quoted literals, escapes and [colour]/[locale] tags for inspection.
    std::wstring plain;
    for (size_t i = 0; i < f.size(); ++i) {
        if (f[i] == L'"') { const size_t e = f.find(L'"', i + 1); if (e == std::wstring::npos) break; i = e; continue; }
        if (f[i] == L'[') { const size_t e = f.find(L']', i + 1); if (e == std::wstring::npos) break; i = e; continue; }
        if (f[i] == L'\\' || f[i] == L'_' || f[i] == L'*') { ++i; continue; }
        plain += static_cast<wchar_t>(std::towlower(f[i]));
    }
    const bool has_date = plain.find(L'y') != std::wstring::npos || plain.find(L'd') != std::wstring::npos;
    const bool has_time = plain.find(L'h') != std::wstring::npos || plain.find(L's') != std::wstring::npos;
    if ((has_date || has_time) && value >= 0 && value < (date1904 ? 2957004 : 2958466)) {
        // Excel serial dates (1900 system; serial 60 is the fictional 1900-02-29).
        const double whole = std::floor(value);
        long long serial = static_cast<long long>(whole);
        long long secs = std::llround((value - whole) * 86400.0);
        if (secs == 86400) { ++serial; secs = 0; }
        if (serial >= (date1904 ? 2957004 : 2958466)) return raw;
        // Serial 1 is 1900-01-01; Excel counts a fictional 1900-02-29 (serial 60).
        const long long unix_days = date1904 ? serial - 24107 : serial - (serial >= 61 ? 25569 : 25568);
        const long long z = unix_days + 719468;
        const long long era = (z >= 0 ? z : z - 146096) / 146097;
        const long long doe = z - era * 146097;
        const long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
        long long y = yoe + era * 400;
        const long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
        const long long mp = (5 * doy + 2) / 153;
        long long d = doy - (153 * mp + 2) / 5 + 1;
        long long m = mp < 10 ? mp + 3 : mp - 9;
        if (m <= 2) ++y;
        if (!date1904 && serial == 60) { y = 1900; m = 2; d = 29; }
        wchar_t out[48];
        if (has_date && has_time)
            swprintf_s(out, L"%04lld-%02lld-%02lld %02lld:%02lld", y, m, d, secs / 3600, (secs / 60) % 60);
        else if (has_date)
            swprintf_s(out, L"%04lld-%02lld-%02lld", y, m, d);
        else
            swprintf_s(out, L"%02lld:%02lld:%02lld", secs / 3600, (secs / 60) % 60, secs % 60);
        return out;
    }
    if (plain.empty() || plain == L"general" || plain == L"@") {
        wchar_t out[48];
        swprintf_s(out, L"%.15g", value);
        return out;
    }
    const bool percent = plain.find(L'%') != std::wstring::npos;
    const bool grouping = plain.find(L",") != std::wstring::npos && plain.find(L'0') != std::wstring::npos;
    int decimals = 0;
    if (const size_t dot = plain.find(L'.'); dot != std::wstring::npos)
        for (size_t i = dot + 1; i < plain.size() && (plain[i] == L'0' || plain[i] == L'#'); ++i) ++decimals;
    if (plain.find(L'e') != std::wstring::npos) {
        wchar_t out[48];
        swprintf_s(out, L"%.*E", decimals, value);
        return out;
    }
    const double shown = percent ? value * 100.0 : value;
    wchar_t digits[64];
    swprintf_s(digits, L"%.*f", (std::min)(decimals, 12), std::fabs(shown));
    std::wstring number = digits;
    if (grouping) {
        const size_t dot = number.find(L'.');
        const size_t int_end = dot == std::wstring::npos ? number.size() : dot;
        std::wstring grouped;
        for (size_t i = 0; i < int_end; ++i) {
            if (i && (int_end - i) % 3 == 0) grouped += L',';
            grouped += number[i];
        }
        number = grouped + number.substr(int_end);
    }
    if (shown < 0 && std::llround(std::fabs(shown) * std::pow(10.0, decimals)) != 0) number = L"-" + number;
    if (percent) number += L'%';
    return number;
}

} // namespace pulse::preview::excel
