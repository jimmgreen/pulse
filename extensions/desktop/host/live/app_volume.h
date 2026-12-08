// app_volume.h - One app's own volume (Core Audio sessions on the default output device), for the
// wheel on the Dock icon of the app that plays now. The system volume is not touched.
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
    bool found = false; // the app has at least one audio session on the default output device
    int sessions = 0;
    int pct = 0;        // after the step
    bool muted = false;
};

// An audio session belongs to the app when its process is one of `pids` (the processes of the
// app's windows) or runs the same executable as `exe_path` (players such as 网易云音乐 render audio
// in a child process). `delta_pct` moves every matching session together, starting from the first
// one's level; 0 only reads. A step up unmutes. COM must be initialised on the calling thread.
AppVolumeResult StepAppVolume(const std::vector<DWORD>& pids, const std::wstring& exe_path, int delta_pct) noexcept;

// The executable name without folder or ".exe", lower-case: how sessions are matched to an app.
std::wstring AppVolumeExeStem(const std::wstring& path);

} // namespace pulse::desktop::live
