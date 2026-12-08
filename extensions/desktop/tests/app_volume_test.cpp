// app_volume_test.cpp - the pure parts of per-app volume (live/app_volume.h): how a wheel step changes one
// session, which sessions are an app's, and how sessions become the volume panel's 应用 rows. A last check
// reads the real sessions of this machine (read only).
#include "host/live/app_volume.h"

#include <objbase.h>

#include <cstdio>
#include <string>
#include <vector>

using namespace pulse::desktop::live;

namespace {
int g_fails = 0;
int g_checks = 0;
void Check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_fails;
        std::printf("FAIL: %s\n", what);
    }
}

AudioSessionFacts Session(const wchar_t* path, const wchar_t* name, float level, bool muted, bool playing) {
    AudioSessionFacts f;
    f.exe_path = path;
    f.name = name;
    f.level = level;
    f.muted = muted;
    f.playing = playing;
    return f;
}

AudioSessionFacts System(float level = 1.0f, bool playing = false) {
    AudioSessionFacts f;
    f.system = true;
    f.level = level;
    f.playing = playing;
    return f;
}
} // namespace

int main() {
    // --- one session, one wheel step ---
    {
        auto r = StepAppAudioLevel(0.50f, false, 5);
        Check(r.level > 0.549f && r.level < 0.551f && !r.muted, "step up 5 from 50");
        r = StepAppAudioLevel(0.50f, false, -5);
        Check(r.level > 0.449f && r.level < 0.451f && !r.muted, "step down 5 from 50");
        r = StepAppAudioLevel(0.98f, false, 5);
        Check(r.level == 1.0f, "step up clamps at 100");
        r = StepAppAudioLevel(0.03f, false, -5);
        Check(r.level == 0.0f && r.muted, "reaching 0 mutes");
        r = StepAppAudioLevel(0.40f, true, 5);
        Check(!r.muted && r.level > 0.449f && r.level < 0.451f, "turning up unmutes");
        r = StepAppAudioLevel(0.40f, true, -5);
        Check(r.muted, "turning down keeps a mute");
        r = StepAppAudioLevel(0.0f, true, 5);
        Check(!r.muted && r.level > 0.049f && r.level < 0.051f, "up from muted 0 sounds at 5");
        r = StepAppAudioLevel(0.33f, true, 0);
        Check(r.muted && r.level > 0.329f && r.level < 0.331f, "no step changes nothing");
        r = StepAppAudioLevel(1.7f, false, 0);
        Check(r.level == 1.0f, "out-of-range level is clamped");
    }

    // --- which sessions are an app's ---
    {
        AudioAppMatch m;
        m.pids = {100, 200};
        m.exe_paths = {L"C:\\Program Files\\NetEase\\CloudMusic\\cloudmusic.exe"};
        m.aumid = L"Microsoft.ZuneMusic_8wekyb3d8bbwe!Microsoft.ZuneMusic";
        Check(AudioSessionMatches(m, 200, L"", L""), "by window pid");
        Check(AudioSessionMatches(m, 999, L"c:\\program files\\netease\\cloudmusic\\CLOUDMUSIC.EXE", L""),
              "by program, case-insensitive (a child process)");
        Check(!AudioSessionMatches(m, 999, L"D:\\Other\\cloudmusic.exe", L""), "same name elsewhere is another program");
        Check(AudioSessionMatches(m, 999, L"C:\\WindowsApps\\x\\Music.UI.exe",
                                  L"microsoft.zunemusic_8wekyb3d8bbwe!microsoft.zunemusic"),
              "by package");
        Check(!AudioSessionMatches(m, 999, L"C:\\a.exe", L"Other!App"), "another package");
        Check(!AudioSessionMatches(m, 0, L"", L""), "pid 0 never matches");
        AudioAppMatch none;
        Check(none.empty(), "empty match");
        Check(!AudioSessionMatches(none, 5, L"C:\\a.exe", L""), "an empty match matches nothing");
        Check(!AudioSessionMatches(none, 5, L"C:\\a.exe", L"x!y") , "empty aumid never matches a package");
        AudioAppMatch only_pid;
        only_pid.pids = {7};
        Check(!only_pid.empty(), "pid-only match is not empty");
    }

    // --- sessions to panel rows ---
    {
        std::vector<AudioSessionFacts> s;
        s.push_back(System(0.8f, true));
        s.push_back(Session(L"C:\\Apps\\Zed.exe", L"Zed", 0.5f, false, false));
        s.push_back(Session(L"C:\\Apps\\edge.exe", L"Microsoft Edge", 0.4f, false, true));
        s.push_back(Session(L"C:\\APPS\\EDGE.EXE", L"", 0.9f, true, false));  // a second Edge stream
        s.push_back(Session(L"C:\\Apps\\Alpha.exe", L"Alpha", 1.0f, true, false));
        s.push_back(Session(L"", L"nameless", 1.0f, false, true));              // no program: dropped
        const auto rows = MergeAudioSessions(s, 6);
        Check(rows.size() == 4, "one row per program, system sounds included");
        if (rows.size() == 4) {
            Check(rows[0].name == L"Microsoft Edge" && rows[0].playing, "playing first");
            Check(rows[0].key == L"c:\\apps\\edge.exe", "key is the lower-case path");
            Check(rows[0].pct == 90, "a program's level is its loudest stream");
            Check(!rows[0].muted, "muted only when every stream is");
            Check(rows[1].name == L"Alpha" && rows[1].muted, "then by name (Alpha), all streams muted");
            Check(rows[2].name == L"Zed", "then Zed");
            Check(rows[3].system && rows[3].key == kSystemSoundsKey, "system sounds last even when playing");
            Check(rows[3].exe_path.empty(), "system sounds have no program");
        }
        const auto capped = MergeAudioSessions(s, 2);
        Check(capped.size() == 2 && !capped[0].system && !capped[1].system, "the cap drops system sounds first");

        std::vector<AudioSessionFacts> one;
        one.push_back(Session(L"C:\\x\\Player.exe", L"", 0.25f, false, false));
        const auto r1 = MergeAudioSessions(one, 6);
        Check(r1.size() == 1 && r1[0].name == L"player", "no name: the program's file name");
        Check(r1.size() == 1 && r1[0].pct == 25, "level as percent");

        std::vector<AudioSessionFacts> mixed;
        mixed.push_back(Session(L"C:\\b.exe", L"B", 0.5f, true, false));
        mixed.push_back(Session(L"C:\\b.exe", L"", 0.5f, false, false));
        mixed.push_back(Session(L"C:\\b.exe", L"", 0.5f, true, false));
        const auto r2 = MergeAudioSessions(mixed, 6);
        Check(r2.size() == 1 && !r2[0].muted, "one stream still sounding: not muted");
        Check(MergeAudioSessions({}, 6).empty(), "no sessions, no rows");
    }

    // --- names ---
    Check(AppVolumeExeStem(L"C:\\A\\B\\QQMusic.EXE") == L"qqmusic", "exe stem");

    // --- this machine (read only) ---
    {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const auto apps = ListAudioApps(kDockAudioAppRows);
        Check(apps.size() <= kDockAudioAppRows, "real list honours the cap");
        bool seen_system = false, order_ok = true;
        for (const auto& a : apps) {
            if (a.system) seen_system = true;
            else if (seen_system) order_ok = false;
            if (!a.system && (a.key.empty() || a.exe_path.empty())) order_ok = false;
            if (a.pct < 0 || a.pct > 100) order_ok = false;
        }
        Check(order_ok, "real list: system sounds last, programs have paths, levels in range");
        std::printf("real sessions: %zu\n", apps.size());
        for (const auto& a : apps) {
            std::printf("  %ls  %d%%%s%s\n", a.system ? L"#system" : a.name.c_str(), a.pct, a.muted ? " muted" : "",
                        a.playing ? " playing" : "");
        }
        AudioAppMatch nobody;
        nobody.exe_paths = {L"C:\\no\\such\\program-pulse-test.exe"};
        const auto r = ChangeAppAudio(nobody, 5, false, false);
        Check(!r.found, "a program without sessions is not found and nothing changes");
        if (SUCCEEDED(hr)) CoUninitialize();
    }

    std::printf("app_volume_test: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails == 0 ? 0 : 1;
}
