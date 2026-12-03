#pragma once
#include <windows.h>
#include <dbt.h>
#include <string_view>
#include <string>
#include <vector>

namespace pulse::app {

// unitmask belongs to the broadcast; copy its value before the message returns.
// A header-only or unrelated notification is an inventory hint, never a removal.
inline DWORD BroadcastVolumeLetters(LPARAM payload) noexcept {
    const auto* header = reinterpret_cast<const DEV_BROADCAST_HDR*>(payload);
    if (!header || header->dbch_size < sizeof(DEV_BROADCAST_VOLUME) ||
        header->dbch_devicetype != DBT_DEVTYP_VOLUME) return 0;
    return reinterpret_cast<const DEV_BROADCAST_VOLUME*>(header)->dbcv_unitmask & 0x03ffffffu;
}

inline DWORD MountedLetterBit(std::wstring_view root) noexcept {
    if (root.starts_with(L"\\\\?\\")) root.remove_prefix(4);
    if (root.size() != 3 || root[1] != L':' || (root[2] != L'\\' && root[2] != L'/')) return 0;
    wchar_t c = root.front();
    if (c >= L'a' && c <= L'z') c -= L'a' - L'A';
    return c >= L'A' && c <= L'Z' ? (1u << (c - L'A')) : 0;
}

// A completed device eject can cover several partitions. A later arrival
// on the same letter already identifies a new occupant, not the ejected disk.
inline DWORD UnreportedEjectLetters(std::wstring_view root, const std::vector<std::wstring>& mounts,
                                    DWORD already_notified) noexcept {
    DWORD letters = MountedLetterBit(root);
    for (const auto& mount : mounts) letters |= MountedLetterBit(mount);
    return letters & ~already_notified;
}

} // namespace pulse::app
