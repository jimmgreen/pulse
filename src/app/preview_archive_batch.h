#pragma once

#include "../../sdk/native/include/pulse/abi.h"
#include "extensions/vfs_path.h"
#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <map>
#include <set>

namespace pulse::app {

// Providers rebase a selection from a single parent. Keep that behavior for a
// single group; for a mixed tree selection retain its parents under staging.
template<class Extract>
PulseStatus ExtractPreviewBatch(const std::vector<std::wstring>& members, const std::filesystem::path& dest,
                                const Extract& extract) {
    struct ByName {
        bool operator()(const std::wstring& a, const std::wstring& b) const {
            return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
        }
    };
    std::map<std::wstring, std::vector<std::wstring>, ByName> groups;
    std::set<std::wstring, ByName> picks, parents;
    if (members.empty()) return PULSE_ERROR_ARGUMENT;
    for (const auto& member : members) {
        size_t pos = 0;
        while (true) {
            const size_t next = member.find(L'\\', pos);
            const auto part = member.substr(pos, next - pos);
            std::string utf8;
            if (!extensions::vfs::WideToUtf8Strict(part, utf8) || !extensions::vfs::IsValidVfsEntryName(utf8) ||
                part.back() == L'.' || part.back() == L' ') return PULSE_ERROR_ARGUMENT;
            auto stem = part.substr(0, part.find(L'.'));
            while (!stem.empty() && stem.back() == L' ') stem.pop_back();
            for (auto& c : stem) if (c >= L'a' && c <= L'z') c -= L'a' - L'A';
            if (stem == L"CON" || stem == L"AUX" || stem == L"NUL" || stem == L"PRN" ||
                stem == L"CONIN$" || stem == L"CONOUT$" ||
                (stem.size() == 4 && (stem.starts_with(L"COM") || stem.starts_with(L"LPT")) &&
                 wcschr(L"0123456789¹²³", stem.back()))) return PULSE_ERROR_ARGUMENT;
            if (next == std::wstring::npos) break;
            parents.insert(member.substr(0, next));
            pos = next + 1;
        }
        if (!picks.insert(member).second) return PULSE_ERROR_ARGUMENT;
        groups[pos ? member.substr(0, pos - 1) : L""].push_back(member);
    }
    for (const auto& pick : picks) if (parents.contains(pick)) return PULSE_ERROR_ARGUMENT;
    for (const auto& [parent, group] : groups) {
        auto target = dest;
        if (groups.size() > 1 && !parent.empty()) {
            for (const auto& part : std::filesystem::path(parent)) {
                target /= part;
                if (!CreateDirectoryW(target.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
                    return PULSE_ERROR_STATE;
                const auto attr = GetFileAttributesW(target.c_str());
                if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY) ||
                    (attr & FILE_ATTRIBUTE_REPARSE_POINT)) return PULSE_ERROR_STATE;
            }
        }
        const PulseStatus status = extract(group, target);
        if (status != PULSE_OK) return status;
        // Providers may skip unsupported members; never publish a partial batch.
        for (const auto& member : group) {
            const auto attr = GetFileAttributesW((target / std::filesystem::path(member).filename()).c_str());
            if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_REPARSE_POINT)) return PULSE_ERROR_STATE;
        }
    }
    return PULSE_OK;
}

}  // namespace pulse::app
