#include "dialog_legacy_delivery.h"
#include <algorithm>
#include <string_view>

namespace pulse::dialog_auto {
namespace {
constexpr std::wstring_view kTree = L"\\Pulse\\DialogBridge\\";
constexpr std::wstring_view kRelease = L"1.0.60-delivery-";
constexpr std::wstring_view kBundle = L"\\DialogBridge\\";
// Release manifest hashes recorded in docs/dialog-takeover-20261110.md.
constexpr std::string_view kManifest64 = "1cf6021fb89bdc29c9230c4dd9ebcf1180deedab06a90bad5cbea4da433f5e83";
constexpr std::string_view kManifest32 = "de27d3f7f8ceb9092a3a2a49b5be08c0d5cfab991619f99a50cb00496a977075";
bool Equal(std::wstring_view a, std::wstring_view b) noexcept {
    return a.size() == b.size() && CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
        b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}
}
bool IsLegacyDeliveryName(std::wstring_view name) noexcept {
    return name.size() == kRelease.size() + 32 && Equal(name.substr(0, kRelease.size()), kRelease) &&
        std::all_of(name.begin() + kRelease.size(), name.end(), [](wchar_t c) {
            return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
        });
}
bool InLegacyDeliveryTree(const std::wstring& local, const std::wstring& path) {
    const std::wstring_view p(path);
    return !local.empty() && p.size() > local.size() + kTree.size() &&
        Equal(p.substr(0, local.size()), local) && Equal(p.substr(local.size(), kTree.size()), kTree);
}
bool InNamedLegacyDelivery(const std::wstring& local, const std::wstring& path) {
    if (!InLegacyDeliveryTree(local, path)) return false;
    const auto suffix = std::wstring_view(path).substr(local.size() + kTree.size());
    return IsLegacyDeliveryName(suffix.substr(0, suffix.find(L'\\')));
}
bool TryLeaseLegacyDelivery(const std::wstring& local, Architecture arch, const std::wstring& path,
    dialog_bundle::BundleLease& lease, DWORD* error) {
    lease = {};
    if (error) *error = ERROR_INVALID_DATA;
    if (!InLegacyDeliveryTree(local, path) ||
        (arch != Architecture::X64 && arch != Architecture::X86)) return false;
    auto suffix = std::wstring_view(path).substr(local.size() + kTree.size());
    const auto pin = arch == Architecture::X64 ? kManifest64 : kManifest32;
    const std::wstring hash(pin.begin(), pin.end());
    const std::wstring leaf = L"\\" + std::wstring(DllNameFor(arch));
    if (suffix.size() != kRelease.size() + 32 + kBundle.size() + hash.size() + leaf.size() ||
        !IsLegacyDeliveryName(suffix.substr(0, kRelease.size() + 32))) return false;
    suffix.remove_prefix(kRelease.size() + 32);
    if (!Equal(suffix.substr(0, kBundle.size()), kBundle) ||
        !Equal(suffix.substr(kBundle.size(), hash.size()), hash) || !Equal(suffix.substr(kBundle.size() + hash.size()), leaf))
        return false;
    const DWORD verified = dialog_bundle::VerifyBundle(path.substr(0, path.size() - leaf.size()), pin, lease);
    if (error) *error = verified;
    return verified == ERROR_SUCCESS;
}
}
