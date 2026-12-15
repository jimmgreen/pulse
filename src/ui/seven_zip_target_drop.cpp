// seven_zip_target_drop.cpp — See seven_zip_target_drop.h for the contract.
#include "seven_zip_target_drop.h"
#include "../common/archiver_temp.h"
#include <cstring>

namespace pulse::ui {
namespace {

bool IsAsciiAlpha(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

bool HasInvalidPathChar(std::wstring_view text, size_t start_index) noexcept {
    for (size_t i = start_index; i < text.size(); ++i) {
        const wchar_t c = text[i];
        if (c < 32) return true;
        switch (c) {
        case L':':
        case L'*':
        case L'?':
        case L'"':
        case L'<':
        case L'>':
        case L'|':
            return true;
        default:
            break;
        }
    }
    return false;
}

bool StartsWithUncExtendedPrefix(std::wstring_view text) noexcept {
    return text.size() >= 8 && text[0] == L'\\' && text[1] == L'\\' &&
           text[2] == L'?' && text[3] == L'\\' &&
           (text[4] == L'U' || text[4] == L'u') &&
           (text[5] == L'N' || text[5] == L'n') &&
           (text[6] == L'C' || text[6] == L'c') &&
           text[7] == L'\\';
}

bool IsExistingDirectoryOnDisk(const std::wstring& dir) {
    if (dir.empty()) return false;
    std::wstring probe = dir;
    if (!probe.starts_with(L"\\\\?\\")) {
        if (probe.starts_with(L"\\\\")) probe = L"\\\\?\\UNC\\" + probe.substr(2);
        else probe = L"\\\\?\\" + probe;
    }
    const DWORD attrs = GetFileAttributesW(probe.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

CLIPFORMAT RegisterFormat(const wchar_t* name) {
    if (!name || !name[0]) return 0;
    return static_cast<CLIPFORMAT>(RegisterClipboardFormatW(name));
}

} // namespace

std::wstring NormalizeSevenZipTargetDir(std::wstring_view dest_dir) {
    if (dest_dir.empty()) return {};
    std::wstring path;
    if (StartsWithUncExtendedPrefix(dest_dir)) {
        path.reserve(dest_dir.size() - 5);
        path.assign(L"\\\\");
        path.append(dest_dir.substr(8));
    } else if (dest_dir.size() >= 4 && dest_dir.substr(0, 4) == L"\\\\?\\") {
        path.assign(dest_dir.substr(4));
    } else {
        path.assign(dest_dir);
    }

    for (wchar_t& c : path) {
        if (c == L'/') c = L'\\';
    }

    // Physical drive path: X:\ or X:\sub\dir -> normalized with single trailing '\'.
    if (path.size() >= 3 && IsAsciiAlpha(path[0]) && path[1] == L':' && path[2] == L'\\') {
        if (HasInvalidPathChar(path, 2)) return {};
        while (path.size() > 3 && path.back() == L'\\') path.pop_back();
        if (path.back() != L'\\') path.push_back(L'\\');
        return path;
    }

    // Standard UNC share path: \\server\share or \\server\share\sub\dir -> single trailing '\'.
    if (path.size() >= 5 && path[0] == L'\\' && path[1] == L'\\' && path[2] != L'\\') {
        if (HasInvalidPathChar(path, 2)) return {};
        const size_t share_slash = path.find(L'\\', 2);
        if (share_slash == std::wstring::npos || share_slash <= 2) return {};
        const std::wstring_view server(path.data() + 2, share_slash - 2);
        if (server == L"." || server == L"..") return {};
        while (path.size() > share_slash + 1 && path.back() == L'\\') path.pop_back();
        if (path.size() <= share_slash + 1) return {};
        const size_t next_slash = path.find(L'\\', share_slash + 1);
        const size_t share_len = (next_slash == std::wstring::npos ? path.size() : next_slash) - (share_slash + 1);
        if (share_len == 0) return {};
        path.push_back(L'\\');
        return path;
    }

    return {};
}

bool SevenZipDirectDropSession::SendTarget(IDataObject* obj, CLIPFORMAT format,
                                           std::wstring_view value) const {
    if (!obj || !format) return false;
    const size_t bytes = (value.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GHND | GMEM_SHARE, bytes);
    if (!memory) return false;
    if (!value.empty()) {
        void* locked = GlobalLock(memory);
        if (!locked) {
            GlobalFree(memory);
            return false;
        }
        std::memcpy(locked, value.data(), value.size() * sizeof(wchar_t));
        GlobalUnlock(memory);
    }
    FORMATETC fmt{format, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM medium{};
    medium.tymed = TYMED_HGLOBAL;
    medium.hGlobal = memory;
    medium.pUnkForRelease = nullptr;
    // Must pass fRelease = FALSE: Explorer and 7-Zip v23+ return S_OK for any
    // unsupported format when fRelease == TRUE, and <=22/NanaZip leak on TRUE.
    const HRESULT hr = obj->SetData(&fmt, &medium, FALSE);
    ReleaseStgMedium(&medium);
    return hr == S_OK;
}

bool SevenZipDirectDropSession::ReadTransferFlags(IDataObject* obj, uint32_t* out_flags) const {
    if (!obj || !get_transfer_format_ || !out_flags) return false;
    *out_flags = 0;
    FORMATETC fmt{get_transfer_format_, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    if (obj->QueryGetData(&fmt) != S_OK) return false;
    STGMEDIUM medium{};
    if (FAILED(obj->GetData(&fmt, &medium))) return false;
    bool ok = false;
    if (medium.tymed == TYMED_HGLOBAL && medium.hGlobal &&
        GlobalSize(medium.hGlobal) >= kSevenZipTransferMinBytes) {
        if (const auto* bytes = static_cast<const uint8_t*>(GlobalLock(medium.hGlobal))) {
            uint32_t struct_id = 0;
            uint32_t struct_size = 0;
            uint32_t flags = 0;
            std::memcpy(&struct_id, bytes, sizeof(struct_id));
            std::memcpy(&struct_size, bytes + 4, sizeof(struct_size));
            std::memcpy(&flags, bytes + kSevenZipTransferFlagsOffset, sizeof(flags));
            if (struct_id == kSevenZipTransferStructId && struct_size >= kSevenZipTransferFlagsOffset) {
                *out_flags = flags;
                ok = true;
            }
            GlobalUnlock(medium.hGlobal);
        }
    }
    ReleaseStgMedium(&medium);
    return ok;
}

bool SevenZipDirectDropSession::Attach(IDataObject* obj,
                                       const std::vector<std::wstring>& hdrop_paths,
                                       const SevenZipTargetFormatNames& names) {
    ClearAndDetach();
    if (!obj) return false;

    const CLIPFORMAT cf_7z = RegisterFormat(names.seven_zip_target);
    const CLIPFORMAT cf_nana = RegisterFormat(names.nanazip_target);
    const CLIPFORMAT cf_transfer = RegisterFormat(names.seven_zip_get_transfer);

    // Path 1: 7-Zip v23+ authoritative probe via 7-Zip::GetTransfer.
    if (cf_transfer) {
        FORMATETC fmt{cf_transfer, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        if (obj->QueryGetData(&fmt) == S_OK) {
            get_transfer_format_ = cf_transfer;
            uint32_t flags = 0;
            const bool is_archive = ReadTransferFlags(obj, &flags) &&
                                    (flags & kSevenZipSourceFlagTempFiles) != 0;
            if (!is_archive || !cf_7z || !SendTarget(obj, cf_7z, L"")) {
                get_transfer_format_ = 0;
                return false;
            }
            obj_ = obj;
            obj_->AddRef();
            target_format_ = cf_7z;
            has_get_transfer_ = true;
            return true;
        }
    }

    // Path 2: 7-Zip <=22 and NanaZip fallback — only accept 7zE.../7zO... archive
    // temp paths (or %TEMP%\7zE... pre-drop placeholder dirs) so ordinary
    // filesystem panel drags are never intercepted.
    if (hdrop_paths.empty()) return false;
    const std::wstring raw_temp_dir = pulse::common::RawTempDirectory();
    const std::wstring temp_dir = pulse::common::PlainPathForTempCheck(raw_temp_dir, true);
    for (const auto& path : hdrop_paths) {
        if (!pulse::common::Is7ZipTempPath(path) &&
            !pulse::common::Is7ZipPrePlaceholderDir(path, temp_dir, raw_temp_dir)) {
            return false;
        }
    }

    if (cf_7z && SendTarget(obj, cf_7z, L"")) {
        obj_ = obj;
        obj_->AddRef();
        target_format_ = cf_7z;
        has_get_transfer_ = false;
        return true;
    }
    if (cf_nana && SendTarget(obj, cf_nana, L"")) {
        obj_ = obj;
        obj_->AddRef();
        target_format_ = cf_nana;
        has_get_transfer_ = false;
        return true;
    }
    return false;
}

bool SevenZipDirectDropSession::UpdateTarget(std::wstring_view dest_dir) {
    if (!obj_ || !target_format_) return false;
    const std::wstring normalized = NormalizeSevenZipTargetDir(dest_dir);
    if (normalized == last_sent_) return !last_sent_.empty();
    if (!SendTarget(obj_, target_format_, normalized)) {
        if (normalized.empty()) last_sent_.clear();
        return false;
    }
    last_sent_ = normalized;
    return !last_sent_.empty();
}

void SevenZipDirectDropSession::ClearAndDetach() {
    if (obj_) {
        if (target_format_ && !last_sent_.empty()) {
            SendTarget(obj_, target_format_, L"");
        }
        obj_->Release();
        obj_ = nullptr;
    }
    target_format_ = 0;
    get_transfer_format_ = 0;
    has_get_transfer_ = false;
    last_sent_.clear();
}

bool SevenZipDirectDropSession::TryCommitDrop(IDataObject* drop_obj, std::wstring_view final_dest_dir) {
    if (!obj_ || !target_format_ || last_sent_.empty()) {
        ClearAndDetach();
        return false;
    }
    const std::wstring normalized = NormalizeSevenZipTargetDir(final_dest_dir);
    if (normalized.empty() || !IsExistingDirectoryOnDisk(normalized)) {
        ClearAndDetach();
        return false;
    }
    IDataObject* active = drop_obj ? drop_obj : obj_;
    if (normalized != last_sent_) {
        if (!SendTarget(active, target_format_, normalized)) {
            ClearAndDetach();
            return false;
        }
        last_sent_ = normalized;
    }
    if (has_get_transfer_) {
        uint32_t flags = 0;
        if (!ReadTransferFlags(active, &flags) ||
            (flags & kSevenZipSourceFlagDoNotProcessInTarget) == 0) {
            ClearAndDetach();
            return false;
        }
    }
    // Commit succeeded: detach WITHOUT clearing the target folder with L"".
    obj_->Release();
    obj_ = nullptr;
    target_format_ = 0;
    get_transfer_format_ = 0;
    has_get_transfer_ = false;
    last_sent_.clear();
    return true;
}

} // namespace pulse::ui
