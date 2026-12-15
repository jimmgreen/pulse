#pragma once

#include "window_glass_sample_geometry.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <vector>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>

namespace pulse::ui::detail {

struct WallpaperWindow {
    HWND hwnd{};
    DWORD pid{};
    RECT bounds{};

    bool SameRenderer(const WallpaperWindow& other) const noexcept {
        return hwnd == other.hwnd && pid == other.pid;
    }

    bool StillAttached(HWND host) const noexcept {
        DWORD current = 0, affinity = WDA_NONE;
        return hwnd && GetWindowThreadProcessId(hwnd, &current) && current == pid &&
            GetAncestor(hwnd, GA_ROOT) == host && IsWindowVisible(hwnd) && !IsHungAppWindow(hwnd) &&
            (!GetWindowDisplayAffinity(host, &affinity) || affinity == WDA_NONE) &&
            (!GetWindowDisplayAffinity(hwnd, &affinity) || affinity == WDA_NONE);
    }
};

// Some shells reject WGC on WorkerW and Progman with E_INVALIDARG. Only ask
// the identified wallpaper child for its own pixels. PrintWindow can block in
// another process, so neither the caller nor shutdown waits on it.
class WallpaperCapture {
public:
    struct Frame {
        RECT rect{};
        std::unique_ptr<uint32_t[]> pixels;

        UINT Width() const noexcept { return static_cast<UINT>(rect.right - rect.left); }
        UINT Height() const noexcept { return static_cast<UINT>(rect.bottom - rect.top); }
    };

    void Cancel() noexcept {
        cancelled_.store(true, std::memory_order_release);
        if (stream_) SetEvent(stream_->wake);
    }

    static std::shared_ptr<WallpaperCapture> Start(HWND host, WallpaperWindow child, RECT region,
                                                   unsigned fps, std::function<void()> notify) {
        auto capture = std::make_shared<WallpaperCapture>();
        capture->region_ = region;
        capture->fps_ = fps;
        capture->notify_ = std::move(notify);

        // Each main window owns its own GPU resources. Only the CPU capture of
        // the same wallpaper renderer is shared, never a window's composited output.
        static std::mutex registry_mutex;
        static std::vector<std::weak_ptr<Stream>> streams;
        std::lock_guard lock(registry_mutex);
        std::erase_if(streams, [](const auto& s) { return s.expired(); });
        for (const auto& weak : streams) {
            auto stream = weak.lock();
            if (stream && stream->host == host && stream->child.SameRenderer(child) && stream->Attach(capture)) {
                capture->stream_ = std::move(stream);
                SetEvent(capture->stream_->wake);
                return capture;
            }
        }
        auto stream = std::make_shared<Stream>();
        if (!stream->wake) return {};
        stream->host = host;
        stream->child = child;
        stream->Attach(capture);
        capture->stream_ = stream;
        streams.push_back(stream);
        auto task = std::make_unique<std::shared_ptr<Stream>>(stream);
        if (!TrySubmitThreadpoolCallback(&Stream::RunCallback, task.get(), nullptr)) return {};
        task.release();
        return capture;
    }

    bool Changed() noexcept { std::lock_guard lock(mutex_); return changed_; }
    bool Pending() noexcept { std::lock_guard lock(mutex_); return pending_ && GetTickCount64() < settle_until_; }

    // Written and read only by the consuming glass thread. The producer
    // may immediately reuse the CPU crop after the upload completes.
    GlassSampleGrid uploaded_grid{};

    template<class Upload>
    bool Consume(const RECT& region, unsigned fps, Upload upload) noexcept {
        {
            std::lock_guard lock(mutex_);
            if (!EqualRect(&region_, &region) || fps != fps_) {
                region_ = region;
                fps_ = fps;
                SetEvent(stream_->wake);
            }
            if (!changed_) return false;
        }
        // Only the owning render thread consumes this crop. While changed_ is
        // set the producer skips it, so a GPU upload cannot stall other windows.
        if (!upload(frame_)) return false;
        std::lock_guard lock(mutex_);
        changed_ = false;
        if (std::exchange(waiting_, false)) SetEvent(stream_->wake);
        return true;
    }

private:
    struct Canvas {
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP dib{};
        void* bits{};
        LONG width{}, height{};
        ULONGLONG oversized_since{};

