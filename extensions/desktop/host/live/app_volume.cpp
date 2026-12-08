#include "host/live/app_volume.h"

#include <audioclient.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <appmodel.h>
#include <shlwapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <functional>
#include <map>
#include <mutex>

#pragma comment(lib, "version.lib")
#pragma comment(lib, "shlwapi.lib")

using Microsoft::WRL::ComPtr;

namespace pulse::desktop::live {

std::wstring AppVolumeExeStem(const std::wstring& path) {
    std::wstring s = path;
    if (const size_t slash = s.find_last_of(L"\\/"); slash != std::wstring::npos) s.erase(0, slash + 1);
    for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
    if (s.size() > 4 && s.compare(s.size() - 4, 4, L".exe") == 0) s.resize(s.size() - 4);
    return s;
}

AppAudioLevel StepAppAudioLevel(float level, bool muted, int delta_pct) noexcept {
    AppAudioLevel out{std::clamp(level, 0.0f, 1.0f), muted};
    if (delta_pct == 0) return out;
    const int pct = std::clamp(static_cast<int>(std::lround(out.level * 100.0f)) + delta_pct, 0, 100);
    out.level = static_cast<float>(pct) / 100.0f;
    if (delta_pct > 0) out.muted = false;   // turning up unmutes, as in Windows' mixer
    if (pct == 0) out.muted = true;         // and all the way down mutes
    return out;
}

std::vector<AudioAppEntry> MergeAudioSessions(const std::vector<AudioSessionFacts>& sessions, size_t max_apps) {
    std::vector<AudioAppEntry> apps;
    std::vector<int> unmuted_count; // per app: sessions not muted, so "muted" means every one is
    for (const auto& s : sessions) {
        std::wstring key = s.system ? std::wstring(kSystemSoundsKey) : s.exe_path;
        if (!s.system) {
            if (key.empty()) continue;
            for (auto& ch : key) ch = static_cast<wchar_t>(std::towlower(ch));
        }
        const int pct = std::clamp(static_cast<int>(std::lround(s.level * 100.0f)), 0, 100);
        auto it = std::find_if(apps.begin(), apps.end(), [&](const AudioAppEntry& a) { return a.key == key; });
        if (it == apps.end()) {
            AudioAppEntry e;
            e.key = key;
            e.exe_path = s.system ? std::wstring() : s.exe_path;
            e.name = s.name;
            e.pct = pct;
            e.muted = s.muted;
            e.playing = s.playing;
            e.system = s.system;
            apps.push_back(std::move(e));
            unmuted_count.push_back(s.muted ? 0 : 1);
            continue;
        }
        const size_t i = static_cast<size_t>(it - apps.begin());
        it->pct = std::max(it->pct, pct);
        it->playing = it->playing || s.playing;
        if (!s.muted) ++unmuted_count[i];
        it->muted = unmuted_count[i] == 0;
        if (it->name.empty()) it->name = s.name;
    }
    for (auto& a : apps) {
        if (a.name.empty() && !a.system) a.name = AppVolumeExeStem(a.exe_path);
    }
    std::stable_sort(apps.begin(), apps.end(), [](const AudioAppEntry& a, const AudioAppEntry& b) {
        if (a.system != b.system) return !a.system;      // system sounds last
        if (a.playing != b.playing) return a.playing;    // what sounds now first
        return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });
    if (apps.size() > max_apps) apps.resize(max_apps);
    return apps;
}

namespace {

struct ProcessIdentity {
    std::wstring path;
    std::wstring aumid;
};

ProcessIdentity QueryProcessIdentity(DWORD pid, bool want_aumid) {
    ProcessIdentity out;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return out;
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = ARRAYSIZE(buf);
    if (QueryFullProcessImageNameW(p, 0, buf, &n)) out.path.assign(buf, n);
    if (want_aumid) {
        wchar_t id[APPLICATION_USER_MODEL_ID_MAX_LENGTH]{};
        UINT32 len = ARRAYSIZE(id);
        if (GetApplicationUserModelId(p, &len, id) == ERROR_SUCCESS) out.aumid = id;
    }
    CloseHandle(p);
    return out;
}

std::wstring ProcessImagePath(DWORD pid) { return QueryProcessIdentity(pid, false).path; }

std::wstring LowerCopy(std::wstring s) {
    for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
    return s;
}

// The program's own description ("网易云音乐", "Microsoft Edge"), cached per path: version resources are
// slow to read and the panel asks every second while it is open.
std::wstring FileDescription(const std::wstring& path) {
    static std::mutex mu;
    static std::map<std::wstring, std::wstring> cache;
    {
        std::lock_guard<std::mutex> lk(mu);
        if (const auto it = cache.find(path); it != cache.end()) return it->second;
    }
    std::wstring desc;
    DWORD ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (size > 0) {
        std::vector<BYTE> data(size);
        if (GetFileVersionInfoW(path.c_str(), 0, size, data.data())) {
            struct Lang { WORD lang; WORD cp; };
            Lang* langs = nullptr;
            UINT bytes = 0;
            std::vector<std::wstring> tries;
            if (VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&langs), &bytes) &&
                langs) {
                for (UINT i = 0; i < bytes / sizeof(Lang); ++i) {
                    wchar_t sub[64];
                    swprintf_s(sub, L"\\StringFileInfo\\%04x%04x\\FileDescription", langs[i].lang, langs[i].cp);
                    tries.emplace_back(sub);
                }
            }
            tries.emplace_back(L"\\StringFileInfo\\040904b0\\FileDescription");
            tries.emplace_back(L"\\StringFileInfo\\080404b0\\FileDescription");
            for (const auto& t : tries) {
                wchar_t* val = nullptr;
                UINT len = 0;
                if (VerQueryValueW(data.data(), t.c_str(), reinterpret_cast<void**>(&val), &len) && val && len > 1) {
                    desc.assign(val, wcsnlen(val, len));
                    while (!desc.empty() && iswspace(desc.back())) desc.pop_back();
                    if (!desc.empty()) break;
                }
            }
        }
    }
    std::lock_guard<std::mutex> lk(mu);
    if (cache.size() > 256) cache.clear();
    cache[path] = desc;
    return desc;
}

