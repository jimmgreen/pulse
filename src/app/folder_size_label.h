#pragma once
#include "folder_sizes.h"
#include "../common/localization.h"
#include "../common/text_format.h"

namespace pulse::app {
// An advertised lower bound must round down: 2047 bytes is not >= 2.0 KB.
inline std::wstring LowerBoundSize(uint64_t bytes) {
    constexpr const wchar_t* units[] = {L"B", L"KB", L"MB", L"GB", L"TB"};
    size_t unit = 0;
    uint64_t scale = 1;
    while (unit + 1 < std::size(units) && bytes / scale >= 1024) {
        ++unit;
        scale *= 1024;
    }
    if (!unit) return format::ByteSize(bytes);
    return std::to_wstring(bytes / scale) + L"." + std::to_wstring((bytes % scale) * 10 / scale)
        + L" " + units[unit];
}

inline bool EstimatedSize(const FolderSizeValue& value) {
    return value.state == FolderSizeState::Cached || value.source != FolderSizeSource::Scan;
}

struct FolderSizeCell {
    std::wstring text;
    bool muted = false, pending = false, idle = false;
};

inline FolderSizeCell PresentFolderSize(const FolderSizeValue& value, const FolderSizeWork& work,
                                       bool expects_auto) {
    if (value.has_value) {
        // A cached partial is a lower bound on an old snapshot, not on today's tree.
        if (value.partial && value.state == FolderSizeState::Cached)
            return {l10n::Get(l10n::StringId::Cache) + L" \u2265 " + LowerBoundSize(value.bytes), true};
        if (value.partial) return {L"\u2265 " + LowerBoundSize(value.bytes), true};
        if (EstimatedSize(value)) return {L"\u2248 " + format::ByteSize(value.bytes), true};
        return {format::ByteSize(value.bytes)};
    }
    if ((work.activity == FolderSizeActivity::Scanning || work.activity == FolderSizeActivity::Deferred) &&
        (work.entries || work.bytes)) return {L"\u2265 " + LowerBoundSize(work.bytes), true};
    if (work.activity == FolderSizeActivity::Scanning ||
        (work.activity == FolderSizeActivity::Queued && work.manual))
        return {l10n::Get(l10n::StringId::Calculating), true};
    if (work.activity == FolderSizeActivity::Failed || value.state == FolderSizeState::Unavailable)
        return {l10n::Get(l10n::StringId::Unavailable), true};
    if (work.activity == FolderSizeActivity::Queued || (work.activity == FolderSizeActivity::Idle && expects_auto))
        return {L"", false, true};
    return {L"\u2014", true, false, true};
}
}
