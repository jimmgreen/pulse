// drag_drop.cpp — See drag_drop.h for the contract.
#include "drag_drop.h"
#include "../fs/fs_recycle.h"
#include "../common/shell_id.h"
#include "../common/rename_filename.h"
#include "../common/archiver_temp.h"
#include <utility>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlguid.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <vector>

namespace pulse::ui {

namespace {
thread_local WindowDropTarget* g_wheel_target = nullptr;

CLIPFORMAT FileDescriptorWFormat() {
    static const CLIPFORMAT cf = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
    return cf;
}

CLIPFORMAT FileDescriptorAFormat() {
    static const CLIPFORMAT cf = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORA));
    return cf;
}

CLIPFORMAT FileContentsFormat() {
    static const CLIPFORMAT cf = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILECONTENTS));
    return cf;
}

CLIPFORMAT UniformResourceLocatorWFormat() {
    static const CLIPFORMAT cf = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"UniformResourceLocatorW"));
    return cf;
}

CLIPFORMAT UniformResourceLocatorAFormat() {
    static const CLIPFORMAT cf = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"UniformResourceLocator"));
    return cf;
}

CLIPFORMAT HtmlFormat() {
    static const CLIPFORMAT cf = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"HTML Format"));
    return cf;
}

bool QueryHGlobalFormatExact(IDataObject* obj, CLIPFORMAT cf) {
    if (!obj || !cf) return false;
    FORMATETC fmt{cf, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    // Strictly require S_OK: zipfldr.dll returns S_FALSE (1) for unsupported
    // CFSTR_FILEDESCRIPTORA, and SUCCEEDED(S_FALSE) would falsely report support.
    return obj->QueryGetData(&fmt) == S_OK;
}

bool IsBrowserBookmarkSource(IDataObject* obj) {
    return QueryHGlobalFormatExact(obj, UniformResourceLocatorWFormat()) ||
           QueryHGlobalFormatExact(obj, UniformResourceLocatorAFormat()) ||
           QueryHGlobalFormatExact(obj, HtmlFormat());
}

bool IsBrowserShortcutExtension(std::wstring_view relative_path) noexcept {
    const size_t slash = relative_path.find_last_of(L"\\/");
    const std::wstring_view leaf = (slash == std::wstring_view::npos)
        ? relative_path : relative_path.substr(slash + 1);
    const size_t dot = leaf.rfind(L'.');
    if (dot == std::wstring_view::npos) return false;
    const std::wstring_view ext = leaf.substr(dot);
    auto eq_ci = [](std::wstring_view a, std::wstring_view b) noexcept {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            const wchar_t ca = (a[i] >= L'A' && a[i] <= L'Z') ? static_cast<wchar_t>(a[i] + 32) : a[i];
            const wchar_t cb = (b[i] >= L'A' && b[i] <= L'Z') ? static_cast<wchar_t>(b[i] + 32) : b[i];
            if (ca != cb) return false;
        }
        return true;
    };
    return eq_ci(ext, L".url") || eq_ci(ext, L".lnk") || eq_ci(ext, L".website");
}

bool ProbeFileContents(IDataObject* obj, CLIPFORMAT content_cf, LONG index) {
    if (!obj || !content_cf || index < 0) return false;
    FORMATETC combined{content_cf, nullptr, DVASPECT_CONTENT, index,
                       TYMED_ISTREAM | TYMED_HGLOBAL | TYMED_ISTORAGE};
    if (obj->QueryGetData(&combined) == S_OK) return true;
    constexpr DWORD kSingleTymeds[] = {TYMED_ISTREAM, TYMED_HGLOBAL, TYMED_ISTORAGE};
    for (DWORD tymed : kSingleTymeds) {
        FORMATETC single{content_cf, nullptr, DVASPECT_CONTENT, index, tymed};
        if (obj->QueryGetData(&single) == S_OK) return true;
    }
    return false;
}

enum class DescriptorReadResult { kUnavailable, kInvalid, kOk };

struct ScopedStgMedium {
    STGMEDIUM value{};
    ~ScopedStgMedium() { ReleaseStgMedium(&value); }
};