// A session's own name; "@dll,-id" references are resolved, the rest of Windows' placeholders dropped.
std::wstring SessionDisplayName(IAudioSessionControl* ctl) {
    LPWSTR raw = nullptr;
    std::wstring name;
    if (SUCCEEDED(ctl->GetDisplayName(&raw)) && raw) {
        name = raw;
        CoTaskMemFree(raw);
    }
    if (!name.empty() && name.front() == L'@') {
        wchar_t buf[256]{};
        name = SUCCEEDED(SHLoadIndirectString(name.c_str(), buf, ARRAYSIZE(buf), nullptr)) ? std::wstring(buf) : std::wstring();
    }
    return name;
}

struct SessionRef {
    ComPtr<IAudioSessionControl> ctl;
    ComPtr<ISimpleAudioVolume> vol;
    DWORD pid = 0;
    bool system = false;
    bool playing = false;
};

// Every live session on every active output device (an app may play on headphones while the default is
// the speakers): expired sessions, and ones that belong to no single process, are left out.
void ForEachSession(const std::function<void(SessionRef&)>& fn) {
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDeviceCollection> devices;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) ||
        FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices))) {
        return;
    }
    UINT dev_count = 0;
    if (FAILED(devices->GetCount(&dev_count))) return;
    for (UINT d = 0; d < dev_count; ++d) {
        ComPtr<IMMDevice> dev;
        ComPtr<IAudioSessionManager2> mgr;
        ComPtr<IAudioSessionEnumerator> sessions;
        if (FAILED(devices->Item(d, &dev)) ||
            FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void**>(mgr.GetAddressOf()))) ||
            FAILED(mgr->GetSessionEnumerator(&sessions))) {
            continue;
        }
        int count = 0;
        if (FAILED(sessions->GetCount(&count))) continue;
        for (int i = 0; i < count; ++i) {
            SessionRef s;
            ComPtr<IAudioSessionControl2> ctl2;
            if (FAILED(sessions->GetSession(i, &s.ctl)) || FAILED(s.ctl.As(&ctl2))) continue;
            AudioSessionState state = AudioSessionStateExpired;
            if (FAILED(s.ctl->GetState(&state)) || state == AudioSessionStateExpired) continue;
            s.playing = state == AudioSessionStateActive;
            s.system = ctl2->IsSystemSoundsSession() == S_OK;
            // AUDCLNT_S_NO_SINGLE_PROCESS (a session shared by several processes) cannot be told apart.
            if (!s.system && (ctl2->GetProcessId(&s.pid) != S_OK || s.pid == 0)) continue;
            if (FAILED(s.ctl.As(&s.vol)) || !s.vol) continue;
            fn(s);
        }
    }
}

