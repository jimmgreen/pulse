#pragma once

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pulse::index::artifact_paths {

inline std::vector<std::wstring> LowerParts(const std::filesystem::path& relative) {
    std::vector<std::wstring> parts;
    for (const auto& component : relative) {
        auto part = component.wstring();
        std::transform(part.begin(), part.end(), part.begin(), towlower);
        parts.push_back(std::move(part));
    }
    return parts;
}

inline bool HexId(std::wstring_view name) {
    return name.size() == 16 && name.find_first_not_of(L"0123456789abcdef") == std::wstring_view::npos;
}

inline bool IsShardDirectory(const std::vector<std::wstring>& parts) {
    return (parts.size() == 1 && (parts[0] == L"v9" || parts[0] == L"volumes")) ||
        (parts.size() == 2 && ((parts[0] == L"v9" && parts[1] == L"volumes") ||
            ((parts[0] == L"v9" || parts[0] == L"volumes") && HexId(parts[1])))) ||
        (parts.size() == 3 && parts[0] == L"v9" && parts[1] == L"volumes" && HexId(parts[2]));
}

inline bool IsFilenameIndexFile(const std::vector<std::wstring>& parts) {
    if (parts.size() == 1) {
        const auto& name = parts[0];
        return name == L"pulse-index.bin" || name == L"pulse-index.bin.tmp" || name == L"pulse-index.dlt" ||
            (name.size() == 17 && name.starts_with(L"pulse-index-") && name.ends_with(L".dlt") &&
             name[12] >= L'a' && name[12] <= L'z');
    }
    const bool shard = (parts.size() == 3 && (parts[0] == L"v9" || parts[0] == L"volumes") && HexId(parts[1])) ||
        (parts.size() == 4 && parts[0] == L"v9" && parts[1] == L"volumes" && HexId(parts[2]));
    if (!shard) return false;
    std::wstring_view name = parts.back();
    if (name.ends_with(L".tmp")) name.remove_suffix(4);
    return name == L"base-a.bin" || name == L"base-b.bin" || name == L"manifest.json" ||
        name == L"wal-a.log" || name == L"wal-b.log";
}

} // namespace pulse::index::artifact_paths
