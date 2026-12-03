// bandizip_fast_drop.h — Bandizip Fast Drag & Drop (0-file CF_HDROP + shared
// memory side-channel) and Mode A BNZ.<hex> temporary-path helpers.
#pragma once
#include <windows.h>
#include <objidl.h>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace pulse::ui {

struct BandizipFastDropNames {
    const wchar_t* mutex = L"BandizipDragDropExtMutex";
    const wchar_t* mapping = L"BandizipDragDropExtMapping";
};

inline constexpr size_t kBandizipFastDropMappingBytes = 0x20d; // 525 bytes
inline constexpr size_t kBandizipFastDropMaxPathChars = 259;   // < MAX_PATH, stays before guard byte 0x20c
inline constexpr uint8_t kBandizipFastDropVersion = 1;
inline constexpr uint8_t kBandizipFastDropStateReady = 1;
inline constexpr uint8_t kBandizipFastDropStateWritten = 2;
inline constexpr DWORD kBandizipFastDropMutexTimeoutMs = 250;

// Pure path validator/normalizer (no disk or kernel calls; safe in DragOver):
// strips \\?\ / \\?\UNC\, normalizes '/' -> '\\', accepts only physical drive
// paths (X:\...) or UNC share paths (\\server\share...), keeps trailing '\\' on
// drive roots, strips trailing '\\' on subdirectories/UNC, and rejects paths
// longer than kBandizipFastDropMaxPathChars. Empty string means unsupported.
std::wstring NormalizeBandizipDropPath(std::wstring_view dest_dir);

// Pure string helper: true when a parent directory segment matches Bandizip's
// Mode A temporary extraction folder ("BNZ.<>=4 hex digits>").
bool IsBandizipTempPath(std::wstring_view path);

// Fast lock-free probe (OpenFileMappingW with FILE_MAP_READ only; zero COM
// calls). Never creates kernel objects. Returns true only when Bandizip's
// mapping exists with version == 1 and state in {1, 2}.
bool IsBandizipFastDropAvailable(const BandizipFastDropNames& names = {});

// Safe probe for DragEnter (e.g. Floating Shelf): checks mapping availability
// first, then excludes ShellIDList / FileGroupDescriptorW / PreferredDropEffect
// via QueryGetData alone, and only then inspects CF_HDROP for count == 0.
bool IsBandizipFastDropObject(IDataObject* obj, const BandizipFastDropNames& names = {});

// Validates/normalizes dest_dir, acquires names.mutex (OpenMutexW only),
// verifies version == 1, writes UTF-16LE path + NUL at offset 2 and guard byte
// 0 at offset 0x20c, and finally transitions state byte [1] to 2.
bool PublishBandizipFastDropPath(std::wstring_view dest_dir,
                                 const BandizipFastDropNames& names = {});

} // namespace pulse::ui
