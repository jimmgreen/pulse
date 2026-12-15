// Download watcher: name rules, speed, and a real download simulated in a private temp folder
// (never the user's Downloads): a growing .crdownload, its rename to the final name, and a
// cancelled one that must not count as finished.
#include "host/live/download_watch.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace live = pulse::desktop::live;

namespace {
int g_count = 0, g_failed = 0;
void Check(bool ok, const char* name) {
    ++g_count;
    g_failed += !ok;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
}

void Append(const std::filesystem::path& p, size_t bytes) {
    std::ofstream f(p, std::ios::binary | std::ios::app);
    const std::vector<char> buf(bytes, 'x');
    f.write(buf.data(), static_cast<std::streamsize>(buf.size()));
}

template <class F>
bool WaitFor(F&& done, int ms) {
    for (int t = 0; t < ms; t += 50) {
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return done();
}
} // namespace

int main() {
    Check(live::IsInProgressDownloadName(L"setup.exe.crdownload") && live::IsInProgressDownloadName(L"A.ZIP.PART") &&
              live::IsInProgressDownloadName(L"movie.mkv.xltd") && !live::IsInProgressDownloadName(L"setup.exe") &&
              !live::IsInProgressDownloadName(L".crdownload") && !live::IsInProgressDownloadName(L"report.partial.docx"),
          "in-progress names: browser and 迅雷 temporary suffixes only");
    Check(live::FinalDownloadName(L"setup.exe.crdownload") == L"setup.exe" && live::FinalDownloadName(L"a.zip.part") == L"a.zip" &&
              live::FinalDownloadName(L"Unconfirmed 123456.crdownload").empty() &&
              live::FinalDownloadName(L"未确认 98765.crdownload").empty() && live::FinalDownloadName(L"notes.txt").empty(),
          "final names: the suffix dropped; Chromium's unnamed downloads have none yet");

    live::SpeedMeter m(3000);
    m.Add(0, 0);
    m.Add(1000, 1'000'000);
    m.Add(2000, 3'000'000);
    const double s1 = m.BytesPerSecond();
    m.Add(6000, 3'000'000); // stalled for 4 s: the window forgets the old progress
    Check(s1 > 1.49e6 && s1 < 1.51e6 && m.BytesPerSecond() == 0.0, "speed: bytes over the window, 0 once stalled");

    const auto dir = std::filesystem::temp_directory_path() / (L"pulse_dl_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    {
        live::DownloadWatcher w;
        w.Start(nullptr, 0, dir.wstring());
        const auto temp = dir / L"setup.exe.crdownload";
        for (int i = 0; i < 6; ++i) {
            Append(temp, 256 * 1024);
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
        }
        const bool seen = WaitFor([&] {
            const auto s = w.Snapshot();
            return s.active.size() == 1 && s.active[0].final_name == L"setup.exe" && s.active[0].bytes >= 5u * 256 * 1024;
        }, 3000);
        const auto mid = w.Snapshot();
        Check(seen, "watch: a growing .crdownload is in progress with the bytes written so far");
        Check(seen && mid.active[0].bytes_per_sec > 100'000.0 && mid.active[0].total_bytes == 0,
              "watch: it has a speed, and an unknown total (the file system does not say)");

        std::filesystem::rename(temp, dir / L"setup.exe", ec);
        const bool done = WaitFor([&] {
            const auto s = w.Snapshot();
            return s.active.empty() && s.finished.size() == 1 && s.finished[0].path.ends_with(L"setup.exe") &&
                   s.finished[0].bytes == 6u * 256 * 1024;
        }, 3000);
        Check(done, "watch: renamed to its final name, it is finished with its full size");

        const auto cancelled = dir / L"other.zip.crdownload";
        Append(cancelled, 1024);
        WaitFor([&] { return w.Snapshot().active.size() == 1; }, 3000);
        std::filesystem::remove(cancelled, ec);
        const bool gone = WaitFor([&] { return w.Snapshot().active.empty(); }, 3000);
        Check(gone && w.Snapshot().finished.size() == 1, "watch: a deleted temporary file is cancelled, not finished");
        w.Stop();
    }
    std::filesystem::remove_all(dir, ec);
    std::printf("Download watch: %d cases, %d failures\n", g_count, g_failed);
    return g_failed ? 1 : 0;
}
