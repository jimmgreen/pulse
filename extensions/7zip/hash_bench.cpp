// pulse_7zip_hash_bench <rounds> <file>...: the extension's 校验和 (engine::Hash),
// CRC32 + SHA-1 + SHA-256 of every file, median of <rounds>. In-process:
// PULSE_HASH_ENGINE=cpp|rust picks the engine. The worker build
// (pulse_7zip_worker_hash_bench, PULSE_7ZIP_WORKER_EXE for an installed
// package's worker) measures what 校验和 runs.
#include "engine.h"
#if PULSE_7ZIP_BENCH_WORKER
#include "worker_client.h"
#include <memory>
#endif

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

int wmain(int argc, wchar_t** argv) {
#if PULSE_7ZIP_BENCH_WORKER
    std::unique_ptr<worker_client::ScopedWorkerExecutable> scoped;
    if (wchar_t exe[1024]{}; GetEnvironmentVariableW(L"PULSE_7ZIP_WORKER_EXE", exe, ARRAYSIZE(exe)) - 1 < ARRAYSIZE(exe) - 1) {
        scoped = std::make_unique<worker_client::ScopedWorkerExecutable>(exe);
        fwprintf(stderr, L"worker: %ls\n", exe);
    }
#endif
    if (argc < 3) {
        fwprintf(stderr, L"usage: pulse_7zip_hash_bench <rounds> <file>...\n");
        return 2;
    }
    const int rounds = std::max(1, _wtoi(argv[1]));
    const std::vector<std::wstring> files(argv + 2, argv + argc);
    std::vector<double> times;
    std::vector<engine::HashResult> last;
    for (int i = 0; i < rounds; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        last = engine::Hash(files, [] { return false; }, nullptr);
        times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    uint64_t bytes = 0;
    for (const auto& r : last) {
        bytes += r.size;
        wprintf(L"  %ls size=%llu crc32=%hs sha1=%hs sha256=%hs %hs\n", r.path.c_str(), r.size, r.crc32.c_str(), r.sha1.c_str(),
                r.sha256.c_str(), r.error.c_str());
    }
    std::sort(times.begin(), times.end());
    const double median = times[times.size() / 2];
    wprintf(L"HASH files=%zu bytes=%.1fMB median=%.0fms (%.0f MB/s)\n", files.size(), bytes / 1048576.0, median,
            median > 0 ? bytes / 1048576.0 / (median / 1000.0) : 0.0);
    return 0;
}
