// pulse_zip_bench <out_dir> <rounds> <source>...: 压缩 (zip_compress.cpp) with
// libarchive's writer (PULSE_ZIP_ENGINE=cpp) and the Rust engine
// (native/pulse_archive), alternating, `rounds` times each. Leaves
// <out_dir>\bench_cpp.zip and bench_rust.zip for a reader to check.
// PULSE_ZIP_BENCH_ONLY=cpp|rust runs one engine and prints the process's
// peak memory, for comparing what each needs.
#include "../app/zip_compress.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

struct Run {
    double ms = 0;
    uint64_t bytes = 0;
    uint64_t files = 0;
    uint64_t size = 0;
};

uint64_t FileSize(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return 0;
    return (static_cast<uint64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
}

bool Once(const std::vector<std::wstring>& sources, const std::wstring& out, bool rust, Run& run) {
    SetEnvironmentVariableW(L"PULSE_ZIP_ENGINE", rust ? L"rust" : L"cpp");
    DeleteFileW(out.c_str());
    std::atomic<bool> cancel{false};
    uint64_t calls = 0;
    const auto t0 = std::chrono::steady_clock::now();
    const auto r = pulse::app::CompressToZip(sources, out, &cancel, [&](uint64_t, uint64_t) { ++calls; });
    run.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (!r.ok) {
        fwprintf(stderr, L"%ls failed: %ls\n", rust ? L"rust" : L"cpp", r.error.c_str());
        return false;
    }
    run.bytes = r.bytes;
    run.files = r.files;
    run.size = FileSize(out);
    wprintf(L"%-4ls files=%llu in=%.1fMB out=%.1fMB ratio=%.4f time=%.0fms speed=%.0fMB/s progress_calls=%llu\n",
            rust ? L"rust" : L"cpp", run.files, run.bytes / 1048576.0, run.size / 1048576.0,
            run.bytes ? static_cast<double>(run.size) / static_cast<double>(run.bytes) : 0.0, run.ms,
            run.ms > 0 ? run.bytes / 1048576.0 / (run.ms / 1000.0) : 0.0, calls);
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
        fwprintf(stderr, L"usage: pulse_zip_bench <out_dir> <rounds> <source>...\n");
        return 2;
    }
    const std::wstring dir = argv[1];
    const int rounds = std::max(1, _wtoi(argv[2]));
    std::vector<std::wstring> sources(argv + 3, argv + argc);
    wchar_t only[8]{};
    const DWORD only_len = GetEnvironmentVariableW(L"PULSE_ZIP_BENCH_ONLY", only, ARRAYSIZE(only));
    if (only_len && only_len < ARRAYSIZE(only)) {
        const bool use_rust = _wcsicmp(only, L"rust") == 0;
        Run run;
        std::vector<double> times;
        for (int i = 0; i < rounds; ++i) {
            if (!Once(sources, dir + (use_rust ? L"\\bench_rust.zip" : L"\\bench_cpp.zip"), use_rust, run)) return 1;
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
        // Alternate which engine goes first, so neither always meets a cold cache.
        for (int k = 0; k < 2; ++k) {
            const bool use_rust = (i + k) % 2 == 1;
            Run& run = use_rust ? b : a;
            if (!Once(sources, dir + (use_rust ? L"\\bench_rust.zip" : L"\\bench_cpp.zip"), use_rust, run)) return 1;
            (use_rust ? rust : cpp).push_back(run.ms);
        }
    }
    if (a.files != b.files || a.bytes != b.bytes) {
        wprintf(L"MISMATCH files %llu/%llu bytes %llu/%llu\n", a.files, b.files, a.bytes, b.bytes);
        return 1;
    }
    const double mc = Median(cpp), mr = Median(rust);
    wprintf(L"SUMMARY files=%llu in=%.1fMB cpp_median=%.0fms rust_median=%.0fms speedup=%.2fx size_cpp=%llu size_rust=%llu "
            L"size_delta=%+.2f%%\n",
            a.files, a.bytes / 1048576.0, mc, mr, mr > 0 ? mc / mr : 0.0, a.size, b.size,
            a.size ? (static_cast<double>(b.size) - static_cast<double>(a.size)) * 100.0 / static_cast<double>(a.size) : 0.0);
    return 0;
}
