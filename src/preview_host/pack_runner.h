#pragma once
// pack_runner.h - Shared subprocess launcher, slot lease, watchdog, and protocol
// framing for optional preview packs (pulse-imgpack.exe, pulse-rawpack.exe).

#include "image_pack.h"
#include "../common/ffmpeg_tool.h"
#include "../common/image_pack_protocol.h"
#include "../common/preview_packs.h"
#include "../common/runtime_log.h"
#include <algorithm>
#include <atomic>
#include <string>
#include <thread>
#include <vector>

namespace pulse::preview::pack_runner {

inline bool HasPropertyRow(const std::vector<PreviewPropertyValue>& rows, const std::wstring& label) {
    return std::any_of(rows.begin(), rows.end(),
                       [&](const PreviewPropertyValue& row) { return row.label == label; });
}

class SlotLease {
public:
    SlotLease(HANDLE semaphore, DWORD wait_ms)
        : semaphore_(semaphore),
          held_(semaphore && WaitForSingleObject(semaphore, wait_ms) == WAIT_OBJECT_0) {}
    ~SlotLease() {
        if (held_) ReleaseSemaphore(semaphore_, 1, nullptr);
    }
    SlotLease(const SlotLease&) = delete;
    SlotLease& operator=(const SlotLease&) = delete;
    bool held() const noexcept { return held_; }

private:
    HANDLE semaphore_;
    bool held_;
};

// Kills the decoder when it overruns; a blocked pipe read then returns.
class Watchdog {
public:
    Watchdog(ffmpeg::Process& process, DWORD timeout_ms)
        : thread_([this, &process, timeout_ms] {
              if (!process.Wait(timeout_ms)) {
                  timed_out_ = true;
                  process.Terminate(ERROR_TIMEOUT);
              }
          }) {}
    ~Watchdog() { thread_.join(); }
    bool timed_out() const noexcept { return timed_out_; }

private:
    std::atomic<bool> timed_out_{false};
    std::thread thread_;
};

inline bool ValidPackHeader(const imgpack::FrameHeader& h, UINT cap, bool require_source_size) noexcept {
    const UINT limit = (std::min)(cap ? cap : imgpack::kMaxCap, imgpack::kMaxCap);
    if (h.magic != imgpack::kMagic || h.version != imgpack::kVersion || !h.width || !h.height ||
        h.width > limit || h.height > limit || h.stride != h.width * 4u) {
        return false;
    }
    if (require_source_size && (!h.source_width || !h.source_height)) return false;
    return uint64_t(h.source_width) * h.source_height <= imgpack::kMaxSourcePixels;
}

inline void FillPackFrame(const imgpack::FrameHeader& h, ImagePackFrame& frame) noexcept {
    frame.width = h.width;
    frame.height = h.height;
    frame.stride = h.stride;
    frame.source_width = h.source_width ? h.source_width : h.width;
    frame.source_height = h.source_height ? h.source_height : h.height;
    frame.flags = h.flags;
}

// Launch failures (blocked by antivirus, damaged pack) back off instead of
// costing a CreateProcess per thumbnail.
struct PackLaunchState {
    static constexpr uint32_t kLaunchFailureLimit = 3;
    static constexpr ULONGLONG kLaunchBackoffMs = 60000;

    std::atomic<uint32_t> launch_failures{0};
    std::atomic<ULONGLONG> backoff_until{0};

