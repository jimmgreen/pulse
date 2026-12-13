#pragma once
#include <windows.h>

namespace pulse::ops {
// One instance per DeleteItem. Aggregate progress can count descendants and
// cannot establish whether a particular requested root was removed.
struct ShellDeleteResult {
    HRESULT outcome = E_PENDING;
    bool seen = false;

    void Post(HRESULT hr) {
        if (seen) { outcome = E_UNEXPECTED; return; }
        seen = true;
        outcome = hr == S_OK || FAILED(hr) ? hr : HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
    }
    HRESULT Verify() const { return seen ? outcome : HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY); }
};

inline HRESULT CheckShellDelete(HRESULT performed, HRESULT query, BOOL aborted, HRESULT item, bool& cancelled) {
    constexpr HRESULT stopped = HRESULT_FROM_WIN32(ERROR_CANCELLED);
    cancelled = cancelled || (query == S_OK && aborted) || performed == stopped ||
                performed == E_ABORT || item == stopped || item == E_ABORT;
    if (FAILED(performed)) return performed;
    if (query != S_OK) return FAILED(query) ? query : E_UNEXPECTED;
    if (cancelled) return stopped;
    if (FAILED(item)) return item;
    return performed == S_OK ? S_OK : HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY);
}
} // namespace pulse::ops
