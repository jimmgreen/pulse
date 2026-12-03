#include "../index/content_session_office_cache.h"
#include <sddl.h>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <thread>
#include <vector>

namespace {
using Cache = pulse::index::ContentSessionOfficeCache;
using Version = pulse::index::document::FileVersion;
using Digest = pulse::index::document::SourceDigest;
namespace fs = std::filesystem;
bool VersionOf(const fs::path& path, Version& v, Digest* digest = nullptr) {
    const auto h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = GetFileInformationByHandle(h, &info) && pulse::index::document::QueryFileVersion(h, info, v) &&
        (!digest || pulse::index::document::DigestSource(h, v.bytes, *digest));
    CloseHandle(h);
    return ok;
}
bool Write(const fs::path& path, const char* text) {
    const auto h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const auto size = static_cast<DWORD>(strlen(text));
    DWORD written = 0;
    const bool ok = WriteFile(h, text, size, &written, nullptr) && written == size;
    return CloseHandle(h) && ok;
}
bool Miss(Cache& c, const fs::path& path, uint64_t cap = Cache::kMaxFileBytes) {
    std::wstring body = L"sentinel";
    uint64_t bytes = 42;
    return !c.TryGet(path.native(), cap, body, bytes) && body == L"sentinel" && bytes == 42;
}
bool Hit(Cache& c, const fs::path& path, std::wstring_view expected, uint64_t size = 8) {
    std::wstring body;
    uint64_t bytes = 0;
    return c.TryGet(path.native(), Cache::kMaxFileBytes, body, bytes) && body == expected && bytes == size;
}
bool Store(Cache& c, const fs::path& path, std::wstring_view body) {
    Version v{};
    Digest digest{};
    return VersionOf(path, v, &digest) && c.StoreComplete(path.native(), v, digest, body);
}
}

