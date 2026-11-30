// file_clipboard.h - Desktop items on the clipboard as files, the way Explorer puts them there.
#pragma once
#include <windows.h>
#include <shlobj.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace pulse::desktop {

// CF_HDROP with the paths plus "Preferred DropEffect" (DROPEFFECT_COPY, or DROPEFFECT_MOVE for a
// cut), so Explorer, other file managers and chat apps can paste the files themselves. `owner` must
// be a window of this thread: with no owner, EmptyClipboard leaves no owner and SetClipboardData
// fails. Returns false and leaves the clipboard untouched when nothing could be written.
inline bool WriteFilesToClipboard(HWND owner, const std::vector<std::wstring>& paths, bool cut) noexcept {
    if (!owner || paths.empty()) return false;
    size_t chars = 1; // the list ends with an empty string
    for (const auto& p : paths) {
        if (p.empty() || p.find(L'\0') != std::wstring::npos) return false;
        chars += p.size() + 1;
    }
    HGLOBAL drop = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + chars * sizeof(wchar_t));
    HGLOBAL effect = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DWORD));
    const auto release = [&] {
        if (drop) GlobalFree(drop);
        if (effect) GlobalFree(effect);
    };
    if (!drop || !effect) {
        release();
        return false;
    }
    auto* files = static_cast<DROPFILES*>(GlobalLock(drop));
    auto* preferred = static_cast<DWORD*>(GlobalLock(effect));
    if (!files || !preferred) {
        if (files) GlobalUnlock(drop);
        if (preferred) GlobalUnlock(effect);
        release();
        return false;
    }
    files->pFiles = sizeof(DROPFILES);
    files->fWide = TRUE;
    auto* out = reinterpret_cast<wchar_t*>(reinterpret_cast<uint8_t*>(files) + sizeof(DROPFILES));
    for (const auto& p : paths) {
        std::memcpy(out, p.c_str(), p.size() * sizeof(wchar_t));
        out += p.size() + 1;
    }
    *preferred = cut ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
    GlobalUnlock(drop);
    GlobalUnlock(effect);

    // Another process can hold the clipboard for a moment (clipboard managers, RDP).
    bool opened = false;
    for (int attempt = 0; attempt < 20 && !(opened = OpenClipboard(owner) != FALSE); ++attempt) Sleep(5);
    if (!opened) {
        release();
        return false;
    }
    const UINT effect_format = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    if (!effect_format || !EmptyClipboard() || !SetClipboardData(CF_HDROP, drop)) {
        CloseClipboard();
        release();
        return false;
    }
    drop = nullptr; // owned by the clipboard now
    if (!SetClipboardData(effect_format, effect)) {
        // Without the effect a cut would paste as a copy: publish nothing rather than that.
        EmptyClipboard();
        CloseClipboard();
        release();
        return false;
    }
    CloseClipboard();
    return true;
}

} // namespace pulse::desktop