DescriptorReadResult ReadDescriptorListW(IDataObject* obj, bool browser_source,
                                         std::vector<VirtualDropItem>& out) {
    out.clear();
    const CLIPFORMAT cf = FileDescriptorWFormat();
    if (!QueryHGlobalFormatExact(obj, cf)) return DescriptorReadResult::kUnavailable;
    FORMATETC format{cf, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    ScopedStgMedium medium;
    if (FAILED(obj->GetData(&format, &medium.value)) || medium.value.tymed != TYMED_HGLOBAL ||
        !medium.value.hGlobal) {
        return DescriptorReadResult::kUnavailable;
    }
    constexpr size_t header = offsetof(FILEGROUPDESCRIPTORW, fgd);
    const size_t bytes = GlobalSize(medium.value.hGlobal);
    if (bytes < header) return DescriptorReadResult::kInvalid;
    struct Locked {
        HGLOBAL memory;
        const FILEGROUPDESCRIPTORW* group;
        ~Locked() { if (group) GlobalUnlock(memory); }
    } locked{medium.value.hGlobal, static_cast<const FILEGROUPDESCRIPTORW*>(GlobalLock(medium.value.hGlobal))};
    if (!locked.group || locked.group->cItems == 0 || locked.group->cItems > kMaxVirtualDropItems ||
        locked.group->cItems > (bytes - header) / sizeof(FILEDESCRIPTORW)) {
        return DescriptorReadResult::kInvalid;
    }

    out.reserve(locked.group->cItems);
    for (UINT i = 0; i < locked.group->cItems; ++i) {
        const auto& file = locked.group->fgd[i];
        const size_t length = wcsnlen_s(file.cFileName, std::size(file.cFileName));
        if (length == 0 || length == std::size(file.cFileName)) return DescriptorReadResult::kInvalid;
        if ((file.dwFlags & FD_ATTRIBUTES) &&
            (file.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE))) {
            return DescriptorReadResult::kInvalid;
        }
        const std::wstring_view raw_name(file.cFileName, length);
        const bool trailing_sep = raw_name.back() == L'\\' || raw_name.back() == L'/';
        const bool is_dir = ((file.dwFlags & FD_ATTRIBUTES) &&
                             (file.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) ||
                            trailing_sep;
        std::wstring relative = NormalizeVirtualRelativePath(raw_name, is_dir);
        if (relative.empty()) return DescriptorReadResult::kInvalid;
        if (!is_dir && browser_source && IsBrowserShortcutExtension(relative)) {
            return DescriptorReadResult::kInvalid;
        }

        VirtualDropItem item{};
        item.descriptor_index = static_cast<LONG>(i);
        item.relative_path = std::move(relative);
        item.is_dir = is_dir;
        item.has_size = !is_dir && (file.dwFlags & FD_FILESIZE) != 0;
        if (item.has_size) {
            item.file_size = (static_cast<uint64_t>(file.nFileSizeHigh) << 32) |
                             static_cast<uint64_t>(file.nFileSizeLow);
        }
        item.has_write_time = (file.dwFlags & FD_WRITESTIME) != 0;
        if (item.has_write_time) item.last_write_time = file.ftLastWriteTime;
        out.push_back(std::move(item));
    }
    return DescriptorReadResult::kOk;
}

DescriptorReadResult ReadDescriptorListA(IDataObject* obj, bool browser_source,
                                         std::vector<VirtualDropItem>& out) {
    out.clear();
    const CLIPFORMAT cf = FileDescriptorAFormat();
    if (!QueryHGlobalFormatExact(obj, cf)) return DescriptorReadResult::kUnavailable;
    FORMATETC format{cf, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    ScopedStgMedium medium;
    if (FAILED(obj->GetData(&format, &medium.value)) || medium.value.tymed != TYMED_HGLOBAL ||
        !medium.value.hGlobal) {
        return DescriptorReadResult::kUnavailable;
    }
    constexpr size_t header = offsetof(FILEGROUPDESCRIPTORA, fgd);
    const size_t bytes = GlobalSize(medium.value.hGlobal);
    if (bytes < header) return DescriptorReadResult::kInvalid;
    struct Locked {
        HGLOBAL memory;
        const FILEGROUPDESCRIPTORA* group;
        ~Locked() { if (group) GlobalUnlock(memory); }
    } locked{medium.value.hGlobal, static_cast<const FILEGROUPDESCRIPTORA*>(GlobalLock(medium.value.hGlobal))};
    if (!locked.group || locked.group->cItems == 0 || locked.group->cItems > kMaxVirtualDropItems ||
        locked.group->cItems > (bytes - header) / sizeof(FILEDESCRIPTORA)) {
        return DescriptorReadResult::kInvalid;
    }

    out.reserve(locked.group->cItems);
    for (UINT i = 0; i < locked.group->cItems; ++i) {
        const auto& file = locked.group->fgd[i];
        const size_t length = strnlen_s(file.cFileName, std::size(file.cFileName));
        if (length == 0 || length == std::size(file.cFileName)) return DescriptorReadResult::kInvalid;
        if ((file.dwFlags & FD_ATTRIBUTES) &&
            (file.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE))) {
            return DescriptorReadResult::kInvalid;
        }
        const int wide_len = MultiByteToWideChar(CP_ACP, 0, file.cFileName, static_cast<int>(length), nullptr, 0);
        if (wide_len <= 0) return DescriptorReadResult::kInvalid;
        std::wstring raw_name(static_cast<size_t>(wide_len), L'\0');
        if (MultiByteToWideChar(CP_ACP, 0, file.cFileName, static_cast<int>(length),
                                raw_name.data(), wide_len) != wide_len) {
            return DescriptorReadResult::kInvalid;
        }
        const bool trailing_sep = raw_name.back() == L'\\' || raw_name.back() == L'/';
        const bool is_dir = ((file.dwFlags & FD_ATTRIBUTES) &&
                             (file.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) ||
                            trailing_sep;
        std::wstring relative = NormalizeVirtualRelativePath(raw_name, is_dir);
        if (relative.empty()) return DescriptorReadResult::kInvalid;
        if (!is_dir && browser_source && IsBrowserShortcutExtension(relative)) {
            return DescriptorReadResult::kInvalid;
        }

        VirtualDropItem item{};
        item.descriptor_index = static_cast<LONG>(i);
        item.relative_path = std::move(relative);
        item.is_dir = is_dir;
        item.has_size = !is_dir && (file.dwFlags & FD_FILESIZE) != 0;
        if (item.has_size) {
            item.file_size = (static_cast<uint64_t>(file.nFileSizeHigh) << 32) |
                             static_cast<uint64_t>(file.nFileSizeLow);
        }
        item.has_write_time = (file.dwFlags & FD_WRITESTIME) != 0;
        if (item.has_write_time) item.last_write_time = file.ftLastWriteTime;
        out.push_back(std::move(item));
    }
    return DescriptorReadResult::kOk;
}

UINT PreferredEffectFormat() {
    static UINT fmt = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    return fmt;
}

UINT PerformedEffectFormat() {
    static UINT fmt = RegisterClipboardFormatW(CFSTR_PERFORMEDDROPEFFECT);
    return fmt;
}

UINT LogicalPerformedEffectFormat() {
    static UINT fmt = RegisterClipboardFormatW(CFSTR_LOGICALPERFORMEDDROPEFFECT);
    return fmt;
}

UINT FileNameWFormat() {
    static UINT fmt = RegisterClipboardFormatW(CFSTR_FILENAMEW);
    return fmt;
}

UINT FileNameFormat() {
    static UINT fmt = RegisterClipboardFormatW(CFSTR_FILENAME);
    return fmt;
}

UINT ShellIdListFormat() {
    static UINT fmt = RegisterClipboardFormatW(CFSTR_SHELLIDLIST);
    return fmt;
}

DWORD ReadDwordFormat(IDataObject* obj, CLIPFORMAT format) {
    if (!obj) return 0;
    FORMATETC fmt{ format, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    ScopedStgMedium medium;
    if (FAILED(obj->GetData(&fmt, &medium.value)) || medium.value.tymed != TYMED_HGLOBAL ||
        !medium.value.hGlobal || GlobalSize(medium.value.hGlobal) < sizeof(DWORD)) return 0;
    DWORD value = 0;
    if (const void* p = GlobalLock(medium.value.hGlobal)) {
        std::memcpy(&value, p, sizeof(value));
        GlobalUnlock(medium.value.hGlobal);
    }
    return value;
}

void WriteDwordFormat(IDataObject* obj, CLIPFORMAT format, DWORD value) {
    if (!obj) return;
    FORMATETC fmt{ format, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    STGMEDIUM medium{};
    medium.tymed = TYMED_HGLOBAL;
    medium.hGlobal = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DWORD));
    if (!medium.hGlobal) return;
    auto* slot = static_cast<DWORD*>(GlobalLock(medium.hGlobal));
    if (!slot) { GlobalFree(medium.hGlobal); return; }
    *slot = value;
    GlobalUnlock(medium.hGlobal);
    if (FAILED(obj->SetData(&fmt, &medium, TRUE))) ReleaseStgMedium(&medium);
}

HRESULT CreateShellFilesDataObject(const std::vector<std::wstring>& paths,
                                   IDataObject** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (paths.empty()) return E_INVALIDARG;
    std::vector<PIDLIST_ABSOLUTE> pidls;
    pidls.reserve(paths.size());
    for (const auto& path : paths) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (FAILED(shell_id::ParseId(path, &pidl)) || !pidl) {
            for (auto* p : pidls) CoTaskMemFree(p);
            return E_FAIL;
        }
        pidls.push_back(pidl);
    }
    IShellItemArray* array = nullptr;
    HRESULT hr = SHCreateShellItemArrayFromIDLists(
        static_cast<UINT>(pidls.size()),
        const_cast<PCIDLIST_ABSOLUTE_ARRAY>(pidls.data()),
        &array);
    for (auto* p : pidls) CoTaskMemFree(p);
    if (FAILED(hr) || !array) return FAILED(hr) ? hr : E_FAIL;
    hr = array->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(out));
    array->Release();
    return hr;
}

} // namespace

// ---------------------------------------------------------------------------
// Pure helpers
// ---------------------------------------------------------------------------
std::wstring VolumeRoot(const std::wstring& path) {
    std::wstring p = path;
    if (p.starts_with(L"\\\\?\\UNC\\")) p = L"\\\\" + p.substr(8);
    else if (p.starts_with(L"\\\\?\\")) p = p.substr(4);
    if (p.size() >= 3 && std::iswalpha(p[0]) && p[1] == L':') return p.substr(0, 3);
    if (p.size() >= 5 && p[0] == L'\\' && p[1] == L'\\') {
        auto s3 = p.find(L'\\', 2);
        if (s3 == std::wstring::npos || s3 + 1 >= p.size()) return L"";
        auto s4 = p.find(L'\\', s3 + 1);
        return p.substr(0, s4); // \\server\share
    }
    return L"";
}

DWORD ComputeDropEffect(DWORD key_state, const std::wstring& source_sample,
                        const std::wstring& dest_dir, DWORD allowed,
                        DWORD preferred_effect) {
    const bool ctrl = (key_state & MK_CONTROL) != 0;
    const bool shift = (key_state & MK_SHIFT) != 0;
    DWORD want;
    if (ctrl && !shift) {
        want = DROPEFFECT_COPY;
    } else if (shift && !ctrl) {
        want = DROPEFFECT_MOVE;
    } else if (ctrl && shift) {
        want = DROPEFFECT_LINK;
    } else {
        // No modifier: a source that names exactly one of copy/move gets it.
        // Browser download lists, Electron-style staged drags and archive
        // tools offer COPY|MOVE but ask for COPY; moving those deletes the
        // user's original. COPY|MOVE itself means "either is fine" (Pulse's
        // own drags publish it), so it keeps Explorer's same-volume default.
        const DWORD preferred = preferred_effect & (DROPEFFECT_COPY | DROPEFFECT_MOVE);
        if (preferred == DROPEFFECT_COPY || preferred == DROPEFFECT_MOVE) {
            want = preferred;
        } else {
            std::wstring sv = VolumeRoot(source_sample);
            std::wstring dv = VolumeRoot(dest_dir);
            want = (!sv.empty() && sv == dv) ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
        }
    }
    if (want & allowed) return want;
    // Fall back to whatever the source allows.
    if (allowed & DROPEFFECT_COPY) return DROPEFFECT_COPY;
    if (allowed & DROPEFFECT_MOVE) return DROPEFFECT_MOVE;
    if (allowed & DROPEFFECT_LINK) return DROPEFFECT_LINK;
    return DROPEFFECT_NONE;
}

