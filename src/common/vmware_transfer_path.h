#pragma once
#include <algorithm>
#include <string_view>

namespace pulse::common {

// VMware Tools publishes guest-local transfer names even when Pulse has a
// different TEMP (or the profile above Temp is spelled with an 8.3 alias).
inline bool IsVmwareTransferPath(std::wstring_view path) {
    const auto lower = [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? c + 32 : c; };
    const auto equals = [&](std::wstring_view a, std::wstring_view b) {
        return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
            [&](wchar_t x, wchar_t y) { return lower(x) == lower(y); });
    };
    const auto digit = [](wchar_t c) { return c >= L'0' && c <= L'9'; };
    if (path.starts_with(L"\\\\?\\")) path.remove_prefix(4);
    if (path.size() < 4 || lower(path[0]) < L'a' || lower(path[0]) > L'z' ||
        path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) return false;
    path.remove_prefix(3);
    unsigned matched = 0;
    for (;;) {
        const auto sep = path.find_first_of(L"\\/");
        const auto part = path.substr(0, sep);
        if (part.empty() || part.back() == L'.' || part.back() == L' ' ||
            part.find_first_of(L":*?\"<>|") != part.npos || part.find(L'\0') != part.npos) return false;
        if (matched >= 4) {
            if (sep == path.npos) return true;
        } else {
            bool ok = false;
            if (matched == 1 && equals(part.substr(0, 7), L"vmware-")) {
                const auto dash = part.rfind(L'-');
                ok = dash > 7 && dash + 1 < part.size() &&
                    std::all_of(part.begin() + dash + 1, part.end(), digit);
            } else if (matched == 2) ok = equals(part, L"VMwareDnD");
            else if (matched == 3) ok = part.size() == 8 &&
                std::all_of(part.begin(), part.end(), [&](wchar_t c) {
                    return digit(c) || (lower(c) >= L'a' && lower(c) <= L'f');
                });
            matched = ok ? matched + 1 : (equals(part, L"Temp") ? 1u : 0u);
            if (sep == path.npos) return false;
        }
        path.remove_prefix(sep + 1);
    }
}

} // namespace pulse::common
