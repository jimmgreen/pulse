// Lossless cold storage shared by Dock and Stage window pictures.
#pragma once

#include "host/render/pixel_compression.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

namespace pulse::desktop::render {

class WindowSnapshotPixels {
public:
    static constexpr size_t kMinPixels = 16384;

    WindowSnapshotPixels() = default;
    explicit WindowSnapshotPixels(std::vector<uint32_t>&& pixels)
        : storage_(std::make_shared<Storage>()) {
        storage_->count = pixels.size();
        storage_->pixels = std::move(pixels);
    }

    size_t Size() const noexcept { return storage_ ? storage_->count : 0; }
    bool Packing() const noexcept { return storage_ && storage_->packing.load(); }

    // Only the host submits work. No HWND, session or cache slot outlives a
    // replacement just because a thread-pool callback has been queued.
    bool CompactAsync() {
        if (Size() < kMinPixels || storage_->submitted) return false;
        auto* job = new (std::nothrow) std::weak_ptr<Storage>(storage_);
        if (!job) return false;
        storage_->packing.store(true);
        if (!TrySubmitThreadpoolCallback(Compact, job, nullptr)) {
            storage_->packing.store(false);
            delete job;
            return false;
        }
        storage_->submitted = true;
        return true;
    }

    size_t Bytes() const {
        if (!storage_) return 0;
        std::lock_guard lock(storage_->mu);
        return storage_->pixels.capacity() * sizeof(uint32_t) + storage_->packed_size;
    }

    bool CopyTo(std::vector<uint32_t>& pixels) const {
        if (!Size()) return false;
        std::unique_lock lock(storage_->mu);
        if (!storage_->pixels.empty()) {
            pixels = storage_->pixels;
            return true;
        }
        // A published buffer is immutable. Decode without holding the mutex.
        lock.unlock();
        pixels.resize(storage_->count);
        const auto* src = storage_->packed.get();
        if (storage_->bgr24) {
            // One unaligned load per BGR triplet. The next pixel's blue is
            // overwritten by alpha. The last pixel has only three bytes left.
            for (size_t i = 0; i + 1 < pixels.size(); ++i, src += 3) {
                uint32_t bgr;
                std::memcpy(&bgr, src, sizeof(bgr));
                pixels[i] = bgr | 0xff000000u;
            }
            pixels.back() = 0xff000000u | src[0] | (src[1] << 8) | (src[2] << 16);
            return true;
        }
        return DecompressPixels(storage_->packed.get(), storage_->packed_size,
                                pixels.data(), pixels.size() * sizeof(uint32_t));
    }

private:
    struct Storage {
        std::mutex mu;
        std::vector<uint32_t> pixels;
        std::unique_ptr<BYTE[]> packed;
        size_t count = 0;
        size_t packed_size = 0;
        bool bgr24 = false;
        bool submitted = false;
        std::atomic<bool> packing{false};
    };

    static void Pack(Storage& data) {
        // Opaque photos can always drop the redundant alpha byte, even if
        // XPRESS cannot find any repetitions. Never infer alpha from a sample.
        const bool opaque = std::all_of(data.pixels.begin(), data.pixels.end(),
                                        [](uint32_t p) { return (p >> 24) == 255; });
        const auto bytes = data.count * sizeof(uint32_t);
        const auto limit = opaque ? data.count * 3 : bytes - bytes / 8;
        auto buffer = std::make_unique_for_overwrite<BYTE[]>(limit);
        size_t written = 0;
        const auto error = CompressPixels(data.pixels.data(), bytes, buffer.get(), limit, written);
        const bool bgr24 = opaque && error == ERROR_INSUFFICIENT_BUFFER;
        if (bgr24) {
            BYTE* dst = buffer.get();
            for (const auto p : data.pixels) {
                *dst++ = static_cast<BYTE>(p);
                *dst++ = static_cast<BYTE>(p >> 8);
                *dst++ = static_cast<BYTE>(p >> 16);
            }
            written = limit;
        } else {
            if (error != ERROR_SUCCESS || !written || written > limit) return;
            auto exact = std::make_unique_for_overwrite<BYTE[]>(written);
            std::copy_n(buffer.get(), written, exact.get());
            buffer = std::move(exact);
        }

        std::vector<uint32_t> old;
        std::lock_guard lock(data.mu);
        data.bgr24 = bgr24;
        data.packed_size = written;
        data.packed = std::move(buffer);
        data.pixels.swap(old);
    }

    static void CALLBACK Compact(PTP_CALLBACK_INSTANCE, void* context) noexcept {
        std::unique_ptr<std::weak_ptr<Storage>> job(static_cast<std::weak_ptr<Storage>*>(context));
        if (auto data = job->lock()) {
            try { Pack(*data); } catch (...) { /* Keep the original frame on allocation failure. */ }
            data->packing.store(false);
        }
    }

    std::shared_ptr<Storage> storage_;
};

}  // namespace pulse::desktop::render