std::wstring FirstDroppableFolder(const std::vector<std::wstring>& sources) {
    for (const auto& path : sources) {
        if (path.empty()) continue;
        const DWORD attrs = GetFileAttributesW(path.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY))
            return path;
    }
    return {};
}

bool LooksLikeFolderShortcut(const std::wstring& path) {
    if (path.size() < 4) return false;
    return _wcsicmp(path.c_str() + (path.size() - 4), L".lnk") == 0;
}

bool DropIntoOwnFolder(const std::vector<std::wstring>& sources, const std::wstring& dest_dir) {
    const auto comparable = [](std::wstring path) {
        if (path.rfind(L"\\\\?\\UNC\\", 0) == 0) path = L"\\\\" + path.substr(8);
        else if (path.rfind(L"\\\\?\\", 0) == 0) path = path.substr(4);
        for (auto& c : path) if (c == L'/') c = L'\\';
        while (path.size() > 3 && path.back() == L'\\') path.pop_back();
        return path;
    };
    const std::wstring dest = comparable(dest_dir);
    if (dest.empty()) return false;
    for (const auto& item : sources) {
        const std::wstring source = comparable(item);
        if (source.empty() || source.size() > dest.size() ||
            _wcsnicmp(dest.c_str(), source.c_str(), source.size()) != 0) continue;
        if (dest.size() == source.size() || dest[source.size()] == L'\\' || source.back() == L'\\')
            return true;
    }
    return false;
}

bool IsDropLaunchProgram(const std::wstring& path) {
    const size_t dot = path.find_last_of(L'.');
    const size_t slash = path.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) return false;
    for (const wchar_t* program : {L".exe", L".com", L".bat", L".cmd"})
        if (_wcsicmp(path.c_str() + dot, program) == 0) return true;
    return false;
}

std::wstring DropLaunchArguments(const std::vector<std::wstring>& sources) {
    std::wstring arguments;
    for (std::wstring path : sources) {
        if (path.rfind(L"\\\\?\\UNC\\", 0) == 0) path = L"\\\\" + path.substr(8);
        else if (path.rfind(L"\\\\?\\", 0) == 0) path = path.substr(4);
        if (path.empty()) continue;
        if (!arguments.empty()) arguments += L' ';
        // File names cannot contain '"'; only a trailing backslash needs care.
        if (path.find_first_of(L" \t") == std::wstring::npos) {
            arguments += path;
            continue;
        }
        arguments += L'"';
        arguments += path;
        if (path.back() == L'\\') arguments += L'\\';
        arguments += L'"';
    }
    return arguments;
}

// ---------------------------------------------------------------------------
// IDataObject inspection
// ---------------------------------------------------------------------------
namespace {
bool LooksLikeRepositoryUrl(std::wstring_view path) {
    const size_t colon = path.find(L':');
    if (colon <= 1 || colon == path.npos || colon + 1 >= path.size() ||
        (path[colon + 1] != L'/' && path[colon + 1] != L'\\')) return false;
    const auto ascii_alpha = [](wchar_t c) { return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z'); };
    if (!ascii_alpha(path[0])) return false;
    for (size_t i = 1; i < colon; ++i) {
        const wchar_t c = path[i];
        if (!ascii_alpha(c) && !(c >= L'0' && c <= L'9') && c != L'+' && c != L'.' && c != L'-') return false;
    }
    return true;
}

// Decode only the leaf for matching. Never resolve or open the URL.
std::wstring RepositoryLeaf(std::wstring_view url) {
    while (!url.empty() && (url.back() == L'/' || url.back() == L'\\')) url.remove_suffix(1);
    const auto slash = url.find_last_of(LR"(/\)");
    if (slash == url.npos || slash <= url.find(L':')) return {};
    const auto leaf = url.substr(slash + 1);
    std::wstring decoded;
    const auto nibble = [](wchar_t c) -> int {
        if (c >= L'0' && c <= L'9') return c - L'0';
        if (c >= L'a' && c <= L'f') return c - L'a' + 10;
        if (c >= L'A' && c <= L'F') return c - L'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < leaf.size();) {
        if (leaf[i] != L'%') { decoded.push_back(leaf[i++]); continue; }
        std::string utf8;
        while (i < leaf.size() && leaf[i] == L'%') {
            if (i + 2 >= leaf.size()) return {};
            const auto h = nibble(leaf[i + 1]), l = nibble(leaf[i + 2]);
            if (h < 0 || l < 0 || (!h && !l)) return {};
            utf8.push_back(static_cast<char>((h << 4) | l));
            i += 3;
        }
        const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
        if (n <= 0) return {};
        const auto start = decoded.size();
        decoded.resize(start + n);
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), decoded.data() + start, n);
    }
    const auto safe = NormalizeVirtualRelativePath(decoded, false);
    return safe == decoded && safe.find(L'\\') == safe.npos ? safe : std::wstring{};
}

enum class HdropKind { None, Empty, Paths, Urls, Invalid };
HdropKind ReadHDrop(IDataObject* obj, std::vector<std::wstring>& out, STGMEDIUM* provider_lease = nullptr) {
    out.clear();
    if (!obj) return HdropKind::None;
    FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM medium{};
    if (FAILED(obj->GetData(&fmt, &medium))) return HdropKind::None;
    if (medium.tymed != TYMED_HGLOBAL || !medium.hGlobal) {
        ReleaseStgMedium(&medium);
        return HdropKind::None;
    }
    HDROP hdrop = static_cast<HDROP>(medium.hGlobal);
    const UINT count = DragQueryFileW(hdrop, 0xFFFFFFFF, nullptr, 0);
    HdropKind kind = HdropKind::Empty;
    for (UINT i = 0; i < count; ++i) {
        const UINT len = DragQueryFileW(hdrop, i, nullptr, 0);
        std::wstring path(static_cast<size_t>(len) + 1, L'\0');
        if (!len || DragQueryFileW(hdrop, i, path.data(), len + 1) != len) {
            kind = HdropKind::Invalid;
            break;
        }
        path.resize(len);
        const auto entry = LooksLikeRepositoryUrl(path) ? HdropKind::Urls : HdropKind::Paths;
        if (kind != HdropKind::Empty && kind != entry) {
            kind = HdropKind::Invalid;
            break;
        }
        kind = entry;
        if (kind == HdropKind::Urls) path = RepositoryLeaf(path);
        if (path.empty()) { kind = HdropKind::Invalid; break; }
        out.push_back(std::move(path));
    }
    if (kind == HdropKind::Invalid) out.clear();
    // pUnkForRelease can retire the actual VMware files.
    if (kind == HdropKind::Paths && provider_lease && medium.pUnkForRelease &&
        std::any_of(out.begin(), out.end(), common::IsVmwareTransferPath))
        *provider_lease = medium;
    else ReleaseStgMedium(&medium);
    return kind;
}

bool RepositoryCopyAllowed(DWORD allowed, DWORD key_state) noexcept {
    return (allowed & DROPEFFECT_COPY) && !(key_state & (MK_SHIFT | MK_ALT));
}
} // namespace

bool ExtractHDropPaths(IDataObject* obj, std::vector<std::wstring>& out) {
    if (ReadHDrop(obj, out) == HdropKind::Paths) return true;
    out.clear();
    return false;
}

