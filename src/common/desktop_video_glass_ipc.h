#pragma once
// desktop_video_glass_ipc.h - Lock-free shared-memory metadata & named DXGI shared texture
// contract between pulse_desktop_host (producer) and main pulse.exe (consumer) for live
// video wallpaper Liquid Glass refraction.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace pulse::ipc {

inline constexpr uint32_t kDesktopVideoGlassMagic = 0x50445647u; // 'PDVG'
inline constexpr uint32_t kDesktopVideoGlassVersion = 1u;
inline constexpr uint32_t kDesktopVideoGlassMaxDim = 8192u;
inline constexpr uint64_t kDesktopVideoGlassHeartbeatStaleMs = 2500u;
inline constexpr uint64_t kDesktopVideoGlassReleaseIdleMs = 3000u;

inline constexpr wchar_t kDesktopVideoGlassMetaName[] = L"Local\\Pulse.DesktopVideoGlass.Meta.v1";
inline constexpr wchar_t kDesktopVideoGlassTexPrefix[] = L"Local\\Pulse.DesktopVideoGlass.Tex.v1.";

enum class DesktopVideoFillMode : uint32_t {
    Fill = 0,    // Cover / crop preserving aspect ratio
    Fit = 1,     // Letterbox preserving aspect ratio
    Stretch = 2, // Fill target ignoring aspect ratio
};

inline void FormatDesktopVideoGlassTexName(uint32_t producer_pid,
                                           uint32_t texture_epoch,
                                           wchar_t* out,
                                           size_t out_chars,
                                           const wchar_t* prefix = kDesktopVideoGlassTexPrefix) noexcept {
    if (!out || out_chars == 0u) return;
    std::swprintf(out, out_chars, L"%ls%lu.%lu",
                  prefix ? prefix : kDesktopVideoGlassTexPrefix,
                  static_cast<unsigned long>(producer_pid),
                  static_cast<unsigned long>(texture_epoch));
}

// Standard-layout shared-memory header (128 bytes, two cache lines).
// Cache line 0: producer-owned seqlock + metadata + frame_id.
// Cache line 1: consumer-owned heartbeat timestamp (zero false sharing).
struct alignas(64) DesktopVideoGlassMeta {
    std::atomic<uint32_t> seq;
    std::atomic<uint32_t> magic;
    std::atomic<uint32_t> version;
    std::atomic<uint32_t> active;
    std::atomic<uint32_t> producer_pid;
    std::atomic<uint32_t> texture_epoch;
    std::atomic<uint32_t> width;
    std::atomic<uint32_t> height;
    std::atomic<uint32_t> fill_mode;
    std::atomic<uint32_t> adapter_luid_low;
    std::atomic<int32_t> adapter_luid_high;
    uint32_t reserved0;
    std::atomic<uint64_t> frame_id;
    uint64_t reserved1;

    alignas(64) std::atomic<uint64_t> consumer_heartbeat_ms;
    uint64_t reserved2[7];
};

static_assert(std::atomic<uint32_t>::is_always_lock_free, "atomic<uint32_t> must be lock-free for shared memory IPC");
static_assert(std::atomic<int32_t>::is_always_lock_free, "atomic<int32_t> must be lock-free for shared memory IPC");
static_assert(std::atomic<uint64_t>::is_always_lock_free, "atomic<uint64_t> must be lock-free for shared memory IPC");
static_assert(sizeof(DesktopVideoGlassMeta) == 128u, "DesktopVideoGlassMeta layout must remain 128 bytes");

struct DesktopVideoGlassSnapshot {
    uint32_t magic = 0;
    uint32_t version = 0;
    uint32_t active = 0;
    uint32_t producer_pid = 0;
    uint32_t texture_epoch = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fill_mode = 0;
    uint32_t adapter_luid_low = 0;
    int32_t adapter_luid_high = 0;
    uint64_t frame_id = 0;
    uint64_t consumer_heartbeat_ms = 0;

    bool MatchesAdapter(LUID luid) const noexcept {
        return adapter_luid_low == luid.LowPart && adapter_luid_high == luid.HighPart;
    }
};

inline bool ReadDesktopVideoGlassMeta(const DesktopVideoGlassMeta* meta,
                                      DesktopVideoGlassSnapshot& out) noexcept {
    if (!meta) return false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        const uint32_t s0 = meta->seq.load(std::memory_order_acquire);
        if ((s0 & 1u) != 0u) continue;
        DesktopVideoGlassSnapshot snap{};
        snap.magic = meta->magic.load(std::memory_order_relaxed);
        snap.version = meta->version.load(std::memory_order_relaxed);
        snap.active = meta->active.load(std::memory_order_relaxed);
        snap.producer_pid = meta->producer_pid.load(std::memory_order_relaxed);
        snap.texture_epoch = meta->texture_epoch.load(std::memory_order_relaxed);
        snap.width = meta->width.load(std::memory_order_relaxed);
        snap.height = meta->height.load(std::memory_order_relaxed);
        snap.fill_mode = meta->fill_mode.load(std::memory_order_relaxed);
        snap.adapter_luid_low = meta->adapter_luid_low.load(std::memory_order_relaxed);
        snap.adapter_luid_high = meta->adapter_luid_high.load(std::memory_order_relaxed);
        snap.frame_id = meta->frame_id.load(std::memory_order_acquire);
        snap.consumer_heartbeat_ms = meta->consumer_heartbeat_ms.load(std::memory_order_acquire);
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint32_t s1 = meta->seq.load(std::memory_order_acquire);
        if (s0 == s1) {
            out = snap;
            return true;
        }
    }
    return false;
}

