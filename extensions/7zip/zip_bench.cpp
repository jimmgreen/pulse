// pulse_7zip_zip_bench <out_dir> <rounds> <level> <source>...: the extension's
// 压缩为 zip (engine::Create) with 7-Zip (PULSE_ZIP_ENGINE=7z) and with
// native/pulse_archive, alternating, into <out_dir>\7z\bench.zip and
// <out_dir>\rust\bench.zip (left for checking). PULSE_ZIP_BENCH_ONLY=7z|rust
// runs one engine (with the worker build: one engine per process).
#include "engine.h"
#if PULSE_7ZIP_BENCH_WORKER
#include "worker_client.h"
#include <memory>
#endif

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace {

bool Once(const std::vector<std::wstring>& sources, const std::wstring& dir, unsigned level, bool rust, double& ms, uint64_t& size) {
    SetEnvironmentVariableW(L"PULSE_ZIP_ENGINE", rust ? L"rust" : L"7z");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    // PULSE_ZIP_BENCH_FORMAT=tar|tgz: 压缩为 tar / tar.gz instead (same file name, for the callers).
    engine::CreateOptions options;
    options.format = engine::Format::Zip;
    wchar_t format[8]{};
    const DWORD format_len = GetEnvironmentVariableW(L"PULSE_ZIP_BENCH_FORMAT", format, ARRAYSIZE(format));
    if (format_len && format_len < ARRAYSIZE(format)) {
        if (_wcsicmp(format, L"tar") == 0) options.format = engine::Format::Tar;
        else if (_wcsicmp(format, L"tgz") == 0) options.format = engine::Format::TarGz;
    }
    options.level = level;
    const auto t0 = std::chrono::steady_clock::now();
    const auto r = engine::Create(sources, dir, L"bench.zip", options, [] { return false; }, nullptr);
    ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (r.status != engine::Status::Ok) {
        fwprintf(stderr, L"%ls failed: %d %hs\n", rust ? L"rust" : L"7z", static_cast<int>(r.status), r.error.c_str());
        return false;
    }
    size = std::filesystem::file_size(std::filesystem::path(dir) / L"bench.zip", ec);
    wprintf(L"%-4ls files=%llu in=%.1fMB zip=%.2fMB time=%.0fms\n", rust ? L"rust" : L"7z", r.files, r.bytes / 1048576.0,
            size / 1048576.0, ms);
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
    if (argc < 5) {
        fwprintf(stderr, L"usage: pulse_7zip_zip_bench <out_dir> <rounds> <level> <source>...\n");
        return 2;
    }
    const std::wstring out = argv[1];
    const int rounds = std::max(1, _wtoi(argv[2]));
    const unsigned level = static_cast<unsigned>(_wtoi(argv[3]));
    std::vector<std::wstring> sources(argv + 4, argv + argc);
    wchar_t only[8]{};
    const DWORD only_len = GetEnvironmentVariableW(L"PULSE_ZIP_BENCH_ONLY", only, ARRAYSIZE(only));
    std::vector<double> t7, tr;
    uint64_t s7 = 0, sr = 0;
    for (int i = 0; i < rounds; ++i) {
        for (int k = 0; k < 2; ++k) {
            bool rust = (i + k) % 2 == 1;
            if (only_len && only_len < ARRAYSIZE(only)) {
                if (k) break;
                rust = _wcsicmp(only, L"rust") == 0;
            }
            double ms = 0;
            uint64_t size = 0;
            if (!Once(sources, out + (rust ? L"\\rust" : L"\\7z"), level, rust, ms, size)) return 1;
            (rust ? tr : t7).push_back(ms);
            (rust ? sr : s7) = size;
        }
    }
    if (!t7.empty() && !tr.empty())
        wprintf(L"SUMMARY level=%u 7z_median=%.0fms rust_median=%.0fms speedup=%.2fx 7z_zip=%.2fMB rust_zip=%.2fMB size=%+.2f%%\n", level,
                Median(t7), Median(tr), Median(tr) > 0 ? Median(t7) / Median(tr) : 0.0, s7 / 1048576.0, sr / 1048576.0,
                s7 ? (double(sr) - double(s7)) * 100.0 / double(s7) : 0.0);
    else
        wprintf(L"ONLY %ls level=%u median=%.0fms zip=%.2fMB\n", tr.empty() ? L"7z" : L"rust", level, Median(tr.empty() ? t7 : tr),
                (tr.empty() ? s7 : sr) / 1048576.0);
    return 0;
}
