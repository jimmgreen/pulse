// pulse_dup_scan_bench <folder> [min_bytes]: the duplicate finder's compare
// (ai_dup_scan.cpp) with the byte-by-byte C++ engine and the Rust BLAKE3 one
// (native/pulse_hash), twice each: the first pass may read from disk, the
// second mostly from the file cache. Exits 1 when the engines disagree.
#include "../app/ai_dup_scan.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

using namespace pulse::app::ai;

namespace {

using GroupSet = std::set<std::vector<std::wstring>>;

GroupSet Groups(const DupScan& scan) {
    GroupSet out;
    for (const DupGroup& g : scan.groups) {
        std::vector<std::wstring> paths;
        for (const DupFile& f : g.files) paths.push_back(f.path);
        out.insert(std::move(paths));
    }
    return out;
}

DupScan Run(const std::wstring& folder, uint64_t min_bytes, bool rust) {
    SetEnvironmentVariableW(L"PULSE_DUP_ENGINE", rust ? L"rust" : L"cpp");
    DupScan scan;
    scan.roots.push_back({folder, L""});
    DupProgress progress;
    std::atomic<bool> cancel{false};
    const auto t0 = std::chrono::steady_clock::now();
    FindDuplicates(scan, min_bytes, progress, cancel);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    wprintf(L"%-4ls workers=%u files=%llu same_size=%llu same_head=%llu groups=%zu dup_files=%llu read=%.1fMB  "
            L"walk=%ums heads=%ums whole=%ums total=%lldms\n",
            rust ? L"rust" : L"cpp", scan.hash_workers, scan.total_files, scan.size_matches, scan.head_matches,
            scan.groups.size(), scan.dup_files, scan.read_bytes / 1048576.0, scan.ms[0], scan.ms[1], scan.ms[2],
            static_cast<long long>(ms));
    return scan;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        fwprintf(stderr, L"usage: pulse_dup_scan_bench <folder> [min_bytes]\n");
        return 2;
    }
    const std::wstring folder = argv[1];
    const uint64_t min_bytes = argc > 2 ? _wcstoui64(argv[2], nullptr, 10) : 1024;
    GroupSet cpp, rust;
    for (int pass = 0; pass < 2; ++pass) {
        cpp = Groups(Run(folder, min_bytes, false));
        rust = Groups(Run(folder, min_bytes, true));
    }
    if (cpp != rust) {
        wprintf(L"MISMATCH cpp=%zu rust=%zu groups\n", cpp.size(), rust.size());
        return 1;
    }
    wprintf(L"MATCH %zu groups\n", cpp.size());
    return 0;
}