inline bool IsDesktopVideoGlassSnapshotValid(const DesktopVideoGlassSnapshot& snap,
                                             LUID expected_luid) noexcept {
    return snap.magic == kDesktopVideoGlassMagic &&
           snap.version == kDesktopVideoGlassVersion &&
           snap.active != 0u &&
           snap.producer_pid != 0u &&
           snap.texture_epoch != 0u &&
           snap.width > 0u && snap.width <= kDesktopVideoGlassMaxDim &&
           snap.height > 0u && snap.height <= kDesktopVideoGlassMaxDim &&
           snap.fill_mode <= static_cast<uint32_t>(DesktopVideoFillMode::Stretch) &&
           snap.MatchesAdapter(expected_luid);
}

inline bool IsDesktopVideoGlassHeartbeatFresh(uint64_t heartbeat_ms,
                                              uint64_t now_ms,
                                              uint64_t stale_ms = kDesktopVideoGlassHeartbeatStaleMs) noexcept {
    if (heartbeat_ms == 0u) return false;
    if (now_ms < heartbeat_ms) {
        // Guard against minor cross-process GetTickCount64() interleaving.
        return (heartbeat_ms - now_ms) <= 1000u;
    }
    return (now_ms - heartbeat_ms) <= stale_ms;
}

inline bool IsDesktopVideoGlassProducerAlive(uint32_t pid) noexcept {
    if (pid == 0u) return false;
    if (pid == GetCurrentProcessId()) return true;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return GetLastError() == ERROR_ACCESS_DENIED;
    DWORD code = 0;
    const bool alive = (GetExitCodeProcess(proc, &code) != FALSE) && (code == STILL_ACTIVE);
    CloseHandle(proc);
    return alive;
}

class DesktopVideoGlassWriter {
public:
    DesktopVideoGlassWriter() = default;
    ~DesktopVideoGlassWriter() noexcept { Close(); }
    DesktopVideoGlassWriter(const DesktopVideoGlassWriter&) = delete;
    DesktopVideoGlassWriter& operator=(const DesktopVideoGlassWriter&) = delete;

    bool Open(const wchar_t* meta_name = kDesktopVideoGlassMetaName) noexcept {
        if (meta_) return true;
        const wchar_t* name = (meta_name && meta_name[0]) ? meta_name : kDesktopVideoGlassMetaName;
        HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                      0, static_cast<DWORD>(sizeof(DesktopVideoGlassMeta)), name);
        if (!h) return false;
        const bool existed = (GetLastError() == ERROR_ALREADY_EXISTS);
        void* view = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(DesktopVideoGlassMeta));
        if (!view) {
            CloseHandle(h);
            return false;
        }
        mapping_ = h;
        meta_ = static_cast<DesktopVideoGlassMeta*>(view);
        if (!existed) {
            std::memset(view, 0, sizeof(DesktopVideoGlassMeta));
        }
        // Preserve any consumer_heartbeat_ms already stamped across a host restart; initialize producer fields.
        WriteLocked([&]() noexcept {
            meta_->magic.store(kDesktopVideoGlassMagic, std::memory_order_relaxed);
            meta_->version.store(kDesktopVideoGlassVersion, std::memory_order_relaxed);
            meta_->active.store(0u, std::memory_order_relaxed);
            meta_->producer_pid.store(GetCurrentProcessId(), std::memory_order_relaxed);
            meta_->width.store(0u, std::memory_order_relaxed);
            meta_->height.store(0u, std::memory_order_relaxed);
            meta_->fill_mode.store(0u, std::memory_order_relaxed);
            meta_->adapter_luid_low.store(0u, std::memory_order_relaxed);
            meta_->adapter_luid_high.store(0, std::memory_order_relaxed);
            meta_->frame_id.store(0u, std::memory_order_relaxed);
        });
        return true;
    }

    void Close() noexcept {
        if (meta_) {
            SetInactive();
            UnmapViewOfFile(meta_);
            meta_ = nullptr;
        }
        if (mapping_) {
            CloseHandle(mapping_);
            mapping_ = nullptr;
        }
    }

    bool IsOpen() const noexcept { return meta_ != nullptr; }
    DesktopVideoGlassMeta* Raw() noexcept { return meta_; }
    const DesktopVideoGlassMeta* Raw() const noexcept { return meta_; }

    void PublishTexture(uint32_t texture_epoch,
                        uint32_t width,
                        uint32_t height,
                        uint32_t fill_mode,
                        LUID adapter_luid,
                        uint64_t frame_id) noexcept {
        if (!meta_) return;
        WriteLocked([&]() noexcept {
            meta_->magic.store(kDesktopVideoGlassMagic, std::memory_order_relaxed);
            meta_->version.store(kDesktopVideoGlassVersion, std::memory_order_relaxed);
            meta_->producer_pid.store(GetCurrentProcessId(), std::memory_order_relaxed);
            meta_->texture_epoch.store(texture_epoch, std::memory_order_relaxed);
            meta_->width.store(width, std::memory_order_relaxed);
            meta_->height.store(height, std::memory_order_relaxed);
            meta_->fill_mode.store(fill_mode, std::memory_order_relaxed);
            meta_->adapter_luid_low.store(adapter_luid.LowPart, std::memory_order_relaxed);
            meta_->adapter_luid_high.store(adapter_luid.HighPart, std::memory_order_relaxed);
            meta_->frame_id.store(frame_id, std::memory_order_relaxed);
            meta_->active.store((texture_epoch != 0u && width > 0u && height > 0u) ? 1u : 0u,
                                std::memory_order_relaxed);
        });
    }

    void UpdateFillMode(uint32_t fill_mode) noexcept {
        if (!meta_) return;
        WriteLocked([&]() noexcept {
            meta_->fill_mode.store(fill_mode, std::memory_order_relaxed);
        });
    }

    void PublishFrameId(uint64_t frame_id) noexcept {
        if (meta_) meta_->frame_id.store(frame_id, std::memory_order_release);
    }

    void SetInactive() noexcept {
        if (!meta_) return;
        WriteLocked([&]() noexcept {
            meta_->active.store(0u, std::memory_order_relaxed);
            meta_->width.store(0u, std::memory_order_relaxed);
            meta_->height.store(0u, std::memory_order_relaxed);
        });
    }

    uint64_t ConsumerHeartbeatMs() const noexcept {
        return meta_ ? meta_->consumer_heartbeat_ms.load(std::memory_order_acquire) : 0u;
    }

    bool HasFreshConsumer(uint64_t now_ms = GetTickCount64(),
                          uint64_t stale_ms = kDesktopVideoGlassHeartbeatStaleMs) const noexcept {
        return IsDesktopVideoGlassHeartbeatFresh(ConsumerHeartbeatMs(), now_ms, stale_ms);
    }

