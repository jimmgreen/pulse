#pragma once
// shell_libraries.h — the Windows libraries (文档/图片/音乐/视频) and the
// known-folder location behind each quick-access link, read and written
// through the Shell so Pulse and Explorer always agree:
//   * a library is IShellLibrary (the .library-ms Explorer edits in 库属性);
//   * a folder's location is IKnownFolderManager::Redirect, what the 位置 tab
//     of 文档属性 runs.
// Header-only: app_model.cpp (several test targets) reads libraries too.

#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <knownfolders.h>
#include <wrl/client.h>
#include <string>
#include <vector>

namespace pulse::shell_libraries {

struct Library {
    // Included folders, the save location first, then the rest in library order.
    std::vector<std::wstring> folders;
};

// Folders added to a library by URL come back in the \\?\ long-path form
// (\\?\D:\x or \\?\UNC\server\x); the Shell will not parse it again, so
// keep the plain path.
inline std::wstring StripLongPrefix(std::wstring path) {
    if (path.rfind(L"\\\\?\\UNC\\", 0) == 0) return L"\\\\" + path.substr(8);
    if (path.rfind(L"\\\\?\\", 0) == 0) return path.substr(4);
    return path;
}

inline std::wstring ItemPath(IShellItem* item) {
    if (!item) return {};
    PWSTR raw = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || !raw) return {};
    std::wstring path(raw);
    CoTaskMemFree(raw);
    return StripLongPrefix(std::move(path));
}

inline bool SamePath(const std::wstring& a, const std::wstring& b) {
    auto trim = [](std::wstring s) {
        s = StripLongPrefix(std::move(s));
        while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
        return s;
    };
    return CompareStringOrdinal(trim(a).c_str(), -1, trim(b).c_str(), -1, TRUE) == CSTR_EQUAL;
}

inline bool Load(REFKNOWNFOLDERID library_id, Library& out) {
    out.folders.clear();
    Microsoft::WRL::ComPtr<IShellLibrary> library;
    if (FAILED(SHLoadLibraryFromKnownFolder(library_id, STGM_READ, IID_PPV_ARGS(&library))) || !library)
        return false;
    Microsoft::WRL::ComPtr<IShellItemArray> items;
    DWORD count = 0;
    if (SUCCEEDED(library->GetFolders(LFF_FORCEFILESYSTEM, IID_PPV_ARGS(&items))) && items &&
        SUCCEEDED(items->GetCount(&count))) {
        for (DWORD i = 0; i < count; ++i) {
            Microsoft::WRL::ComPtr<IShellItem> item;
            if (FAILED(items->GetItemAt(i, &item))) continue;
            std::wstring path = ItemPath(item.Get());
            if (!path.empty()) out.folders.push_back(std::move(path));
        }
    }
    Microsoft::WRL::ComPtr<IShellItem> save;
    if (SUCCEEDED(library->GetDefaultSaveFolder(DSFT_DETECT, IID_PPV_ARGS(&save))) && save) {
        const std::wstring path = ItemPath(save.Get());
        for (size_t i = 1; i < out.folders.size(); ++i) {
            if (!SamePath(out.folders[i], path)) continue;
            std::wstring first = std::move(out.folders[i]);
            out.folders.erase(out.folders.begin() + static_cast<std::ptrdiff_t>(i));
            out.folders.insert(out.folders.begin(), std::move(first));
            break;
        }
    }
    return true;
}

// Replaces the library's folders with `folders` in that order; the first one
// becomes the save location. Folders the Shell cannot resolve are skipped.
inline HRESULT Save(REFKNOWNFOLDERID library_id, const std::vector<std::wstring>& folders) {
    Microsoft::WRL::ComPtr<IShellLibrary> library;
    HRESULT hr = SHLoadLibraryFromKnownFolder(library_id, STGM_READWRITE, IID_PPV_ARGS(&library));
    if (FAILED(hr) || !library) return FAILED(hr) ? hr : E_FAIL;
    std::vector<Microsoft::WRL::ComPtr<IShellItem>> wanted;
    for (const auto& path : folders) {
        Microsoft::WRL::ComPtr<IShellItem> item;
        const std::wstring plain = StripLongPrefix(path);
        if (SUCCEEDED(SHCreateItemFromParsingName(plain.c_str(), nullptr, IID_PPV_ARGS(&item))) && item)
            wanted.push_back(item);
    }
    if (wanted.empty() && !folders.empty()) return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
    // Library order is insertion order: take the file-system folders out, then
    // add the list back in the order asked for. Other locations stay put.
    Microsoft::WRL::ComPtr<IShellItemArray> current;
    DWORD count = 0;
    if (SUCCEEDED(library->GetFolders(LFF_FORCEFILESYSTEM, IID_PPV_ARGS(&current))) && current &&
        SUCCEEDED(current->GetCount(&count))) {
        for (DWORD i = 0; i < count; ++i) {
            Microsoft::WRL::ComPtr<IShellItem> item;
            if (SUCCEEDED(current->GetItemAt(i, &item)) && item) library->RemoveFolder(item.Get());
        }
    }
    for (const auto& item : wanted) {
        hr = library->AddFolder(item.Get());
        if (FAILED(hr)) return hr;
    }
    if (!wanted.empty()) {
        hr = library->SetDefaultSaveFolder(DSFT_DETECT, wanted.front().Get());
        if (FAILED(hr)) return hr;
    }
    return library->Commit();
}

// Where the folder lives on a fresh profile (%USERPROFILE%\Documents, …).
inline std::wstring DefaultLocation(REFKNOWNFOLDERID folder_id) {
    PWSTR raw = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(folder_id, KF_FLAG_DEFAULT_PATH | KF_FLAG_DONT_VERIFY, nullptr, &raw);
    std::wstring path = SUCCEEDED(hr) && raw ? std::wstring(raw) : std::wstring{};
    if (raw) CoTaskMemFree(raw);
    return path;
}

// 位置 › 移动…: points the known folder at `target`, moving what the old
// location holds when `move_contents` (the Shell shows its own progress and
// conflict UI, owned by `owner`). `error` gets the Shell's message, if any.
inline HRESULT Relocate(HWND owner, REFKNOWNFOLDERID folder_id, const std::wstring& target,
                        bool move_contents, std::wstring* error) {
    Microsoft::WRL::ComPtr<IKnownFolderManager> manager;
    HRESULT hr = CoCreateInstance(CLSID_KnownFolderManager, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&manager));
    if (FAILED(hr) || !manager) return FAILED(hr) ? hr : E_FAIL;
    // The registry must get a plain path; \\?\ there breaks other programs.
    const std::wstring plain = StripLongPrefix(target);
    CreateDirectoryW(plain.c_str(), nullptr);
    KF_REDIRECT_FLAGS flags = KF_REDIRECT_WITH_UI;
    if (move_contents) flags |= KF_REDIRECT_COPY_CONTENTS | KF_REDIRECT_DEL_SOURCE_CONTENTS;
    LPWSTR message = nullptr;
    hr = manager->Redirect(folder_id, owner, flags, plain.c_str(), 0, nullptr, &message);
    if (message) {
        if (error) *error = message;
        CoTaskMemFree(message);
    }
    return hr;
}

} // namespace pulse::shell_libraries
