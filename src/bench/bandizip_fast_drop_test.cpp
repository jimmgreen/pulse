#include "../ops/bandizip_fast_drop.h"

#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <thread>

namespace {
int failures = 0;
void Check(bool ok, const char* label) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
    if (!ok) ++failures;
}
}

int wmain() {
    const auto root = std::filesystem::temp_directory_path() /
        (L"pulse-bandizip-map-test-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    const bool written = pulse::ops::WriteBandizipDropTarget(root.wstring());
    Check(written, "writes the Bandizip destination mapping");

    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, L"BandizipDragDropExtMapping");
    Check(mapping != nullptr, "keeps the named mapping alive for Bandizip");
    if (mapping) {
        const auto* view = static_cast<const BYTE*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 4096));
        Check(view != nullptr, "maps the Bandizip destination");
        if (view) {
            WORD version = 0;
            std::memcpy(&version, view, sizeof(version));
            const auto* path = reinterpret_cast<const wchar_t*>(view + sizeof(version));
            Check(version == 0x0201, "uses the observed mapping version");
            Check(std::wcscmp(path, root.c_str()) == 0, "writes the destination as UTF-16LE");
            UnmapViewOfFile(view);
        }
        CloseHandle(mapping);
    }

    HANDLE held_mutex = CreateMutexW(nullptr, FALSE, L"BandizipDragDropExtMutex");
    HANDLE acquired = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Check(held_mutex && acquired && release, "creates the mutex contention fixture");
    if (held_mutex && acquired && release) {
        std::thread holder([&] {
            WaitForSingleObject(held_mutex, INFINITE);
            SetEvent(acquired);
            WaitForSingleObject(release, INFINITE);
            ReleaseMutex(held_mutex);
        });
        Check(WaitForSingleObject(acquired, 2000) == WAIT_OBJECT_0, "holds the mapping mutex");
        const ULONGLONG start = GetTickCount64();
        const bool blocked = pulse::ops::WriteBandizipDropTarget(root.wstring());
        const ULONGLONG elapsed = GetTickCount64() - start;
        Check(!blocked && elapsed < 500, "fails fast when the mapping mutex is busy");
        SetEvent(release);
        holder.join();
        Check(pulse::ops::WriteBandizipDropTarget(root.wstring()),
              "writes after the mutex contention clears");
    }
    if (release) CloseHandle(release);
    if (acquired) CloseHandle(acquired);
    if (held_mutex) CloseHandle(held_mutex);

    std::filesystem::remove_all(root, ec);
    std::printf("Bandizip fast drop: %d failed\n", failures);
    return failures ? 1 : 0;
}
