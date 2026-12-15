// archiver_temp.h — Header-only archiver temporary-extraction path matchers
// and shared external-temp staging helpers for Bandizip, 7-Zip/NanaZip,
// WinRAR, and PeaZip. Safe for UI/DropOver and console tests (no ops/app link).
#pragma once

#include "path_utils.h"
#include "vmware_transfer_path.h"

#include <windows.h>
#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::common {

namespace detail {

inline bool IsAsciiAlpha(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

inline bool IsAsciiDigit(wchar_t c) noexcept {
    return c >= L'0' && c <= L'9';
}

inline bool IsAsciiHex(wchar_t c) noexcept {
    return IsAsciiDigit(c) || (c >= L'A' && c <= L'F') || (c >= L'a' && c <= L'f');
}

inline bool IsPeaZipIdChar(wchar_t c) noexcept {
    return IsAsciiAlpha(c) || IsAsciiDigit(c) || c == L'_' || c == L'-';
}

inline wchar_t LowerAscii(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
}

inline bool EqualAsciiInsensitive(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (LowerAscii(a[i]) != LowerAscii(b[i])) return false;
    }
    return true;
}

inline bool EndsWithAsciiInsensitive(std::wstring_view s, std::wstring_view suffix) noexcept {
    if (s.size() < suffix.size()) return false;
    return EqualAsciiInsensitive(s.substr(s.size() - suffix.size()), suffix);
}

inline bool StartsWithAsciiInsensitive(std::wstring_view s, std::wstring_view prefix) noexcept {
    if (s.size() < prefix.size()) return false;
    return EqualAsciiInsensitive(s.substr(0, prefix.size()), prefix);
}

inline std::wstring VolumeRootOf(std::wstring_view raw) {
    std::wstring plain = path::StripExtendedPathPrefix(raw);
    for (wchar_t& c : plain) {
        if (c == L'/') c = L'\\';
    }
    if (plain.size() >= 2 && IsAsciiAlpha(plain[0]) && plain[1] == L':') {
        std::wstring root;
        root.reserve(3);
        root.push_back(plain[0]);
        root.push_back(L':');
        root.push_back(L'\\');
        return root;
    }
    if (plain.size() >= 5 && plain[0] == L'\\' && plain[1] == L'\\' && plain[2] != L'\\') {
        const size_t share_slash = plain.find(L'\\', 2);
        if (share_slash == std::wstring::npos || share_slash <= 2) return {};
        const size_t after_share = plain.find(L'\\', share_slash + 1);
        const size_t end = (after_share == std::wstring::npos) ? plain.size() : after_share;
        if (end <= share_slash + 1) return {};
        return plain.substr(0, end);
    }
    return {};
}

inline bool SameVolumeRoot(std::wstring_view a, std::wstring_view b) {
    const std::wstring va = VolumeRootOf(a);
    const std::wstring vb = VolumeRootOf(b);
    return !va.empty() && !vb.empty() && path::EqualInsensitive(va, vb);
}

struct SegmentSpan {
    size_t start = 0;
    size_t end = 0;
};

inline std::vector<SegmentSpan> SplitParentSegments(std::wstring_view clean_path) {
    std::vector<SegmentSpan> out;
    const size_t leaf_sep = clean_path.find_last_of(L'\\');
    if (leaf_sep == std::wstring_view::npos) return out;
    const std::wstring_view parent = clean_path.substr(0, leaf_sep);
    size_t pos = 0;
    while (pos < parent.size()) {
        while (pos < parent.size() && parent[pos] == L'\\') ++pos;
        if (pos >= parent.size()) break;
        const size_t end = parent.find(L'\\', pos);
        const size_t seg_end = (end == std::wstring_view::npos) ? parent.size() : end;
        out.push_back({pos, seg_end});
        if (end == std::wstring_view::npos) break;
        pos = end + 1;
    }
    return out;
}

} // namespace detail