bool ExtractHDropPaths(IDataObject* obj, std::vector<std::wstring>& out, STGMEDIUM& provider_lease) {
    if (ReadHDrop(obj, out, &provider_lease) == HdropKind::Paths) return true;
    out.clear();
    return false;
}
bool IsShellItemId(const std::wstring& path) {
    return path.size() > 2 && path[0] == L':' && path[1] == L':';
}

bool ExtractShellItemIds(IDataObject* obj, std::vector<std::wstring>& out) {
    out.clear();
    if (!obj) return false;
    IShellItemArray* array = nullptr;
    if (FAILED(SHCreateShellItemArrayFromDataObject(obj, IID_PPV_ARGS(&array))) || !array) return false;
    DWORD count = 0;
    if (FAILED(array->GetCount(&count))) count = 0;
    for (DWORD i = 0; i < count; ++i) {
        IShellItem* item = nullptr;
        LPWSTR name = nullptr;
        if (SUCCEEDED(array->GetItemAt(i, &item)) && item &&
            SUCCEEDED(item->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &name)) && name) {
            // A phone item travels as its ID list: its parsing name does not parse back.
            out.emplace_back(IsShellItemId(name) ? shell_id::FromItem(item) : std::wstring(name));
        }
        if (name) CoTaskMemFree(name);
        if (item) item->Release();
        if (out.size() != i + 1 || !IsShellItemId(out.back())) {
            out.clear();
            break;
        }
    }
    array->Release();
    return !out.empty();
}

DWORD PreferredDropEffect(IDataObject* obj) {
    return ReadDwordFormat(obj, static_cast<CLIPFORMAT>(PreferredEffectFormat()));
}

bool HasVirtualFileDropFormat(IDataObject* obj) {
    if (!obj) return false;
    return QueryHGlobalFormatExact(obj, FileDescriptorWFormat()) ||
           QueryHGlobalFormatExact(obj, FileDescriptorAFormat());
}

bool VirtualDropMatchesPaths(const std::vector<std::wstring>& paths, const std::vector<VirtualDropItem>& items) {
    if (paths.empty() || items.empty()) return false;
    using Name = std::wstring_view;
    std::vector<Name> leaves, roots;
    for (const Name path : paths) {
        const auto leaf = path.substr(path.find_last_of(L"\\/") + 1);
        if (leaf.empty()) return false;
        leaves.push_back(leaf);
    }
    for (const auto& item : items) {
        const Name name = item.relative_path;
        roots.push_back(name.substr(0, name.find(L'\\')));
    }
    const auto compare = [](Name a, Name b) {
        return CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
                                    b.data(), static_cast<int>(b.size()), TRUE);
    };
    const auto less = [&](Name a, Name b) { return compare(a, b) == CSTR_LESS_THAN; };
    const auto equal = [&](Name a, Name b) { return compare(a, b) == CSTR_EQUAL; };
    std::sort(leaves.begin(), leaves.end(), less);
    std::sort(roots.begin(), roots.end(), less);
    roots.erase(std::unique(roots.begin(), roots.end(), equal), roots.end());
    return leaves.size() == roots.size() && std::equal(leaves.begin(), leaves.end(), roots.begin(), equal);
}

static bool ReadVirtualFileDropInternal(IDataObject* obj, std::vector<VirtualDropItem>& items, bool verify_all) {
    items.clear();
    if (!obj) return false;
    const CLIPFORMAT content_cf = FileContentsFormat();
    if (!content_cf) return false;

    const bool browser_source = IsBrowserBookmarkSource(obj);
    std::vector<VirtualDropItem> parsed;
    const DescriptorReadResult w_result = ReadDescriptorListW(obj, browser_source, parsed);
    if (w_result == DescriptorReadResult::kInvalid) return false;
    if (w_result == DescriptorReadResult::kUnavailable) {
        if (ReadDescriptorListA(obj, browser_source, parsed) != DescriptorReadResult::kOk) {
            return false;
        }
    }

    if (!ValidateVirtualDropTree(parsed)) return false;

    // Sample CFSTR_FILECONTENTS on up to 8 non-directory file items. Directory
    // entries are skipped (zipfldr.dll rejects GetData on directories), and an
    // all-empty-directory batch requires no FILECONTENTS probe.
    constexpr size_t kMaxContentProbes = 8;
    size_t probed = 0;
    for (const auto& item : parsed) {
        if (item.is_dir) continue;
        if (!ProbeFileContents(obj, content_cf, item.descriptor_index)) return false;
        if (++probed >= kMaxContentProbes && !verify_all) break;
    }

    items.swap(parsed);
    return true;
}

bool ReadVirtualFileDrop(IDataObject* obj, std::vector<VirtualDropItem>& items) {
    return ReadVirtualFileDropInternal(obj, items, false);
}

// ---------------------------------------------------------------------------
// Format enumerator for FileDataObject.
// ---------------------------------------------------------------------------
namespace {

constexpr ULONG kFormatCount = 6;

class FormatEnumerator final : public IEnumFORMATETC {
public:
    IFACEMETHODIMP QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumFORMATETC) {
            *out = static_cast<IEnumFORMATETC*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    IFACEMETHODIMP_(ULONG) Release() override {
        LONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    IFACEMETHODIMP Next(ULONG count, FORMATETC* out, ULONG* fetched) override {
        ULONG n = 0;
        while (n < count && pos_ < kFormatCount) {
            out[n] = Format(pos_);
            ++pos_;
            ++n;
        }
        if (fetched) *fetched = n;
        return n == count ? S_OK : S_FALSE;
    }
    IFACEMETHODIMP Skip(ULONG count) override {
        const ULONG remaining = pos_ < kFormatCount ? kFormatCount - pos_ : 0;
        ULONG skipped = (std::min)(count, remaining);
        pos_ += skipped;
        return skipped == count ? S_OK : S_FALSE;
    }
    IFACEMETHODIMP Reset() override { pos_ = 0; return S_OK; }
    IFACEMETHODIMP Clone(IEnumFORMATETC** out) override {
        if (!out) return E_POINTER;
        auto* clone = new FormatEnumerator();
        clone->pos_ = pos_;
        *out = clone;
        return S_OK;
    }

private:
    static FORMATETC Format(ULONG i) {
        FORMATETC f{};
        f.dwAspect = DVASPECT_CONTENT;
        f.lindex = -1;
        f.tymed = TYMED_HGLOBAL;
        switch (i) {
        case 0: f.cfFormat = CF_HDROP; break;
        case 1: f.cfFormat = (CLIPFORMAT)PreferredEffectFormat(); break;
        case 2: f.cfFormat = (CLIPFORMAT)PerformedEffectFormat(); break;
        case 3: f.cfFormat = (CLIPFORMAT)FileNameWFormat(); break;
        case 4: f.cfFormat = (CLIPFORMAT)FileNameFormat(); break;
        default: f.cfFormat = (CLIPFORMAT)ShellIdListFormat(); break;
        }
        return f;
    }
    LONG ref_ = 1;
    ULONG pos_ = 0;
};

} // namespace

// ---------------------------------------------------------------------------
// FileDataObject
// ---------------------------------------------------------------------------
FileDataObject::FileDataObject(const std::vector<std::wstring>& paths, DWORD preferred_effect)
    : paths_(paths), preferred_effect_(preferred_effect) {}

FileDataObject* FileDataObject::Create(const std::vector<std::wstring>& paths,
                                       DWORD preferred_effect) {
    return new FileDataObject(paths, preferred_effect);
}

HRESULT FileDataObject::QueryInterface(REFIID riid, void** out) {
    if (!out) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDataObject) {
        *out = static_cast<IDataObject*>(this);
        AddRef();
        return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
}

ULONG FileDataObject::AddRef() {
    return ++ref_;
}

ULONG FileDataObject::Release() {
    LONG r = --ref_;
    if (r == 0) delete this;
    return r;
}

HGLOBAL FileDataObject::RenderHDrop() const {
    size_t chars = 1;
    for (const auto& p : paths_) chars += p.size() + 1;
    size_t bytes = sizeof(DROPFILES) + chars * sizeof(wchar_t);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    if (!h) return nullptr;
    auto* df = static_cast<DROPFILES*>(GlobalLock(h));
    if (!df) { GlobalFree(h); return nullptr; }
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    wchar_t* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<uint8_t*>(df) + sizeof(DROPFILES));
    for (const auto& p : paths_) {
        std::memcpy(dst, p.c_str(), p.size() * sizeof(wchar_t));
        dst += p.size() + 1;
    }
    GlobalUnlock(h);
    return h;
}

