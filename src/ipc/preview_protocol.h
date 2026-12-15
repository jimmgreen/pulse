#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include "../common/preview_integrity.h"

namespace pulse::ipc {
constexpr uint32_t kPreviewMagic = 0x57565250; // PRVW
// Grid decode budget protocol v1. Struct sizes stay unchanged; old hosts
// reject the new request magic instead of interpreting a grant as a request.
constexpr uint32_t kPreviewBudgetRequestMagic = 0x31425650;
constexpr uint32_t kPreviewBudgetProposalMagic = 0x31424450;
constexpr uint32_t kPreviewBudgetGrant = 0x31474250;
enum class PreviewContentKind : uint32_t {
    None = 0,
    Bitmap = 1,
    Text = 2,
    Hex = 3,
    Unsupported = 4,
    // Archive contents: a tab-separated tree (see archive_listing.h) that the
    // UI draws itself - summary, type mix and an expandable folder tree.
    Archive = 5,
    // Markdown rendered view: block records plus the source (see
    // preview_host/markdown_document.h), drawn by ui/markdown_view.cpp.
    Markdown = 6,
    // CSV/TSV/XLSX grid: sheet and row records (see
    // preview_host/table_document.h), drawn by ui/table_view.cpp.
    Table = 7,
    // JSON/XML tree: node records plus the source (see
    // preview_host/tree_document.h), drawn by ui/tree_view.cpp.
    Tree = 8,
};
enum class PreviewRequestKind : uint32_t {
    Content = 0,
    Properties = 1,
};
constexpr uint32_t kPreviewFlagEmbeddedPsd = 1u << 1;
constexpr uint32_t kPreviewFlagInlineBitmap = 1u << 2;
constexpr uint32_t kPreviewFlagTransportStream = 1u << 3; // Confirmed MPEG-TS/M2TS packet headers.
// This bitmap was rasterized from drawing data, not an embedded or shell cover.
constexpr uint32_t kPreviewFlagScalableRaster = 1u << 4;
constexpr uint32_t kPreviewFlagSharedSlot = 1u << 5;
constexpr uint32_t kPreviewFlagTruncated = 1u << 0;
// Source encoding of a Text preview, stored in response flag bits 8..11.
constexpr uint32_t kPreviewFlagEncodingShift = 8;
constexpr uint32_t kPreviewFlagEncodingMask = 0xFu << kPreviewFlagEncodingShift;
enum class PreviewTextEncoding : uint32_t { Unknown = 0, Utf8, Utf8Bom, Utf16Le, Utf16Be, Ansi, Utf32Le, Utf32Be };
// PreviewRequest::flags. Grid: a list/grid/sidebar thumbnail (as opposed to
// the details pane or Quick Look), whatever its pixel size - extra large icons
// on high-DPI screens ask for more than kGridThumbnailEdge.
constexpr uint32_t kPreviewRequestFlagGrid = 1u << 0;
// Quick Look on a folder: its contents listing (folder_listing.h, as an
// Archive payload) instead of the folder icon. frame_index 0 is a quick pass,
// 1 the full count.
constexpr uint32_t kPreviewRequestFlagFolderListing = 1u << 1;
// Quick Look: rich document payloads (Markdown) instead of plain text.
constexpr uint32_t kPreviewRequestFlagRichText = 1u << 2;
// Isolated, low-priority folder artwork; never the ordinary folder listing.
constexpr uint32_t kPreviewRequestFlagFolderThumbnail = 1u << 3;
constexpr uint32_t kPreviewRequestFlagFolderRefresh = 1u << 4;
constexpr uint32_t kPreviewRequestFlagFolderSingle = 1u << 5;
// Resolve document image metadata inside the cancellable preview host.
constexpr uint32_t kPreviewRequestFlagDocumentImage = 1u << 6;
// The hover card: a glance, not an inspection. Decoders may answer with a
// cheaper picture (embedded cover or thumbnail) or fail fast where the full
// path would spend seconds on something the card cannot use.
constexpr uint32_t kPreviewRequestFlagCard = 1u << 7;
constexpr uint32_t kPreviewRequestFlagPsdRefine = 1u << 8;
constexpr uint32_t kPreviewRequestFlagInlineBitmap = 1u << 9;
constexpr uint32_t kPreviewRequestFlagPreGranted64M = 1u << 10;
// A picture inside an archive: the path is "<archive path>|<member path>"
// ('|' never occurs in a Windows path). Quick Look's archive thumbnail view.
constexpr uint32_t kPreviewRequestFlagArchiveMember = 1u << 11;
// Folder artwork as a card (folder card style): the first picture inside fills
// a tabbed card behind a frosted leaf. A folder without a picture fails, and
// the UI draws its tinted card instead.
constexpr uint32_t kPreviewRequestFlagFolderCard = 1u << 12;
// Incremental continuation chunk for progressive streaming previews (PPTX on-demand
// slide canvas, CSV/XLSX/SQLite row chunks, Text/Markdown/DOCX continuation blocks).
// `frame_index` carries the format-specific chunk cursor (e.g. slide index or
// PackStreamSheetChunk(sheet_index, chunk_index)).
constexpr uint32_t kPreviewRequestFlagStreamChunk = 1u << 13;
// One stationary animation frame, not playback, scrubbing, a hover card or a grid tile.
constexpr uint32_t kPreviewRequestFlagPausedAnimation = 1u << 14;
constexpr uint32_t kPreviewRequestFlagSharedSlot = 1u << 15;
// Client understands the shorter portrait folder-card atlas; otherwise send the legacy square atlas.
constexpr uint32_t kPreviewRequestFlagFolderPortraitAtlas = 1u << 16;
inline constexpr uint32_t PackStreamSheetChunk(uint32_t sheet_index, uint32_t chunk_index) noexcept {
    return ((sheet_index & 0xFFFFu) << 16) | (chunk_index & 0xFFFFu);
}
inline constexpr uint32_t UnpackStreamSheet(uint32_t token) noexcept { return (token >> 16) & 0xFFFFu; }
inline constexpr uint32_t UnpackStreamChunk(uint32_t token) noexcept { return token & 0xFFFFu; }
constexpr wchar_t kPreviewArchiveMemberSeparator = L'|';
inline bool IsArchiveMemberPath(const std::wstring& path) noexcept {
    const size_t bar = path.find(kPreviewArchiveMemberSeparator);
    return bar != std::wstring::npos && bar > 0 && bar + 1 < path.size();
}
constexpr size_t kPreviewMaxInlineBitmapBytes = 256u * 1024u;
constexpr uint64_t kPreviewPreGrantedBudgetBytes = 64ull << 20;
constexpr uint32_t kPreviewMaxTextChars = 32768;
constexpr uint32_t kPreviewMaxArchiveChars = 512u * 1024u;
constexpr uint32_t kPreviewMaxTableChars = 2u * 1024u * 1024u;
constexpr uint32_t kPreviewMinPixelSize = 32;
constexpr uint32_t kPreviewDefaultPixelSize = 512;
// Quick Look asks for its window's longest edge in physical pixels: up to a
// full-screen 4K window, so large pictures stay sharp instead of being
// stretched from a 1024 px decode. Cards and grids ask for far less.
constexpr uint32_t kPreviewMaxPixelSize = 4096;
constexpr uint32_t kPreviewGifMaxPixelSize = 1024;
constexpr uint32_t kPreviewPixelBucket = 128;

inline uint32_t ClampPreviewPixelSize(uint32_t requested, bool gif) noexcept {
    const uint32_t cap = gif ? kPreviewGifMaxPixelSize : kPreviewMaxPixelSize;
    if (requested < kPreviewMinPixelSize) return kPreviewMinPixelSize;
    if (requested > cap) return cap;
    return requested;
}

inline uint32_t BucketPreviewPixelSize(uint32_t longest_edge) noexcept {
    if (longest_edge <= kPreviewDefaultPixelSize) return kPreviewDefaultPixelSize;
    const uint32_t bucket = ((longest_edge + kPreviewPixelBucket - 1u) /
                             kPreviewPixelBucket) * kPreviewPixelBucket;
    return bucket > kPreviewMaxPixelSize ? kPreviewMaxPixelSize : bucket;
}
struct PreviewRequest {
    uint32_t magic = kPreviewMagic;
    uint32_t request_id = 0;
    uint64_t generation = 0;
    PreviewRequestKind kind = PreviewRequestKind::Content;
    uint32_t pixel_size = 0;
    uint32_t attrs = 0;
    uint32_t path_chars = 0;
    uint32_t frame_index = 0;
    uint32_t flags = 0;
};
struct PreviewResponse {
    uint32_t magic = kPreviewMagic;
    uint32_t request_id = 0;
    uint64_t generation = 0;
    int32_t status = 0;
    PreviewContentKind kind = PreviewContentKind::None;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t mapping_chars = 0;
    uint32_t text_chars = 0;
    uint32_t error_chars = 0;
    uint32_t property_count = 0;
    uint32_t flags = 0;
    uint32_t bytes_read = 0;
    uint32_t frame_count = 1;
    uint32_t frame_delay_ms = 0;
    uint32_t loop_count = 0;
    uint32_t source_width = 0;
    uint32_t source_height = 0;
    // Grid thumbnails of videos: System.Media.Duration in ms, 0 when unknown.
    uint32_t duration_ms = 0;
    preview::Integrity integrity;
};
inline std::wstring PreviewPipeName(DWORD pid, DWORD host_pid = 0) {
    auto name = L"\\\\.\\pipe\\PulsePreview-" + std::to_wstring(pid);
    if (host_pid) name += L"-" + std::to_wstring(host_pid);
    return name;
}
inline std::wstring PreviewSharedSlotName(DWORD pid, DWORD host_pid) {
    return L"Local\\PulsePreviewSlot-" + std::to_wstring(pid) + L"-" + std::to_wstring(host_pid);
}
inline bool ReadAll(HANDLE h, void* data, DWORD bytes) {
    auto* p = static_cast<unsigned char*>(data);
    while (bytes) { DWORD n = 0; if (!ReadFile(h, p, bytes, &n, nullptr) || !n) return false; p += n; bytes -= n; }
    return true;
}
inline bool WriteAll(HANDLE h, const void* data, DWORD bytes) {
    auto* p = static_cast<const unsigned char*>(data);
    while (bytes) { DWORD n = 0; if (!WriteFile(h, p, bytes, &n, nullptr) || !n) return false; p += n; bytes -= n; }
    return true;
}
} // namespace pulse::ipc
