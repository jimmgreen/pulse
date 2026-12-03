#pragma once

#include <windows.h>
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace pulse::app::archive_stage {

inline HWND FindOwner(HWND owner, const wchar_t* expected_class) noexcept {
    for (HWND hwnd : {owner, GetAncestor(owner, GA_ROOT)}) {
        wchar_t cls[128]{};
        DWORD pid = 0;
        if (hwnd && GetWindowThreadProcessId(hwnd, &pid) && pid == GetCurrentProcessId() &&
            GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) && wcscmp(cls, expected_class) == 0) return hwnd;
    }
    return nullptr;
}

// %TEMP%\Pulse\vfs_cache\<pid>_x<seq>: where items wait on their way out.
inline std::wstring VfsStagingDir() {
    static std::atomic<uint64_t> seq{1};
    wchar_t temp[MAX_PATH + 2]{};
    const DWORD n = GetTempPathW(static_cast<DWORD>(std::size(temp)), temp);
    if (n == 0 || n >= std::size(temp)) return {};
    std::filesystem::path dir(std::wstring_view(temp, n));
    std::error_code ec;
    for (const auto* part : {L"Pulse", L"vfs_cache"}) {
        dir /= part;
        std::filesystem::create_directory(dir, ec);
        const DWORD attr = GetFileAttributesW(dir.c_str());
        if (ec || attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY) ||
            (attr & FILE_ATTRIBUTE_REPARSE_POINT)) return {};
    }
    for (unsigned attempt = 0; attempt < 128; ++attempt) {
        const auto fresh = dir / (std::to_wstring(GetCurrentProcessId()) + L"_x" + std::to_wstring(seq.fetch_add(1)));
        if (std::filesystem::create_directory(fresh, ec)) return fresh.wstring();
        if (ec) return {};
    }
    return {};
}

// Only remove private stage roots created by this process. Revalidate the
// cache ancestry on disposal; no archive-controlled path is a cleanup root.
inline void DiscardStage(const std::wstring& path) noexcept {
    try {
        wchar_t temp[MAX_PATH + 2]{};
        const DWORD n = GetTempPathW(static_cast<DWORD>(std::size(temp)), temp);
        if (!n || n >= std::size(temp)) return;
        const std::filesystem::path root(path);
        const auto base = std::filesystem::path(std::wstring_view(temp, n)) / L"Pulse" / L"vfs_cache";
        const auto name = root.filename().wstring();
        const auto prefix = std::to_wstring(GetCurrentProcessId()) + L"_x";
        if (root.parent_path() != base || !name.starts_with(prefix) || name.size() == prefix.size() ||
            name.find_first_not_of(L"0123456789", prefix.size()) != std::wstring::npos) return;
        for (const auto& dir : {base.parent_path(), base, root}) {
            const DWORD attr = GetFileAttributesW(dir.c_str());
            if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY) ||
                (attr & FILE_ATTRIBUTE_REPARSE_POINT)) return;
        }
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    } catch (...) {}
}

inline DWORD WINAPI DiscardStageWork(void* context) {
    std::unique_ptr<std::wstring> path(static_cast<std::wstring*>(context));
    DiscardStage(*path);
    return 0;
}

inline void QueueDiscardStage(std::wstring path) noexcept {
    auto* owned = new (std::nothrow) std::wstring(std::move(path));
    if (!owned) { DiscardStage(path); return; }
    if (!QueueUserWorkItem(DiscardStageWork, owned, WT_EXECUTEDEFAULT)) DiscardStageWork(owned);
}

inline std::vector<std::wstring> VfsStagedChildren(const std::wstring& dir) {
    std::vector<std::wstring> out;
    std::error_code ec;
    for (auto it = std::filesystem::directory_iterator(dir, ec); it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (ec) return {};
        out.push_back(it->path().wstring());
    }
    if (ec) return {};
    return out;
}

}  // namespace pulse::app::archive_stage
