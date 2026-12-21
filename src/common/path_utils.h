// path_utils.h — Shared path helpers. Header-only on purpose: preview_host /
// shell_host / index host are separate exes and must not gain link dependencies.
#pragma once

#include "windows_path_prefix.h"

#include <cwctype>
#include <string>
#include <string_view>
#include <windows.h>
#include <shellapi.h>

namespace pulse::path {

inline bool Exists(std::wstring_view p) {
    const std::wstring path(p);
    return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

inline bool EqualInsensitive(std::wstring_view left, std::wstring_view right) {
    return CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
                                right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

// One key for all spellings _wcsicmp calls equal (it lowers each character
// alike), so paths can go in hash sets.
inline std::wstring FoldedKey(std::wstring_view p) {
    std::wstring key(p);
    for (wchar_t& c : key) c = static_cast<wchar_t>(std::towlower(c));
    return key;
}

// Shell APIs (SHCreateItemFromParsingName, IFileOperation, SHGetFileInfo)
// reject \\?\ extended paths even for short paths, while the fs layer hands
// them out for long-path support. \\?\UNC\server\share -> \\server\share,
// \\?\C:\dir -> C:\dir.
inline std::wstring StripExtendedPathPrefix(std::wstring_view p) {
    switch (detail::ClassifyExtendedDosPrefix(p)) {
    case detail::ExtendedDosPrefix::Unc:
        return std::wstring(L"\\\\") + std::wstring(p.substr(8));
    case detail::ExtendedDosPrefix::Drive: p.remove_prefix(4); break;
    case detail::ExtendedDosPrefix::None: break;
    }
    return std::wstring(p);
}

// How a path is written as text (clipboard or a UI label). The separator
// never changes the path handed to the filesystem.
enum class TextPathSeparator {
    Backslash,         // E:\dir\file
    ForwardSlash,      // E:/dir/file
    EscapedBackslash,  // E:\\dir\\file
};

inline std::wstring FormatTextPath(std::wstring_view raw, TextPathSeparator style) {
    std::wstring path = StripExtendedPathPrefix(raw);
    if (path.starts_with(L"pulse:")) return path;  // virtual paths keep their spelling
    for (wchar_t& c : path) {
        if (c == L'/') c = L'\\';
    }
    if (style == TextPathSeparator::Backslash) return path;
    std::wstring out;
    out.reserve(path.size() * (style == TextPathSeparator::EscapedBackslash ? 2 : 1));
    for (const wchar_t c : path) {
        if (c != L'\\') {
            out.push_back(c);
        } else if (style == TextPathSeparator::ForwardSlash) {
            out.push_back(L'/');
        } else {
            out.append(L"\\\\");
        }
    }
    return out;
}

// The inverse of the escaped style: a path typed or shown with doubled
// separators returns to one separator, so it can be navigated or re-formatted.
inline std::wstring CollapseTextPathSeparators(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    size_t i = 0;
    if (text.size() >= 2 && text[0] == L'\\' && text[1] == L'\\') {  // UNC keeps its pair
        out.append(L"\\\\");
        i = 2;
    }
    while (i < text.size()) {
        const wchar_t c = text[i];
        if (c == L'\\' || c == L'/') {
            while (i < text.size() && (text[i] == L'\\' || text[i] == L'/')) ++i;
            if (out.empty() || out.back() != L'\\') out.push_back(L'\\');
        } else {
            out.push_back(c);
            ++i;
        }
    }
    return out;
}

// Long paths get the \\?\ form so Win32 file APIs accept deep trees (>240 chars).
inline std::wstring ExtendForApi(std::wstring_view p) {
    if (p.size() < 240 || p.starts_with(L"\\\\?\\") || p.starts_with(L"\\??\\") || p.starts_with(L"\\\\.\\"))
        return std::wstring(p);
    if (p.starts_with(L"\\\\")) return std::wstring(L"\\\\?\\UNC\\") + std::wstring(p.substr(2));
    if (p.size() >= 3 && p[1] == L':' && p[2] == L'\\' &&
        ((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z')))
        return std::wstring(L"\\\\?\\") + std::wstring(p);
    return std::wstring(p);
}

} // namespace pulse::path
