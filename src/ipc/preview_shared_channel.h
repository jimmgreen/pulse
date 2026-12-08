#pragma once

// Persistent shared-memory transport + cooperative cancellation control block
// between a ThumbnailCache lane (client) and its owned Pulse.Preview.exe host.
// Reserves up to 64 MiB upfront and commits payload pages monotonically in
// 1 MiB chunks on demand so small sessions pay negligible commit cost while
// steady-state frames avoid CreateFileMappingW, MapViewOfFile, and pipe ACKs.

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <new>
#include <string>
#include <utility>

namespace pulse::ipc {

constexpr uint32_t kPreviewSharedMagic = 0x31535650; // PVS1
constexpr uint32_t kPreviewSharedVersion = 1;
constexpr size_t kPreviewSharedControlBytes = 64u * 1024u;
constexpr size_t kPreviewSharedMaxPayloadBytes = 64u * 1024u * 1024u;
constexpr size_t kPreviewSharedCommitGranularity = 1024u * 1024u;

struct PreviewSharedControl {
    uint32_t magic;
    uint32_t version;
    uint64_t capacity_bytes;
    std::atomic<uint32_t> cancel_request_id;
    std::atomic<uint32_t> payload_request_id;
    std::atomic<uint32_t> payload_bytes;
    uint32_t reserved;
};

static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "PreviewSharedControl atomics must be lock-free across processes");
static_assert(sizeof(PreviewSharedControl) <= kPreviewSharedControlBytes,
              "PreviewSharedControl must fit within the committed control page");

class PreviewSharedSlot {
public:
    PreviewSharedSlot() = default;
    ~PreviewSharedSlot() { Close(); }

    PreviewSharedSlot(const PreviewSharedSlot&) = delete;
    PreviewSharedSlot& operator=(const PreviewSharedSlot&) = delete;

    PreviewSharedSlot(PreviewSharedSlot&& other) noexcept
        : mapping_(std::exchange(other.mapping_, nullptr)),
          view_(std::exchange(other.view_, nullptr)),
          capacity_(std::exchange(other.capacity_, 0)),
          committed_payload_(std::exchange(other.committed_payload_, 0)) {}

    PreviewSharedSlot& operator=(PreviewSharedSlot&& other) noexcept {
        if (this != &other) {
            Close();
            mapping_ = std::exchange(other.mapping_, nullptr);
            view_ = std::exchange(other.view_, nullptr);
            capacity_ = std::exchange(other.capacity_, 0);
            committed_payload_ = std::exchange(other.committed_payload_, 0);
        }
        return *this;
    }

    bool Create(const std::wstring& name, SECURITY_ATTRIBUTES* sa) {
        Close();
        const size_t total = kPreviewSharedControlBytes + kPreviewSharedMaxPayloadBytes;
        const DWORD high = static_cast<DWORD>((static_cast<uint64_t>(total) >> 32) & 0xFFFFFFFFull);
        const DWORD low = static_cast<DWORD>(static_cast<uint64_t>(total) & 0xFFFFFFFFull);
        HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, sa, PAGE_READWRITE | SEC_RESERVE,
                                        high, low, name.c_str());
        if (!map) return false;
        void* view = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, total);
        if (!view || !VirtualAlloc(view, kPreviewSharedControlBytes, MEM_COMMIT, PAGE_READWRITE)) {
            if (view) UnmapViewOfFile(view);
            CloseHandle(map);
            return false;
        }
        auto* ctrl = new (view) PreviewSharedControl{};
        ctrl->magic = kPreviewSharedMagic;
        ctrl->version = kPreviewSharedVersion;
        ctrl->capacity_bytes = kPreviewSharedMaxPayloadBytes;
        ctrl->cancel_request_id.store(0, std::memory_order_relaxed);
        ctrl->payload_request_id.store(0, std::memory_order_relaxed);
        ctrl->payload_bytes.store(0, std::memory_order_relaxed);
        ctrl->reserved = 0;

        mapping_ = map;
        view_ = view;
        capacity_ = kPreviewSharedMaxPayloadBytes;
        committed_payload_ = 0;
        return true;
    }

    bool Open(const std::wstring& name) {
        Close();
        const size_t total = kPreviewSharedControlBytes + kPreviewSharedMaxPayloadBytes;
        HANDLE map = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name.c_str());
        if (!map) return false;
        void* view = MapViewOfFile(map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, total);
        if (!view || !VirtualAlloc(view, kPreviewSharedControlBytes, MEM_COMMIT, PAGE_READWRITE)) {
            if (view) UnmapViewOfFile(view);
            CloseHandle(map);
            return false;
        }
        const auto* ctrl = static_cast<const PreviewSharedControl*>(view);
        if (ctrl->magic != kPreviewSharedMagic ||
            ctrl->version != kPreviewSharedVersion ||
            ctrl->capacity_bytes != kPreviewSharedMaxPayloadBytes) {
            UnmapViewOfFile(view);
            CloseHandle(map);
            return false;
        }
        mapping_ = map;
        view_ = view;
        capacity_ = static_cast<size_t>(ctrl->capacity_bytes);
        committed_payload_ = 0;
        return true;
    }

    void Close() noexcept {
        if (view_) {
            UnmapViewOfFile(view_);
            view_ = nullptr;
        }
        if (mapping_) {
            CloseHandle(mapping_);
            mapping_ = nullptr;
        }
        capacity_ = 0;
        committed_payload_ = 0;
    }

    bool IsOpen() const noexcept { return view_ != nullptr; }
    size_t Capacity() const noexcept { return capacity_; }

    PreviewSharedControl* Control() noexcept {
        return static_cast<PreviewSharedControl*>(view_);
    }
    const PreviewSharedControl* Control() const noexcept {
        return static_cast<const PreviewSharedControl*>(view_);
    }

    uint8_t* Payload() noexcept {
        return view_ ? static_cast<uint8_t*>(view_) + kPreviewSharedControlBytes : nullptr;
    }
    const uint8_t* Payload() const noexcept {
        return view_ ? static_cast<const uint8_t*>(view_) + kPreviewSharedControlBytes : nullptr;
    }

    bool EnsureCommitted(size_t payload_bytes) noexcept {
        if (!view_ || payload_bytes > capacity_) return false;
        if (payload_bytes <= committed_payload_) return true;
        const size_t gran = kPreviewSharedCommitGranularity;
        const size_t rounded = ((payload_bytes + gran - 1u) / gran) * gran;
        const size_t target = (std::min)(capacity_, rounded);
        if (!VirtualAlloc(Payload() + committed_payload_, target - committed_payload_,
                          MEM_COMMIT, PAGE_READWRITE)) {
            return false;
        }
        committed_payload_ = target;
        return true;
    }

    void RequestCancel(uint32_t request_id) noexcept {
        if (auto* ctrl = Control()) {
            ctrl->cancel_request_id.store(request_id, std::memory_order_release);
        }
    }

    void ClearCancel() noexcept {
        if (auto* ctrl = Control()) {
            ctrl->cancel_request_id.store(0, std::memory_order_release);
        }
    }

    void PublishPayload(uint32_t request_id, uint32_t bytes) noexcept {
        if (auto* ctrl = Control()) {
            ctrl->payload_bytes.store(bytes, std::memory_order_relaxed);
            ctrl->payload_request_id.store(request_id, std::memory_order_release);
        }
    }

private:
    HANDLE mapping_ = nullptr;
    void* view_ = nullptr;
    size_t capacity_ = 0;
    size_t committed_payload_ = 0;
};

} // namespace pulse::ipc
