// app_volume.h - One app's own volume (Core Audio sessions on every active output device): the wheel and
// Ctrl+click on its Dock icon, and the 应用 rows of the Dock's volume panel. The system volume is not touched.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string>
#include <vector>

namespace pulse::desktop::live {

struct AppVolumeResult {
    bool found = false; // the app has at least one live audio session
    int sessions = 0;
    int pct = 0;        // after the step
    bool muted = false;
    bool playing = false; // one of its sessions sounds now
};

// Which sessions are an app's: those of its windows' processes, of any process running one of its programs
// (players such as 网易云音乐 and browsers render audio in a child process), or of its package.
struct AudioAppMatch {
    std::vector<DWORD> pids;
    std::vector<std::wstring> exe_paths;
    std::wstring aumid;
    bool empty() const noexcept { return pids.empty() && exe_paths.empty() && aumid.empty(); }
};
bool AudioSessionMatches(const AudioAppMatch& app, DWORD pid, const std::wstring& exe_path, const std::wstring& aumid);

// Changes an app's own sessions on every active output device. COM must be initialised on the calling thread.
//
// `delta_pct` moves every matching session by the same amount, keeping their balance; as in Windows' mixer,
// reaching 0 mutes and turning up unmutes. `toggle_mute` mutes them all, or unmutes them all when all are
// muted. `only_if_playing`: change nothing unless one of them sounds now (`found` is then false). The result
// is read back after the change: the loudest session's level, muted when every session is.
AppVolumeResult ChangeAppAudio(const AudioAppMatch& app, int delta_pct, bool toggle_mute, bool only_if_playing) noexcept;

// The same without mute or the playing rule, for the now-playing icon's wheel: the sessions of `pids` or of
// the program `exe_path`; 0 only reads.
AppVolumeResult StepAppVolume(const std::vector<DWORD>& pids, const std::wstring& exe_path, int delta_pct) noexcept;

// The executable name without folder or ".exe", lower-case: how sessions are matched to an app.
std::wstring AppVolumeExeStem(const std::wstring& path);

// --- the volume panel's 应用 rows ---

// One program with an audio session (all its sessions together), or Windows' system sounds.
struct AudioAppEntry {
    std::wstring key;       // the program's path in lower case; "#system" for system sounds
    std::wstring exe_path;  // for its icon
    std::wstring name;      // the session's own name, else the program's description, else its file name
    int pct = 100;          // the loudest of its sessions
    bool muted = false;     // every session muted
    bool playing = false;   // one of them sounds now
    bool system = false;
    bool operator==(const AudioAppEntry&) const noexcept = default;
};
inline constexpr wchar_t kSystemSoundsKey[] = L"#system";
inline constexpr size_t kDockAudioAppRows = 6; // the volume panel shows at most this many

// The programs with an audio session now: playing ones first, then by name, at most `max_apps`, and system
// sounds last. COM must be initialised on the calling thread.
std::vector<AudioAppEntry> ListAudioApps(size_t max_apps) noexcept;
// Every session of the program `key` (an AudioAppEntry::key). A level above 0 unmutes, 0 mutes.
bool SetAudioAppVolume(const std::wstring& key, int pct) noexcept;
bool SetAudioAppMute(const std::wstring& key, bool mute) noexcept;

// --- pure parts, for the unit test ---

// One session's level after a step of `delta_pct` (Windows' mixer rules, above).
struct AppAudioLevel {
    float level = 0.0f;
    bool muted = false;
};
AppAudioLevel StepAppAudioLevel(float level, bool muted, int delta_pct) noexcept;

// What is known about one session.
struct AudioSessionFacts {
    std::wstring exe_path;  // empty for system sounds
    std::wstring name;      // already resolved (see AudioAppEntry::name)
    float level = 1.0f;
    bool muted = false;
    bool playing = false;
    bool system = false;
};
// Sessions to panel rows, one per program, ordered as ListAudioApps.
std::vector<AudioAppEntry> MergeAudioSessions(const std::vector<AudioSessionFacts>& sessions, size_t max_apps);

} // namespace pulse::desktop::live
