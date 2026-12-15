#pragma once
#include <windows.h>
#include <string>

namespace pulse::legacy_delivery_maintenance {
inline constexpr wchar_t kHelper[] = L"pulse_user_maintenance.exe";
inline constexpr wchar_t kKey[] = L"Software\\Pulse\\Maintenance";
inline constexpr wchar_t kValue[] = L"LegacyDeliveryV1State";
inline constexpr wchar_t kReceipt[] = L"Pulse Setup: Legacy Delivery Maintenance Runtime";
enum class State { New, Busy, Settled };
inline bool Due(State state, bool busy_only) {
    return state == State::Busy || (!busy_only && state == State::New);
}

inline bool MediumToken() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD n = 0;
    TOKEN_ELEVATION elevation{};
    alignas(TOKEN_MANDATORY_LABEL) BYTE label[256]{};
    const bool queried = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &n) &&
        GetTokenInformation(token, TokenIntegrityLevel, label, sizeof(label), &n);
    CloseHandle(token);
    if (!queried || elevation.TokenIsElevated) return false;
    PSID sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(label)->Label.Sid;
    if (!IsValidSid(sid)) return false;
    const auto count = *GetSidSubAuthorityCount(sid);
    return count && *GetSidSubAuthority(sid, count - 1) == SECURITY_MANDATORY_MEDIUM_RID;
}

// Data, not an executable command. An older installation never acts on this value.
inline State ParseState(const std::wstring& runtime, const std::wstring& value) {
    if (value.size() != runtime.size() + 1 || _wcsicmp(value.c_str() + 1, runtime.c_str()) != 0) return State::New;
    return value.front() == L'+' ? State::Settled : value.front() == L'-' ? State::Busy : State::New;
}
inline State StateFor(const std::wstring& runtime) {
    std::wstring value(runtime.size() + 2, L'\0');
    DWORD bytes = static_cast<DWORD>(value.size() * sizeof(wchar_t));
    if (RegGetValueW(HKEY_CURRENT_USER, kKey, kValue, RRF_RT_REG_SZ, nullptr, value.data(), &bytes) ||
        bytes != value.size() * sizeof(wchar_t)) return State::New;
    value.pop_back();
    return ParseState(runtime, value);
}

inline LSTATUS SetSettled(const std::wstring& runtime, bool settled) {
    const auto value = (settled ? L"+" : L"-") + runtime;
    HKEY key = nullptr;
    auto status = RegCreateKeyExW(HKEY_CURRENT_USER, kKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
    if (status != ERROR_SUCCESS) return status;
    status = RegSetValueExW(key, kValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
        static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return status;
}
}
