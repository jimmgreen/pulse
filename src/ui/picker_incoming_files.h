#pragma once

#include "folder_picker_model.h"
#include "../common/archiver_temp.h"

namespace pulse::ui {

// DragOver must stay in memory. Existence, access, links and caller vetoes are
// resolved later by the normal asynchronous validation / FileOk path.
// When `allow_placeholder` is true (DragOver only), WinRAR bare hover filenames
// and 7-Zip v23+ %TEMP%\7zE... pre-drop placeholder dirs are allowed through so
// Drop can validate the real extracted files on disk.
inline bool PickerCanUseIncomingFiles(const std::vector<std::wstring>& paths,
    PickerMode mode, const PickerOptions& options, bool multiselect,
    bool allow_placeholder = false) {
    if ((mode != PickerMode::File && mode != PickerMode::Image) || paths.empty() ||
        paths.size() > 64 || (!multiselect && paths.size() != 1)) return false;
    const std::wstring raw_temp = allow_placeholder ? common::RawTempDirectory() : std::wstring();
    const std::wstring temp_dir = allow_placeholder ? common::PlainPathForTempCheck(raw_temp, true) : std::wstring();
    for (const auto& path : paths) {
        if (allow_placeholder && common::Is7ZipPrePlaceholderDir(path, temp_dir, raw_temp)) continue;
        const bool bare_placeholder = allow_placeholder && common::IsBarePlaceholderFilename(path);
        if (!IsPickerDiskPath(path) && !bare_placeholder) return false;
        const size_t sep = path.find_last_of(L"\\/");
        const std::wstring leaf = (sep == std::wstring::npos) ? path : path.substr(sep + 1);
        if (!PickerMatchesFilter(leaf, mode, options)) return false;
    }
    return true;
}

// Using an existing file never transfers ownership to the target. In particular,
// do not answer MOVE to a source that could then delete its original file.
inline DWORD PickerUseFilesEffect(DWORD allowed) {
    return allowed & DROPEFFECT_LINK ? DROPEFFECT_LINK : allowed & DROPEFFECT_COPY ? DROPEFFECT_COPY : DROPEFFECT_NONE;
}

} // namespace pulse::ui
