// ffmpeg_playback_test - Quick Look playback through the FFmpeg preview pack.
// Pure helpers always run; the integration part needs a real FFmpeg with
// libx265 (PULSE_TEST_FFMPEG=<ffmpeg.exe>, else C:\ffmpeg\bin) and is skipped
// without one.
#include "../ui/ffmpeg_playback.h"
#include "../ui/audio_waveform.h"
#include "../common/preview_file_release.h"
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

using namespace pulse;
using namespace pulse::ui;

namespace {
int g_failed = 0, g_passed = 0;
void Check(bool ok, const char* what) {
    if (ok) { ++g_passed; return; }
    ++g_failed;
    std::printf("FAIL: %s\n", what);
}
bool Near(double a, double b, double tolerance) { return std::fabs(a - b) <= tolerance; }
double Sec(int64_t t) { return t / 10'000'000.0; }

std::wstring Env(const wchar_t* name) {
    wchar_t value[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(name, value, MAX_PATH);
    return n && n < MAX_PATH ? value : L"";
}

bool RunWait(const std::wstring& command) {
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    std::wstring line = command;
    if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return false;
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0;
}

int ChildProcesses() {
    int count = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W entry{sizeof(entry)};
    for (BOOL ok = Process32FirstW(snap, &entry); ok; ok = Process32NextW(snap, &entry))
        if (entry.th32ParentProcessID == GetCurrentProcessId()) ++count;
    CloseHandle(snap);
    return count;
}

// Pumps like VideoPreview's loop for `ms`; returns the frames shown.
int PumpFor(FfmpegPlayback& player, DWORD ms, std::shared_ptr<const FfmpegFrame>* last = nullptr) {
    int frames = 0;
    const ULONGLONG until = GetTickCount64() + ms;
    while (GetTickCount64() < until) {
        if (auto frame = player.Pump()) {
            ++frames;
            if (last) *last = frame;
        }
        Sleep(4);
    }
    return frames;
}

// The first frame after Start (paused or not).
std::shared_ptr<const FfmpegFrame> FirstFrame(FfmpegPlayback& player, DWORD timeout_ms = 5000) {
    const ULONGLONG until = GetTickCount64() + timeout_ms;
    while (GetTickCount64() < until) {
        if (auto frame = player.Pump()) return frame;
        Sleep(4);
    }
    return nullptr;
}

void PureHelpers() {
    SIZE s = FfmpegFrameSize(1920, 1080, {960, 600});
    Check(s.cx == 960 && s.cy == 540, "frame size fits the box");
    s = FfmpegFrameSize(640, 360, {1920, 1080});
    Check(s.cx == 640 && s.cy == 360, "frame size never enlarges");
    s = FfmpegFrameSize(1001, 563, {1001, 563});
    Check(s.cx % 2 == 0 && s.cy % 2 == 0, "frame size is even");
    s = FfmpegFrameSize(101, 57, {320, 240});
    Check(s.cx == 100 && s.cy == 56, "even rounding never enlarges an odd source");
    s = FfmpegFrameSize(101, 57, {99, 55});
    Check(s.cx == 98 && s.cy == 54, "even rounding stays inside an odd playback box");
    s = FfmpegFrameSize(4000, 10, {100, 100});
    Check(s.cx >= 16 && s.cy >= 16, "frame size has a floor");

    Check(FfmpegOutputRate(0) == 25.0, "unknown rate plays at 25 fps");
    Check(Near(FfmpegOutputRate(23.976), 23.976, 1e-9), "film rate kept");
    Check(FfmpegOutputRate(59.94) == 30.0, "high rates capped at 30 fps");

    Check(FfmpegTempoFilter(1.0f).empty(), "no tempo filter at 1x");
    Check(FfmpegTempoFilter(2.0f) == L"atempo=2", "2x is one stage");
    Check(FfmpegTempoFilter(4.0f) == L"atempo=2,atempo=2", "4x chains two stages");
    Check(FfmpegTempoFilter(0.25f) == L"atempo=0.5,atempo=0.5", "0.25x chains two stages");
    Check(FfmpegTempoFilter(1.5f) == L"atempo=1.5", "1.5x is one stage");

    const char* dvd =
        "Input #0, mpeg, from 'file:x.vob':\n"
        "  Duration: 00:01:30.50, start: 0.280633, bitrate: 5000 kb/s\n"
        "  Stream #0:0[0x1e0]: Video: mpeg2video (Main), yuv420p(tv, top first), 720x576 [SAR 64:45 DAR 16:9], 25 fps, 25 tbr, 90k tbn\n"
        "  Stream #0:1[0x80]: Audio: ac3, 48000 Hz, stereo, fltp, 192 kb/s\n";
    FfmpegMediaInfo info;
    Check(ParseFfmpegMediaInfo(dvd, info), "DVD log parses");
    Check(info.duration == 905'000'000, "duration in 100 ns");
    FfmpegMediaInfo long_clip;
    Check(ParseFfmpegMediaInfo("  Duration: 1200:00:00.00, start: 0.0\n  Stream #0:0: Video: h264, 64x48, 30 fps\n", long_clip) &&
          long_clip.duration == 43200000000000ll, "playback duration exceeds the thumbnail IPC range");
    Check(info.video && info.audio, "video and audio streams found");
    Check(info.width == 1024 && info.height == 576, "anamorphic picture gets its display width");
    Check(info.fps == 25.0, "frame rate read");

    const std::string tracks = std::string(dvd) +
        "  Stream #0:2(eng): Audio: aac, 48000 Hz, stereo\n"
        "  Stream #0:3(zho): Subtitle: subrip (default)\n"
        "  Stream #0:4: Subtitle: hdmv_pgs_subtitle\n"
        "    comment: Stream #0:5: Audio: mp3\n";
    Check(ParseFfmpegMediaInfo(tracks, info) && info.audio_tracks.size() == 2 &&
        info.subtitle_tracks.size() == 2, "track enumeration ignores metadata impostors");
    Check(info.audio_tracks.size() == 2 && info.audio_tracks[1].id == 1 &&
        info.audio_tracks[1].label.find(L"eng") != std::wstring::npos, "audio map uses type-relative index and language");
    Check(info.subtitle_tracks.size() == 2 && info.subtitle_tracks[0].supported &&
        !info.subtitle_tracks[1].supported, "text subtitles supported, bitmap subtitles explicit unsupported");
    Check(ParseFfmpegSubtitleFilters(" ... subtitles V->V Render\n ... setpts V->V Timestamp\n"), "required subtitle filters detected");
    Check(ParseFfmpegSubtitleFilters(" .. subtitles V->V Render\n TS setpts V->V Timestamp\n"), "two flag FFmpeg format supported");
    Check(ParseFfmpegSubtitleFilters(" ... subtitles V->V Render\n TSC setpts V->V Timestamp\n"), "three flag FFmpeg format supported");
    Check(!ParseFfmpegSubtitleFilters(" xx subtitles V->V Render\n .. setpts V->V Timestamp\n"), "invalid filter flags rejected");
    Check(!ParseFfmpegSubtitleFilters(" note: subtitles V->V Render\n .. setpts V->V Timestamp\n"), "misleading descriptive text is not a subtitle filter");
    Check(!ParseFfmpegSubtitleFilters(" .. subtitles A->A Render\n .. setpts V->V Timestamp\n"), "filter stream type must be video");
    Check(!ParseFfmpegSubtitleFilters(" ... subtitles V->V Render\n"), "setpts is required for subtitle seeking");
    Check(!ParseFfmpegSubtitleFilters(" ... scale V->V Scale\n"), "limited preview pack has no subtitles");
    info.subtitle_filters = true;
    FfmpegPlayback selection(L"", L"", info);
    Check(selection.SelectTracks(1, 0), "second audio and first subtitle accepted");
    Check(!selection.SelectTracks(2, 0) && !selection.SelectTracks(0, 1) && !selection.SelectTracks(0, -2),
        "invalid track and bitmap subtitle rejected");
    Check(selection.SelectTracks(0, -1), "subtitles can be disabled");

    const char* mp3 =
        "Input #0, mp3, from 'file:x.mp3':\n"
        "  Duration: 00:03:12.04, start: 0.025057, bitrate: 320 kb/s\n"
        "  Stream #0:0: Audio: mp3 (mp3float), 44100 Hz, stereo, fltp, 320 kb/s\n"
        "  Stream #0:1: Video: mjpeg (Baseline), yuvj420p(pc), 600x600 [SAR 1:1 DAR 1:1], 90k tbr, 90k tbn (attached pic)\n";
    Check(ParseFfmpegMediaInfo(mp3, info) && info.audio && !info.video, "cover art is not a video stream");
    const char* tbr_only = "  Stream #0:0: Video: h264, yuv420p, 1280x720, 23.98 tbr, 1k tbn\n";
    Check(Near(ffmpeg::ParseFrameRate(tbr_only), 23.98, 1e-9), "tbr used when fps is absent");
    Check(!ParseFfmpegMediaInfo("Invalid data found when processing input\n", info), "garbage is no media");
    const std::string misleading =
        "Input #0, matroska, from 'file:test.mkv':\n"
        "  Metadata:\n"
        "    title           : Duration: 99:59:59.99 Video: h264, 9999x9999, SAR 99:1, 120 fps\n"
        "    comment         : Stream #0:0: Video: h264, 9999x9999, 120 fps\n";
    Check(ParseFfmpegMediaInfo(misleading + dvd, info) && info.duration == 905'000'000 &&
          info.width == 1024 && info.height == 576 && info.fps == 25,
          "metadata cannot override actual playback size SAR fps or seek duration");
    Check(!ParseFfmpegMediaInfo(misleading, info), "metadata-only Video and Stream text do not create a stream");
    const char* multiple =
        "  Duration: N/A, start: 0\n"
        "  Stream #0:0: Video: mjpeg, 600x600, 90k tbr (attached pic)\n"
        "  Stream #0:1: Video: h264, yuv420p, 320x240 [SAR 2:1 DAR 8:3]\n"
        "  Stream #0:2: Video: hevc, yuv420p, 1920x1080 [SAR 4:1 DAR 64:9], 60 fps\n";
    Check(ParseFfmpegMediaInfo(multiple, info) && info.duration == 0 && info.width == 640 &&
          info.height == 240 && info.fps == 0, "video properties all belong to first real stream, not cover or later stream");

    const char* rotated_dm =
        "Input #0, mov,mp4,m4a,3gp,3g2,mj2, from 'file:douyin.mp4':\n"
        "  Duration: 00:00:15.00, start: 0\n"
        "  Stream #0:0[0x1](und): Video: hevc (Main), yuv420p, 1920x1080 [SAR 1:1 DAR 16:9], 30 fps\n"
        "    Side data:\n"
        "      displaymatrix: rotation of -90.00 degrees\n";
    Check(ParseFfmpegMediaInfo(rotated_dm, info) && info.video && info.width == 1080 && info.height == 1920,
          "displaymatrix -90 rotation swaps coded landscape frame to portrait dimensions");

    const char* rotated_meta =
        "Input #0, mov,mp4,m4a,3gp,3g2,mj2, from 'file:phone.mp4':\n"
        "  Duration: 00:00:10.00, start: 0\n"
        "  Stream #0:0[0x1]: Video: h264, yuv420p, 1920x1080, 30 fps\n"
        "    Metadata:\n"
        "      rotate          : 270\n";
    Check(ParseFfmpegMediaInfo(rotated_meta, info) && info.video && info.width == 1080 && info.height == 1920,
          "rotate metadata 270 swaps coded landscape frame to portrait dimensions");

    const char* rotated_180 =
        "  Stream #0:0[0x1]: Video: h264, yuv420p, 1920x1080, 30 fps\n"
        "    Side data:\n"
        "      displaymatrix: rotation of -180.00 degrees\n";
    Check(ParseFfmpegMediaInfo(rotated_180, info) && info.video && info.width == 1920 && info.height == 1080,
          "displaymatrix 180 rotation keeps landscape dimensions");
}

void Integration(const std::wstring& fixture_exe, const std::wstring& ffmpeg_exe) {
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring dir = std::wstring(tmp) + L"pulse_ffmpeg_playback_" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring video = dir + L"\\clip hevc.mkv";
    const std::wstring audio = dir + L"\\tone.wv";
    const std::wstring q = ffmpeg::QuoteArgument(fixture_exe);
    const bool made_video = RunWait(q + L" -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=320x240:rate=30:duration=4"
        L" -f lavfi -i sine=frequency=440:duration=4 -c:v libx265 -preset ultrafast -x265-params log-level=none"
        L" -c:a aac -shortest -metadata " + ffmpeg::QuoteArgument(
            L"title=Duration: 99:59:59.99 Video: h264, 9999x9999 [SAR 99:1], 120 fps") +
        L" -metadata " + ffmpeg::QuoteArgument(L"comment=Stream #0:0: Video: h264, 9999x9999, 120 fps") +
        L" " + ffmpeg::QuoteArgument(video));
    const bool made_audio = RunWait(q + L" -hide_banner -loglevel error -y -f lavfi -i sine=frequency=330:duration=1.5"
        L" -c:a wavpack " + ffmpeg::QuoteArgument(audio));
    Check(made_video && made_audio, "fixtures generated");
    if (!made_video || !made_audio) return;
    const int children_before = ChildProcesses();

    FfmpegMediaInfo info;
    ULONGLONG t0 = GetTickCount64();
    Check(ProbeFfmpegMedia(ffmpeg_exe, video, info), "probe opens the HEVC clip");
    const ULONGLONG probe_ms = GetTickCount64() - t0;
    Check(Near(Sec(info.duration), 4.0, 0.1), "probe duration");
    Check(info.video && info.audio && info.width == 320 && info.height == 240 && Near(info.fps, 30, 0.01),
          "probe streams, size and rate");
    {
        FfmpegPlayback broken(ffmpeg_exe, dir + L"\\missing.mkv", info);
        Check(broken.Start(0, 1.0f, {320, 240}, true), "decoder process starts for invalid input");
        const ULONGLONG until = GetTickCount64() + 5000;
        while (!broken.Failed() && GetTickCount64() < until) Sleep(10);
        Check(broken.Failed() && !broken.Ended(), "decoder failure is not normal EOF");
        for (int i = 0; i < 100 && broken.Diagnostic().empty(); ++i) Sleep(10);
        Check(!broken.Diagnostic().empty(), "decoder error text retained");
    }
    {
        std::atomic<unsigned> wakes{0};
        FfmpegPlayback player(ffmpeg_exe, video, info, [&] { ++wakes; });
        t0 = GetTickCount64();
        Check(player.Start(0, 1.0f, {1920, 1080}, false), "paused start");
        auto first = FirstFrame(player);
        const ULONGLONG first_ms = GetTickCount64() - t0;
        Check(first && first->width == 320 && first->height == 240 && first->time == 0, "first frame, not enlarged");
        Check(first && first->pixels.size() == 320u * 240 * 4, "BGRA frame bytes");
        Check(PumpFor(player, 300) == 0 && player.Position() == 0, "paused: no frames, position held");
        Check(wakes.load() > 0, "decoded frames wake the waiting player");
        Sleep(200);
        const unsigned idle_wakes = wakes.load();
        Sleep(200);
        Check(wakes.load() == idle_wakes, "paused queue stops producing wakeups");
        Check(player.Step(), "step while paused");
        auto stepped = player.Pump();
        Check(stepped && Near(Sec(stepped->time), 1.0 / 30, 0.002), "step shows the next frame");

        player.SetPlaying(true);   // after a step: restarts at the stepped frame
        const int frames = PumpFor(player, 1500);
        const double played = Sec(player.Position());
        std::printf("  probe %llu ms, first frame %llu ms, 1.5 s play: %d frames, clock %.2f s, audio %s\n",
                    probe_ms, first_ms, frames, played, player.audio_open() ? "waveOut" : "wall clock");
        Check(frames >= 30, "about 30 fps while playing");
        Check(played > 0.9 && played < 2.0, "clock advances with playback");

        player.SetPlaying(false);
        const int64_t paused = player.Position();
        PumpFor(player, 300);
        Check(player.Position() == paused, "pause holds the clock");

        player.Start(30'000'000, 1.0f, {1920, 1080}, false);
        auto seeked = FirstFrame(player);
        Check(seeked && Near(Sec(seeked->time), 3.0, 0.001), "seek shows the frame at the target");

        player.Start(35'000'000, 1.0f, {1920, 1080}, true);
        bool ended = false;
        for (ULONGLONG until = GetTickCount64() + 4000; GetTickCount64() < until && !ended; Sleep(10)) {
            player.Pump();
            ended = player.Ended();
        }
        Check(ended, "playback ends at the end of the file");

        player.Start(0, 2.0f, {640, 480}, true);
        FirstFrame(player);
        PumpFor(player, 1000);
        const double fast = Sec(player.Position());
        Check(fast > 1.4 && fast < 2.8, "2x rate doubles the clock");
        Check(player.frame_size().cx == 320, "box larger than the video keeps its size");
        player.Start(0, 1.0f, {160, 160}, false);
        auto small = FirstFrame(player);
        Check(small && small->width == 160 && small->height == 120, "small box scales the frames down");
    }
    {
        FfmpegMediaInfo tone;
        Check(ProbeFfmpegMedia(ffmpeg_exe, audio, tone) && tone.audio && !tone.video, "audio-only probe");
        FfmpegPlayback player(ffmpeg_exe, audio, tone);
        Check(player.Start(0, 1.0f, {640, 480}, true), "audio-only start");
        PumpFor(player, 700);
        const double at = Sec(player.Position());
        Check(at > 0.3 && at < 1.2, "audio-only clock advances");
        bool ended = false;
        for (ULONGLONG until = GetTickCount64() + 3000; GetTickCount64() < until && !ended; Sleep(20)) ended = player.Ended();
        Check(ended, "audio-only playback ends");
    }
    {
        // Waveform for audio Media Foundation cannot read: 1 s silence, 1 s tone.
        const std::wstring wave = dir + L"\\half.wv";
        const bool made = RunWait(q + L" -hide_banner -loglevel error -y -f lavfi -i "
            L"\"aevalsrc=if(lt(t\\,1)\\,0\\,0.9*sin(2*PI*440*t)):s=44100:d=2\" -c:a wavpack " + ffmpeg::QuoteArgument(wave));
        Check(made, "waveform fixture generated");
        std::vector<float> peaks;
        float progress = 0;
        int publishes = 0;
        std::atomic<bool> stop{false};
        const ULONGLONG w0 = GetTickCount64();
        const bool ok = made && FfmpegWaveform(ffmpeg_exe, wave, stop,
            [&](const std::vector<float>& levels, float at) { peaks = levels; progress = at; ++publishes; });
        std::printf("  waveform: %llu ms, %d publishes\n", GetTickCount64() - w0, publishes);
        Check(ok && progress == 1.0f && peaks.size() == AudioWaveform::kBuckets, "ffmpeg waveform completes");
        float quiet = 0, tone = 1;
        for (size_t i = 0; i + 20 < peaks.size() / 2; ++i) quiet = (std::max)(quiet, peaks[i]);
        for (size_t i = peaks.size() / 2 + 20; i < peaks.size(); ++i) tone = (std::min)(tone, peaks[i]);
        Check(quiet < 0.02f && tone > 0.9f, "waveform follows silence then tone");
        Check(!FfmpegWaveform(ffmpeg_exe, dir + L"\\missing.wv", stop, [](const std::vector<float>&, float) {}),
              "missing file has no waveform");
        DeleteFileW(wave.c_str());
    }
    FfmpegMediaInfo none;
    Check(!ProbeFfmpegMedia(ffmpeg_exe, dir + L"\\missing.mkv", none), "missing file does not probe");
    Sleep(200);
    Check(ChildProcesses() == children_before, "no ffmpeg left running");
    DeleteFileW(video.c_str());
    DeleteFileW(audio.c_str());
    RemoveDirectoryW(dir.c_str());
}
} // namespace

void LevelsMath() {
    WaveformLevels levels(4);
    for (int i = 0; i < 100; ++i) {
        levels.Add(0, (i & 1) ? 0.5f : -0.5f);                       // loudest: RMS 0.5
        levels.Add(1, (i & 1) ? 0.5f * 0.17783f : -0.5f * 0.17783f);  // -15 dB
        levels.Add(2, (i & 1) ? 0.005f : -0.005f);                   // -40 dB
    }
    const std::vector<float> v = levels.Levels();
    Check(v.size() == 4 && std::fabs(v[0] - 1.0f) < 1e-4f, "loudest bucket is full height");
    Check(std::fabs(v[1] - 0.5f) < 0.01f, "-15 dB is half height (30 dB window)");
    Check(v[2] == 0.0f && v[3] == 0.0f, "below the window and unreached buckets are empty");
    WaveformLevels silent(3);
    for (int i = 0; i < 10; ++i) silent.Add(1, 0.0f);
    const std::vector<float> s = silent.Levels();
    Check(s[0] == 0.0f && s[1] == 0.0f && s[2] == 0.0f, "silence stays flat");
}

void ProbeCancellation() {
    const int children_before = ChildProcesses();
    wchar_t self[32768];
    GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
    std::atomic<bool> stop{false};
    std::thread cancel([&] { Sleep(100); stop = true; });
    FfmpegMediaInfo info;
    const ULONGLONG start = GetTickCount64();
    Check(!ProbeFfmpegMedia(self, L"cancel-test", info, &stop), "cancelled probe produces no result");
    cancel.join();
    Check(GetTickCount64() - start < 1500, "probe cancels without eight-second timeout");
    Check(ChildProcesses() == children_before, "cancelled probe child has exited before return");
    stop = false;
    const ULONGLONG filters_start = GetTickCount64();
    std::thread cancel_filters([&] { Sleep(100); stop = true; });
    Check(!FfmpegSubtitleFilters(self, &stop), "cancelled filter capability probe reports unavailable");
    cancel_filters.join();
    Check(GetTickCount64() - filters_start < 1500 && ChildProcesses() == children_before,
        "filter probe cancellation exits promptly and reaps child");
}

void TrackIntegration(const std::wstring& media, bool limited = false) {
    const std::wstring ffmpeg_exe = Env(L"PULSE_TEST_FFMPEG");
    Check(!ffmpeg_exe.empty(), "track tests require PULSE_TEST_FFMPEG");
    if (ffmpeg_exe.empty()) return;
    FfmpegMediaInfo info;
    Check(ProbeFfmpegMedia(ffmpeg_exe, media, info), "probe multitrack fixture");
    Check(info.audio_tracks.size() == 2 && info.subtitle_tracks.size() == 2, "real fixture has two audio and two subtitle tracks");
    if (info.audio_tracks.size() != 2 || info.subtitle_tracks.size() != 2) return;
    Check(info.subtitle_filters != limited, limited ? "installed limited pack rejects subtitle filters" : "full pack has subtitle filters");
    const int before = ChildProcesses();
    {
        FfmpegPlayback player(ffmpeg_exe, media, info);
        if (limited) {
            Check(!info.subtitle_tracks[0].supported && !info.subtitle_tracks[1].supported, "unsupported pack marks subtitle tracks unavailable");
            Check(!player.SelectTracks(1, 0), "missing filters reject subtitle selection before starting decoder");
            Check(player.SelectTracks(1, -1), "limited pack still selects second audio");
            Check(player.Start(10'000'000, 1.0f, {640, 360}, true), "limited pack starts enhanced audio playback");
            Check(FirstFrame(player) && PumpFor(player, 500) > 0 && !player.Failed(), "limited pack plays video and second audio without subtitle filters");
        } else {
        Check(player.Start(10'000'000, 1.0f, {640, 360}, false), "paused seek with subtitles off");
        auto off = FirstFrame(player);
        Check(off && !player.Failed(), "off frame decodes");
        Check(player.SelectTracks(1, 0), "select second audio and first subtitle");
        Check(player.Start(10'000'000, 1.0f, {640, 360}, false), "restart at seek with subtitle");
        auto on = FirstFrame(player);
        Check(on && !player.Failed(), "subtitle filter decodes after seek");
        Check(off && on && off->pixels != on->pixels, "embedded text subtitle changes rendered pixels");
        Check(player.SelectTracks(1, 1), "select second subtitle");
        player.Start(10'000'000, 1.0f, {640, 360}, false);
        auto other = FirstFrame(player);
        Check(on && other && on->pixels != other->pixels, "second subtitle changes rendered pixels");
        Check(player.SelectTracks(1, -1), "disable subtitles");
        player.Start(10'000'000, 1.0f, {640, 360}, false);
        auto restored = FirstFrame(player);
        Check(off && restored && off->pixels == restored->pixels, "subtitle off restores original frame");
        player.SetPlaying(true);
        Check(PumpFor(player, 600) > 0 && !player.Failed(), "second audio track plays without decoder failure");
        }
    }
    Check(ChildProcesses() == before, "track switching leaves no decoder process");
}

void StartupClock(const std::wstring& path, bool audio, bool video) {
    const std::wstring exe = Env(L"PULSE_TEST_FFMPEG");
    FfmpegMediaInfo info;
    Check(ProbeFfmpegMedia(exe, path, info) && info.audio == audio && info.video == video,
          "real clip has the expected streams");
    FfmpegPlayback player(exe, path, info);
    player.SetVolume(0, true); // Exercise the real output clock without disturbing desktop audio.
    constexpr int64_t target = 5'000'000;
    Check(player.Start(target, 1.0f, {320, 240}, true), "start playing after a seek");
    Check(!audio || player.audio_open(), "waveOut actually opened for the audio fixture");
    Sleep(400); // Startup latency must not consume frames before the first Pump.
    const int64_t before = player.Position();
    if (video) {
        Check(before == target, "clock held before first video handoff");
        player.SetPlaying(false);
        player.SetPlaying(true);
        Sleep(100);
        Check(player.Position() == target, "early resume cannot bypass the first-frame gate");
        auto first = FirstFrame(player);
        Check(first && first->time == target && first->pixels.size() == 320u * 240 * 4, "first frame at seek target");
        auto next = FirstFrame(player);
        Check(next && next->time == target + 333333, "second source frame is not skipped at startup");
    } else {
        Check(before > target, "audio-only playback advances without a video pump");
    }
    const int frames = PumpFor(player, 400);
    const auto after = player.Position();
    Check(after > target && (!video || frames >= 5) && !player.Failed(), "clock and playback advance after startup");
    player.SetPlaying(false);
    const auto paused = player.Position();
    Sleep(80);
    Check(player.Position() == paused, "pause holds after startup");
    if (video) {
        Check(player.Start(0, 1.0f, {320, 240}, false), "restart paused");
        auto first = FirstFrame(player);
        Sleep(100);
        Check(first && !player.Pump() && player.Position() == 0, "first paused frame does not start playback");
        player.SetPlaying(true);
        Check(PumpFor(player, 300) >= 4 && player.Position() > 0, "resume after paused first frame");
    }
    if (audio && video) {
        // This fixture has two seconds of video and four seconds of audio.
        constexpr int64_t tail = 30'000'000;
        Check(player.Start(tail, 1.0f, {320, 240}, true), "seek past video into audio tail");
        const int tail_frames = PumpFor(player, 700);
        Check(tail_frames == 0 && player.Position() > tail && !player.Failed(),
              "a clean video EOF with no frame releases the remaining audio");
    }
    std::printf("startup audio=%d video=%d wave=%d before=%lld after=%lld frames=%d\n",
                audio, video, player.audio_open(), static_cast<long long>(before),
                static_cast<long long>(after), frames);
}

int wmain(int argc, wchar_t** argv) {
    // The first fixture has two tracks and at least 2s of video; the second
    // has fewer than six 40ms PCM buffers and more than a second of video.
    if (argc == 4 && wcscmp(argv[1], L"--pcm-clock") == 0) {
        const auto exe = Env(L"PULSE_TEST_FFMPEG");
        FfmpegMediaInfo tracks, tail;
        if (!ProbeFfmpegMedia(exe, argv[2], tracks) || !tracks.video || tracks.duration < 20000000 ||
            tracks.audio_tracks.size() < 2 || !ProbeFfmpegMedia(exe, argv[3], tail) || !tail.audio || !tail.video)
            return 2;
        {
            FfmpegPlayback player(exe, argv[2], tracks);
            player.SetVolume(0, true);
            for (int n = 0; n < 4; ++n) {
                const bool back = (n % 2) != 0;
                const int64_t origin = back ? 2000000 : 10000000;
                Check(player.SelectTracks(n % 2, -1) &&
                      player.Start(origin, back ? 2.f : .5f, {320, 240}, false) && player.audio_open(),
                      "fresh wave device for seek, rate and selected track");
                const auto frame = FirstFrame(player);
                Check(frame && frame->time == origin && player.Position() == origin,
                      "reset PCM completions do not advance the next generation");
                player.SetPlaying(true);
                const auto until = GetTickCount64() + 2000;
                while (player.Position() <= origin + 500000 && GetTickCount64() < until) PumpFor(player, 10);
                Check(player.Position() > origin + 500000, "selected PCM timeline advances");
                player.SetPlaying(false);
                const auto held = player.Position();
                PumpFor(player, 100);
                Check(player.Position() == held, "pause does not interpolate across the hold");
            }
        }
        {
            FfmpegPlayback player(exe, argv[3], tail);
            player.SetVolume(0, true);
            Check(player.Start(0, 1, {160, 120}, true) && player.audio_open(), "short audio stream opens");
            const auto until = GetTickCount64() + 5000;
            std::shared_ptr<const FfmpegFrame> last;
            while (!player.Ended() && GetTickCount64() < until) PumpFor(player, 10, &last);
            Check(player.Ended() && !player.Failed() && last && last->time >= 9000000,
                  "last partial PCM buffer drains and longer video reaches EOF");
        }
        std::printf("PCM clock: %d passed, %d failed\n", g_passed, g_failed);
        return g_failed ? 1 : 0;
    }
    if (argc == 2 && wcscmp(argv[1], L"--file-mutation") == 0) {
        wchar_t temp[MAX_PATH]{}, file[MAX_PATH]{}, other[MAX_PATH]{};
        if (!GetTempPathW(MAX_PATH, temp) || !GetTempFileNameW(temp, L"pvr", 0, file)) return 2;
        if (!GetTempFileNameW(temp, L"pvr", 0, other)) { DeleteFileW(file); return 2; }
        HANDLE input = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        std::promise<void> released, untouched;
        bool stopped = false, wrong = false;
        auto active = preview_file::Register(file, [&] {
            stopped = true;
            if (input != INVALID_HANDLE_VALUE) { CloseHandle(input); input = INVALID_HANDLE_VALUE; }
            released.set_value();
        }, released.get_future().share());
        auto peer = preview_file::Register(other, [&] { wrong = true; untouched.set_value(); }, untouched.get_future().share());
        Check(!preview_file::ForMutation(other) && !wrong, "unlocked input is not interrupted");
        std::wstring alias = file;
        CharUpperBuffW(alias.data(), static_cast<DWORD>(alias.size()));
        auto guarded = preview_file::ForMutation(alias);
        Check(guarded && !preview_file::Register(alias, [] {}, {}), "verified case alias is fenced");
        Check(guarded && stopped && !wrong, "exact delete-sharing conflict releases only its registered reader");
        Check(!preview_file::Register(file, [] {}, {}), "same-path reopen does not race the mutation");
        guarded.reset();
        Check(!!preview_file::Register(file, [] {}, {}), "explicit reopen admitted after commit");
        if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
        DeleteFileW(file); DeleteFileW(other);
        std::printf("file mutation: %d passed, %d failed\n", g_passed, g_failed);
        return g_failed != 0;
    }
    if (argc == 3 && (wcscmp(argv[1], L"--drag-release") == 0 || wcscmp(argv[1], L"--drag-captions") == 0)) {
        const bool captions = wcscmp(argv[1], L"--drag-captions") == 0;
        const std::wstring exe = Env(L"PULSE_TEST_FFMPEG");
        FfmpegMediaInfo info;
        if (captions) Check(FfmpegSubtitleFilters(exe), "real pack has subtitle rendering filters");
        Check(ProbeFfmpegMedia(exe, argv[2], info) && info.audio_tracks.size() >= 2 && info.video,
              "real drag fixture has video and a second audio track");
        FfmpegPlayback player(exe, argv[2], info);
        player.SetVolume(0, true);
        Check(player.SelectTracks(1, -1), "second audio track selected before drag");
        constexpr int64_t target = 5'000'000;
        std::shared_ptr<const FfmpegFrame> bare;
        if (captions) {
            Check(player.Start(target, 1, {320, 240}, false), "unsubtitled reference starts");
            bare = FirstFrame(player);
            Check(bare && player.SelectTracks(1, 0), "enable embedded caption with second audio");
        }
        Check(player.Start(target, 1, {320, 240}, false, true) && !player.audio_open(),
              "intermediate drag starts without waveOut");
        const auto interim = FirstFrame(player);
        Check(interim && interim->time == target, "intermediate drag decodes exact target");
        if (captions) Check(interim && bare && interim->pixels != bare->pixels, "drag visibly retains selected caption");
        Check(!player.Step() && player.Position() == target, "intermediate playback has one paused frame");
        Check(player.Start(target, 1, {320, 240}, false) && player.audio_open(),
              "release restores real audio output");
        const auto exact = FirstFrame(player);
        Check(exact && interim && exact->time == target && exact->pixels == interim->pixels,
              "interim and release pictures match pixel for pixel");
        player.SetPlaying(true);
        Check(PumpFor(player, 500) > 0 && player.Position() > target && !player.Failed(),
              "audio and video resume after exact release");
        std::printf("drag release: %d passed, %d failed\n", g_passed, g_failed);
        return g_failed ? 1 : 0;
    }
    if (argc == 5 && wcscmp(argv[1], L"--startup-clock") == 0) {
        StartupClock(argv[2], true, true);
        StartupClock(argv[3], false, true);
        StartupClock(argv[4], true, false);
        std::printf("startup clock: %d passed, %d failed\n", g_passed, g_failed);
        return g_failed ? 1 : 0;
    }
    if (argc == 3 && wcscmp(argv[1], L"--slow-cadence") == 0) {
        const std::wstring exe = Env(L"PULSE_TEST_FFMPEG");
        FfmpegMediaInfo info;
        Check(ProbeFfmpegMedia(exe, argv[2], info) && Near(info.fps, 0.5, 0.0001),
              "half-fps recording retains its source rate");
        FfmpegPlayback player(exe, argv[2], info);
        Check(player.Start(0, 1.0f, {64, 48}, false), "open slow clip paused");
        auto red = FirstFrame(player);
        Check(red && red->pixels[2] > 240 && red->pixels[0] < 10, "paused first frame is red");
        player.SetPlaying(true);
        int next_frames = 0;
        const ULONGLONG until = GetTickCount64() + 7000;
        while (GetTickCount64() < until && !player.Ended()) {
            if (auto next = player.Pump()) {
                ++next_frames;
                Check(next->time == 20000000 && next->pixels[0] > 240 && next->pixels[2] < 10,
                      "blue frame arrives at its source timestamp");
            }
            Sleep(3);
        }
        Check(next_frames == 1 && player.Ended() && player.Position() == 40000000,
              "last frame held until four seconds, without fabricated frames");
        Check(player.Start(20000000, 1.0f, {64, 48}, false), "seek paused to second frame");
        auto blue = FirstFrame(player);
        Check(blue && blue->time == 20000000 && blue->pixels[0] > 240, "paused seek gives blue frame");
        std::printf("slow cadence: %d passed, %d failed\n", g_passed, g_failed);
        return g_failed ? 1 : 0;
    }
    if (argc == 3 && wcscmp(argv[1], L"--single-frame") == 0) {
        const std::wstring exe = Env(L"PULSE_TEST_FFMPEG");
        FfmpegMediaInfo info;
        Check(ProbeFfmpegMedia(exe, argv[2], info), "probe one-frame MP4");
        FfmpegPlayback player(exe, argv[2], info);
        Check(player.Start(0, 1.0f, {64, 48}, false), "open one-frame MP4 paused");
        const auto frame = FirstFrame(player);
        Check(frame && frame->time == 0 && frame->pixels.size() == 64u * 48 * 4 &&
              frame->pixels[0] < 10 && frame->pixels[1] > 240 && frame->pixels[2] > 240,
              "single yellow frame survives frame-rate conversion");
        std::printf("single frame: %d passed, %d failed\n", g_passed, g_failed);
        return g_failed ? 1 : 0;
    }
    if (argc == 3 && wcscmp(argv[1], L"--sparse-two-frame") == 0) {
        const std::wstring exe = Env(L"PULSE_TEST_FFMPEG");
        FfmpegMediaInfo info;
        Check(!exe.empty() && ProbeFfmpegMedia(exe, argv[2], info) &&
              info.duration == 43200000000000ll, "probe 50-day sparse recording");
        FfmpegPlayback player(exe, argv[2], info);
        for (int pass = 0; pass < 2 && !g_failed; ++pass) {
            const int64_t target = pass ? info.duration : 0;
            Check(player.Start(target, 1.0f, {64, 48}, false), "start paused at sparse boundary");
            const auto frame = FirstFrame(player);
            Check(frame && frame->time == target && frame->pixels.size() == 64u * 48 * 4 &&
                  frame->pixels[pass ? 0 : 2] > 240 && frame->pixels[pass ? 2 : 0] < 10,
                  "sparse boundary has the expected time and red/blue frame");
        }
        std::printf("sparse playback: %d passed, %d failed\n", g_passed, g_failed);
        return g_failed ? 1 : 0;
    }
    if (argc == 3 && (wcscmp(argv[1], L"--tracks-only") == 0 || wcscmp(argv[1], L"--limited-pack-only") == 0)) {
        PureHelpers();
        TrackIntegration(argv[2], wcscmp(argv[1], L"--limited-pack-only") == 0);
        std::printf("ffmpeg tracks: %d passed, %d failed\n", g_passed, g_failed);
        return g_failed ? 1 : 0;
    }
    if (argc == 2 && wcscmp(argv[1], L"--cancel") == 0) {
        ProbeCancellation();
        std::printf("ffmpeg cancellation: %d passed, %d failed\n", g_passed, g_failed);
        return g_failed ? 1 : 0;
    }
    // Deterministic stalled decoder used by ProbeCancellation.
    if (argc > 1) { Sleep(30000); return 1; }
    ProbeCancellation();
    PureHelpers();
    LevelsMath();
    std::wstring ffmpeg_exe = Env(L"PULSE_TEST_FFMPEG");
    if (ffmpeg_exe.empty() && GetFileAttributesW(L"C:\\ffmpeg\\bin\\ffmpeg.exe") != INVALID_FILE_ATTRIBUTES)
        ffmpeg_exe = L"C:\\ffmpeg\\bin\\ffmpeg.exe";
    if (ffmpeg_exe.empty()) std::printf("  (no FFmpeg: integration part skipped)\n");
    else {
        const std::wstring pack_exe = Env(L"PULSE_TEST_PACK_FFMPEG");
        Integration(ffmpeg_exe, pack_exe.empty() ? ffmpeg_exe : pack_exe);
    }
    std::printf("ffmpeg_playback_test: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
