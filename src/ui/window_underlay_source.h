#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <memory>
struct ID3D11Device;
struct ID2D1DeviceContext;
struct ID2D1Bitmap1;

namespace pulse::ui {

namespace detail {

// QPC-microsecond frame-pacing state machine shared by WindowUnderlaySource's
// WGC FrameArrived callback and PumpWgcFrame consumer:
//   - 2ms VSync headroom (60Hz -> 14000us, 30Hz -> 30000us), zero GetTickCount64 quantization
//   - Clears `posted` BEFORE any consumer pacing check (eliminates 250ms posted deadlock)
//   - Tracks `deferred_frame` so throttled tail frames wake at the next QPC beat
struct UnderlayPacingGate {
    static constexpr int64_t IntervalUs(unsigned fps) noexcept {
        return (fps >= 60u) ? 14000LL : 30000LL;
    }
    static constexpr int64_t WgcMinUpdateIntervalUs(unsigned fps) noexcept {
        return (fps >= 60u) ? 13500LL : 29500LL;
    }

    enum class ArriveAction {
        PostNow,
        DeferTimer,
        AlreadyPosted,
    };

    struct ArriveResult {
        ArriveAction action = ArriveAction::AlreadyPosted;
        int64_t defer_delay_us = 0;
    };

    std::atomic<bool> posted{false};
    std::atomic<bool> deferred_frame{false};
    std::atomic<int64_t> last_post_us{0};
    std::atomic<uint64_t> generation{0};
    std::atomic<unsigned> fps{60};

    ArriveResult OnFrameArrived(int64_t now_us, bool force) noexcept {
        generation.fetch_add(1, std::memory_order_release);
        return RequestWake(now_us, force);
    }

    ArriveResult RequestWake(int64_t now_us, bool force) noexcept {
        const int64_t interval_us = IntervalUs(fps.load(std::memory_order_relaxed));
        int64_t prev_us = last_post_us.load(std::memory_order_relaxed);
        if (!force && prev_us != 0 && now_us >= prev_us && (now_us - prev_us) < interval_us) {
            deferred_frame.store(true, std::memory_order_release);
            return {ArriveAction::DeferTimer, interval_us - (now_us - prev_us)};
        }
        if (!force) {
            if (!last_post_us.compare_exchange_strong(prev_us, now_us, std::memory_order_acq_rel)) {
                if (now_us >= prev_us && (now_us - prev_us) < interval_us) {
                    deferred_frame.store(true, std::memory_order_release);
                    return {ArriveAction::DeferTimer, interval_us - (now_us - prev_us)};
                }
                last_post_us.store(now_us, std::memory_order_release);
            }
        } else {
            last_post_us.store(now_us, std::memory_order_release);
        }
        deferred_frame.store(false, std::memory_order_release);
        if (!posted.exchange(true, std::memory_order_acq_rel)) {
            return {ArriveAction::PostNow, 0};
        }
        return {ArriveAction::AlreadyPosted, 0};
    }

    bool BeginConsume(int64_t now_us, bool has_frame, int64_t last_copy_us,
                      bool has_pending_frame, int64_t& out_defer_us) noexcept {
        out_defer_us = 0;
        posted.store(false, std::memory_order_release);
        const int64_t interval_us = IntervalUs(fps.load(std::memory_order_relaxed));
        const int64_t consume_min_us = interval_us - 2000LL;
        if (has_frame && last_copy_us != 0 && now_us >= last_copy_us &&
            (now_us - last_copy_us) < consume_min_us) {
            if (has_pending_frame) {
                deferred_frame.store(true, std::memory_order_release);
                out_defer_us = consume_min_us - (now_us - last_copy_us);
            }
            return false;
        }
        return true;
    }

    void OnPostFailed() noexcept {
        posted.store(false, std::memory_order_release);
    }

    ArriveResult OnDeferredTimer(int64_t now_us) noexcept {
        if (!deferred_frame.exchange(false, std::memory_order_acq_rel)) {
            return {ArriveAction::AlreadyPosted, 0};
        }
        return RequestWake(now_us, /*force=*/false);
    }
};

} // namespace detail

// Captures and composites the live desktop backdrop beneath Pulse (desktop wallpaper
// base + up to 3 visible overlapping windows in Z-order via WGC with PrintWindow
// fallback). Never uses WDA_EXCLUDEFROMCAPTURE so Pulse stays visible in screenshots.
class WindowUnderlaySource {
public:
    WindowUnderlaySource();
    ~WindowUnderlaySource();
    // Paint-thread only; a non-null borrowed bitmap corresponds to screen_rect.
    // On hidden/minimized/detached transitions call Reset, even if no paint is scheduled.
    ID2D1Bitmap1* Update(HWND owner, ID3D11Device*, ID2D1DeviceContext*, UINT frame_msg,
        unsigned fps, bool visible_active, RECT& screen_rect) noexcept;
    // Monotonically increasing generation incremented only when the underlay bitmap's
    // pixel contents or layout actually change (allows frost/luma passes to skip work
    // on UI-only repaints).
    uint64_t FrameGeneration() const noexcept;
    // Shrinks oversized grow-only GPU textures / composite targets after drag-resize.
    void TrimOversizedBuffers() noexcept;
    // Legacy compatibility helper backed by the 16x16 smoothed luma grid (never
    // resets on 1px window moves and tolerates partial screen overlap).
    bool LightInk(unsigned region, RECT screen, bool theme_dark, bool& mixed) noexcept;
    bool PollChanged(HWND owner) noexcept;
    void Reset() noexcept;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pulse::ui
