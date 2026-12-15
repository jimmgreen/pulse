#pragma once
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>

struct ID3D11Device;
struct ID2D1DeviceContext;
struct ID2D1Bitmap1;

namespace pulse::ui {
namespace detail {

// QPC-microsecond frame-pacing gate shared by WGC FrameArrived and PumpWgcFrame (Dekker-safe).
struct UnderlayPacingGate {
    static constexpr unsigned NormalizeRate(unsigned hz) noexcept { return hz < 1 ? 1 : hz > 1000 ? 1000 : hz; }
    static constexpr int64_t PeriodUs(unsigned hz) noexcept { return 1000000LL / NormalizeRate(hz); }
    static constexpr int64_t IntervalUs(unsigned hz) noexcept {
        const int64_t p = PeriodUs(hz), h = p * 4 / 25;
        return p - (h < 3333 ? h : 3333);
    }
    static constexpr int64_t WgcMinUpdateIntervalUs(unsigned hz) noexcept {
        const int64_t lead = PeriodUs(hz) / 24;
        return IntervalUs(hz) - (lead < 500 ? lead : 500);
    }

    enum class ArriveAction { PostNow, DeferTimer, AlreadyPosted };
    struct ArriveResult { ArriveAction action = ArriveAction::AlreadyPosted; int64_t defer_delay_us = 0; };

    std::atomic<bool> posted{false}, deferred_frame{false};
    std::atomic<int64_t> last_post_us{0};
    std::atomic<uint64_t> generation{0};
    std::atomic<unsigned> fps{60};

    void ClearPosted() noexcept { posted.store(false, std::memory_order_seq_cst); }
    void OnPostFailed() noexcept { ClearPosted(); }

    ArriveResult OnFrameArrived(int64_t now_us, bool force) noexcept {
        generation.fetch_add(1, std::memory_order_release);
        return RequestWake(now_us, force);
    }

    ArriveResult RequestWake(int64_t now_us, bool force) noexcept {
        const int64_t iv = IntervalUs(fps.load(std::memory_order_relaxed));
        int64_t prev = last_post_us.load(std::memory_order_relaxed);
        auto too_soon = [&](int64_t base) noexcept { return base != 0 && now_us >= base && (now_us - base) < iv; };
        if (!force && too_soon(prev)) {
            deferred_frame.store(true, std::memory_order_release);
            return {ArriveAction::DeferTimer, iv - (now_us - prev)};
        }
        if (force) {
            last_post_us.store(now_us, std::memory_order_release);
        } else if (!last_post_us.compare_exchange_strong(prev, now_us, std::memory_order_acq_rel)) {
            if (too_soon(prev)) {
                deferred_frame.store(true, std::memory_order_release);
                return {ArriveAction::DeferTimer, iv - (now_us - prev)};
            }
            last_post_us.store(now_us, std::memory_order_release);
        }
        deferred_frame.store(false, std::memory_order_release);
        return {!posted.exchange(true, std::memory_order_seq_cst) ? ArriveAction::PostNow : ArriveAction::AlreadyPosted, 0};
    }

    template <class PendingFn>
    bool BeginConsumeWith(int64_t now_us, bool has_frame, int64_t last_copy_us,
                          PendingFn&& has_pending_fn, int64_t& out_defer_us) noexcept {
        out_defer_us = 0;
        ClearPosted();
        const bool pending = static_cast<bool>(has_pending_fn());
        const int64_t iv = IntervalUs(fps.load(std::memory_order_relaxed));
        const int64_t min_us = iv - (iv / 7 < 2000 ? iv / 7 : 2000);
        if (has_frame && last_copy_us != 0 && now_us >= last_copy_us && (now_us - last_copy_us) < min_us) {
            if (pending) {
                deferred_frame.store(true, std::memory_order_release);
                out_defer_us = min_us - (now_us - last_copy_us);
            }
            return false;
        }
        return true;
    }

    bool BeginConsume(int64_t now_us, bool has_frame, int64_t last_copy_us,
                      bool has_pending_frame, int64_t& out_defer_us) noexcept {
        return BeginConsumeWith(now_us, has_frame, last_copy_us,
                                [has_pending_frame]() noexcept { return has_pending_frame; }, out_defer_us);
    }

