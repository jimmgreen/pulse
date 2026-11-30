// pulse_7zip_unzip_bench <zip> <out_dir> <rounds>: the extension's 解压
// (engine::Extract, what the worker runs) with 7-Zip (PULSE_UNZIP_ENGINE=7z)
// and with native/pulse_archive, alternating, `rounds` times each, into
// <out_dir>\7z and <out_dir>\rust - left in place for a tree comparison.
// PULSE_UNZIP_BENCH_ONLY=7z|rust runs one engine and prints peak memory.
// Clearing the previous output is not timed.
#include "engine.h"
#if PULSE_7ZIP_BENCH_WORKER
#include "worker_client.h"
#include <memory>
#endif

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace {

struct Run {
    double ms = 0;
    uint64_t files = 0, bytes = 0, reports = 0;
};

bool Once(const std::wstring& zip, const std::wstring& out, bool rust, Run& run) {
    SetEnvironmentVariableW(L"PULSE_UNZIP_ENGINE", rust ? L"rust" : L"7z");
    std::error_code ec;
    std::filesystem::remove_all(out, ec);
    std::filesystem::create_directories(out, ec);
    run.reports = 0;
    const auto t0 = std::chrono::steady_clock::now();
    const auto r = engine::Extract(
        zip, out, false, [] { return false; }, [&](const engine::Progress&) { ++run.reports; },
        [](bool, std::wstring&) { return false; });
    run.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (r.status != engine::Status::Ok) {
        fwprintf(stderr, L"%ls failed: %d %hs\n", rust ? L"rust" : L"7z", static_cast<int>(r.status), r.error.c_str());
        return false;
    }
    run.files = r.files;
    run.bytes = r.bytes;
    wprintf(L"%-4ls files=%llu out=%.1fMB time=%.0fms speed=%.0fMB/s reports=%llu\n", rust ? L"rust" : L"7z", run.files,
            run.bytes / 1048576.0, run.ms, run.ms > 0 ? run.bytes / 1048576.0 / (run.ms / 1000.0) : 0.0, run.reports);
    fflush(stdout);
    return true;
}

double Median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v[v.size() / 2];
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
#if PULSE_7ZIP_BENCH_WORKER
    // PULSE_7ZIP_WORKER_EXE: run an installed package's worker instead of the one beside this file.
    std::unique_ptr<worker_client::ScopedWorkerExecutable> scoped;
    if (wchar_t exe[1024]{}; GetEnvironmentVariableW(L"PULSE_7ZIP_WORKER_EXE", exe, ARRAYSIZE(exe)) - 1 < ARRAYSIZE(exe) - 1) {
        scoped = std::make_unique<worker_client::ScopedWorkerExecutable>(exe);
        fwprintf(stderr, L"worker: %ls\n", exe);
    }
#endif
    if (argc < 4) {
        fwprintf(stderr, L"usage: pulse_7zip_unzip_bench <zip> <out_dir> <rounds>\n");
        return 2;
    }
    const std::wstring zip = argv[1], dir = argv[2];
    const int rounds = std::max(1, _wtoi(argv[3]));
    wchar_t only[8]{};
    const DWORD only_len = GetEnvironmentVariableW(L"PULSE_UNZIP_BENCH_ONLY", only, ARRAYSIZE(only));
    if (only_len && only_len < ARRAYSIZE(only)) {
        const bool use_rust = _wcsicmp(only, L"rust") == 0;
        Run run;
        std::vector<double> times;
        for (int i = 0; i < rounds; ++i) {
            if (!Once(zip, dir + (use_rust ? L"\\rust" : L"\\7z"), use_rust, run)) return 1;
            times.push_back(run.ms);
        }
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
        wprintf(L"ONLY %ls median=%.0fms peak_working_set=%.1fMB peak_private=%.1fMB private_after=%.1fMB\n",
                use_rust ? L"rust" : L"7z", Median(times), pmc.PeakWorkingSetSize / 1048576.0,
                pmc.PeakPagefileUsage / 1048576.0, pmc.PrivateUsage / 1048576.0);
        return 0;
    }
    std::vector<double> sz, rust;
    Run a, b;
    for (int i = 0; i < rounds; ++i) {
        for (int k = 0; k < 2; ++k) {
            const bool use_rust = (i + k) % 2 == 1;
            Run& run = use_rust ? b : a;
            if (!Once(zip, dir + (use_rust ? L"\\rust" : L"\\7z"), use_rust, run)) return 1;
            (use_rust ? rust : sz).push_back(run.ms);
        }
    }
    if (a.files != b.files || a.bytes != b.bytes) {
        wprintf(L"MISMATCH files %llu/%llu bytes %llu/%llu\n", a.files, b.files, a.bytes, b.bytes);
        return 1;
    }
    const double m7 = Median(sz), mr = Median(rust);
    wprintf(L"SUMMARY files=%llu out=%.1fMB 7z_median=%.0fms rust_median=%.0fms speedup=%.2fx\n", a.files,
            a.bytes / 1048576.0, m7, mr, mr > 0 ? m7 / mr : 0.0);
    return 0;
}
