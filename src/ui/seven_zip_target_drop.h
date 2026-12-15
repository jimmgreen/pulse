// seven_zip_target_drop.h — 7-Zip / NanaZip SetTargetFolder direct extraction
// protocol (skips %TEMP% double-I/O for archive drags into physical folders).
#pragma once
#include <windows.h>
#include <objidl.h>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::ui {

struct SevenZipTargetFormatNames {
    const wchar_t* seven_zip_target = L"7-Zip::SetTargetFolder";
    const wchar_t* nanazip_target = L"NanaZip::SetTargetFolder";
    const wchar_t* seven_zip_get_transfer = L"7-Zip::GetTransfer";
};

inline constexpr uint32_t kSevenZipTransferStructId = 3;
inline constexpr size_t kSevenZipTransferFlagsOffset = 64;
inline constexpr size_t kSevenZipTransferMinBytes = 68; // offset 64 + uint32_t Flags
inline constexpr uint32_t kSevenZipSourceFlagDoNotProcessInTarget = 1u << 1;
inline constexpr uint32_t kSevenZipSourceFlagTempFiles = 1u << 6;

// Pure path normalizer (no disk/kernel calls; safe in DragOver):
// strips \\?\ / \\?\UNC\, normalizes '/' -> '\\', accepts physical drive paths
// (X:\...) and standard UNC share paths (\\server\share...), ensures a single
// trailing '\\', and has no 259-char limit. Empty string means unsupported.
std::wstring NormalizeSevenZipTargetDir(std::wstring_view dest_dir);

// Stateful per-drag session owned by WindowDropTarget.
// Attach() activates ONLY for archive drags (7-Zip v23+ k_SourceFlags_TempFiles
// or 7-Zip <=22 / NanaZip %TEMP%\7zE... paths); ordinary filesystem drags from
// 7-Zip/NanaZip are never intercepted. All SetData calls use fRelease = FALSE.
class SevenZipDirectDropSession {
public:
    SevenZipDirectDropSession() = default;
    ~SevenZipDirectDropSession() { ClearAndDetach(); }

    SevenZipDirectDropSession(const SevenZipDirectDropSession&) = delete;
    SevenZipDirectDropSession& operator=(const SevenZipDirectDropSession&) = delete;

    bool Active() const noexcept { return obj_ != nullptr; }
    bool HasSentTarget() const noexcept { return obj_ != nullptr && !last_sent_.empty(); }
    const std::wstring& LastSentTarget() const noexcept { return last_sent_; }

    // Called during DragEnter after extracting initial CF_HDROP paths.
    bool Attach(IDataObject* obj, const std::vector<std::wstring>& hdrop_paths,
                const SevenZipTargetFormatNames& names = {});

    // Called during DragEnter and DragOver. Sends normalized physical folder
    // (or empty string L"" when moving onto a non-physical/rejected target).
    bool UpdateTarget(std::wstring_view dest_dir);

    // Called during DragLeave or when falling back to standard CF_HDROP.
    // Clears the source's cached target folder with L"" before releasing obj_.
    void ClearAndDetach();

    // Called at the start of Drop() BEFORE GetData(CF_HDROP).
    // Returns true iff DragOver sent a valid physical directory, final_dest_dir
    // is a valid existing directory, SetTargetFolder succeeded, and (for 7-Zip
    // v23+) GetTransfer confirms k_SourceFlags_DoNotProcessInTarget.
    // When returning true, releases obj_ WITHOUT clearing the target folder.
    bool TryCommitDrop(IDataObject* drop_obj, std::wstring_view final_dest_dir);

private:
    bool SendTarget(IDataObject* obj, CLIPFORMAT format, std::wstring_view value) const;
    bool ReadTransferFlags(IDataObject* obj, uint32_t* out_flags) const;

    IDataObject* obj_ = nullptr;
    CLIPFORMAT target_format_ = 0;
    CLIPFORMAT get_transfer_format_ = 0;
    bool has_get_transfer_ = false;
    std::wstring last_sent_;
};

} // namespace pulse::ui
