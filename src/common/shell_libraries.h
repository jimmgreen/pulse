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
#include <algorithm>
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

// Refuse partial snapshots. An offline folder must not silently disappear the
// next time the user reorders a library.
inline bool Read(IShellLibrary* library, Library& out) {
    out.folders.clear();
    Microsoft::WRL::ComPtr<IShellItemArray> items;
    DWORD count = 0;
    if (!library || FAILED(library->GetFolders(LFF_FORCEFILESYSTEM, IID_PPV_ARGS(&items))) ||
        !items || FAILED(items->GetCount(&count)) || !count) return false;
    std::vector<std::wstring> paths;
    for (DWORD i = 0; i < count; ++i) {
        Microsoft::WRL::ComPtr<IShellItem> item;
        if (FAILED(items->GetItemAt(i, &item))) return false;
        auto path = ItemPath(item.Get());
        if (path.empty()) return false;
        paths.push_back(std::move(path));
    }
    Microsoft::WRL::ComPtr<IShellItem> save;
    if (FAILED(library->GetDefaultSaveFolder(DSFT_DETECT, IID_PPV_ARGS(&save)))) return false;
    const auto path = ItemPath(save.Get());
    const auto it = std::find_if(paths.begin(), paths.end(), [&](const auto& folder) { return SamePath(folder, path); });
    if (it == paths.end()) return false;
    std::rotate(paths.begin(), it, it + 1);
    out.folders = std::move(paths);
    return true;
}

inline bool Load(REFKNOWNFOLDERID library_id, Library& out) {
    Microsoft::WRL::ComPtr<IShellLibrary> library;
    out.folders.clear();
    return SUCCEEDED(SHLoadLibraryFromKnownFolder(library_id, STGM_READ, IID_PPV_ARGS(&library))) &&
           Read(library.Get(), out);
}

// Work on an uncommitted Shell object. Resolve every requested folder before
// changing the list and commit only if every operation succeeded.
inline HRESULT Update(IShellLibrary* library, const std::vector<std::wstring>& original,
                      const std::vector<std::wstring>& folders) {
    if (!library || folders.empty()) return E_INVALIDARG;
    Library snapshot;
    if (!Read(library, snapshot) ||
        !std::equal(original.begin(), original.end(), snapshot.folders.begin(), snapshot.folders.end(), SamePath))
        return HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
    std::vector<Microsoft::WRL::ComPtr<IShellItem>> wanted;
    for (const auto& path : folders) {
        Microsoft::WRL::ComPtr<IShellItem> item;
        const auto plain = StripLongPrefix(path);
        HRESULT hr = SHCreateItemFromParsingName(plain.c_str(), nullptr, IID_PPV_ARGS(&item));
        if (FAILED(hr) || !item) return FAILED(hr) ? hr : E_FAIL;
        SFGAOF attributes = 0;
        hr = item->GetAttributes(SFGAO_FOLDER | SFGAO_FILESYSTEM | SFGAO_VALIDATE, &attributes);
        if (FAILED(hr)) return hr;
        if ((attributes & (SFGAO_FOLDER | SFGAO_FILESYSTEM)) != (SFGAO_FOLDER | SFGAO_FILESYSTEM))
            return HRESULT_FROM_WIN32(ERROR_DIRECTORY);
        wanted.push_back(std::move(item));
    }
    Microsoft::WRL::ComPtr<IShellItemArray> current;
    HRESULT hr = library->GetFolders(LFF_FORCEFILESYSTEM, IID_PPV_ARGS(&current));
    if (FAILED(hr) || !current) return FAILED(hr) ? hr : E_FAIL;
    DWORD count = 0;
    if (FAILED(hr = current->GetCount(&count))) return hr;
    for (DWORD i = 0; i < count; ++i) {
        Microsoft::WRL::ComPtr<IShellItem> item;
        if (FAILED(hr = current->GetItemAt(i, &item))) return hr;
        if (FAILED(hr = library->RemoveFolder(item.Get()))) return hr;
    }
    for (const auto& item : wanted)
        if (FAILED(hr = library->AddFolder(item.Get()))) return hr;
    if (FAILED(hr = library->SetDefaultSaveFolder(DSFT_DETECT, wanted.front().Get()))) return hr;
    return library->Commit();
}

inline HRESULT Save(REFKNOWNFOLDERID library_id, const std::vector<std::wstring>& original,
                    const std::vector<std::wstring>& folders) {
    Microsoft::WRL::ComPtr<IShellLibrary> library;
    const HRESULT hr = SHLoadLibraryFromKnownFolder(library_id, STGM_READWRITE, IID_PPV_ARGS(&library));
    return FAILED(hr) ? hr : Update(library.Get(), original, folders);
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
    if (!CreateDirectoryW(plain.c_str(), nullptr)) {
        const DWORD code = GetLastError();
        if (code != ERROR_ALREADY_EXISTS) return HRESULT_FROM_WIN32(code);
        const auto attributes = GetFileAttributesW(plain.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY))
            return HRESULT_FROM_WIN32(ERROR_DIRECTORY);
    }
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