int wmain() {
    const auto base = fs::absolute(L"bench_data") / L"office-session-cache";
    fs::create_directories(base);
    const auto dir = base / (std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(dir)) return 2;
    int failures = 0;
    auto check = [&](bool ok, const char* test) { std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", test); if (!ok) ++failures; };
    // Synthetic bytes exercise the reader's version contract, not OOXML parsing.
    const auto file = dir / L"body.DOCX";
    Version original{}; Digest original_digest{};
    Cache cache;
    check(Write(file, "01234567") && VersionOf(file, original, &original_digest), "actual local fixture and strong child version");
    check(Cache::EligiblePath(file.native()) && Cache::EligiblePath((dir / L"book.xlsx").native()) &&
          Cache::EligiblePath((dir / L"show.PpTx").native()) && !Cache::EligiblePath((dir / L"old.doc").native()) &&
          !Cache::EligiblePath(L"\\\\host\\share\\file.docx") && !Cache::EligiblePath(L"C:\\a.docx:stream.docx") &&
          !Cache::EligiblePath(L"\\\\.\\pipe\\A.docx"), "OOXML allowlist and nonlocal or stream bypass");
    check(Miss(cache, file) && cache.StoreComplete(file.native(), original, original_digest, L"first full body") &&
          Hit(cache, file, L"first full body"), "small complete content hit; exact file size and body copied");
    check(Miss(cache, file, 7), "actual handle size exceeds caller limit: miss without result mutation");
    auto guard = [&](DWORD access, DWORD share) { return CreateFileW(file.c_str(), access, share, nullptr, OPEN_EXISTING, 0, nullptr); };
    auto h = guard(GENERIC_READ, FILE_SHARE_WRITE | FILE_SHARE_DELETE);
    check(h != INVALID_HANDLE_VALUE && Miss(cache, file), "open handle denying data reads rejects prior body");
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    h = guard(GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE);
    check(h != INVALID_HANDLE_VALUE && Miss(cache, file), "even a share-friendly concurrent writer bypasses cache");
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    h = guard(GENERIC_READ, FILE_SHARE_READ);
    OVERLAPPED ov{}; ov.Offset = 3;
    const bool locked = h != INVALID_HANDLE_VALUE && LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov);
    check(locked && Miss(cache, file) && !cache.StoreComplete(file.native(), original, original_digest, L"locked"),
        "one interior exclusively locked byte rejects prior hit and store");
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    check(Hit(cache, file, L"first full body"), "unlock without changing data restores real hit");

    DWORD needed = 0;
    GetFileSecurityW(file.c_str(), DACL_SECURITY_INFORMATION, nullptr, 0, &needed);
    std::vector<BYTE> saved(needed);
    PSECURITY_DESCRIPTOR deny = nullptr;
    const bool prepared = needed && GetFileSecurityW(file.c_str(), DACL_SECURITY_INFORMATION, saved.data(), needed, &needed) &&
        ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(D;;0x1;;;WD)(A;;FA;;;OW)", SDDL_REVISION_1, &deny, nullptr);
    const bool denied = prepared && SetFileSecurityW(file.c_str(), DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, deny);
    h = guard(GENERIC_READ, FILE_SHARE_READ);
    check(denied && h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED && Miss(cache, file),
        "actual DACL revoke denies fresh GENERIC_READ and cached content");
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (deny) LocalFree(deny);
    check(denied && SetFileSecurityW(file.c_str(), DACL_SECURITY_INFORMATION, saved.data()) &&
        Store(cache, file, L"after permission") && Hit(cache, file, L"after permission"), "restored permissions admit newly verified body");
    check(VersionOf(file, original, &original_digest), "pin current source version");
    h = guard(GENERIC_WRITE | FILE_WRITE_ATTRIBUTES, 0);
    DWORD written = 0;
    FILETIME modified{static_cast<DWORD>(original.modified), static_cast<DWORD>(original.modified >> 32)};
    const bool edited = h != INVALID_HANDLE_VALUE && WriteFile(h, "ABCDEFGH", 8, &written, nullptr) &&
        written == 8 && SetFileTime(h, nullptr, nullptr, &modified);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    Version edited_version{}; Digest edited_digest{};
    check(edited && VersionOf(file, edited_version, &edited_digest) && original.id == edited_version.id &&
        original.modified == edited_version.modified && original.bytes == edited_version.bytes && edited_digest != original_digest &&
        Miss(cache, file) && !cache.StoreComplete(file.native(), original, original_digest, L"stale"), "same file, size and restored mtime: actual new bytes reject old hit and stale fill");
    // Force a deterministic metadata twin. Also exercise natural timestamp
    // collisions in a tight rewrite loop below; never wait for the next tick.
    h = guard(FILE_WRITE_ATTRIBUTES, 0);
    FILE_BASIC_INFO exact{};
    exact.LastWriteTime.QuadPart = static_cast<LONGLONG>(original.modified);
    exact.ChangeTime.QuadPart = static_cast<LONGLONG>(original.changed);
    const bool same_clock = h != INVALID_HANDLE_VALUE && SetFileInformationByHandle(h, FileBasicInfo, &exact, sizeof(exact));
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    check(same_clock && VersionOf(file, edited_version, &edited_digest) && edited_version == original &&
        edited_digest != original_digest && Miss(cache, file) &&
        !cache.StoreComplete(file.native(), original, original_digest, L"old contents"),
        "exact metadata twin including ChangeTime: changed bytes reject hit AND stale child proof");
    unsigned collisions = 0;
    bool loop_ok = true;
    for (int i = 0; i < 150; ++i) {
        Version a{}, b{}; Digest digest{};
        if (!VersionOf(file, a, &digest) || !cache.StoreComplete(file.native(), a, digest, L"old") || !Hit(cache,file,L"old")) {
            loop_ok = false; break;
        }
        h = guard(GENERIC_WRITE | FILE_WRITE_ATTRIBUTES, 0);
        FILETIME saved_time{static_cast<DWORD>(a.modified), static_cast<DWORD>(a.modified >> 32)};
        const bool wrote = h != INVALID_HANDLE_VALUE && WriteFile(h, i % 2 ? "ABCDEFGH" : "01234567", 8, &written, nullptr) &&
            written == 8 && SetFileTime(h, nullptr, nullptr, &saved_time);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (!wrote || !VersionOf(file,b) || a.bytes != b.bytes || a.modified != b.modified || !Miss(cache,file) ||
            cache.StoreComplete(file.native(), a, digest, L"stale")) { loop_ok = false; break; }
        if (a == b) ++collisions;
    }
    std::printf("real undelayed rewrites=150 exact natural metadata collisions=%u\n", collisions);
    check(loop_ok, "undelayed rewrites neither return stale content nor accept stale fills");
    const auto replacement = dir / L"replacement.docx";
    check(Store(cache, file, L"new bytes") && Write(replacement, "NEWBYTES") &&
        MoveFileExW(replacement.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING) &&
        Miss(cache, file) && !cache.StoreComplete(file.native(), edited_version, edited_digest, L"old identity"), "replacement file cannot inherit old body or fill");
    check(Store(cache, file, L"") && Hit(cache, file, L""), "verified complete empty body distinct from miss");

    Cache bounded;
    std::vector<fs::path> paths;
    bool all = true;
    for (unsigned i = 0; i < Cache::kMaxEntries + 1; ++i) {
        paths.push_back(dir / (std::to_wstring(i) + L".xlsx"));
        all = all && Write(paths.back(), "12345678") && Store(bounded, paths.back(), L"x");
    }
    check(all && Miss(bounded, paths.front()) && Hit(bounded, paths.back(), L"x"), "17 items evict LRU, retain newest of 16");
    Cache scans;
    const auto fill = [&](size_t i, uint64_t gen) {
        Version v{}; Digest digest{};
        return VersionOf(paths[i], v, &digest) && scans.StoreComplete(paths[i], v, digest, L"x", gen);
    };
    scans.BeginGeneration(101);
    bool primed = true;
    for (size_t i = 0; i < Cache::kMaxEntries; ++i) primed = fill(i, 101) && primed;
    scans.BeginGeneration(205);
    std::wstring scan_body; uint64_t scan_bytes = 0;
    check(primed && !scans.CanCapture(paths.back(), 205) && !fill(16, 205) &&
        scans.TryGet(paths.front(), 100, scan_body, scan_bytes, 205) && scan_body == L"x",
        "early new miss cannot evict an unread previous-generation hit");
    scans.BeginGeneration(800);
    check(!fill(16, 205) && !scans.TryGet(paths.front(), 100, scan_body, scan_bytes, 205) &&
        scans.CanCapture(paths.back(), 800) && fill(16, 800) &&
        scans.TryGet(paths.front(), 100, scan_body, scan_bytes, 800),
        "unused entries age out after one scan; old in-flight reads cannot evict the new generation");
    const std::wstring big(Cache::kMaxBodyChars, L'z');
    Cache bytes_bound;
    all = true;
    for (unsigned i = 0; i < 8; ++i) all = all && Store(bytes_bound, paths[i], big);
    check(all && Miss(bytes_bound, paths[0]) && Hit(bytes_bound, paths[7], big), "2 MiB aggregate path/body budget evicts before entry cap");
    check(!Store(bytes_bound, paths[7], big + L"X") && Hit(bytes_bound, paths[7], big), "oversized body bypass preserves prior entry");
    const auto oversized = dir / L"big.docx";
    check(Write(oversized, "x"), "create file-cap fixture");
    h = CreateFileW(oversized.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    LARGE_INTEGER end{}; end.QuadPart = Cache::kMaxFileBytes + 1;
    const bool extended = h != INVALID_HANDLE_VALUE && SetFilePointerEx(h, end, nullptr, FILE_BEGIN) && SetEndOfFile(h);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    check(extended && !Store(cache, oversized, L"x") && Miss(cache, oversized), "over-limit source never admitted even with tiny plain text");

    std::atomic<bool> go = false, done = false;
    std::vector<std::thread> threads;
    std::atomic<unsigned> bad = 0;
    for (unsigned i = 0; i < 4; ++i) threads.emplace_back([&] {
        while (!go.load()) std::this_thread::yield();
        while (!done.load()) { std::wstring copy; uint64_t n = 0; cache.TryGet(file.native(), 100, copy, n); Store(cache, file, L"x"); }
        for (unsigned j = 0; j < 8; ++j) if (!Miss(cache, file) || Store(cache, file, L"x")) ++bad;
    });
    go = true;
    Sleep(10);
    cache.Retire(); done = true;
    for (auto& thread : threads) thread.join();
    check(!bad && Miss(cache, file) && !Store(cache, file, L"z"), "retired scope cannot repopulate or deliver; concurrent readers quiesce");
    check(DeleteFileW(file.c_str()) != FALSE, "cache retains no open file or byte-range lock");
    std::error_code ec;
    fs::remove_all(dir, ec); check(!ec, "isolated directory cleaned");
    return failures ? 1 : 0;
}