    ArriveResult OnDeferredTimer(int64_t now_us) noexcept {
        if (!deferred_frame.exchange(false, std::memory_order_acq_rel)) return {ArriveAction::AlreadyPosted, 0};
        return RequestWake(now_us, false);
    }
};

// Computes monitor-mapped rectangle for Cover(0) / Fit(1) / Stretch(2) wallpaper or video source.
inline bool ComputeFittedRect(const RECT& monitor_rc, UINT src_w, UINT src_h, uint32_t fill_mode, RECT& out) noexcept {
    if (!src_w || !src_h || monitor_rc.right <= monitor_rc.left || monitor_rc.bottom <= monitor_rc.top) return false;
    if (fill_mode == 2u) { out = monitor_rc; return true; }
    const LONG mw = monitor_rc.right - monitor_rc.left, mh = monitor_rc.bottom - monitor_rc.top;
    const double sc = (fill_mode == 1u)
        ? (std::min)(double(mw) / double(src_w), double(mh) / double(src_h))
        : (std::max)(double(mw) / double(src_w), double(mh) / double(src_h));
    const LONG dw = (std::max)(1L, static_cast<LONG>(std::lround(double(src_w) * sc)));
    const LONG dh = (std::max)(1L, static_cast<LONG>(std::lround(double(src_h) * sc)));
    const LONG l = monitor_rc.left + (mw - dw) / 2, t = monitor_rc.top + (mh - dh) / 2;
    out = {l, t, l + dw, t + dh};
    return true;
}

struct VideoCropPlan {
    UINT sx = 0, sy = 0, cw = 0, ch = 0;
    RECT screen_rect{};
    RECT full_rect{};
    RECT clipped_owner{};
    bool need_alloc = false;
    bool valid = false;
};

// Plans a grow-only window-rect sub-region copy from a shared desktop video texture (e.g. 4K -> window rect)
// while preserving exact UV mapping and Cover/Fit/Stretch geometry across drags and resizes.
inline VideoCropPlan ComputeVideoSubregion(UINT shared_w, UINT shared_h, const RECT& monitor_rc, uint32_t fill_mode,
                                           const RECT& owner_screen, UINT cur_alloc_w, UINT cur_alloc_h,
                                           LONG margin_px = 64, UINT max_edge = 4096u) noexcept {
    VideoCropPlan plan{};
    if (!shared_w || !shared_h || shared_w > max_edge || shared_h > max_edge ||
        !ComputeFittedRect(monitor_rc, shared_w, shared_h, fill_mode, plan.full_rect))
        return plan;

    const LONG fw_i = plan.full_rect.right - plan.full_rect.left;
    const LONG fh_i = plan.full_rect.bottom - plan.full_rect.top;
    const double fw = double(fw_i), fh = double(fh_i);
    auto use_full = [&]() noexcept {
        plan.sx = 0; plan.sy = 0; plan.cw = shared_w; plan.ch = shared_h;
        plan.screen_rect = plan.full_rect;
        plan.need_alloc = (cur_alloc_w != shared_w || cur_alloc_h != shared_h);
        plan.valid = true;
        return plan;
    };

    if (!IntersectRect(&plan.clipped_owner, &owner_screen, &plan.full_rect) ||
        plan.clipped_owner.right <= plan.clipped_owner.left ||
        plan.clipped_owner.bottom <= plan.clipped_owner.top) {
        return use_full();
    }

    // Small or heavily upscaled sources already have tiny VRAM footprint; copy whole frame for zero texel quantization.
    if ((shared_w <= 640u && shared_h <= 480u) ||
        shared_w * 2u < static_cast<UINT>(fw_i) || shared_h * 2u < static_cast<UINT>(fh_i)) {
        return use_full();
    }

    const bool exact_1to1 = (shared_w == static_cast<UINT>(fw_i) && shared_h == static_cast<UINT>(fh_i));
    auto to_lo = [](LONG v, LONG base, double span, UINT dim) noexcept -> UINT {
        const double t = std::floor(double(v - base) * double(dim) / span);
        return static_cast<UINT>(std::clamp(static_cast<LONG>(t), 0L, static_cast<LONG>(dim - 1u)));
    };
    auto to_hi = [](LONG v, LONG base, double span, UINT dim, UINT lo) noexcept -> UINT {
        const double t = std::ceil(double(v - base) * double(dim) / span);
        return static_cast<UINT>(std::clamp(static_cast<LONG>(t), static_cast<LONG>(lo + 1u), static_cast<LONG>(dim)));
    };

    UINT req_sx = to_lo(plan.clipped_owner.left, plan.full_rect.left, fw, shared_w);
    UINT req_sy = to_lo(plan.clipped_owner.top, plan.full_rect.top, fh, shared_h);
    UINT req_ex = to_hi(plan.clipped_owner.right, plan.full_rect.left, fw, shared_w, req_sx);
    UINT req_ey = to_hi(plan.clipped_owner.bottom, plan.full_rect.top, fh, shared_h, req_sy);
    if (!exact_1to1) {
        if (req_sx > 0) --req_sx;
        if (req_sy > 0) --req_sy;
        if (req_ex < shared_w) ++req_ex;
        if (req_ey < shared_h) ++req_ey;
    }
    const UINT req_w = req_ex - req_sx, req_h = req_ey - req_sy;

    const RECT want{
        (std::max)(plan.full_rect.left, plan.clipped_owner.left - margin_px),
        (std::max)(plan.full_rect.top, plan.clipped_owner.top - margin_px),
        (std::min)(plan.full_rect.right, plan.clipped_owner.right + margin_px),
        (std::min)(plan.full_rect.bottom, plan.clipped_owner.bottom + margin_px)};
    const UINT des_sx = to_lo(want.left, plan.full_rect.left, fw, shared_w);
    const UINT des_sy = to_lo(want.top, plan.full_rect.top, fh, shared_h);
    const UINT des_ex = to_hi(want.right, plan.full_rect.left, fw, shared_w, des_sx);
    const UINT des_ey = to_hi(want.bottom, plan.full_rect.top, fh, shared_h, des_sy);
    const UINT des_w = (std::max)(req_w, des_ex - des_sx);
    const UINT des_h = (std::max)(req_h, des_ey - des_sy);

    UINT cw = 0, ch = 0;
    if (cur_alloc_w >= req_w && cur_alloc_h >= req_h && cur_alloc_w <= shared_w && cur_alloc_h <= shared_h) {
        cw = cur_alloc_w; ch = cur_alloc_h;
        plan.need_alloc = false;
    } else {
        cw = (std::min)(shared_w, (std::max)(des_w, (std::min)(cur_alloc_w, shared_w)));
        ch = (std::min)(shared_h, (std::max)(des_h, (std::min)(cur_alloc_h, shared_h)));
        if (static_cast<uint64_t>(cw) * ch * 4u >= static_cast<uint64_t>(shared_w) * shared_h * 3u) {
            return use_full();
        }
        plan.need_alloc = (cur_alloc_w != cw || cur_alloc_h != ch);
    }

    const LONG min_sx = (std::max)(0L, static_cast<LONG>(req_ex) - static_cast<LONG>(cw));
    const LONG max_sx = (std::min)(static_cast<LONG>(shared_w - cw), static_cast<LONG>(req_sx));
    const double mid_x = (double(plan.clipped_owner.left + plan.clipped_owner.right) * 0.5 - double(plan.full_rect.left)) * double(shared_w) / fw;
    plan.sx = static_cast<UINT>(std::clamp(static_cast<LONG>(std::lround(mid_x - double(cw) * 0.5)), min_sx, max_sx));

    const LONG min_sy = (std::max)(0L, static_cast<LONG>(req_ey) - static_cast<LONG>(ch));
    const LONG max_sy = (std::min)(static_cast<LONG>(shared_h - ch), static_cast<LONG>(req_sy));
    const double mid_y = (double(plan.clipped_owner.top + plan.clipped_owner.bottom) * 0.5 - double(plan.full_rect.top)) * double(shared_h) / fh;
    plan.sy = static_cast<UINT>(std::clamp(static_cast<LONG>(std::lround(mid_y - double(ch) * 0.5)), min_sy, max_sy));

    plan.cw = cw; plan.ch = ch;
    if (exact_1to1) {
        plan.screen_rect = {
            plan.full_rect.left + static_cast<LONG>(plan.sx),
            plan.full_rect.top + static_cast<LONG>(plan.sy),
            plan.full_rect.left + static_cast<LONG>(plan.sx + cw),
            plan.full_rect.top + static_cast<LONG>(plan.sy + ch)};
    } else {
        plan.screen_rect = {
            plan.full_rect.left + static_cast<LONG>(std::lround(double(plan.sx) * fw / double(shared_w))),
            plan.full_rect.top + static_cast<LONG>(std::lround(double(plan.sy) * fh / double(shared_h))),
            plan.full_rect.left + static_cast<LONG>(std::lround(double(plan.sx + cw) * fw / double(shared_w))),
            plan.full_rect.top + static_cast<LONG>(std::lround(double(plan.sy + ch) * fh / double(shared_h)))};
        if (plan.screen_rect.right <= plan.screen_rect.left) plan.screen_rect.right = plan.screen_rect.left + 1;
        if (plan.screen_rect.bottom <= plan.screen_rect.top) plan.screen_rect.bottom = plan.screen_rect.top + 1;
    }
    plan.valid = true;
    return plan;
}

} // namespace detail

// Build eligibility helpers for Windows 10+ native Liquid Glass underlay.
// UnderlaySupportedOnBuild: all Windows 10+ builds (10240+) can render wallpaper/video glass.
// BorderlessWgcEligible: WGC window capture requires Win10 21H1+ (19043+) with IsBorderRequired
// so older Win10 builds never display the yellow system capture border.
constexpr bool UnderlaySupportedOnBuild(unsigned build) noexcept { return build >= 10240u; }
constexpr bool BorderlessWgcEligible(unsigned build, bool wgc_supported, bool has_is_border_required) noexcept {
    return build >= 19043u && wgc_supported && has_is_border_required;
}
bool BorderlessWindowCaptureSupported() noexcept;

// Resolves active desktop wallpaper path: prefers Pulse Desktop Organizer's active video
// wallpaper poster frame when PulseDesktopSurfaceWindow is visible, else SPI_GETDESKWALLPAPER.
std::wstring ResolveDesktopWallpaperPath() noexcept;

namespace detail {
struct UnderlayWakeTarget;

// Keep captured windows even if another candidate cannot provide a frame.
// Still wait for a live first frame when candidates exist; the caller can
// keep its startup bridge until a meaningful source becomes available.
constexpr bool CanPublishUnderlay(size_t targets, unsigned ready_mask,
                                  bool wallpaper_ready) noexcept {
    return ready_mask != 0 || (targets == 0 && wallpaper_ready);
}
constexpr bool UseOpaqueCoverageWithoutBase(bool opaque_covered, unsigned ready_mask,
                                           size_t targets) noexcept {
    return opaque_covered && targets != 0 && ready_mask == ((1u << targets) - 1u);
}
} // namespace detail

enum class UnderlaySelfPolicy : uint8_t {
    Block,
    IgnoreSelfPid,
    CaptureOtherSelfWindows
};

// Supplies live desktop underlay (async WIC wallpaper base + Z-order WGC windows, with
// zero-composite fast paths). Returns nullptr only when genuinely uncapturable or pending.
class WindowUnderlaySource {
public:
    WindowUnderlaySource();
    ~WindowUnderlaySource();
    void SetWakeEvent(HANDLE event) noexcept;
    ID2D1Bitmap1* Update(HWND owner, ID3D11Device* gpu, ID2D1DeviceContext* dc, UINT frame_msg,
                         unsigned fps, bool visible_active, RECT& screen_rect,
                         const RECT* override_window_rect,
                         UnderlaySelfPolicy self_policy) noexcept;
    ID2D1Bitmap1* Update(HWND owner, ID3D11Device* gpu, ID2D1DeviceContext* dc, UINT frame_msg,
                         unsigned fps, bool visible_active, RECT& screen_rect,
                         const RECT* override_window_rect = nullptr,
                         bool ignore_self_windows = false) noexcept;
    uint64_t FrameGeneration() const noexcept;
    // Only a full, single wallpaper crop has a matching CPU grid.
    bool CopyWallpaperGrid(ID2D1Bitmap1* shown, const RECT& client, uint32_t* out, size_t count) const noexcept;
    bool WallpaperLoaded() const noexcept;
    // True only while an active capture source (WGC slot or async wallpaper job) is still
    // warming up its very first frame; false once ready, inactive, or uncapturable.
    bool HasPendingFirstFrame() const noexcept;
    void TrimOversizedBuffers() noexcept;
    bool PollChanged(HWND owner, const RECT* override_window_rect = nullptr) noexcept;
    void Reset() noexcept;
private:
    struct Impl;
    std::shared_ptr<detail::UnderlayWakeTarget> wake_target_;
    std::unique_ptr<Impl> impl_;
};

} // namespace pulse::ui
