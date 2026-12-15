#pragma once

#include <windows.h>
#include <filesystem>

namespace pulse::bench {

// A nonblocking picker paint may defer to the next frame. Keep one request
// alive until the renderer consumes it. An atom outlives a timed-out send.
inline bool CapturePickerSnapshot(HWND window, const std::filesystem::path& path) {
    constexpr auto key = L"Pulse.PickerTestSnapshot";
    DWORD pid = 0;
    if (!GetWindowThreadProcessId(window, &pid) || pid != GetCurrentProcessId() || GetPropW(window, key)) return false;
    WIN32_FILE_ATTRIBUTE_DATA before{};
    const bool existed = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &before) != FALSE;
    const auto atom = GlobalAddAtomW(path.c_str());
    if (!atom) return false;
    if (!SetPropW(window, key, reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(atom)))) {
        GlobalDeleteAtom(atom);
        return false;
    }
    const auto deadline = GetTickCount64() + 5000;
    bool captured = false;
    while (IsWindow(window) && GetTickCount64() < deadline) {
        // Request a full frame so a previous partial hover frame cannot be captured.
        InvalidateRect(window, nullptr, FALSE);
        DWORD_PTR ignored = 0;
        if (!SendMessageTimeoutW(window, WM_PAINT, 0, 0, SMTO_BLOCK | SMTO_ABORTIFHUNG, 5000, &ignored)) break;
        if (!GetPropW(window, key)) {
            WIN32_FILE_ATTRIBUTE_DATA after{};
            captured = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &after) &&
                (after.nFileSizeHigh || after.nFileSizeLow) &&
                (!existed || CompareFileTime(&before.ftLastWriteTime, &after.ftLastWriteTime) != 0);
            break;
        }
        Sleep(16);
    }
    if (RemovePropW(window, key)) GlobalDeleteAtom(atom);
    return captured;
}

} // namespace pulse::bench
