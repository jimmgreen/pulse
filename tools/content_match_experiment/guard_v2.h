#pragma once
#include "match_kernel.h"

namespace pulse::match_experiment {
// Leave all exact matches to MSVC's already-vectorized std::search and leave
// short patterns/windows to the production path. Only build a shift table
// after ruling out eight common early positions using the existing CRT map.
template<class F>
inline size_t GuardedFind(F find, const Code* h, size_t n, const Code* p, size_t m, const Fold* fold) {
    if (!fold || m < 8 || m > 128 || n < 512 || m > n) return fallback;
    for (size_t j = 0; j < m; ++j)
        if (p[j] >= 128) return fallback;
    constexpr size_t prefix = 8; // n >= 512, m <= 128, so all eight starts fit.
    for (size_t i = 0; i < prefix; ++i) {
        size_t j = 0;
        for (; j < m; ++j) {
            const Code c = h[i+j];
            if (c >= 128) return fallback;
            if (fold[c] != fold[p[j]]) break;
        }
        if (j == m) return i;
    }
    const size_t result = find(h+prefix,n-prefix,p,m,fold);
    return result == miss || result == fallback ? result : prefix + result;
}
}
