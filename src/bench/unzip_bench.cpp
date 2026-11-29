// pulse_unzip_bench <zip> <out_dir> <rounds>: 解压 (ExtractArchive, the
// AI tool and extract path) with libarchive (PULSE_UNZIP_ENGINE=cpp) and the
// Rust reader (native/pulse_archive), alternating, `rounds` times each, into
// <out_dir>\cpp and <out_dir>\rust - left in place for a tree comparison.
// PULSE_UNZIP_BENCH_ONLY=cpp|rust runs one engine and prints the process's
// peak memory. Deleting the previous output is not timed.
#include "../app/ai_archive_tools.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace {

struct Run {
    double ms = 0;
    uint64_t bytes = 0;
    size_t files = 0;
    size_t dirs = 0;
};

bool Once(const std::wstring& zip, const std::wstring& out, bool rust, Run& run) {
    SetEnvironmentVariableW(L"PULSE_UNZIP_ENGINE", rust ? L"rust" : L"cpp");
    std::error_code ec;
    std::filesystem::remove_all(out, ec);
    std::atomic<bool> cancel{false};
    const auto t0 = std::chrono::steady_clock::now();
    const auto r = pulse::app::ai::ExtractArchive(zip, out, {}, cancel);
    run.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (!r.ok) {
        fwprintf(stderr, L"%ls failed: %hs %hs\n", rust ? L"rust" : L"cpp", r.error_code.c_str(),
                 r.error_message.c_str());
        return false;
    }
    run.bytes = r.extracted_bytes;
    run.files = r.extracted_files;
    run.dirs = r.extracted_dirs;
    wprintf(L"%-4ls files=%zu dirs=%zu unsafe=%zu out=%.1fMB time=%.0fms speed=%.0fMB/s\n", rust ? L"rust" : L"cpp",
            run.files, run.dirs, r.skipped_unsafe, run.bytes / 1048576.0, run.ms,
            run.ms > 0 ? run.bytes / 1048576.0 / (run.ms / 1000.0) : 0.0);
    fflush(stdout);
    return true;
}

double Median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v[v.size() / 2];
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) {
        fwprintf(stderr, L"usage: pulse_unzip_bench <zip> <out_dir> <rounds>\n");
        return 2;
    }
    const std::wstring zip = argv[1];
    const std::wstring dir = argv[2];
    const int rounds = std::max(1, _wtoi(argv[3]));
    wchar_t only[8]{};
    const DWORD only_len = GetEnvironmentVariableW(L"PULSE_UNZIP_BENCH_ONLY", only, ARRAYSIZE(only));
    if (only_len && only_len < ARRAYSIZE(only)) {
        const bool use_rust = _wcsicmp(only, L"rust") == 0;
        Run run;
        std::vector<double> times;
        for (int i = 0; i < rounds; ++i) {
            if (!Once(zip, dir + (use_rust ? L"\\rust" : L"\\cpp"), use_rust, run)) return 1;
            times.push_back(run.ms);
        }
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc));
        wprintf(L"ONLY %ls median=%.0fms peak_working_set=%.1fMB peak_private=%.1fMB private_after=%.1fMB\n",
                use_rust ? L"rust" : L"cpp", Median(times), pmc.PeakWorkingSetSize / 1048576.0,
                pmc.PeakPagefileUsage / 1048576.0, pmc.PrivateUsage / 1048576.0);
        return 0;
    }
    std::vector<double> cpp, rust;
    Run a, b;
    for (int i = 0; i < rounds; ++i) {
        for (int k = 0; k < 2; ++k) {
            const bool use_rust = (i + k) % 2 == 1;
            Run& run = use_rust ? b : a;
            if (!Once(zip, dir + (use_rust ? L"\\rust" : L"\\cpp"), use_rust, run)) return 1;
            (use_rust ? rust : cpp).push_back(run.ms);
        }
    }
    if (a.files != b.files || a.bytes != b.bytes || a.dirs != b.dirs) {
        wprintf(L"MISMATCH files %zu/%zu dirs %zu/%zu bytes %llu/%llu\n", a.files, b.files, a.dirs, b.dirs, a.bytes,
                b.bytes);
        return 1;
    }
    const double mc = Median(cpp), mr = Median(rust);
    wprintf(L"SUMMARY files=%zu dirs=%zu out=%.1fMB cpp_median=%.0fms rust_median=%.0fms speedup=%.2fx\n", a.files,
            a.dirs, a.bytes / 1048576.0, mc, mr, mr > 0 ? mc / mr : 0.0);
    return 0;
}
