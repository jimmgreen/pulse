#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace pulse::match_experiment {
using Code = wchar_t;
using Fold = std::uint16_t;
static_assert(sizeof(Code) == 2);
inline constexpr size_t miss = static_cast<size_t>(-1);
inline constexpr size_t fallback = miss - 1;
extern "C" size_t pulse_rs_find(const Code*, size_t, const Code*, size_t, const Fold*);

// Horspool with a 256-bucket table. Hash collisions can only shorten a shift.
// An inspected non-ASCII haystack unit needs CRT folding: retry the entire
// window, not just its suffix. Uninspected units cannot invalidate a shift
// proven by a known trailing unit. Null fold selects exact UTF-16 matching.
inline size_t CppFind(const Code* h, size_t n, const Code* p, size_t m, const Fold* fold) {
    if (!m) return 0;
    if (m > n) return miss;
    if (fold)
        for (size_t j = 0; j < m; ++j)
            if (p[j] >= 128) return fallback;
    auto key = [fold](Code c) -> Fold { return fold ? fold[c] : static_cast<Fold>(c); };
    std::array<size_t, 256> skip;
    skip.fill(m);
    for (size_t j = 0; j + 1 < m; ++j) skip[key(p[j]) & 255] = m - 1 - j;
    const Fold last = key(p[m - 1]);
    for (size_t i = 0; i <= n - m;) {
        const Code c = h[i + m - 1];
        if (fold && c >= 128) return fallback;
        const Fold k = key(c);
        if (k == last) {
            size_t j = 0;
            for (; j + 1 < m; ++j) {
                if (fold && h[i + j] >= 128) return fallback;
                if (key(h[i + j]) != key(p[j])) break;
            }
            if (j + 1 == m) return i;
        }
        i += skip[k & 255];
    }
    return miss;
}
}