        ~Canvas() {
            if (dc) DeleteDC(dc);
            if (dib) DeleteObject(dib);
        }

        bool EnsureSize(LONG w, LONG h, const RECT& bounds) noexcept {
            // PrintWindow can ignore the DC viewport on GPU swap chains. Keep one
            // scratch DIB reaching the crop's bottom-right corner and crop explicitly.
            constexpr int64_t kMaxPixels = 4096LL * 4096;
            if (!dc || w <= 0 || h <= 0 || int64_t(w) * h > kMaxPixels) return false;
            if (dib && width >= w && height >= h) {
                if (int64_t(width) * height <= 2LL * w * h) { oversized_since = 0; return true; }
                const auto now = GetTickCount64();
                if (!oversized_since) oversized_since = now;
                if (now - oversized_since < 1500u) return true;
            }
            oversized_since = 0;
            // Allocate the first crop exactly. During a drag keep a little
            // headroom so every new right/bottom edge needn't replace the DIB.
            if (dib && (w > width || h > height)) {
                const LONG rw = std::min(bounds.right - bounds.left, (w + 127L) & ~127L);
                const LONG rh = std::min(bounds.bottom - bounds.top, (h + 63L) & ~63L);
                if (int64_t(rw) * rh <= std::min(kMaxPixels, 2LL * w * h)) { w = rw; h = rh; }
            }
            if (dib) DeleteObject(dib);
            width = w; height = h;
            BITMAPINFO info{};
            info.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
            dib = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
            return dib != nullptr;
        }

        bool Grab(HWND hwnd, const RECT& bounds, const RECT& region) noexcept {
            RECT crop{};
            if (!IntersectRect(&crop, &region, &bounds) ||
                !EnsureSize(crop.right - bounds.left, crop.bottom - bounds.top, bounds)) return false;
            const auto old = SelectObject(dc, dib);
            if (!old) return false;
            const bool ok = PrintWindow(hwnd, dc, PW_RENDERFULLCONTENT) != FALSE;
            GdiFlush();
            SelectObject(dc, old);
            return ok;
        }

        bool Copy(const RECT& bounds, const RECT& region, Frame& frame) const {
            RECT crop{};
            if (!IntersectRect(&crop, &region, &bounds) || crop.right - bounds.left > width ||
                crop.bottom - bounds.top > height) return false;
            const auto* src = static_cast<const uint32_t*>(bits) + size_t(crop.top - bounds.top) * width +
                              (crop.left - bounds.left);
            const UINT w = static_cast<UINT>(crop.right - crop.left), h = static_cast<UINT>(crop.bottom - crop.top);
            const size_t row_bytes = size_t(w) * sizeof(uint32_t);
            if (!frame.pixels) {
                // Some GPU surfaces acknowledge the request but only return black.
                bool nonblack = false;
                for (UINT y = 0; y < h && !nonblack; ++y) {
                    const auto* row = src + size_t(y) * width;
                    nonblack = std::any_of(row, row + w, [](uint32_t v) { return (v & 0xffffffu) != 0; });
                }
                if (!nonblack) return false;
            }
            if (frame.Width() != w || frame.Height() != h) {
                frame.pixels = std::make_unique_for_overwrite<uint32_t[]>(size_t(w) * h);
            }
            UINT y = 0;
            if (EqualRect(&crop, &frame.rect)) {
                for (; y < h && !std::memcmp(frame.pixels.get() + size_t(y) * w, src + size_t(y) * width, row_bytes); ++y) {}
                if (y == h) return false;
            }
            for (; y < h; ++y)
                std::memcpy(frame.pixels.get() + size_t(y) * w, src + size_t(y) * width, row_bytes);
            frame.rect = crop;
            return true;
        }
    };

    struct Stream {
        HWND host{};
        WallpaperWindow child{};
        HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        std::mutex mutex;
        bool retired = false;
        std::vector<std::weak_ptr<WallpaperCapture>> clients;

        ~Stream() { if (wake) CloseHandle(wake); }

        bool Attach(const std::shared_ptr<WallpaperCapture>& client) {
            std::lock_guard lock(mutex);
            if (retired) return false;
            clients.push_back(client);
            return true;
        }

