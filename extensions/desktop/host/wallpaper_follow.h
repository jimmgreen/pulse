// wallpaper_follow.h - whether Windows' wallpaper is now one the user chose while a Pulse preset is the
// desktop's (the preset is applied by setting Windows' wallpaper to a picture of it). Then Pulse follows the
// user: the desktop shows that picture, the glass must sample it, and leaving Pulse must not put back the
// wallpaper from before.
#pragma once

#include <cwctype>
#include <string_view>

namespace pulse::desktop::host {

inline bool SameWallpaperPath(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    return true;
}

// `current`: Windows' wallpaper now; `preset_picture`: the picture Pulse writes for its presets;
// `last_seen`: Windows' wallpaper the last time this was asked (empty: never asked, nothing to compare).
// Only a change counts: a preset that failed to apply leaves the old wallpaper, which is not a new choice.
inline bool UserChoseSystemWallpaper(bool preset_active, std::wstring_view current, std::wstring_view preset_picture,
                                     std::wstring_view last_seen) noexcept {
    if (!preset_active || current.empty() || last_seen.empty()) return false;
    if (SameWallpaperPath(current, preset_picture)) return false;   // our own preset going on
    return !SameWallpaperPath(current, last_seen);
}

}  // namespace pulse::desktop::host