// Plain Win32 form (strips \\?\ / \\?\UNC\, normalizes '/' -> '\\', trims
// trailing '\\' beyond drive root). Optionally expands 8.3 short components.
inline std::wstring PlainPathForTempCheck(std::wstring_view raw, bool expand_short_names = false) {
    std::wstring plain = path::StripExtendedPathPrefix(raw);
    for (wchar_t& c : plain) {
        if (c == L'/') c = L'\\';
    }
    while (plain.size() > 3 && plain.back() == L'\\') plain.pop_back();
    if (expand_short_names && plain.find(L'~') != std::wstring::npos) {
        const bool is_unc = plain.starts_with(L"\\\\");
        const bool is_drive = plain.size() >= 3 && detail::IsAsciiAlpha(plain[0]) &&
                              plain[1] == L':' && plain[2] == L'\\';
        if (is_unc || is_drive) {
            const std::wstring extended = is_unc ? (L"\\\\?\\UNC\\" + plain.substr(2))
                                                 : (L"\\\\?\\" + plain);
            wchar_t buffer[32768];
            const DWORD n = GetLongPathNameW(extended.c_str(), buffer, ARRAYSIZE(buffer));
            if (n > 0 && n < ARRAYSIZE(buffer)) {
                plain = path::StripExtendedPathPrefix(std::wstring_view(buffer, n));
                for (wchar_t& c : plain) {
                    if (c == L'/') c = L'\\';
                }
                while (plain.size() > 3 && plain.back() == L'\\') plain.pop_back();
            }
        }
    }
    return plain;
}

// Raw %TEMP% as returned by GetTempPathW (may retain 8.3 short names, needed
// to match non-existent placeholder paths during DragOver / cancelled Drop).
inline std::wstring RawTempDirectory() {
    wchar_t buffer[MAX_PATH + 1]{};
    const DWORD n = GetTempPathW(ARRAYSIZE(buffer), buffer);
    if (n == 0 || n >= ARRAYSIZE(buffer)) return {};
    return PlainPathForTempCheck(std::wstring_view(buffer, n), false);
}

// ---------------------------------------------------------------------------
// Archiver temporary directory segment matchers (case-insensitive, pure)
// ---------------------------------------------------------------------------

// Bandizip: ^BNZ\.[0-9A-Fa-f]{4,}$
inline bool IsBandizipDirSegment(std::wstring_view segment) noexcept {
    if (segment.size() < 8) return false;
    if (!detail::StartsWithAsciiInsensitive(segment, L"BNZ.")) return false;
    for (size_t i = 4; i < segment.size(); ++i) {
        if (!detail::IsAsciiHex(segment[i])) return false;
    }
    return true;
}

// 7-Zip / NanaZip: ^7z[EO][0-9A-Fa-f]{6,16}(\.tmp)?$
// When drag_extract_only == true, only 7zE (drag-out temp folder) matches.
inline bool Is7ZipDirSegment(std::wstring_view segment, bool drag_extract_only = false) noexcept {
    if (detail::EndsWithAsciiInsensitive(segment, L".tmp")) {
        segment.remove_suffix(4);
    }
    if (segment.size() < 9 || segment.size() > 19) return false; // 3 prefix + 6..16 hex
    if (segment[0] != L'7' || detail::LowerAscii(segment[1]) != L'z') return false;
    const wchar_t kind = detail::LowerAscii(segment[2]);
    if (drag_extract_only) {
        if (kind != L'e') return false;
    } else {
        if (kind != L'e' && kind != L'o') return false;
    }
    for (size_t i = 3; i < segment.size(); ++i) {
        if (!detail::IsAsciiHex(segment[i])) return false;
    }
    return true;
}

// WinRAR: ^Rar\$(?:DR|DI|EX)[A-Za-z]?\d+\.\d+(?:\.rartemp)?$
inline bool IsWinRarDirSegment(std::wstring_view segment) noexcept {
    if (detail::EndsWithAsciiInsensitive(segment, L".rartemp")) {
        segment.remove_suffix(8);
    }
    if (segment.size() < 9) return false; // Rar$ + 2 + 1 + '.' + 1
    if (!detail::StartsWithAsciiInsensitive(segment, L"Rar$")) return false;
    const std::wstring_view mode = segment.substr(4, 2);
    if (!detail::EqualAsciiInsensitive(mode, L"DR") &&
        !detail::EqualAsciiInsensitive(mode, L"DI") &&
        !detail::EqualAsciiInsensitive(mode, L"EX")) {
        return false;
    }
    size_t i = 6;
    if (i < segment.size() && detail::IsAsciiAlpha(segment[i])) ++i;
    const size_t d1_start = i;
    while (i < segment.size() && detail::IsAsciiDigit(segment[i])) ++i;
    if (i == d1_start || i >= segment.size() || segment[i] != L'.') return false;
    ++i;
    const size_t d2_start = i;
    while (i < segment.size() && detail::IsAsciiDigit(segment[i])) ++i;
    return i > d2_start && i == segment.size();
}

