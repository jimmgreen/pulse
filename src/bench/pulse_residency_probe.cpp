// Read-only sample of Pulse memory accounting. Query page attributes in
// bounded batches. No reads of page contents, working-set trims or debug rights.
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cwchar>

namespace {
struct Pages {
    uint64_t committed = 0, resident = 0, exclusive = 0;
};
bool Target(const wchar_t* name) {
    return !_wcsicmp(name, L"pulse.exe") || !_wcsicmp(name, L"Pulse.Index.exe");
}
bool Sample(const PROCESSENTRY32W& process, HANDLE handle) {
    wchar_t image[32768];
    DWORD size = ARRAYSIZE(image);
    if (!QueryFullProcessImageNameW(handle, 0, image, &size)) return false;
    const auto slash = wcsrchr(image, L'\\');
    if (!slash || _wcsicmp(slash + 1, process.szExeFile)) return false;
    PROCESS_MEMORY_COUNTERS_EX totals{};
    if (!K32GetProcessMemoryInfo(handle, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&totals),
                                 sizeof(totals))) return false;
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const auto step = system.dwPageSize;
    const auto last = reinterpret_cast<uintptr_t>(system.lpMaximumApplicationAddress);
    std::array<Pages, 3> groups{};
    std::array<PSAPI_WORKING_SET_EX_INFORMATION, 4096> batch{};
    std::array<unsigned char, 4096> types{};
    size_t used = 0;
    auto flush = [&] {
        if (used && !K32QueryWorkingSetEx(handle, batch.data(),
                static_cast<DWORD>(used * sizeof(batch.front())))) return false;
        for (size_t i = 0; i < used; ++i) {
            const auto& page = batch[i].VirtualAttributes;
            if (!page.Valid) continue;
            auto& group = groups[types[i]];
            group.resident += step;
            if (!page.Shared) group.exclusive += step;
        }
        used = 0;
        return true;
    };
    for (uintptr_t address = 0; address <= last;) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQueryEx(handle, reinterpret_cast<void*>(address), &region, sizeof(region))) return false;
        const auto end = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
        if (end <= address) return false;
        if (region.State == MEM_COMMIT) {
            const unsigned char type = region.Type == MEM_PRIVATE ? 0 : region.Type == MEM_MAPPED ? 1 : 2;
            groups[type].committed += region.RegionSize;
            for (auto p = address; p < end; p += step) {
                batch[used].VirtualAddress = reinterpret_cast<void*>(p);
                types[used++] = type;
                if (used == batch.size() && !flush()) return false;
            }
        }
        address = end;
    }
    if (!flush()) return false;
    std::printf("%ls,%lu,%zu,%zu", process.szExeFile, process.th32ProcessID,
                totals.PrivateUsage, totals.WorkingSetSize);
    for (const auto& group : groups)
        std::printf(",%llu,%llu,%llu", group.committed, group.resident, group.exclusive);
    std::puts("");
    return true;
}
}

int main() {
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return 1;
    std::puts("name,pid,private_commit,ws,private_region,private_ws,private_unshared,"
              "mapped_region,mapped_ws,mapped_unshared,image_region,image_ws,image_unshared");
    PROCESSENTRY32W process{};
    process.dwSize = sizeof(process);
    int matches = 0, samples = 0;
    for (BOOL more = Process32FirstW(snapshot, &process); more; more = Process32NextW(snapshot, &process)) {
        if (!Target(process.szExeFile)) continue;
        ++matches;
        const HANDLE handle = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, process.th32ProcessID);
        if (handle && Sample(process, handle)) ++samples;
        else std::fprintf(stderr, "%ls pid=%lu unavailable error=%lu\n", process.szExeFile,
                          process.th32ProcessID, GetLastError());
        if (handle) CloseHandle(handle);
    }
    CloseHandle(snapshot);
    return !samples ? 1 : matches == samples ? 0 : 2;
}