        static void CALLBACK RunCallback(PTP_CALLBACK_INSTANCE instance, void* context) noexcept {
            std::unique_ptr<std::shared_ptr<Stream>> stream(static_cast<std::shared_ptr<Stream>*>(context));
            CallbackMayRunLong(instance);
            try { (*stream)->Run(); }
            catch (...) {
                std::lock_guard lock((*stream)->mutex);
                (*stream)->retired = true;
            }
        }

        struct Request {
            std::shared_ptr<WallpaperCapture> client;
            RECT region;
        };

        void Run() {
            using Clock = std::chrono::steady_clock;
            Canvas canvas;
            std::vector<Request> batch;
            unsigned unchanged = 0;
            DWORD delay = 0;
            for (;;) {
                batch.clear();
                if (WaitForSingleObject(wake, delay) == WAIT_OBJECT_0) unchanged = 0;
                const auto started = Clock::now();
                RECT area{};
                unsigned rate = 1;
                DWORD next_due = 1000;
                {
                    std::lock_guard lock(mutex);
                    std::erase_if(clients, [&](const auto& weak) {
                        auto client = weak.lock();
                        if (!client || client->cancelled_.load(std::memory_order_acquire)) return true;
                        std::lock_guard client_lock(client->mutex_);
                        if (client->changed_) {
                            client->waiting_ = true;
                            return false;
                        }
                        const auto fps = std::clamp(client->fps_, 1u, 24u);
                        rate = std::max(rate, fps);
                        if (started < client->next_) {
                            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(client->next_ - started);
                            next_due = std::min(next_due, static_cast<DWORD>(remaining.count()));
                            return false;
                        }
                        UnionRect(&area, &area, &client->region_);
                        batch.push_back({client, client->region_});
                        client->next_ = started + std::chrono::milliseconds(1000 / fps);
                        return false;
                    });
                    if (clients.empty()) { retired = true; return; }
                }
                if (batch.empty()) { delay = next_due; continue; }

                RECT bounds{};
                const bool valid = child.StillAttached(host) && GetWindowRect(child.hwnd, &bounds);
                const bool grabbed = valid && canvas.Grab(child.hwnd, bounds, area);
                bool any_changed = false;
                for (auto& request : batch) {
                    auto& client = *request.client;
                    if (client.cancelled_.load(std::memory_order_acquire)) continue;
                    // PrintWindow may have taken longer than a move event.
                    // Reuse its result for the newest crop if it still fits.
                    {
                        std::lock_guard lock(client.mutex_);
                        request.region = client.region_;
                    }
                    // On very wide virtual desktops a union may exceed the DIB budget.
                    // Individual crops that still fit should continue to update.
                    const bool ready = grabbed || (valid && batch.size() > 1 &&
                        int64_t(area.right - bounds.left) * (area.bottom - bounds.top) > 4096LL * 4096 &&
                        canvas.Grab(child.hwnd, bounds, request.region));
                    bool changed = ready && canvas.Copy(bounds, request.region, client.frame_);
                    {
                        std::lock_guard lock(client.mutex_);
                        client.pending_ = false;
                        if (changed && !EqualRect(&request.region, &client.region_)) {
                            client.frame_.rect = {};
                            changed = false;
                        }
                        client.changed_ = changed;
                    }
                    if (changed && !client.cancelled_.load(std::memory_order_acquire)) {
                        client.notify_();
                        any_changed = true;
                    }
                }
                unchanged = any_changed ? 0u : std::min(unchanged + 1, 8u);
                const auto period = std::max((1000u + rate - 1) / rate, unchanged >= 8 ? 220u : (unchanged >= 3 ? 90u : 0u));
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
                delay = elapsed < period ? period - static_cast<DWORD>(elapsed) : 4u;
            }
        }
    };

    std::shared_ptr<Stream> stream_;
    std::function<void()> notify_;
    std::atomic<bool> cancelled_{false};
    std::chrono::steady_clock::time_point next_{};
    const ULONGLONG settle_until_ = GetTickCount64() + 500;
    std::mutex mutex_;
    Frame frame_;
    RECT region_{};
    unsigned fps_{};
    bool pending_ = true, changed_ = false, waiting_ = false;
};

} // namespace pulse::ui::detail
