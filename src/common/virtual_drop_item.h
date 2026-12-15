// virtual_drop_item.h — Shared validated representation and path rules for
// OLE virtual file drops (CFSTR_FILEDESCRIPTORW/A + CFSTR_FILECONTENTS).
#pragma once

#include "rename_filename.h"

#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <cwctype>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace pulse {

inline constexpr size_t kMaxVirtualDropItems = 65536;

struct VirtualDropItem {
    LONG descriptor_index = -1;
    std::wstring relative_path; // '\\'-separated relative path, each segment validated by IsRenameFilename
    bool is_dir = false;
    bool has_size = false;
    bool has_write_time = false;
    uint64_t file_size = 0;
    FILETIME last_write_time{};
    bool rewind_stream = false; // Selected provider uses an EOF-positioned FILECONTENTS stream.
};

inline std::wstring FoldVirtualPathKey(std::wstring_view path) {
    std::wstring key(path);
    for (wchar_t& c : key) {
        c = static_cast<wchar_t>(std::towlower(c));
    }
    return key;
}

// Normalizes '/' -> '\\', strips a single trailing separator when `is_dir`,
// and validates every path segment with IsRenameFilename (rejecting empty
// segments, leading separators, drive letters, colons, '.'/'..', control
// characters, trailing dots/spaces, and reserved Windows device names).
// Returns empty string when invalid.
inline std::wstring NormalizeVirtualRelativePath(std::wstring_view raw, bool is_dir) {
    if (raw.empty()) return {};
    if (raw.front() == L'\\' || raw.front() == L'/') return {};

    if (is_dir && (raw.back() == L'\\' || raw.back() == L'/')) {
        raw.remove_suffix(1);
    }
    if (raw.empty()) return {};
    if (raw.back() == L'\\' || raw.back() == L'/') return {};

    std::wstring out;
    out.reserve(raw.size());
    size_t pos = 0;
    while (pos <= raw.size()) {
        const size_t sep = raw.find_first_of(L"\\/", pos);
        const size_t end = (sep == std::wstring_view::npos) ? raw.size() : sep;
        const std::wstring_view segment = raw.substr(pos, end - pos);
        if (segment.empty() || segment == L"." || segment == L"..") return {};
        std::wstring seg_str(segment);
        if (!IsRenameFilename(seg_str)) return {};
        if (!out.empty()) out.push_back(L'\\');
        out.append(seg_str);
        if (sep == std::wstring_view::npos) break;
        pos = sep + 1;
    }
    return out;
}

// Validates a complete batch of virtual drop items in O(total path length):
// - Non-empty and <= kMaxVirtualDropItems
// - Every item has a normalized safe relative_path (and descriptor_index >= 0 for files)
// - Case-folded deduplication across all entries
// - No file/directory conflict (a path cannot be both a file and a directory/ancestor)
inline bool ValidateVirtualDropTree(const std::vector<VirtualDropItem>& items) {
    if (items.empty() || items.size() > kMaxVirtualDropItems) return false;
    std::unordered_set<std::wstring> seen_entries;
    std::unordered_set<std::wstring> file_paths;
    std::unordered_set<std::wstring> dir_paths;
    seen_entries.reserve(items.size());
    file_paths.reserve(items.size());

    for (const auto& item : items) {
        if (!item.is_dir && item.descriptor_index < 0) return false;
        const std::wstring normalized = NormalizeVirtualRelativePath(item.relative_path, item.is_dir);
        if (normalized.empty() || normalized != item.relative_path) return false;

        const std::wstring folded = FoldVirtualPathKey(normalized);
        if (!seen_entries.insert(folded).second) return false;

        if (item.is_dir) {
            if (file_paths.count(folded) != 0) return false;
            dir_paths.insert(folded);
        } else {
            if (dir_paths.count(folded) != 0) return false;
            file_paths.insert(folded);
        }

        size_t slash = folded.find(L'\\');
        while (slash != std::wstring::npos) {
            const std::wstring ancestor = folded.substr(0, slash);
            if (file_paths.count(ancestor) != 0) return false;
            dir_paths.insert(ancestor);
            slash = folded.find(L'\\', slash + 1);
        }
    }
    return true;
}

} // namespace pulse
