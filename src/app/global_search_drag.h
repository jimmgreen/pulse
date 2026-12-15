#pragma once

#include "../common/path_utils.h"

#include <oleidl.h>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::app {

inline constexpr bool IsAsciiDriveLetter(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

// Normalizes an index/search result path for Win32/OLE CF_HDROP & UI display:
// strips \\?\ and \\?\UNC\, including bare drive roots like \\?\D:, and ensures X: -> X:\.
inline std::wstring NormalizeGlobalSearchDragPath(std::wstring_view raw) {
    if (raw.empty()) return {};
    std::wstring s = path::StripExtendedPathPrefix(raw);
    if (s.size() >= 6 && s.starts_with(L"\\\\?\\") &&
        IsAsciiDriveLetter(s[4]) && s[5] == L':') {
        s.erase(0, 4);
    }
    if (s.size() == 2 && IsAsciiDriveLetter(s[0]) && s[1] == L':') {
        s.push_back(L'\\');
    }
    return s;
}

inline bool IsDriveRootPath(std::wstring_view p) {
    const std::wstring norm = NormalizeGlobalSearchDragPath(p);
    return norm.size() == 3 && IsAsciiDriveLetter(norm[0]) && norm[1] == L':' && norm[2] == L'\\';
}

struct GlobalSearchDragRowView {
    std::wstring path;
    std::wstring recycle_path;
    bool app = false;
};

struct GlobalSearchDragPayload {
    std::vector<std::wstring> paths;
    DWORD allowed_effects = 0;
};

inline bool IsDragEligibleSearchRow(const GlobalSearchDragRowView& row) noexcept {
    return !row.app && row.recycle_path.empty() && !row.path.empty() &&
           !std::wstring_view(row.path).starts_with(L"pulse:");
}

inline GlobalSearchDragPayload BuildGlobalSearchDragPayload(
    const std::vector<GlobalSearchDragRowView>& rows,
    int drag_index,
    const std::vector<std::wstring>& marked_paths,
    bool command_mode,
    bool stale) {
    GlobalSearchDragPayload payload;
    if (command_mode || stale || drag_index < 0 || static_cast<size_t>(drag_index) >= rows.size()) {
        return payload;
    }
    const auto& clicked = rows[static_cast<size_t>(drag_index)];
    if (!IsDragEligibleSearchRow(clicked)) {
        return payload;
    }
    const std::wstring clicked_norm = NormalizeGlobalSearchDragPath(clicked.path);
    if (clicked_norm.empty()) {
        return payload;
    }

    auto append_unique = [&](const std::wstring& candidate) {
        const std::wstring norm = NormalizeGlobalSearchDragPath(candidate);
        if (norm.empty() || std::wstring_view(norm).starts_with(L"pulse:")) return;
        for (const auto& existing : payload.paths) {
            if (path::EqualInsensitive(existing, norm)) return;
        }
        payload.paths.push_back(norm);
    };

    bool clicked_is_marked = false;
    for (const auto& m : marked_paths) {
        if (path::EqualInsensitive(NormalizeGlobalSearchDragPath(m), clicked_norm)) {
            clicked_is_marked = true;
            break;
        }
    }

    if (clicked_is_marked) {
        for (const auto& m : marked_paths) {
            append_unique(m);
        }
    }
    if (payload.paths.empty()) {
        payload.paths.push_back(clicked_norm);
    }

    bool any_drive_root = false;
    for (const auto& p : payload.paths) {
        if (IsDriveRootPath(p)) {
            any_drive_root = true;
            break;
        }
    }
    payload.allowed_effects = any_drive_root ? DROPEFFECT_COPY : (DROPEFFECT_COPY | DROPEFFECT_MOVE);
    return payload;
}

} // namespace pulse::app