HGLOBAL FileDataObject::RenderDword(DWORD v) const {
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DWORD));
    if (!h) return nullptr;
    auto* slot = static_cast<DWORD*>(GlobalLock(h));
    if (!slot) { GlobalFree(h); return nullptr; }
    *slot = v;
    GlobalUnlock(h);
    return h;
}

HGLOBAL FileDataObject::RenderFileNameW() const {
    if (paths_.empty()) return nullptr;
    const std::wstring& w = paths_[0];
    const SIZE_T bytes = (w.size() + 1) * sizeof(wchar_t);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    if (!h) return nullptr;
    void* dst = GlobalLock(h);
    if (!dst) { GlobalFree(h); return nullptr; }
    std::memcpy(dst, w.c_str(), bytes);
    GlobalUnlock(h);
    return h;
}

HGLOBAL FileDataObject::RenderFileNameA() const {
    if (paths_.empty()) return nullptr;
    const int n = WideCharToMultiByte(CP_ACP, 0, paths_[0].c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return nullptr;
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, static_cast<SIZE_T>(n));
    if (!h) return nullptr;
    WideCharToMultiByte(CP_ACP, 0, paths_[0].c_str(), -1,
                        static_cast<char*>(GlobalLock(h)), n, nullptr, nullptr);
    GlobalUnlock(h);
    return h;
}

HGLOBAL FileDataObject::RenderShellIdList() const {
    if (paths_.empty()) return nullptr;
    std::vector<PIDLIST_ABSOLUTE> pidls;
    pidls.reserve(paths_.size());
    for (const auto& path : paths_) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (FAILED(shell_id::ParseId(path, &pidl)) || !pidl) {
            for (auto* p : pidls) CoTaskMemFree(p);
            return nullptr;
        }
        pidls.push_back(pidl);
    }

    PIDLIST_ABSOLUTE parent = ILClone(pidls[0]);
    if (parent) ILRemoveLastID(parent);
    bool same_parent = parent != nullptr;
    for (size_t i = 1; same_parent && i < pidls.size(); ++i) {
        PIDLIST_ABSOLUTE other = ILClone(pidls[i]);
        if (!other) {
            same_parent = false;
            break;
        }
        ILRemoveLastID(other);
        same_parent = ILIsEqual(parent, other) != FALSE;
        CoTaskMemFree(other);
    }

    const UINT cidl = static_cast<UINT>(pidls.size());
    const UINT header = static_cast<UINT>(sizeof(UINT) * (cidl + 2));
    auto pidl_size = [](PCUIDLIST_RELATIVE p) -> UINT {
        return p ? ILGetSize(p) : 2;
    };

    std::vector<PCUIDLIST_RELATIVE> children;
    children.reserve(pidls.size());
    UINT pidl_bytes = same_parent ? pidl_size(parent) : 2;
    if (same_parent) {
        for (auto* p : pidls) children.push_back(ILFindLastID(p));
    } else {
        for (auto* p : pidls) children.push_back(p);
    }
    for (auto* c : children) pidl_bytes += pidl_size(c);

    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, header + pidl_bytes);
    if (!h) {
        if (parent) CoTaskMemFree(parent);
        for (auto* p : pidls) CoTaskMemFree(p);
        return nullptr;
    }
    auto* base = static_cast<BYTE*>(GlobalLock(h));
    if (!base) {
        GlobalFree(h);
        if (parent) CoTaskMemFree(parent);
        for (auto* p : pidls) CoTaskMemFree(p);
        return nullptr;
    }
    auto* ida = reinterpret_cast<CIDA*>(base);
    ida->cidl = cidl;
    UINT offset = header;
    ida->aoffset[0] = offset;
    if (same_parent && parent) {
        const UINT sz = ILGetSize(parent);
        std::memcpy(base + offset, parent, sz);
        offset += sz;
    } else {
        offset += 2;
    }
    for (UINT i = 0; i < cidl; ++i) {
        ida->aoffset[i + 1] = offset;
        const UINT sz = pidl_size(children[i]);
        std::memcpy(base + offset, children[i], sz);
        offset += sz;
    }
    GlobalUnlock(h);
    if (parent) CoTaskMemFree(parent);
    for (auto* p : pidls) CoTaskMemFree(p);
    return h;
}

bool FileDataObject::IsSupportedFormat(const FORMATETC* fmt) const {
    if (!fmt || fmt->dwAspect != DVASPECT_CONTENT) return false;
    if ((fmt->tymed & TYMED_HGLOBAL) == 0) return false;
    return fmt->cfFormat == CF_HDROP ||
           fmt->cfFormat == (CLIPFORMAT)PreferredEffectFormat() ||
           fmt->cfFormat == (CLIPFORMAT)PerformedEffectFormat() ||
           fmt->cfFormat == (CLIPFORMAT)LogicalPerformedEffectFormat() ||
           fmt->cfFormat == (CLIPFORMAT)FileNameWFormat() ||
           fmt->cfFormat == (CLIPFORMAT)FileNameFormat() ||
           fmt->cfFormat == (CLIPFORMAT)ShellIdListFormat();
}

HRESULT FileDataObject::QueryGetData(FORMATETC* fmt) {
    return IsSupportedFormat(fmt) ? S_OK : DV_E_FORMATETC;
}

HRESULT FileDataObject::GetData(FORMATETC* fmt, STGMEDIUM* out) {
    if (!out) return E_POINTER;
    std::memset(out, 0, sizeof(*out));
    if (!IsSupportedFormat(fmt)) return DV_E_FORMATETC;
    HGLOBAL h = nullptr;
    if (fmt->cfFormat == CF_HDROP) {
        h = RenderHDrop();
    } else if (fmt->cfFormat == (CLIPFORMAT)PreferredEffectFormat()) {
        h = RenderDword(preferred_effect_);
    } else if (fmt->cfFormat == (CLIPFORMAT)PerformedEffectFormat()) {
        h = RenderDword(performed_effect_);
    } else if (fmt->cfFormat == (CLIPFORMAT)LogicalPerformedEffectFormat()) {
        h = RenderDword(logical_effect_);
    } else if (fmt->cfFormat == (CLIPFORMAT)FileNameWFormat()) {
        h = RenderFileNameW();
    } else if (fmt->cfFormat == (CLIPFORMAT)FileNameFormat()) {
        h = RenderFileNameA();
    } else {
        h = RenderShellIdList();
        if (!h) return E_FAIL;
    }
    if (!h) return E_OUTOFMEMORY;
    out->tymed = TYMED_HGLOBAL;
    out->hGlobal = h;
    return S_OK;
}

HRESULT FileDataObject::SetData(FORMATETC* fmt, STGMEDIUM* medium, BOOL release) {
    if (!fmt || !medium) return E_INVALIDARG;
    const bool logical = fmt->cfFormat == (CLIPFORMAT)LogicalPerformedEffectFormat();
    if (fmt->cfFormat != (CLIPFORMAT)PerformedEffectFormat() &&
        fmt->cfFormat != (CLIPFORMAT)PreferredEffectFormat() && !logical)
        return DV_E_FORMATETC;
    if (medium->tymed != TYMED_HGLOBAL || !medium->hGlobal) return DV_E_TYMED;
    if (DWORD* p = static_cast<DWORD*>(GlobalLock(medium->hGlobal))) {
        if (fmt->cfFormat == (CLIPFORMAT)PreferredEffectFormat()) preferred_effect_ = *p;
        else if (logical) logical_effect_ = *p;
        else performed_effect_ = *p;
        GlobalUnlock(medium->hGlobal);
    }
    if (release) ReleaseStgMedium(medium);
    return S_OK;
}