// The sessions of one panel row (an AudioAppEntry::key).
std::vector<ComPtr<ISimpleAudioVolume>> SessionsOfKey(const std::wstring& key) {
    std::vector<ComPtr<ISimpleAudioVolume>> out;
    const bool want_system = key == kSystemSoundsKey;
    std::map<DWORD, std::wstring> paths;
    ForEachSession([&](SessionRef& s) {
        if (s.system != want_system) return;
        if (!want_system) {
            auto it = paths.find(s.pid);
            if (it == paths.end()) it = paths.emplace(s.pid, LowerCopy(ProcessImagePath(s.pid))).first;
            if (it->second != key) return;
        }
        out.push_back(s.vol);
    });
    return out;
}

void ReadBack(const std::vector<ComPtr<ISimpleAudioVolume>>& vols, AppVolumeResult& out) {
    float loudest = 0.0f;
    bool all_muted = true;
    for (const auto& v : vols) {
        float level = 0.0f;
        BOOL m = FALSE;
        if (SUCCEEDED(v->GetMasterVolume(&level))) loudest = std::max(loudest, level);
        if (FAILED(v->GetMute(&m)) || !m) all_muted = false;
    }
    out.pct = std::clamp(static_cast<int>(std::lround(loudest * 100.0f)), 0, 100);
    out.muted = !vols.empty() && all_muted;
}

} // namespace

bool AudioSessionMatches(const AudioAppMatch& app, DWORD pid, const std::wstring& exe_path, const std::wstring& aumid) {
    if (pid != 0 && std::find(app.pids.begin(), app.pids.end(), pid) != app.pids.end()) return true;
    if (!exe_path.empty()) {
        for (const auto& p : app.exe_paths) {
            if (!p.empty() && _wcsicmp(p.c_str(), exe_path.c_str()) == 0) return true;
        }
    }
    return !aumid.empty() && !app.aumid.empty() && _wcsicmp(aumid.c_str(), app.aumid.c_str()) == 0;
}

