#pragma once

#include <windows.h>
#include <algorithm>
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

    ~WallpaperCapture() { if (stop_) CloseHandle(stop_); }
    void Cancel() noexcept { SetEvent(stop_); }

    template<class Notify>
    static std::shared_ptr<WallpaperCapture> Start(HWND host, WallpaperWindow child, RECT region,
                                                   unsigned fps, Notify notify) {
        auto capture = std::make_shared<WallpaperCapture>();
        if (!capture->stop_) return {};
        capture->region_ = region;
        capture->fps_ = fps;
        auto run = [capture, host, child, notify = std::move(notify)]() noexcept {
            capture->Run(host, child, notify);
        };
        using Task = decltype(run);
        auto task = std::make_unique<Task>(std::move(run));
        if (!TrySubmitThreadpoolCallback([](PTP_CALLBACK_INSTANCE instance, void* ctx) noexcept {
                std::unique_ptr<Task> work(static_cast<Task*>(ctx));
                CallbackMayRunLong(instance);
                (*work)();
            }, task.get(), nullptr)) return {};
        task.release();
        return capture;
    }

    bool Changed() noexcept { std::lock_guard lock(mutex_); return changed_; }
    bool Pending() noexcept { std::lock_guard lock(mutex_); return pending_ && GetTickCount64() < settle_until_; }

    template<class Upload>
    bool Consume(const RECT& region, unsigned fps, Upload upload) noexcept {
        std::lock_guard lock(mutex_);
        region_ = region;
        fps_ = fps;
        if (!changed_) return false;
        if (!upload(frame_)) return false;
        changed_ = false;
        return true;
    }

private:
    struct Canvas {
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP dib{};
        void* bits{};
        LONG width{}, height{};

        ~Canvas() {
            if (dc) DeleteDC(dc);
            if (dib) DeleteObject(dib);
        }

        bool EnsureSize(LONG w, LONG h) noexcept {
            // PrintWindow can ignore the DC viewport on GPU swap chains. Keep one
            // scratch DIB reaching the crop's bottom-right corner and crop explicitly.
            constexpr int64_t kMaxPixels = 4096LL * 4096;
            if (!dc || w <= 0 || h <= 0 || int64_t(w) * h > kMaxPixels) return false;
            if (dib && width >= w && height >= h && int64_t(width) * height <= 2LL * w * h) return true;
            if (dib) DeleteObject(dib);
            width = w; height = h;
            BITMAPINFO info{};
            info.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
            dib = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
            return dib != nullptr;
        }

        bool Read(const WallpaperWindow& child, const RECT& region, Frame& frame) {
            RECT bounds{}, crop{};
            if (!GetWindowRect(child.hwnd, &bounds) || !IntersectRect(&crop, &region, &bounds) ||
                !EnsureSize(crop.right - bounds.left, crop.bottom - bounds.top)) return false;
            const auto old = SelectObject(dc, dib);
            if (!old) return false;
            const bool ok = PrintWindow(child.hwnd, dc, PW_RENDERFULLCONTENT) != FALSE;
            GdiFlush();
            SelectObject(dc, old);
            if (!ok) return false;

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

    template<class Notify>
    void Run(HWND host, const WallpaperWindow& child, const Notify& notify) noexcept {
        Canvas canvas;
        unsigned unchanged = 0;
        DWORD delay = 0;
        while (WaitForSingleObject(stop_, delay) == WAIT_TIMEOUT) {
            RECT region{};
            unsigned rate = 0;
            {
                std::lock_guard lock(mutex_);
                // A single crop is shared with the uploader. Never overwrite a
                // pending frame or collect a queue of frames behind a busy UI.
                if (changed_) { delay = 16; continue; }
                region = region_;
                rate = std::clamp(fps_, 1u, 24u);
            }
            const auto started = GetTickCount64();
            bool changed = false;
            try {
                changed = child.StillAttached(host) && canvas.Read(child, region, frame_);
            } catch (...) { break; }
            if (WaitForSingleObject(stop_, 0) != WAIT_TIMEOUT) break;
            {
                std::lock_guard lock(mutex_);
                pending_ = false;
                if (changed && !EqualRect(&region, &region_)) {
                    frame_.rect = {};
                    changed = false;
                }
                changed_ = changed;
            }
            if (changed) notify();
            unchanged = changed ? 0u : (std::min)(unchanged + 1, 8u);
            const DWORD period = (std::max)((1000u + rate - 1) / rate, unchanged >= 8 ? 220u : (unchanged >= 3 ? 90u : 0u));
            const ULONGLONG elapsed = GetTickCount64() - started;
            delay = elapsed < period ? period - static_cast<DWORD>(elapsed) : 10u;
        }
        std::lock_guard lock(mutex_);
        pending_ = false;
    }

    HANDLE stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    const ULONGLONG settle_until_ = GetTickCount64() + 500;
    std::mutex mutex_;
    Frame frame_;
    RECT region_{};
    unsigned fps_{};
    bool pending_ = true, changed_ = false;
};

} // namespace pulse::ui::detail
