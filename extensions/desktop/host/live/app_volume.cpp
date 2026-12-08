#include "host/live/app_volume.h"

#include <audioclient.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cwctype>

using Microsoft::WRL::ComPtr;

namespace pulse::desktop::live {

std::wstring AppVolumeExeStem(const std::wstring& path) {
    std::wstring s = path;
    if (const size_t slash = s.find_last_of(L"\\/"); slash != std::wstring::npos) s.erase(0, slash + 1);
    for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
    if (s.size() > 4 && s.compare(s.size() - 4, 4, L".exe") == 0) s.resize(s.size() - 4);
    return s;
}

namespace {
std::wstring ProcessImageStem(DWORD pid) {
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return {};
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = ARRAYSIZE(buf);
    std::wstring stem;
    if (QueryFullProcessImageNameW(p, 0, buf, &n)) stem = AppVolumeExeStem(std::wstring(buf, n));
    CloseHandle(p);
    return stem;
}
} // namespace

AppVolumeResult StepAppVolume(const std::vector<DWORD>& pids, const std::wstring& exe_path, int delta_pct) noexcept {
    AppVolumeResult out;
    try {
        const std::wstring want_stem = exe_path.empty() ? std::wstring() : AppVolumeExeStem(exe_path);
        if (pids.empty() && want_stem.empty()) return out;

        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDevice> dev;
        ComPtr<IAudioSessionManager2> mgr;
        ComPtr<IAudioSessionEnumerator> sessions;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) ||
            FAILED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)) ||
            FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void**>(mgr.GetAddressOf()))) ||
            FAILED(mgr->GetSessionEnumerator(&sessions))) {
            return out;
        }
        int count = 0;
        if (FAILED(sessions->GetCount(&count))) return out;

        std::vector<ComPtr<ISimpleAudioVolume>> mine;
        for (int i = 0; i < count; ++i) {
            ComPtr<IAudioSessionControl> ctl;
            ComPtr<IAudioSessionControl2> ctl2;
            if (FAILED(sessions->GetSession(i, &ctl)) || FAILED(ctl.As(&ctl2))) continue;
            if (ctl2->IsSystemSoundsSession() == S_OK) continue;
            AudioSessionState state = AudioSessionStateExpired;
            if (SUCCEEDED(ctl->GetState(&state)) && state == AudioSessionStateExpired) continue;
            DWORD pid = 0;
            // AUDCLNT_S_NO_SINGLE_PROCESS (a session shared by several processes) cannot be told apart.
            if (ctl2->GetProcessId(&pid) != S_OK || pid == 0) continue;
            const bool by_pid = std::find(pids.begin(), pids.end(), pid) != pids.end();
            if (!by_pid && (want_stem.empty() || ProcessImageStem(pid) != want_stem)) continue;
            ComPtr<ISimpleAudioVolume> vol;
            if (SUCCEEDED(ctl.As(&vol)) && vol) mine.push_back(vol);
        }
        if (mine.empty()) return out;

        float level = 0.0f;
        BOOL muted = FALSE;
        mine.front()->GetMasterVolume(&level);
        mine.front()->GetMute(&muted);
        int pct = static_cast<int>(std::lround(level * 100.0f));
        if (delta_pct != 0) {
            pct = std::clamp(pct + delta_pct, 0, 100);
            const float next = static_cast<float>(pct) / 100.0f;
            for (const auto& v : mine) {
                v->SetMasterVolume(next, nullptr);
                if (delta_pct > 0 && muted) v->SetMute(FALSE, nullptr);
            }
            if (delta_pct > 0) muted = FALSE;
        }
        out.found = true;
        out.sessions = static_cast<int>(mine.size());
        out.pct = pct;
        out.muted = muted != FALSE;
    } catch (...) {
        out = {};
    }
    return out;
}

} // namespace pulse::desktop::live
