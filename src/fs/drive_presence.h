#pragma once
#include "drive_kind.h"
#include <stdexcept>

namespace pulse::fs {
inline DWORD DriveLetterBit(std::wstring_view path) {
    const wchar_t letter = DriveLetterOf(path);
    return letter ? 1ul << (letter - L'A') : 0;
}

// A failed media read is not generally a removed volume (locked disks,
// unrecoverable sectors and inaccessible network shares are still drives).
inline bool EmptyOpticalDrive(UINT type, DWORD volume_error) {
    return type == DRIVE_CDROM &&
        (volume_error == ERROR_NOT_READY || volume_error == ERROR_NO_MEDIA_IN_DRIVE);
}

// Called by the sidebar worker, which needs both visible volumes and the
// identities of empty optical slots for subsequent background polling.
template<class Add, class Probe>
DWORD EnumerateSidebarDriveRoots(Add&& add, Probe probe) {
    const DWORD logical = GetLogicalDrives();
    // A zero return indicates API failure, not that every tab lost its volume.
    if (!logical) throw std::runtime_error("GetLogicalDrives failed");
    DWORD optical = 0;
    for (unsigned i = 0; i < 26; ++i) {
        const DWORD bit = 1ul << i;
        if (!(logical & bit)) continue;
        const wchar_t root[] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', L'\0'};
        const UINT type = GetDriveTypeW(root);
        if (type == DRIVE_CDROM) optical |= bit;
        if (type == DRIVE_NO_ROOT_DIR) continue;
        if (!probe(root, type)) {
            add(root, L"", type);
            continue;
        }
        wchar_t name[MAX_PATH + 1]{};
        if (!GetVolumeInformationW(root, name, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0) &&
            EmptyOpticalDrive(type, GetLastError())) continue;
        add(root, name, type);
    }
    return optical;
}

template<class Add>
DWORD EnumerateSidebarDriveRoots(Add&& add) {
    return EnumerateSidebarDriveRoots(add, [](const wchar_t*, UINT) { return true; });
}

// Routine sidebar ticks already run on an I/O worker with critical-error
// dialogs suppressed. Probe media only for optical slots: a tray can change
// without changing the logical-letter bitmap. Unknown errors are not removal.
inline bool DriveTopologyChanged(DWORD last_present, DWORD optical_slots) {
    const DWORD logical = GetLogicalDrives();
    if (!logical) return false;
    if ((logical & ~optical_slots) != (last_present & ~optical_slots)) return true;
    DWORD present = logical;
    for (unsigned i = 0; i < 26; ++i) {
        const DWORD bit = 1ul << i;
        if (!(logical & optical_slots & bit)) continue;
        const wchar_t root[] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', L'\0'};
        if (GetDriveTypeW(root) != DRIVE_CDROM) return true;
        wchar_t name[MAX_PATH + 1]{};
        if (!GetVolumeInformationW(root, name, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0) &&
            EmptyOpticalDrive(DRIVE_CDROM, GetLastError())) present &= ~bit;
    }
    return present != last_present;
}

// Written only on the UI thread. Enumeration workers read the published mask.
// A successful eject can precede the OS drive-letter change. Don't let the
// still-present letter through until arrival, or an observed absence then return.
class DrivePresence {
public:
    void Notify(DWORD removed, DWORD arrived) {
        absent_ &= ~(arrived | (removed & ~hidden_.load()));
        hidden_ = (hidden_.load() | removed) & ~arrived;
    }
    void Reconcile(DWORD present, DWORD previous_rows) {
        const DWORD removed = previous_rows & ~present;
        const DWORD hidden = (hidden_.load() | removed) & ~(present & absent_);
        absent_ = hidden & ~present;
        hidden_ = hidden;
    }
    DWORD Hidden() const { return hidden_.load(); }
private:
    std::atomic<DWORD> hidden_{0};
    DWORD absent_ = 0;
};

inline DrivePresence& ProcessDrivePresence() {
    static DrivePresence presence;
    return presence;
}
inline DWORD RemovedDriveLetters() { return ProcessDrivePresence().Hidden(); }
} // namespace pulse::fs