HRESULT FileDataObject::EnumFormatEtc(DWORD dir, IEnumFORMATETC** out) {
    if (!out) return E_POINTER;
    if (dir != DATADIR_GET) return E_NOTIMPL;
    *out = new FormatEnumerator();
    return S_OK;
}

// ---------------------------------------------------------------------------
// ListDropSource
// ---------------------------------------------------------------------------
HRESULT ListDropSource::QueryInterface(REFIID riid, void** out) {
    if (!out) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDropSource) {
        *out = static_cast<IDropSource*>(this);
        AddRef();
        return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
}

ULONG ListDropSource::Release() {
    LONG r = --ref_;
    if (r == 0) delete this;
    return r;
}

namespace {
DragVisualFactory g_drag_visual_factory = nullptr;
thread_local DragVisual* g_active_drag_visual = nullptr;
} // namespace

void SetDragVisualFactory(DragVisualFactory factory) { g_drag_visual_factory = factory; }

bool SetDragVisualFeedback(const std::wstring& text) {
    if (!DragVisualActive()) return false;
    g_active_drag_visual->Feedback(text);
    return true;
}

bool DragVisualActive() { return g_active_drag_visual && g_active_drag_visual->Active(); }

struct DragLanding {
    std::vector<RECT> rects;
};

namespace {
// Only the latest drop accepts rows. A previous animation can still be
// finishing on another thread and must not clear or take the new rows.
std::mutex g_land_mu;
bool g_land_expect = false;
ULONGLONG g_land_expect_at = 0;
std::weak_ptr<DragLanding> g_landing;
} // namespace

void ExpectDragLanding() {
    std::lock_guard<std::mutex> lock(g_land_mu);
    g_landing.reset();
    g_land_expect = true;
    g_land_expect_at = GetTickCount64();
}

std::shared_ptr<DragLanding> TakeDragLandingExpectation(bool can_land) {
    std::lock_guard<std::mutex> lock(g_land_mu);
    const bool fresh = g_land_expect && GetTickCount64() - g_land_expect_at < 2000;
    g_land_expect = false;
    if (!fresh || !can_land) return {};
    auto landing = std::make_shared<DragLanding>();
    g_landing = landing;
    return landing;
}

bool DragLandingAwaiting() {
    std::lock_guard<std::mutex> lock(g_land_mu);
    return !g_landing.expired();
}

bool LandDragStack(const std::vector<RECT>& screen_rects) {
    std::lock_guard<std::mutex> lock(g_land_mu);
    auto landing = g_landing.lock();
    if (!landing || screen_rects.empty()) return false;
    landing->rects = screen_rects;
    g_landing.reset();
    return true;
}

std::vector<RECT> TakeDragLandingRects(std::shared_ptr<DragLanding>& landing, bool timeout) {
    std::lock_guard<std::mutex> lock(g_land_mu);
    // Expire the recipient under the same lock as delivery. A successful
    // LandDragStack must never race the last check and lose its rows.
    auto rects = std::move(landing->rects);
    if (timeout || !rects.empty()) landing.reset();
    return rects;
}

HRESULT ListDropSource::QueryContinueDrag(BOOL escape_pressed, DWORD key_state) {
    if (visual_) visual_->Track();
    if (escape_pressed) {
        if (esc_hook_ && esc_hook_()) return S_OK; // target consumed Esc (spring-back)
        cancelled_ = true;
        if (visual_) visual_->StopTracking();
        return DRAGDROP_S_CANCEL;
    }
    if (!(key_state & (MK_LBUTTON | MK_RBUTTON))) {
        if (visual_) visual_->StopTracking();
        return DRAGDROP_S_DROP;
    }
    return S_OK;
}

DWORD DoFileDragDrop(const std::vector<std::wstring>& paths, DWORD allowed_effects,
                     std::function<bool()> esc_consumed, const std::wstring& source_view, bool dark) {
    // Recycle rows name the original path, which may now belong to a new file.
    if (paths.empty() || fs::IsRecycleViewPath(source_view)) return DROPEFFECT_NONE;
    // A foreign OLE target may implement MOVE as copy-and-delete itself.
    // Phone sources have no verifiable filesystem identity for that protocol.
    const bool shell_items = std::any_of(paths.begin(), paths.end(), IsShellItemId);
    if (shell_items) {
        if (!(allowed_effects & DROPEFFECT_COPY) ||
            !std::all_of(paths.begin(), paths.end(), IsShellItemId)) return DROPEFFECT_NONE;
        allowed_effects = DROPEFFECT_COPY;
    }

    IDataObject* data = nullptr;
    FileDataObject* fallback = nullptr;
    // Filesystem drags use the in-memory FileDataObject directly so starting a
    // drag never hits SHParseDisplayName on every selected path on the UI thread
    // (CFSTR_SHELLIDLIST is still rendered lazily if an external shell target
    // asks for it). Shell item ids (phone/MTP) have no CF_HDROP form and still
    // build the shell IDataObject.
    if (shell_items) {
        if (FAILED(CreateShellFilesDataObject(paths, &data)) || !data)
            return DROPEFFECT_NONE;
        WriteDwordFormat(data, (CLIPFORMAT)PreferredEffectFormat(), allowed_effects);
    } else {
        fallback = FileDataObject::Create(paths, allowed_effects);
        data = fallback;
    }

    auto* source = new ListDropSource();
    source->SetEscHook(std::move(esc_consumed));
    DragVisual* visual = g_drag_visual_factory ? g_drag_visual_factory(paths, dark) : nullptr;
    source->SetVisual(visual);
    g_active_drag_visual = visual;
    DWORD effect = DROPEFFECT_NONE;
    // Explorer's file drags also allow LINK. Apps that open a dropped file
    // often answer LINK, and without it they show the no-drop cursor (#235).
    // Preferred DropEffect above keeps only the caller's copy/move, so drop
    // targets that pick a default (Explorer, Pulse) still copy or move.
    const DWORD offered = shell_items ? allowed_effects : allowed_effects | DROPEFFECT_LINK;
    const HRESULT drag_hr = ::DoDragDrop(data, source, offered, &effect);
    g_active_drag_visual = nullptr;
    if (shell_items) {
        if (drag_hr == DRAGDROP_S_DROP && !source->Cancelled()) {
            if (effect == DROPEFFECT_NONE)
                effect = ReadDwordFormat(data, static_cast<CLIPFORMAT>(PerformedEffectFormat()));
            if (effect != DROPEFFECT_COPY) effect = DROPEFFECT_NONE;
        } else {
            effect = DROPEFFECT_NONE;
        }
    }
    if (!shell_items && effect == DROPEFFECT_NONE && drag_hr == DRAGDROP_S_DROP) {
        // Optimized move (Pulse, Explorer): the target moved the items itself
        // and reports NONE so that we do not delete them; it still moved.
        const DWORD logical = fallback ? fallback->LogicalEffect()
            : ReadDwordFormat(data, (CLIPFORMAT)LogicalPerformedEffectFormat());
        if (logical == DROPEFFECT_MOVE) effect = DROPEFFECT_MOVE;
    }
    if (visual) {
        // Hand off before the effect fix-up below: a drop that Explorer
        // performed asynchronously still landed, so only a refused or
        // cancelled drag flies the stack back.
        source->SetVisual(nullptr);
        const bool dropped = drag_hr == DRAGDROP_S_DROP && !source->Cancelled();
        visual->Finish(effect, !dropped);
        visual = nullptr;
    }
    if (!shell_items && effect == DROPEFFECT_NONE) {
        if (fallback && fallback->PerformedEffect() != 0) {
            effect = fallback->PerformedEffect();
        } else if (!fallback) {
            const DWORD performed =
                ReadDwordFormat(data, (CLIPFORMAT)PerformedEffectFormat());
            if (performed != 0) effect = performed;
        }
    }
    source->Release();
    data->Release();
    return effect;
}