AppVolumeResult ChangeAppAudio(const AudioAppMatch& app, int delta_pct, bool toggle_mute, bool only_if_playing) noexcept {
    AppVolumeResult out;
    try {
        if (app.empty()) return out;
        std::vector<ComPtr<ISimpleAudioVolume>> mine;
        bool playing = false;
        std::map<DWORD, ProcessIdentity> known;
        const bool want_aumid = !app.aumid.empty();
        ForEachSession([&](SessionRef& s) {
            if (s.system) return;
            bool match = std::find(app.pids.begin(), app.pids.end(), s.pid) != app.pids.end();
            if (!match) {
                auto it = known.find(s.pid);
                if (it == known.end()) it = known.emplace(s.pid, QueryProcessIdentity(s.pid, want_aumid)).first;
                match = AudioSessionMatches(app, s.pid, it->second.path, it->second.aumid);
            }
            if (!match) return;
            mine.push_back(s.vol);
            playing = playing || s.playing;
        });
        if (mine.empty() || (only_if_playing && !playing)) return out;

        if (toggle_mute) {
            bool all_muted = true;
            for (const auto& v : mine) {
                BOOL m = FALSE;
                if (FAILED(v->GetMute(&m)) || !m) all_muted = false;
            }
            for (const auto& v : mine) v->SetMute(all_muted ? FALSE : TRUE, nullptr);
        } else if (delta_pct != 0) {
            for (const auto& v : mine) {
                float level = 0.0f;
                BOOL m = FALSE;
                if (FAILED(v->GetMasterVolume(&level)) || FAILED(v->GetMute(&m))) continue;
                const AppAudioLevel next = StepAppAudioLevel(level, m != FALSE, delta_pct);
                v->SetMasterVolume(next.level, nullptr);
                if (next.muted != (m != FALSE)) v->SetMute(next.muted ? TRUE : FALSE, nullptr);
            }
        }
        out.found = true;
        out.sessions = static_cast<int>(mine.size());
        out.playing = playing;
        ReadBack(mine, out);
    } catch (...) {
        out = {};
    }
    return out;
}

AppVolumeResult StepAppVolume(const std::vector<DWORD>& pids, const std::wstring& exe_path, int delta_pct) noexcept {
    try {
        AudioAppMatch app;
        app.pids = pids;
        if (!exe_path.empty()) app.exe_paths.push_back(exe_path);
        return ChangeAppAudio(app, delta_pct, false, false);
    } catch (...) {
        return {};
    }
}

std::vector<AudioAppEntry> ListAudioApps(size_t max_apps) noexcept {
    try {
        std::vector<AudioSessionFacts> facts;
        std::map<DWORD, std::wstring> paths;
        ForEachSession([&](SessionRef& s) {
            AudioSessionFacts f;
            f.system = s.system;
            f.playing = s.playing;
            BOOL m = FALSE;
            if (SUCCEEDED(s.vol->GetMute(&m))) f.muted = m != FALSE;
            float level = 1.0f;
            if (SUCCEEDED(s.vol->GetMasterVolume(&level))) f.level = level;
            if (!s.system) {
                auto it = paths.find(s.pid);
                if (it == paths.end()) it = paths.emplace(s.pid, ProcessImagePath(s.pid)).first;
                f.exe_path = it->second;
                if (f.exe_path.empty()) return; // another user's or a protected process
                f.name = SessionDisplayName(s.ctl.Get());
                if (f.name.empty()) f.name = FileDescription(f.exe_path);
            }
            facts.push_back(std::move(f));
        });
        return MergeAudioSessions(facts, max_apps);
    } catch (...) {
        return {};
    }
}

bool SetAudioAppVolume(const std::wstring& key, int pct) noexcept {
    try {
        const auto vols = SessionsOfKey(key);
        const float level = static_cast<float>(std::clamp(pct, 0, 100)) / 100.0f;
        for (const auto& v : vols) {
            v->SetMasterVolume(level, nullptr);
            BOOL m = FALSE;
            v->GetMute(&m);
            const bool want_mute = pct <= 0;
            if ((m != FALSE) != want_mute) v->SetMute(want_mute ? TRUE : FALSE, nullptr);
        }
        return !vols.empty();
    } catch (...) {
        return false;
    }
}

bool SetAudioAppMute(const std::wstring& key, bool mute) noexcept {
    try {
        const auto vols = SessionsOfKey(key);
        for (const auto& v : vols) v->SetMute(mute ? TRUE : FALSE, nullptr);
        return !vols.empty();
    } catch (...) {
        return false;
    }
}

} // namespace pulse::desktop::live