private:
    template <class Fn>
    void WriteLocked(Fn&& fn) noexcept {
        const uint32_t s = meta_->seq.load(std::memory_order_relaxed);
        const uint32_t odd = (s & 1u) ? s : (s + 1u);
        meta_->seq.store(odd, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_release);
        fn();
        meta_->seq.store(odd + 1u, std::memory_order_release);
    }

    HANDLE mapping_ = nullptr;
    DesktopVideoGlassMeta* meta_ = nullptr;
};

class DesktopVideoGlassReader {
public:
    DesktopVideoGlassReader() = default;
    ~DesktopVideoGlassReader() noexcept { Close(); }
    DesktopVideoGlassReader(const DesktopVideoGlassReader&) = delete;
    DesktopVideoGlassReader& operator=(const DesktopVideoGlassReader&) = delete;

    bool Open(const wchar_t* meta_name = kDesktopVideoGlassMetaName) noexcept {
        if (meta_) return true;
        const wchar_t* name = (meta_name && meta_name[0]) ? meta_name : kDesktopVideoGlassMetaName;
        HANDLE h = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name);
        if (!h) return false;
        void* view = MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(DesktopVideoGlassMeta));
        if (!view) {
            CloseHandle(h);
            return false;
        }
        mapping_ = h;
        meta_ = static_cast<DesktopVideoGlassMeta*>(view);
        return true;
    }

    void Close() noexcept {
        if (meta_) {
            UnmapViewOfFile(meta_);
            meta_ = nullptr;
        }
        if (mapping_) {
            CloseHandle(mapping_);
            mapping_ = nullptr;
        }
    }

    bool IsOpen() const noexcept { return meta_ != nullptr; }
    const DesktopVideoGlassMeta* Raw() const noexcept { return meta_; }

    void StampHeartbeat(uint64_t now_ms = GetTickCount64()) noexcept {
        if (meta_) meta_->consumer_heartbeat_ms.store(now_ms, std::memory_order_release);
    }

    bool Read(DesktopVideoGlassSnapshot& out) const noexcept {
        return ReadDesktopVideoGlassMeta(meta_, out);
    }

    uint64_t PeekFrameId() const noexcept {
        return meta_ ? meta_->frame_id.load(std::memory_order_acquire) : 0u;
    }

    bool IsActive() const noexcept {
        return meta_ &&
               meta_->magic.load(std::memory_order_relaxed) == kDesktopVideoGlassMagic &&
               meta_->version.load(std::memory_order_relaxed) == kDesktopVideoGlassVersion &&
               meta_->active.load(std::memory_order_acquire) != 0u;
    }

private:
    HANDLE mapping_ = nullptr;
    DesktopVideoGlassMeta* meta_ = nullptr;
};

} // namespace pulse::ipc