// ---------------------------------------------------------------------------
// WindowDropTarget
// ---------------------------------------------------------------------------
WindowDropTarget::WindowDropTarget(HWND hwnd, DropTargetCallbacks cb)
    : hwnd_(hwnd), cb_(std::move(cb)) {}

WindowDropTarget::~WindowDropTarget() {
    ReleaseStgMedium(&hover_hdrop_);
    seven_zip_direct_.ClearAndDetach();
    StopWheelHook();
    StopScroll();
}

void WindowDropTarget::StartWheelHook() {
    if (wheel_hook_ || !IsWindow(hwnd_) || GetWindowThreadProcessId(hwnd_, nullptr) != GetCurrentThreadId()) return;
    wheel_hook_ = SetWindowsHookExW(WH_GETMESSAGE, &WheelHook, nullptr, GetCurrentThreadId());
    if (wheel_hook_) g_wheel_target = this;
}

void WindowDropTarget::StopWheelHook() {
    if (g_wheel_target == this) g_wheel_target = nullptr;
    if (wheel_hook_) UnhookWindowsHookEx(wheel_hook_);
    wheel_hook_ = nullptr;
    wheel_refresh_until_ = 0;
}

LRESULT CALLBACK WindowDropTarget::WheelHook(int code, WPARAM remove, LPARAM message) {
    auto* target = g_wheel_target;
    auto* msg = reinterpret_cast<MSG*>(message);
    if (code >= 0 && remove == PM_REMOVE && target && !target->wheel_forwarding_ && msg &&
        (msg->message == WM_MOUSEWHEEL || msg->message == WM_MOUSEHWHEEL)) {
        const POINT pt{static_cast<short>(LOWORD(msg->lParam)), static_cast<short>(HIWORD(msg->lParam))};
        const HWND hit = WindowFromPoint(pt);
        if (hit == target->hwnd_ || IsChild(target->hwnd_, hit)) {
            const UINT type = msg->message;
            const WPARAM keys = msg->wParam;
            const LPARAM position = msg->lParam;
            msg->message = WM_NULL;
            target->wheel_refresh_until_ = GetTickCount64() + 400;
            target->wheel_forwarding_ = true;
            target->AddRef();
            SendMessageW(target->hwnd_, type, keys, position);
            target->wheel_forwarding_ = false;
            target->Release();
        }
    }
    return CallNextHookEx(nullptr, code, remove, message);
}

void WindowDropTarget::StopScroll() {
    if (scrolling_) KillTimer(hwnd_, kScrollTimer);
    scrolling_ = false;
}

void WindowDropTarget::TickScroll() {
    if (!scrolling_ || (sources_.empty() && !bandizip_fast_drop_) || !cb_.drag_scroll) return;
    POINT point{};
    if (!GetCursorPos(&point) || WindowFromPoint(point) != hwnd_) return;
    ScreenToClient(hwnd_, &point);
    if (cb_.drag_scroll(point) || GetTickCount64() < wheel_refresh_until_)
        RouteDragOver(point, keys_, allowed_);
}

HRESULT WindowDropTarget::QueryInterface(REFIID riid, void** out) {
    if (!out) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDropTarget) {
        *out = static_cast<IDropTarget*>(this);
        AddRef();
        return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
}

ULONG WindowDropTarget::Release() {
    LONG r = --ref_;
    if (r == 0) delete this;
    return r;
}

POINT WindowDropTarget::ClientPoint(POINTL pt) const {
    POINT p{ pt.x, pt.y };
    ScreenToClient(hwnd_, &p);
    return p;
}

DWORD WindowDropTarget::RouteDragOver(POINT pt, DWORD keys, DWORD allowed) {
    if (bandizip_fast_drop_) {
        allowed &= DROPEFFECT_COPY;
        return allowed && cb_.bandizip_fast_drag_over
            ? cb_.bandizip_fast_drag_over(pt, keys, allowed) & allowed
            : DROPEFFECT_NONE;
    }
    if (virtual_files_) {
        if (repository_urls_ && !RepositoryCopyAllowed(allowed, keys)) return DROPEFFECT_NONE;
        allowed &= DROPEFFECT_COPY;
        return allowed && cb_.virtual_drag_over ? cb_.virtual_drag_over(sources_, pt, keys, allowed) & allowed
                                                : DROPEFFECT_NONE;
    }
    DWORD result = allowed && cb_.drag_over
        ? cb_.drag_over(sources_, pt, keys, allowed, preferred_) & allowed
        : DROPEFFECT_NONE;
    if (seven_zip_direct_.Active()) {
        if (result != DROPEFFECT_NONE && (allowed & DROPEFFECT_COPY) && cb_.resolve_direct_drop_folder) {
            const std::wstring direct_dir = cb_.resolve_direct_drop_folder(pt, keys, DROPEFFECT_COPY);
            if (seven_zip_direct_.UpdateTarget(direct_dir)) {
                result = DROPEFFECT_COPY;
            }
        } else {
            seven_zip_direct_.UpdateTarget({});
        }
    }
    return result;
}

HRESULT WindowDropTarget::DragEnter(IDataObject* obj, DWORD key_state, POINTL pt,
                                    DWORD* effect) {
    if (!effect) return E_POINTER;
    seven_zip_direct_.ClearAndDetach();
    StopScroll();
    sources_.clear();
    StopWheelHook();
    preferred_ = 0;
    virtual_files_ = false;
    repository_urls_ = false;
    bandizip_fast_drop_ = false;
    const DWORD allowed = *effect & (DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);
    ScopedStgMedium previous{std::exchange(hover_hdrop_, STGMEDIUM{})};
    const auto kind = ReadHDrop(obj, sources_, &hover_hdrop_);
    if (kind == HdropKind::Invalid) { *effect = DROPEFFECT_NONE; return S_OK; }
    if (kind == HdropKind::Urls) {
        // TortoiseSVN resolves repository descriptors on demand, potentially
        // recursively over the network. Do not fetch them on pointer entry.
        if (!(allowed & DROPEFFECT_COPY) || !cb_.virtual_drag_over || !cb_.virtual_drop ||
            !HasVirtualFileDropFormat(obj) || PreferredDropEffect(obj) == DROPEFFECT_LINK) {
            sources_.clear();
            *effect = DROPEFFECT_NONE;
            return S_OK;
        }
        repository_urls_ = true;
        virtual_files_ = true;
    } else if (kind != HdropKind::Paths && !ExtractShellItemIds(obj, sources_)) {
        std::vector<VirtualDropItem> virtual_items;
        if ((allowed & DROPEFFECT_COPY) && cb_.virtual_drag_over && cb_.virtual_drop &&
            ReadVirtualFileDrop(obj, virtual_items)) {
            sources_.reserve(virtual_items.size());
            for (const auto& item : virtual_items) sources_.push_back(item.relative_path);
            virtual_files_ = true;
        } else if (kind == HdropKind::Empty && (allowed & DROPEFFECT_COPY) &&
                   cb_.bandizip_fast_drag_over && cb_.bandizip_fast_drop &&
                   IsBandizipFastDropAvailable(cb_.bandizip_names)) {
            bandizip_fast_drop_ = true;
        } else {
            *effect = DROPEFFECT_NONE;
            return S_OK;
        }
    } else if (kind == HdropKind::Paths && cb_.resolve_direct_drop_folder) {
        seven_zip_direct_.Attach(obj, sources_, cb_.seven_zip_formats);
    }
    preferred_ = (virtual_files_ || bandizip_fast_drop_) ? DROPEFFECT_COPY : PreferredDropEffect(obj);
    allowed_ = allowed;
    if (allowed) StartWheelHook();
    keys_ = key_state;
    if (hwnd_ && allowed && cb_.drag_scroll && !scrolling_)
        scrolling_ = SetTimer(hwnd_, kScrollTimer, 50, nullptr) != 0;
    *effect = RouteDragOver(ClientPoint(pt), key_state, allowed);
    return S_OK;
}

