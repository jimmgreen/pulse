#pragma once
#include "engine.h"
#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>

namespace engine::plan {

// Keep archive names in the existing plan, with only views in this index.
// Compare using Windows ordinal semantics, including the non-ASCII case pairs.
struct Less {
    bool operator()(std::wstring_view a, std::wstring_view b) const {
        return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_LESS_THAN;
    }
};

template<class Range, class Pick, class Utf8>
bool CheckTargets(const Range& entries, Pick pick, const Cancelled& cancelled, ExtractResult& result, Utf8 utf8) {
    std::map<std::wstring_view, bool, Less> seen;
    const auto conflict = [&](std::wstring_view name) {
        result.status = Status::InvalidInput;
        result.error = "Conflicting archive paths: " + utf8(std::wstring(name));
        return false;
    };
    size_t index = 0;
    bool nested = false;
    for (const auto& value : entries) {
        if ((index & 1023) == 0 && cancelled && cancelled()) { result.status = Status::Cancelled; return false; }
        const Entry* item = pick(value, index++);
        if (!item || item->path.empty()) continue;
        nested = nested || item->path.find(L'\\') != std::wstring::npos;
        const auto [it, added] = seen.try_emplace(item->path, item->dir);
        if (!added && !(it->second && item->dir)) return conflict(item->path);
    }
    if (!nested) return true;
    // Both "name" as a regular file and "name\child" would prevent extraction.
    std::wstring prefix;
    for (const auto& [name, directory] : seen) {
        if ((++index & 1023) == 0 && cancelled && cancelled()) { result.status = Status::Cancelled; return false; }
        if (directory) continue;
        prefix.assign(name);
        prefix.push_back(L'\\');
        const auto next = seen.lower_bound(prefix);
        if (next != seen.end() && next->first.size() >= prefix.size() &&
            !Less{}(prefix, next->first.substr(0, prefix.size()))) return conflict(name);
    }
    return true;
}

// Only report a provable gap. No guessing from equal part sizes or file age.
inline std::wstring MissingPart(const std::filesystem::path& path, const Cancelled& cancelled) {
    const auto leaf = path.filename().wstring();
    const auto dot = leaf.rfind(L'.');
    if (dot == leaf.npos) return {};
    const auto ext = leaf.substr(dot);
    size_t start = dot + 1, end = leaf.size();
    if (!_wcsicmp(ext.c_str(), L".rar")) {
        const auto part = dot ? leaf.rfind(L'.', dot - 1) : leaf.npos;
        if (part == leaf.npos || _wcsnicmp(leaf.c_str() + part, L".part", 5)) return {};
        start = part + 5;
        end = dot;
    } else if (ext.size() < 4) return {};
    auto number = [](std::wstring_view digits) {
        unsigned n = 0;
        if (digits.size() > 9) return 0u;
        for (wchar_t c : digits) {
            if (c < L'0' || c > L'9') return 0u;
            n = n * 10 + static_cast<unsigned>(c - L'0');
        }
        return n;
    };
    const auto selected = number(std::wstring_view(leaf).substr(start, end - start));
    if (!selected) return {};
    const auto prefix = leaf.substr(0, start), suffix = leaf.substr(end);
    const auto pattern = (path.parent_path() / (prefix + L"*" + suffix)).wstring();
    WIN32_FIND_DATAW data{};
    const HANDLE search = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
    if (search == INVALID_HANDLE_VALUE) return {};
    struct Guard { HANDLE h; ~Guard() { FindClose(h); } } close{search};
    std::set<unsigned> found;
    do {
        if (cancelled && cancelled()) return {};
        const std::wstring_view name(data.cFileName);
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || name.size() < prefix.size() + suffix.size() + 1 ||
            _wcsnicmp(name.data(), prefix.c_str(), prefix.size()) ||
            _wcsicmp(name.data() + name.size() - suffix.size(), suffix.c_str())) continue;
        auto digits = name.substr(start, name.size() - start - suffix.size());
        const auto n = number(digits);
        if (n && digits.size() >= end - start && (digits.size() == end - start || digits.front() != L'0')) found.insert(n);
    } while (FindNextFileW(search, &data));
    if (GetLastError() != ERROR_NO_MORE_FILES || found.size() < 2 || !found.contains(selected)) return {};
    unsigned expected = 1;
    for (unsigned actual : found) {
        if (actual != expected) {
            auto digits = std::to_wstring(expected);
            if (digits.size() < end - start) digits.insert(0, end - start - digits.size(), L'0');
            return prefix + digits + suffix;
        }
        ++expected;
    }
    return {};
}
} // namespace engine::plan