    bool Start(packs::PackId pack_id, const wchar_t* tool_name, const char* backoff_event,
               ffmpeg::Process& process, const std::wstring& arguments, SIZE_T memory_limit,
               DWORD stdout_buffer, DWORD priority = BELOW_NORMAL_PRIORITY_CLASS) {
        if (GetTickCount64() < backoff_until.load()) return false;
        const std::wstring exe = packs::PackToolPath(pack_id, tool_name);
        if (exe.empty()) return false;
        ffmpeg::LaunchOptions options;
        options.memory_limit = memory_limit;
        options.stdout_buffer = stdout_buffer;
        options.priority = priority;
        options.discard_stderr = true;  // a line at most; nobody needs to drain it
        if (process.Start(exe, arguments, options)) {
            launch_failures = 0;
            return true;
        }
        if (launch_failures.fetch_add(1) + 1 >= kLaunchFailureLimit) {
            backoff_until = GetTickCount64() + kLaunchBackoffMs;
            launch_failures = 0;
            diagnostics::runtime::Event(backoff_event, {{"error", GetLastError()}});
        }
        return false;
    }
};

struct PackDecodeConfig {
    packs::PackId pack_id;
    const wchar_t* tool_name = nullptr;
    const char* backoff_event = nullptr;
    const char* busy_event = nullptr;
    const char* startup_failed_event = nullptr;
    const char* frame_event = nullptr;
    const char* frame_failed_event = nullptr;
    HANDLE slot = nullptr;
    DWORD slot_wait_ms = 0;
    SIZE_T memory_limit = 0;
    DWORD timeout_ms = 5000;
    DWORD priority = BELOW_NORMAL_PRIORITY_CLASS;
    bool require_source_size = false;
};

inline bool RunPackProcessDecode(PackLaunchState& state, const PackDecodeConfig& cfg,
                                 const std::wstring& arguments, UINT cap, bool grid,
                                 ImagePackFrame& frame, DWORD& exit_code) {
    exit_code = 0;
    frame = ImagePackFrame{};
    cap = std::clamp<UINT>(cap, 16, imgpack::kMaxCap);
    const ULONGLONG started = GetTickCount64();
    SlotLease lease(cfg.slot, cfg.slot_wait_ms);
    if (!lease.held()) {
        if (cfg.slot_wait_ms || cfg.pack_id == packs::PackId::Raw) {
            diagnostics::runtime::Event(cfg.busy_event, {{"grid", grid ? 1u : 0u}});
        }
        return false;
    }
    bool ok = false;
    bool timed_out = false;
    DWORD code = 0;
    for (int attempt = 0;; ++attempt) {
        ffmpeg::Process process;
        if (!state.Start(cfg.pack_id, cfg.tool_name, cfg.backoff_event, process, arguments,
                         cfg.memory_limit, 1u << 20, cfg.priority)) {
            return false;
        }
        ok = false;
        {
            Watchdog watchdog(process, cfg.timeout_ms);
            imgpack::FrameHeader header;
            if (process.ReadOutExact(&header, sizeof(header)) &&
                ValidPackHeader(header, cap, cfg.require_source_size)) {
                FillPackFrame(header, frame);
                frame.pixels.resize(static_cast<size_t>(header.stride) * header.height);
                ok = process.ReadOutExact(frame.pixels.data(), static_cast<DWORD>(frame.pixels.size()));
            }
            // Drain to the end so a well-behaved decoder exits with its code.
            uint8_t rest[256];
            while (process.ReadOut(rest, sizeof(rest))) ok = false;  // more than announced
            process.Wait(INFINITE);                                  // the watchdog bounds this
            timed_out = watchdog.timed_out();
        }
        code = process.ExitCode();
        // Starved before main(): one more try after a breath (see ffmpeg::StartupFailed).
        if (attempt == 0 && !timed_out && ffmpeg::StartupFailed(code)) {
            diagnostics::runtime::Event(cfg.startup_failed_event, {{"code", static_cast<uint64_t>(code)}});
            frame = ImagePackFrame{};
            Sleep(150);
            continue;
        }
        break;
    }
    exit_code = timed_out ? 0 : code;
    ok = ok && !timed_out && code == imgpack::kExitOk;
    diagnostics::runtime::Event(
        ok ? cfg.frame_event : cfg.frame_failed_event,
        {{"ms", GetTickCount64() - started},
         {"grid", grid ? 1u : 0u},
         {"code", static_cast<uint64_t>(code)},
         {"thumb", (frame.flags & imgpack::kFlagEmbeddedThumbnail) ? 1u : 0u}});
    if (!ok) frame = ImagePackFrame{};
    return ok;
}

inline bool RunPackProcessProbe(PackLaunchState& state, packs::PackId pack_id, const wchar_t* tool_name,
                                const char* backoff_event, const std::wstring& path,
                                std::vector<PreviewPropertyValue>& rows, size_t max_rows) {
    if (rows.size() >= max_rows) return false;
    ffmpeg::Process process;
    // Headers only: small, quick, and outside the decode slots.
    if (!state.Start(pack_id, tool_name, backoff_event, process, L"probe " + ffmpeg::QuoteArgument(path),
                     static_cast<SIZE_T>(256) * 1024 * 1024, 64 * 1024)) {
        return false;
    }
    std::string text;
    {
        Watchdog watchdog(process, 5000);
        char buffer[4096];
        while (const DWORD got = process.ReadOut(buffer, sizeof(buffer))) {
            if (text.size() < 64 * 1024) text.append(buffer, got);
        }
        process.Wait(INFINITE);
        if (watchdog.timed_out()) return false;
    }
    if (process.ExitCode() != imgpack::kExitOk) return false;
    bool added = false;
    for (PreviewPropertyValue& row : ParseImagePackProbe(text)) {
        if (rows.size() >= max_rows) break;
        if (HasPropertyRow(rows, row.label)) continue;
        rows.push_back(std::move(row));
        added = true;
    }
    return added;
}

}  // namespace pulse::preview::pack_runner