HRESULT WindowDropTarget::DragOver(DWORD key_state, POINTL pt, DWORD* effect) {
    if (!effect) return E_POINTER;
    if (sources_.empty() && !bandizip_fast_drop_) {
        *effect = DROPEFFECT_NONE;
        return S_OK;
    }
    const DWORD allowed = *effect & (DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);
    allowed_ = allowed;
    keys_ = key_state;
    if (!allowed) StopScroll();
    else if (hwnd_ && cb_.drag_scroll && !scrolling_)
        scrolling_ = SetTimer(hwnd_, kScrollTimer, 50, nullptr) != 0;
    *effect = RouteDragOver(ClientPoint(pt), key_state, allowed);
    return S_OK;
}

HRESULT WindowDropTarget::DragLeave() {
    ScopedStgMedium hover{std::exchange(hover_hdrop_, STGMEDIUM{})};
    seven_zip_direct_.ClearAndDetach();
    StopWheelHook();
    StopScroll();
    sources_.clear();
    virtual_files_ = false;
    repository_urls_ = false;
    bandizip_fast_drop_ = false;
    preferred_ = 0;
    if (cb_.drag_leave) cb_.drag_leave();
    return S_OK;
}

HRESULT WindowDropTarget::Drop(IDataObject* obj, DWORD key_state, POINTL pt, DWORD* effect) {
    ScopedStgMedium hover{std::exchange(hover_hdrop_, STGMEDIUM{})};
    ScopedStgMedium drop_medium;
    StopWheelHook();
    StopScroll();
    if (!effect) {
        seven_zip_direct_.ClearAndDetach();
        return E_POINTER;
    }
    const DWORD allowed = *effect & (DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);
    std::vector<std::wstring> sources;
    if (!allowed) {
        *effect = DROPEFFECT_NONE;
        DragLeave();
        return S_OK;
    }
    if (seven_zip_direct_.HasSentTarget() && (allowed & DROPEFFECT_COPY) &&
        cb_.resolve_direct_drop_folder) {
        const std::wstring final_dir =
            cb_.resolve_direct_drop_folder(ClientPoint(pt), key_state, DROPEFFECT_COPY);
        if (seven_zip_direct_.TryCommitDrop(obj, final_dir)) {
            *effect = DROPEFFECT_COPY;
            // seven_zip_direct_ is already detached without clearing L"", so
            // DragLeave only resets UI drop feedback.
            DragLeave();
            return S_OK;
        }
    } else {
        seven_zip_direct_.ClearAndDetach();
    }
    const auto kind = ReadHDrop(obj, sources, &drop_medium.value);
    if (kind == HdropKind::Urls || kind == HdropKind::Invalid) {
        *effect = DROPEFFECT_NONE;
        std::vector<VirtualDropItem> items;
        const auto point = ClientPoint(pt);
        if (kind == HdropKind::Urls && RepositoryCopyAllowed(allowed, key_state) &&
            cb_.virtual_drag_over && cb_.virtual_drop && HasVirtualFileDropFormat(obj) &&
            PreferredDropEffect(obj) != DROPEFFECT_LINK &&
            ReadVirtualFileDropInternal(obj, items, true) && VirtualDropMatchesPaths(sources, items)) {
            const bool tortoise = QueryHGlobalFormatExact(obj, static_cast<CLIPFORMAT>(
                RegisterClipboardFormatW(L"TSVN_SVNURL")));
            std::vector<std::wstring> names;
            names.reserve(items.size());
            for (auto& item : items) {
                if (tortoise) {
                    // A repository export is a new local download. Do not
                    // replace Windows' actual write time with the SVN revision
                    // date, including the directory timestamps applied last.
                    item.has_write_time = false;
                    item.last_write_time = {};
                    if (!item.is_dir) {
                        item.rewind_stream = true;
                        // TortoiseSVN uses FD_FILESIZE=0 for unknown lengths
                        // (text export may change line endings).
                        if (item.file_size == 0) item.has_size = false;
                    }
                }
                names.push_back(item.relative_path);
            }
            if (cb_.virtual_drag_over(names, point, key_state, DROPEFFECT_COPY) == DROPEFFECT_COPY)
                *effect = cb_.virtual_drop(names, std::move(items), obj, point, key_state, DROPEFFECT_COPY)
                    & DROPEFFECT_COPY;
        }
        DragLeave();
        return S_OK;
    }
    if (kind != HdropKind::Paths && !ExtractShellItemIds(obj, sources)) {
        std::vector<VirtualDropItem> virtual_items;
        if ((allowed & DROPEFFECT_COPY) && cb_.virtual_drop && ReadVirtualFileDrop(obj, virtual_items)) {
            sources.reserve(virtual_items.size());
            for (const auto& item : virtual_items) sources.push_back(item.relative_path);
            *effect = cb_.virtual_drop(sources, std::move(virtual_items), obj, ClientPoint(pt),
                                       key_state, DROPEFFECT_COPY) & DROPEFFECT_COPY;
        } else if (kind == HdropKind::Empty && (allowed & DROPEFFECT_COPY) && cb_.bandizip_fast_drop &&
                   IsBandizipFastDropAvailable(cb_.bandizip_names)) {
            const std::wstring dest = cb_.bandizip_fast_drop(ClientPoint(pt), key_state, DROPEFFECT_COPY);
            *effect = !dest.empty() && PublishBandizipFastDropPath(dest, cb_.bandizip_names)
                ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        } else {
            *effect = DROPEFFECT_NONE;
        }
        DragLeave(); // reset feedback even when the worker rejected the request
        return S_OK;
    }
    // Read the preference from the dropped object itself rather than the
    // DragEnter cache: Drop is the call that decides whether originals move.
    const DWORD preferred = PreferredDropEffect(obj);
    // A provider can offer both a retired temporary filename and valid content.
    // Never substitute streams for a move, a link, or only part of a selection.
    if ((allowed & DROPEFFECT_COPY) && !(key_state & (MK_SHIFT | MK_ALT)) &&
        ((key_state & MK_CONTROL) || !(preferred & (DROPEFFECT_MOVE | DROPEFFECT_LINK))) &&
        cb_.virtual_drop && cb_.virtual_drag_over && !sources.empty() &&
        std::all_of(sources.begin(), sources.end(), common::IsVmwareTransferPath) &&
        std::any_of(sources.begin(), sources.end(), common::IsPathMissingOnDisk)) {
        std::vector<VirtualDropItem> items;
        if (ReadVirtualFileDrop(obj, items) && VirtualDropMatchesPaths(sources, items)) {
            std::vector<std::wstring> names;
            for (const auto& item : items) names.push_back(item.relative_path);
            const auto point = ClientPoint(pt);
            if (cb_.virtual_drag_over(names, point, key_state, DROPEFFECT_COPY) == DROPEFFECT_COPY) {
                *effect = cb_.virtual_drop(names, std::move(items), obj, point, key_state, DROPEFFECT_COPY)
                    & DROPEFFECT_COPY;
                DragLeave();
                return S_OK;
            }
        }
    }
    DWORD performed = cb_.drop ? cb_.drop(sources, ClientPoint(pt), key_state, allowed, preferred) & allowed
                               : DROPEFFECT_NONE;
    // Pulse never leaves deleting to the source: a move is queued as an ops
    // Move that removes the originals only after their copy landed. So a move
    // is reported as an optimized move (pdwEffect and Performed DropEffect
    // NONE, Logical Performed DropEffect MOVE). Reporting MOVE would ask the
    // source for an unoptimized move, and Explorer then deletes the originals
    // while the queued move has not read them yet, e.g. Shift+drag to a share.
    const DWORD reported = performed == DROPEFFECT_MOVE ? DROPEFFECT_NONE : performed;
    *effect = reported;
    WriteDwordFormat(obj, (CLIPFORMAT)PerformedEffectFormat(), reported);
    WriteDwordFormat(obj, (CLIPFORMAT)LogicalPerformedEffectFormat(), performed);
    sources_.clear();
    virtual_files_ = false;
    repository_urls_ = false;
    bandizip_fast_drop_ = false;
    return S_OK;
}

} // namespace pulse::ui