// PeaZip run folder: ^\.p(?:d|s|e)?tmp[A-Za-z0-9_-]{6,}$
inline bool IsPeaZipRunSegment(std::wstring_view segment) noexcept {
    if (segment.size() < 11) return false; // ".ptmp" (5) + >= 6 id chars
    if (segment[0] != L'.' || detail::LowerAscii(segment[1]) != L'p') return false;
    size_t i = 2;
    const wchar_t opt = detail::LowerAscii(segment[i]);
    if (opt == L'd' || opt == L's' || opt == L'e') ++i;
    if (i + 3 > segment.size() || !detail::EqualAsciiInsensitive(segment.substr(i, 3), L"tmp")) {
        return false;
    }
    i += 3;
    if (segment.size() - i < 6) return false;
    for (; i < segment.size(); ++i) {
        if (!detail::IsPeaZipIdChar(segment[i])) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Full-path archiver temp matchers (parent directory segments only)
// ---------------------------------------------------------------------------

inline bool IsBandizipTempPath(std::wstring_view raw) noexcept {
    while (!raw.empty() && (raw.back() == L'\\' || raw.back() == L'/')) raw.remove_suffix(1);
    const size_t leaf_sep = raw.find_last_of(L"\\/");
    if (leaf_sep == std::wstring_view::npos) return false;
    const std::wstring_view parent = raw.substr(0, leaf_sep);
    size_t pos = 0;
    while (pos < parent.size()) {
        while (pos < parent.size() && (parent[pos] == L'\\' || parent[pos] == L'/')) ++pos;
        if (pos >= parent.size()) break;
        const size_t end = parent.find_first_of(L"\\/", pos);
        const size_t len = (end == std::wstring_view::npos ? parent.size() : end) - pos;
        if (IsBandizipDirSegment(parent.substr(pos, len))) return true;
        if (end == std::wstring_view::npos) break;
        pos = end + 1;
    }
    return false;
}

inline bool Is7ZipTempPath(std::wstring_view raw) noexcept {
    while (!raw.empty() && (raw.back() == L'\\' || raw.back() == L'/')) raw.remove_suffix(1);
    const size_t leaf_sep = raw.find_last_of(L"\\/");
    if (leaf_sep == std::wstring_view::npos) return false;
    const std::wstring_view parent = raw.substr(0, leaf_sep);
    size_t pos = 0;
    while (pos < parent.size()) {
        while (pos < parent.size() && (parent[pos] == L'\\' || parent[pos] == L'/')) ++pos;
        if (pos >= parent.size()) break;
        const size_t end = parent.find_first_of(L"\\/", pos);
        const size_t len = (end == std::wstring_view::npos ? parent.size() : end) - pos;
        if (Is7ZipDirSegment(parent.substr(pos, len), false)) return true;
        if (end == std::wstring_view::npos) break;
        pos = end + 1;
    }
    return false;
}

inline bool IsWinRarTempPath(std::wstring_view raw) noexcept {
    while (!raw.empty() && (raw.back() == L'\\' || raw.back() == L'/')) raw.remove_suffix(1);
    const size_t leaf_sep = raw.find_last_of(L"\\/");
    if (leaf_sep == std::wstring_view::npos) return false;
    const std::wstring_view parent = raw.substr(0, leaf_sep);
    size_t pos = 0;
    while (pos < parent.size()) {
        while (pos < parent.size() && (parent[pos] == L'\\' || parent[pos] == L'/')) ++pos;
        if (pos >= parent.size()) break;
        const size_t end = parent.find_first_of(L"\\/", pos);
        const size_t len = (end == std::wstring_view::npos ? parent.size() : end) - pos;
        if (IsWinRarDirSegment(parent.substr(pos, len))) return true;
        if (end == std::wstring_view::npos) break;
        pos = end + 1;
    }
    return false;
}

inline bool IsPeaZipTempPath(std::wstring_view raw) {
    const std::wstring clean = PlainPathForTempCheck(raw, false);
    const auto segs = detail::SplitParentSegments(clean);
    for (size_t i = 0; i < segs.size(); ++i) {
        const std::wstring_view seg(clean.data() + segs[i].start, segs[i].end - segs[i].start);
        if (!detail::EqualAsciiInsensitive(seg, L"peazip-tmp")) continue;
        if (i + 1 < segs.size()) {
            const std::wstring_view next(clean.data() + segs[i + 1].start,
                                         segs[i + 1].end - segs[i + 1].start);
            if (IsPeaZipRunSegment(next)) return true;
            if (detail::EqualAsciiInsensitive(next, L".pztmp") && i + 2 < segs.size()) {
                const std::wstring_view run(clean.data() + segs[i + 2].start,
                                            segs[i + 2].end - segs[i + 2].start);
                if (IsPeaZipRunSegment(run)) return true;
            }
        }
    }
    return false;
}

inline bool IsArchiverTempPath(std::wstring_view path) {
    return IsBandizipTempPath(path) || Is7ZipTempPath(path) ||
           IsWinRarTempPath(path) || IsPeaZipTempPath(path);
}

// 7-Zip v23/v24 drag-out publishes an existing empty placeholder directory
// directly under %TEMP% named 7zE<6..16 hex>[.tmp] during DragEnter/DragOver.
inline bool Is7ZipPrePlaceholderDir(std::wstring_view raw,
                                    std::wstring_view temp_dir,
                                    std::wstring_view raw_temp_dir = {}) {
    if (raw.empty() || (temp_dir.empty() && raw_temp_dir.empty())) return false;
    const std::wstring clean = PlainPathForTempCheck(raw, false);
    const size_t sep = clean.find_last_of(L'\\');
    if (sep == std::wstring::npos || sep + 1 >= clean.size()) return false;
    const std::wstring_view leaf(clean.data() + sep + 1, clean.size() - sep - 1);
    if (!Is7ZipDirSegment(leaf, true)) return false;

    std::wstring parent = clean.substr(0, sep);
    if (parent.size() == 2 && parent[1] == L':') parent.push_back(L'\\');
    if (!temp_dir.empty()) {
        const std::wstring norm_temp = PlainPathForTempCheck(temp_dir, false);
        if (path::EqualInsensitive(parent, norm_temp)) return true;
    }
    if (!raw_temp_dir.empty()) {
        const std::wstring norm_raw = PlainPathForTempCheck(raw_temp_dir, false);
        if (path::EqualInsensitive(parent, norm_raw)) return true;
    }
    if (parent.find(L'~') != std::wstring::npos && !temp_dir.empty()) {
        const std::wstring expanded_parent = PlainPathForTempCheck(parent, true);
        const std::wstring norm_temp = PlainPathForTempCheck(temp_dir, true);
        if (path::EqualInsensitive(expanded_parent, norm_temp)) return true;
    }
    return false;
}

// WinRAR drag-out publishes bare filenames (no directory separator or colon) in
// CF_HDROP during DragEnter/DragOver before extracting on Drop.
inline bool IsBarePlaceholderFilename(std::wstring_view path) noexcept {
    if (path.empty() || path == L"." || path == L"..") return false;
    return path.find_first_of(L"\\/:") == std::wstring_view::npos;
}

// Returns the archiver temp session directory containing `raw` (e.g.
// "D:\Work\BNZ.7a3f1c2b", "D:\Work\7zE1A2B3C4D", "D:\Work\Rar$DR01.123", or
// "D:\Work\peazip-tmp\.pztmp\.pdtmpAb12_-"), or empty if `raw` does not match.
inline std::wstring ArchiverTempBaseDir(std::wstring_view raw) {
    const std::wstring clean = PlainPathForTempCheck(raw, false);
    const auto segs = detail::SplitParentSegments(clean);
    for (size_t i = 0; i < segs.size(); ++i) {
        const std::wstring_view seg(clean.data() + segs[i].start, segs[i].end - segs[i].start);
        if (IsBandizipDirSegment(seg) || Is7ZipDirSegment(seg, false) || IsWinRarDirSegment(seg)) {
            return clean.substr(0, segs[i].end);
        }
        if (detail::EqualAsciiInsensitive(seg, L"peazip-tmp") && i + 1 < segs.size()) {
            const std::wstring_view next(clean.data() + segs[i + 1].start,
                                         segs[i + 1].end - segs[i + 1].start);
            if (IsPeaZipRunSegment(next)) {
                return clean.substr(0, segs[i + 1].end);
            }
            if (detail::EqualAsciiInsensitive(next, L".pztmp") && i + 2 < segs.size()) {
                const std::wstring_view run(clean.data() + segs[i + 2].start,
                                            segs[i + 2].end - segs[i + 2].start);
                if (IsPeaZipRunSegment(run)) {
                    return clean.substr(0, segs[i + 2].end);
                }
            }
        }
    }
    return {};
}

// ---------------------------------------------------------------------------
// Shared external-temp & staging path helpers
// ---------------------------------------------------------------------------

inline bool PathStrictlyInside(std::wstring_view raw_path, std::wstring_view raw_dir) {
    if (raw_path.empty() || raw_dir.empty()) return false;
    const std::wstring a = PlainPathForTempCheck(raw_path, false);
    const std::wstring b = PlainPathForTempCheck(raw_dir, false);
    if (b.empty() || a.size() <= b.size()) return false;
    if (CompareStringOrdinal(a.c_str(), static_cast<int>(b.size()),
                             b.c_str(), static_cast<int>(b.size()), TRUE) != CSTR_EQUAL) {
        return false;
    }
    return b.back() == L'\\' || a[b.size()] == L'\\';
}

inline bool IsInsideStageRoot(std::wstring_view path,
                              std::wstring_view stage_root,
                              std::wstring_view raw_stage_root = {}) {
    if (path.empty() || (stage_root.empty() && raw_stage_root.empty())) return false;
    auto matches_root = [&](std::wstring_view root, bool expand) {
        if (root.empty()) return false;
        const std::wstring a = PlainPathForTempCheck(path, expand);
        const std::wstring b = PlainPathForTempCheck(root, expand);
        if (b.empty() || a.size() < b.size()) return false;
        if (CompareStringOrdinal(a.c_str(), static_cast<int>(b.size()),
                                 b.c_str(), static_cast<int>(b.size()), TRUE) != CSTR_EQUAL) {
            return false;
        }
        return a.size() == b.size() || b.back() == L'\\' || a[b.size()] == L'\\';
    };
    if (matches_root(stage_root, false) || matches_root(raw_stage_root, false)) return true;
    if (path.find(L'~') != std::wstring_view::npos || stage_root.find(L'~') != std::wstring_view::npos) {
        if (matches_root(stage_root, true)) return true;
    }
    return false;
}

inline bool IsExternalTempPath(std::wstring_view path,
                               std::wstring_view temp_dir,
                               std::wstring_view raw_temp_dir,
                               std::wstring_view stage_root) {
    if (path.empty()) return false;
    const std::wstring raw_stage_root = raw_temp_dir.empty()
        ? std::wstring() : PlainPathForTempCheck(raw_temp_dir, false) + L"\\PulseDrop";
    if (IsInsideStageRoot(path, stage_root, raw_stage_root)) return false;

    if (IsVmwareTransferPath(path)) return true;
    if (!raw_temp_dir.empty() && PathStrictlyInside(path, raw_temp_dir)) return true;
    if (!temp_dir.empty() && PathStrictlyInside(path, temp_dir)) return true;
    if (!temp_dir.empty() && path.find(L'~') != std::wstring_view::npos) {
        const std::wstring expanded = PlainPathForTempCheck(path, true);
        if (!IsInsideStageRoot(expanded, stage_root, raw_stage_root) &&
            PathStrictlyInside(expanded, temp_dir)) {
            return true;
        }
    }
    return IsArchiverTempPath(path);
}

inline bool IsExternalTempPath(std::wstring_view path,
                               std::wstring_view temp_dir,
                               std::wstring_view stage_root) {
    return IsExternalTempPath(path, temp_dir, {}, stage_root);
}

inline bool AreAllExternalTempPaths(const std::vector<std::wstring>& paths,
                                    std::wstring_view temp_dir,
                                    std::wstring_view raw_temp_dir,
                                    std::wstring_view stage_root) {
    if (paths.empty()) return false;
    return std::all_of(paths.begin(), paths.end(), [&](const std::wstring& p) {
        return IsExternalTempPath(p, temp_dir, raw_temp_dir, stage_root);
    });
}

inline bool AreAllArchiverTempPaths(const std::vector<std::wstring>& paths,
                                    std::wstring_view raw_temp_dir,
                                    std::wstring_view stage_root) {
    if (paths.empty()) return false;
    const std::wstring raw_stage_root = raw_temp_dir.empty()
        ? std::wstring() : PlainPathForTempCheck(raw_temp_dir, false) + L"\\PulseDrop";
    return std::all_of(paths.begin(), paths.end(), [&](const std::wstring& p) {
        return !IsInsideStageRoot(p, stage_root, raw_stage_root) && IsArchiverTempPath(p);
    });
}

// Selects the `temp_dir` root to pass to app::StageDropSources:
// - If any source is inside `temp_dir` (and outside `stage_root`), returns `temp_dir`.
// - Otherwise, if an external archiver temp source (Bandizip/7-Zip/WinRAR/PeaZip)
//   uses a custom directory outside %TEMP%, returns its session directory
//   (optionally restricted to same volume as `stage_root` so O(1) hard-linking
//   is guaranteed without cross-volume copies on the UI thread).
inline std::wstring EffectiveTempRootForStage(const std::vector<std::wstring>& sources,
                                              std::wstring_view temp_dir,
                                              std::wstring_view stage_root,
                                              bool same_volume_only_for_custom = false) {
    if (sources.empty()) return std::wstring(temp_dir);
    for (const auto& p : sources) {
        if (!IsInsideStageRoot(p, stage_root) && !temp_dir.empty()) {
            if (PathStrictlyInside(p, temp_dir)) return std::wstring(temp_dir);
            if (p.find(L'~') != std::wstring::npos &&
                PathStrictlyInside(PlainPathForTempCheck(p, true), temp_dir)) {
                return std::wstring(temp_dir);
            }
        }
    }
    for (const auto& p : sources) {
        if (IsInsideStageRoot(p, stage_root) || !IsArchiverTempPath(p)) continue;
        const std::wstring base = ArchiverTempBaseDir(p);
        if (base.empty()) continue;
        if (same_volume_only_for_custom && !stage_root.empty() &&
            !detail::SameVolumeRoot(base, stage_root)) {
            continue;
        }
        return base;
    }
    return std::wstring(temp_dir);
}

// True only when GetFileAttributesW fails specifically with
// ERROR_FILE_NOT_FOUND or ERROR_PATH_NOT_FOUND (archiver cancelled/wrong password).
inline bool IsPathMissingOnDisk(std::wstring_view raw) {
    if (raw.empty() || IsBarePlaceholderFilename(raw)) return false;
    std::wstring probe(raw);
    for (wchar_t& c : probe) {
        if (c == L'/') c = L'\\';
    }
    if (!probe.starts_with(L"\\\\?\\")) {
        if (probe.starts_with(L"\\\\")) {
            probe = L"\\\\?\\UNC\\" + probe.substr(2);
        } else if (probe.size() >= 3 && detail::IsAsciiAlpha(probe[0]) &&
                   probe[1] == L':' && probe[2] == L'\\') {
            probe = L"\\\\?\\" + probe;
        }
    }
    if (GetFileAttributesW(probe.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
    const DWORD err = GetLastError();
    return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
}

inline bool AllPathsMissingOnDisk(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return false;
    return std::all_of(paths.begin(), paths.end(), [](const std::wstring& p) {
        return IsPathMissingOnDisk(p);
    });
}

} // namespace pulse::common
