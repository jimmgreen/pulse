#pragma once

#include <string_view>

namespace pulse::preview::xlsx {

// Preserve the original token while parsing a cell formula. Quoted worksheet
// names escape an apostrophe by doubling it. No workbook or 3-D references.
inline std::wstring_view SheetPrefix(std::wstring_view& input) {
    size_t n = 0;
    if (input.starts_with(L'\'')) {
        n = 1;
        while (n < input.size() && n <= 514) {
            if (input[n++] != L'\'') continue;
            if (n == input.size() || input[n] != L'\'') break;
            ++n;
        }
    } else {
        while (n < input.size() && n <= 256) {
            const auto c = input[n];
            if (!(c >= L'A' && c <= L'Z') && !(c >= L'a' && c <= L'z') &&
                !(c >= L'0' && c <= L'9') && c != L'_' && c != L'.' && c < 128) break;
            ++n;
        }
    }
    if (!n || n >= input.size() || input[n] != L'!') return {};
    const auto token = input.substr(0, n);
    if (token.find_first_of(L"[]:\\/?*") != token.npos || (token.starts_with(L'\'') && !token.ends_with(L'\'')))
        return {};
    input.remove_prefix(n + 1);
    return token;
}

} // namespace pulse::preview::xlsx
