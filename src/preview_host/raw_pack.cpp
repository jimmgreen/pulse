#include "raw_pack.h"
#include "pack_runner.h"
#include "../common/ffmpeg_tool.h"
#include "../common/preview_packs.h"
#include <algorithm>

namespace pulse::preview {
namespace {

HANDLE GridSlots() {
    static const HANDLE slots = CreateSemaphoreW(nullptr, 1, 1, nullptr);
    return slots;
}

HANDLE ViewSlot() {
    static const HANDLE slot = CreateSemaphoreW(nullptr, 1, 1, nullptr);
    return slot;
}

pack_runner::PackLaunchState g_raw_launch_state;

}  // namespace

bool RawPackAvailable() {
    return packs::ResolvePack(packs::PackId::Raw).source != packs::ToolSource::None;
}

bool RawPackDecode(const std::wstring& path, UINT cap, bool allow_full_decode, ImagePackFrame& frame) {
    const bool grid = !allow_full_decode;
    cap = std::clamp<UINT>(cap, 16, imgpack::kMaxCap);
    const std::wstring arguments = (allow_full_decode ? L"decode-full " : L"decode ") +
                                   ffmpeg::QuoteArgument(path) + L" " + std::to_wstring(cap);
    pack_runner::PackDecodeConfig cfg;
    cfg.pack_id = packs::PackId::Raw;
    cfg.tool_name = L"pulse-rawpack.exe";
    cfg.backoff_event = "raw_pack_backoff";
    cfg.busy_event = "raw_pack_busy";
    cfg.startup_failed_event = "raw_pack_startup_failed";
    cfg.frame_event = "raw_pack_frame";
    cfg.frame_failed_event = "raw_pack_frame_failed";
    cfg.slot = grid ? GridSlots() : ViewSlot();
    cfg.slot_wait_ms = grid ? 0 : 1000;
    // Embedded previews stay cheap; only explicit large views may demosaic.
    cfg.memory_limit = static_cast<SIZE_T>(grid ? 512 : 1536) * 1024 * 1024;
    cfg.timeout_ms = grid ? 3000 : 20000;
    cfg.priority = NORMAL_PRIORITY_CLASS;
    cfg.require_source_size = true;
    DWORD exit_code = 0;
    return pack_runner::RunPackProcessDecode(g_raw_launch_state, cfg, arguments, cap, grid, frame, exit_code);
}

bool RawPackProperties(const std::wstring& path, std::vector<PreviewPropertyValue>& rows, size_t max_rows) {
    return pack_runner::RunPackProcessProbe(g_raw_launch_state, packs::PackId::Raw, L"pulse-rawpack.exe",
                                            "raw_pack_backoff", path, rows, max_rows);
}

}  // namespace pulse::preview
