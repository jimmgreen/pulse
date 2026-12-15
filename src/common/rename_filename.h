#pragma once
#include <array>
#include <string>
#include <string_view>

namespace pulse {

// Why a name cannot be used, so a failed rename can say so.
enum class RenameFilenameIssue { None, Empty, InvalidCharacter, TrailingDotOrSpace, Reserved };

inline RenameFilenameIssue RenameFilenameProblem(std::wstring_view name) noexcept {
    if (name.empty()) return RenameFilenameIssue::Empty;
    size_t dot = name.size();
    for (size_t i = 0; i < name.size(); ++i) {
        const wchar_t c = name[i];
        if (static_cast<unsigned int>(c) < 32u || c == L'\\' || c == L'/' || c == L':' ||
            c == L'*' || c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|') {
            return RenameFilenameIssue::InvalidCharacter;
        }
        if (c == L'.' && dot == name.size()) dot = i;
    }
    // Also covers "." and "..".
    if (name.back() == L'.' || name.back() == L' ') return RenameFilenameIssue::TrailingDotOrSpace;
    std::wstring_view stem = name.substr(0, dot);
    while (!stem.empty() && stem.back() == L' ') stem.remove_suffix(1);
    if (stem.size() < 3 || stem.size() > 7) return RenameFilenameIssue::None;
    std::array<wchar_t, 7> buf{};
    for (size_t i = 0; i < stem.size(); ++i) {
        const wchar_t c = stem[i];
        buf[i] = (c >= L'a' && c <= L'z') ? static_cast<wchar_t>(c - (L'a' - L'A')) : c;
    }
    const std::wstring_view upper(buf.data(), stem.size());
    if (upper == L"CON" || upper == L"PRN" || upper == L"AUX" || upper == L"NUL" ||
        upper == L"CONIN$" || upper == L"CONOUT$") {
        return RenameFilenameIssue::Reserved;
    }
    if (upper.size() == 4 && (upper.starts_with(L"COM") || upper.starts_with(L"LPT")) &&
        ((upper[3] >= L'1' && upper[3] <= L'9') || upper[3] == L'\u00b9' ||
         upper[3] == L'\u00b2' || upper[3] == L'\u00b3')) {
        return RenameFilenameIssue::Reserved;
    }
    return RenameFilenameIssue::None;
}

inline bool IsRenameFilename(std::wstring_view name) noexcept {
    return RenameFilenameProblem(name) == RenameFilenameIssue::None;
}

} // namespace pulse
