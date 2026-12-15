// dock_window_preview.cpp - see dock_window_preview.h. A minimised window shows its last frame, not just its icon.
#include "host/overlays/dock_window_preview.h"
#include "host/overlays/dock_preview_icons.h"
#include "host/overlays/dock_preview_queue.h"
#include "host/overlays/dock_trace.h"
#include "host/overlays/dock_window_picker.h"

#include <dwmapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <iterator>

namespace pulse::desktop::overlays {

namespace {

constexpr wchar_t kClassName[] = L"PulseDockWindowPreview";
constexpr UINT_PTR kTimerWatch = 1;
constexpr UINT_PTR kTimerDeliver = 2;
constexpr UINT kHoverReuseMs = 600;
constexpr size_t kMaxThumbnails = 12;
constexpr int kHitAll = -2;
// DWM window attributes by value, so older SDK headers build too (unknown ones fail harmlessly).
constexpr DWORD kDwmaUseDarkMode = 20;
constexpr DWORD kDwmaCornerPreference = 33;
constexpr DWORD kDwmaExcludedFromPeek = 12;
constexpr DWORD kDwmCornerRound = 2;
// A minimised window's DWM thumbnail smaller than this is the minimised caption stub, not a kept frame.
constexpr LONG kMinIconicFrameW = 200;
constexpr LONG kMinIconicFrameH = 120;

int Px(float v) { return static_cast<int>(std::lround(v)); }

BITMAPINFO PreviewBitmapInfo(int w, int h) {
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
    return info;
}

// A full first paint can contain several large snapshots. Share only the
// resize work with one pool thread. Both lanes claim distinct cards and use
// their own memory DCs. Neither the window nor its DC goes to the worker.
struct PreviewScaleBatch {
    std::vector<DockPreviewImage>& images;
    const std::vector<RECT>& targets;
    std::atomic<size_t> next{0};

    void Run() noexcept {
        std::vector<uint32_t> scratch;
        for (;;) {
            const size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= images.size()) return;
            if (!images[i].NeedsThumbnail(targets[i])) continue;
            try {
                images[i].PixelsFor(targets[i], scratch);
            } catch (const std::bad_alloc&) {
                return;  // The normal paint path can still use the source.
            }
        }
    }

    static void CALLBACK Resize(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) noexcept {
        static_cast<PreviewScaleBatch*>(context)->Run();
    }

    void Prepare() {
        if (images.size() < 3 || images.size() != targets.size()) return;
        size_t count = 0;
        for (size_t i = 0; i < images.size(); ++i)
            if (images[i].NeedsThumbnail(targets[i]) && ++count == 3) break;
        if (count < 3) return;
        PTP_WORK work = CreateThreadpoolWork(Resize, this, nullptr);
        if (!work) return;
        SubmitThreadpoolWork(work);
        Run();
        // Cancel unstarted work if the pool was busy. A running callback
        // finishes its last card before this stack frame goes away.
        WaitForThreadpoolWorkCallbacks(work, TRUE);
        CloseThreadpoolWork(work);
    }
};

} // namespace

bool DockPreviewImage::NeedsThumbnail(const RECT& thumb) const noexcept {
    const int w = thumb.right - thumb.left, h = thumb.bottom - thumb.top;
    return w > 4 && h > 4 && w < width && h < height && Valid();
}

// The preview retains only the exact, unclipped GDI thumbnail so
// subsequent hover and partial paints can reuse it with the same corner mask.
const uint32_t* DockPreviewImage::PixelsFor(const RECT& thumb, std::vector<uint32_t>& scratch) {
    if (!Valid()) return nullptr;
    if (bgra.empty() && !shared.CopyTo(scratch)) return nullptr;
    const uint32_t* source = bgra.empty() ? scratch.data() : bgra.data();
    if (!NeedsThumbnail(thumb)) return source;
    const int w = thumb.right - thumb.left, h = thumb.bottom - thumb.top;
    std::vector<uint32_t> scaled(static_cast<size_t>(w) * h);
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return source;
    void* bits = nullptr;
    const auto target = PreviewBitmapInfo(w, h);
    HBITMAP dib = CreateDIBSection(dc, &target, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (dib && bits) {
        if (HGDIOBJ previous = SelectObject(dc, dib)) {
            const auto input = PreviewBitmapInfo(width, height);
            ok = SetStretchBltMode(dc, HALFTONE) && SetBrushOrgEx(dc, 0, 0, nullptr) &&
                 StretchDIBits(dc, 0, 0, w, h, 0, 0, width, height, source, &input, DIB_RGB_COLORS, SRCCOPY) > 0 &&
                 GdiFlush();
            if (ok) std::copy_n(static_cast<const uint32_t*>(bits), scaled.size(), scaled.data());
            SelectObject(dc, previous);
        }
    }
    if (dib) DeleteObject(dib);
    DeleteDC(dc);
    if (!ok) return source;
    bgra.swap(scaled);
    width = w;
    height = h;
    shared = {};
    return bgra.data();
}

// ---------------------------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------------------------

RECT DockPreviewBox::Fit(SIZE source) const noexcept {
    const float aspect = source.cx > 0 && source.cy > 0 ? static_cast<float>(source.cx) / static_cast<float>(source.cy) : 1.6f;
    float w = width, h = width / aspect;
    if (h > height) { h = height; w = height * aspect; }
    w = std::max(w, 8.f);
    h = std::max(h, 8.f);
    const float x = left + (width - w) * .5f;
    const float y = top + (height - h) * .5f;
    return RECT{Px(x), Px(y), Px(x + w), Px(y + h)};
}

DockPreviewLayout LayoutDockWindowPreview(const std::vector<SIZE>& source_sizes, const RECT& icon_screen,
                                          const RECT& work_screen, float scale, uint8_t dock_edge,
                                          float thumb_factor) {
    DockPreviewLayout out;
    const size_t n = std::min(source_sizes.size(), kMaxThumbnails);
    if (n == 0) return out;
    const float s = std::clamp(scale, 0.5f, 4.0f);
    const float pad = 8.0f * s, gap = 6.0f * s, cp = 6.0f * s, title_h = 28.0f * s, margin = 8.0f * s;
    const bool vertical = dock_edge == 1 || dock_edge == 2;
    float avail = vertical ? static_cast<float>(work_screen.bottom - work_screen.top) - 2.0f * margin
                           : static_cast<float>(work_screen.right - work_screen.left) - 2.0f * margin;
    const float big = std::clamp(thumb_factor, 1.0f, 2.5f);
    const float box_w0 = kDockPreviewThumbW * s * big, box_h0 = kDockPreviewThumbH * s * big;
    // Length of one card along the row (or column) for a box factor f.
    auto along = [&](float f) { return vertical ? title_h + box_h0 * f + 2.0f * cp : box_w0 * f + 2.0f * cp; };
    auto total = [&](size_t k, float f) {
        return static_cast<float>(k) * along(f) + static_cast<float>(k > 0 ? k - 1 : 0) * gap + 2.0f * pad;
    };
    float f = 1.0f;
    if (total(n, 1.0f) > avail) {
        const float per = (avail - 2.0f * pad + gap) / static_cast<float>(n) - gap;   // room per card
        const float box_room = per - (vertical ? title_h + 2.0f * cp : 2.0f * cp);
        f = std::clamp(box_room / (vertical ? box_h0 : box_w0), kDockPreviewMinFactor, 1.0f);
    }
    const float footer = n < source_sizes.size() || total(n, f) > avail + 0.01f ? 36.0f * s : 0.0f;
    if (vertical) avail -= footer;
    size_t shown = n;
    while (shown > 1 && total(shown, f) > avail + 0.01f) --shown;
    out.shown = shown;

    const float box_w = box_w0 * f, box_h = box_h0 * f;
    const float card_w = box_w + 2.0f * cp, card_h = title_h + box_h + 2.0f * cp;
    const float panel_w = vertical ? card_w + 2.0f * pad : total(shown, f);
    const float panel_h = (vertical ? total(shown, f) : card_h + 2.0f * pad) + footer;
    const float icon_cx = (icon_screen.left + icon_screen.right) * 0.5f;
    const float icon_cy = (icon_screen.top + icon_screen.bottom) * 0.5f;
    const float wl = static_cast<float>(work_screen.left) + margin, wr = static_cast<float>(work_screen.right) - margin;
    const float wt = static_cast<float>(work_screen.top) + margin, wb = static_cast<float>(work_screen.bottom) - margin;
    float x = 0.0f, y = 0.0f;
    if (!vertical) {
        x = std::clamp(icon_cx - panel_w * 0.5f, wl, std::max(wl, wr - panel_w));
        y = std::max(wt, static_cast<float>(icon_screen.top) - 10.0f * s - panel_h);
    } else {
        x = dock_edge == 1 ? static_cast<float>(icon_screen.right) + 10.0f * s
                           : static_cast<float>(icon_screen.left) - 10.0f * s - panel_w;
        y = std::clamp(icon_cy - panel_h * 0.5f, wt, std::max(wt, wb - panel_h));
    }
    out.panel = RECT{Px(x), Px(y), Px(x + panel_w), Px(y + panel_h)};
    if (footer > 0.0f) {
        out.all_windows = {Px(x + pad), Px(y + panel_h - pad - footer + gap),
                           Px(x + panel_w - pad), Px(y + panel_h - pad)};
    }

    for (size_t i = 0; i < shown; ++i) {
        const float step = static_cast<float>(i) * (along(f) + gap);
        const float cl = vertical ? x + pad : x + pad + step;
        const float ct = vertical ? y + pad + step : y + pad;
        const RECT card{Px(cl), Px(ct), Px(cl + card_w), Px(ct + card_h)};
        out.cards.push_back(card);
        const float close_sz = 22.0f * s;
        const RECT close{Px(cl + card_w - cp - close_sz), Px(ct + cp - 1.0f * s), Px(cl + card_w - cp),
                         Px(ct + cp - 1.0f * s + close_sz)};
        out.closes.push_back(close);
        out.titles.push_back(RECT{Px(cl + cp + 22.0f * s), Px(ct + cp), close.left - Px(4.0f * s),
                                  Px(ct + cp + title_h - 8.0f * s)});
        out.boxes.push_back({cl + cp, ct + cp + title_h, box_w, box_h});
        out.thumbs.push_back(out.boxes.back().Fit(source_sizes[i]));
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// Hover timing
// ---------------------------------------------------------------------------------------------

DockPreviewHover::Action DockPreviewHover::Update(std::wstring_view target, bool over_preview, uint64_t now, bool revealed) {
    if (!suppressed_.empty() && target != suppressed_) suppressed_.clear();
    const std::wstring_view t = (!suppressed_.empty() && target == suppressed_) ? std::wstring_view{} : target;
    const bool open = !shown_.empty();
    if (open && (t == shown_ || over_preview)) {
        candidate_.clear();
        enter_at_ = leave_at_ = 0;
        return Action::None;
    }

    if (t.empty() || (open && !revealed)) {
        candidate_.clear();
        enter_at_ = 0;
    } else if (candidate_ != t) {
        candidate_.assign(t);
        enter_at_ = now + (open ? kSwitchMs : kEnterMs);
    } else if (revealed && now >= enter_at_) {
        shown_ = candidate_;
        candidate_.clear();
        enter_at_ = leave_at_ = 0;
        return Action::Show;
    }

    // A long sweep must not leave an unrelated preview floating indefinitely.
    // Keep the latest candidate's deadline if the old preview expires mid-switch.
    if (open) {
        if (!leave_at_) leave_at_ = now + kLeaveMs;
        if (now >= leave_at_) {
            shown_.clear();
            leave_at_ = 0;
            return Action::Close;
        }
    }
    return Action::None;
}

void DockPreviewHover::Dismissed(std::wstring_view key) {
    suppressed_.assign(key);   // key can be Shown() when the last window closes
    shown_.clear();
    candidate_.clear();
    enter_at_ = leave_at_ = 0;
}

// ---------------------------------------------------------------------------------------------
// Window
// ---------------------------------------------------------------------------------------------

struct DockWindowPreview::Impl {
    HWND hwnd = nullptr;
    WindowFn activate_fn, close_fn;
    DockPreviewIcons icons;
    DockWindowPicker picker;
    DockWindowPreviewRequest req;
    std::vector<HTHUMBNAIL> thumbs;
    ULONGLONG reuse_until = 0;
    bool live_group = false;
    dock_trace::PreviewTimes times;
    std::shared_ptr<DockPreviewQueue> loading;
    std::vector<bool> iconic;
    std::vector<DockPreviewImage> snaps;   // minimised windows' frames from the host (empty = none)
    std::vector<std::wstring> titles;
    DockPreviewLayout layout;
    bool open = false;
    bool picking = false;
    int hover = -1;
    bool hover_close = false;
    bool tracking = false;

    ~Impl() {
        icons.Clear();
        ReleaseThumbnails();
        if (hwnd && IsWindow(hwnd)) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            DestroyWindow(hwnd);
        }
    }

    bool EnsureWindow() {
        if (hwnd) return true;
        dock_trace::Scope elapsed(dock_trace::Stage::PreviewWindow);
        static ATOM atom = 0;
        if (!atom) {
            WNDCLASSEXW wc{sizeof(wc)};
            wc.lpfnWndProc = &Impl::WndProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = kClassName;
            atom = RegisterClassExW(&wc);
            if (!atom && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
        }
        hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kClassName, L"", WS_POPUP | WS_CLIPCHILDREN,
                               0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), this);
        if (!hwnd) return false;
        const DWORD corner = kDwmCornerRound;
        DwmSetWindowAttribute(hwnd, kDwmaCornerPreference, &corner, sizeof(corner));
        const BOOL exclude = TRUE;
        DwmSetWindowAttribute(hwnd, kDwmaExcludedFromPeek, &exclude, sizeof(exclude));
        return true;
    }

    void CancelLoading() noexcept {
        if (!loading) return;
        dock_trace::Scope elapsed(dock_trace::Stage::PreviewCancel);
        loading->Cancel();
        loading.reset();
        if (hwnd) KillTimer(hwnd, kTimerDeliver);
    }

    void ReleaseThumbnails() {
        CancelLoading();
        if (reuse_until && hwnd) KillTimer(hwnd, kTimerWatch);
        reuse_until = 0;
        live_group = false;
        dock_trace::Scope elapsed(dock_trace::Stage::PreviewRelease);
        for (HTHUMBNAIL t : thumbs)
            if (t) DwmUnregisterThumbnail(t);
        thumbs.clear();
    }

    static SIZE NormalSize(HWND w) {
        WINDOWPLACEMENT wp{sizeof(wp)};
        if (GetWindowPlacement(w, &wp)) {
            return SIZE{wp.rcNormalPosition.right - wp.rcNormalPosition.left,
                        wp.rcNormalPosition.bottom - wp.rcNormalPosition.top};
        }
        return SIZE{0, 0};
    }

    static std::wstring Title(HWND w) {
        wchar_t buf[512]{};
        const int n = GetWindowTextW(w, buf, static_cast<int>(std::size(buf)));
        if (n == static_cast<int>(std::size(buf)) - 1) {
            const int length = std::min(GetWindowTextLengthW(w), 32767);
            if (length > n) {
                std::wstring title(static_cast<size_t>(length) + 1, L'\0');
                title.resize(static_cast<size_t>(GetWindowTextW(w, title.data(), length + 1)));
                return title;
            }
        }
        return n > 0 ? std::wstring(buf, static_cast<size_t>(n)) : std::wstring{};
    }

    std::wstring PickerTitle(size_t i) const {
        auto title = req.headless ? std::wstring{} : Title(req.windows[i]);
        return title.empty() ? L"#" + std::to_wstring(i + 1) : std::move(title);
    }

    void ReadPickerTitles() {
        titles.clear();
        titles.reserve(req.windows.size());
        for (size_t i = 0; i < req.windows.size(); ++i) titles.push_back(PickerTitle(i));
    }

    // Only a complete group of live DWM thumbnails can survive a short hover exit.
    // Re-read source sizes on return. Snapshots and minimized cards always use Show's cold path.
    bool ResumeSources(std::vector<SIZE>& sizes, size_t shown) const {
        if (shown != thumbs.size()) return false;
        dock_trace::Scope elapsed(dock_trace::Stage::PreviewReuse);
        for (size_t i = 0; i < shown; ++i) {
            HWND w = req.windows[i];
            if (!IsWindowVisible(w) || IsIconic(w) ||
                FAILED(DwmQueryThumbnailSourceSize(thumbs[i], &sizes[i])) ||
                sizes[i].cx <= 0 || sizes[i].cy <= 0) return false;
        }
        return true;
    }

    static RECT Destination(const DockPreviewLayout& panel, size_t index) noexcept {
        RECT rect = panel.thumbs[index];
        OffsetRect(&rect, -panel.panel.left, -panel.panel.top);
        return rect;
    }

    bool PresentThumbnail(size_t i, RECT destination) {
        dock_trace::Scope elapsed(dock_trace::Stage::PreviewUpdate);
        DWM_THUMBNAIL_PROPERTIES tp{};
        tp.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
        tp.rcDestination = destination;
        tp.fVisible = TRUE;
        tp.opacity = 255;
        tp.fSourceClientAreaOnly = FALSE;
        if (FAILED(DwmUpdateThumbnailProperties(thumbs[i], &tp))) {
            DwmUnregisterThumbnail(thumbs[i]);
            thumbs[i] = nullptr;
            return false;
        }
        times.Mark(dock_trace::Stage::PreviewFirst);
        return true;
    }

    void DeliverThumbnail(bool after_input = false) {
        if (!loading || !open || picking) return;
        if (!after_input && HIWORD(GetQueueStatus(QS_INPUT)) && SetTimer(hwnd, kTimerDeliver, 1, nullptr)) return;
        loading->Acknowledge();
        if (!loading->Ready()) return;
        // One visible handoff per dispatch. Layout and hit targets stay fixed.
        dock_trace::Scope elapsed(dock_trace::Stage::PreviewStep);
        auto card = loading->Take();
        const size_t i = card.index;
        const bool sized = card.size.cx > 0 && card.size.cy > 0;
        const bool current = card.source == req.windows[i] && card.Current() &&
                             (IsIconic(card.source) != FALSE) == iconic[i];
        if (card.handle && current && (!iconic[i] || (sized && card.size.cx >= kMinIconicFrameW &&
                                                     card.size.cy >= kMinIconicFrameH))) {
            if (sized) layout.thumbs[i] = layout.boxes[i].Fit(card.size);
            thumbs[i] = card.handle;
            PresentThumbnail(i, Destination(layout, i));
        } else if (card.handle) {
            DwmUnregisterThumbnail(card.handle);
        }
        InvalidateItem(static_cast<int>(i));
        const bool done = loading->Done();
        if (done) {
            loading.reset();
            KillTimer(hwnd, kTimerDeliver);
            live_group = thumbs.size() > 1 && std::all_of(thumbs.begin(), thumbs.end(), [](auto t) { return t != nullptr; }) &&
                         std::none_of(iconic.begin(), iconic.end(), [](bool value) { return value; });
            times.Mark(dock_trace::Stage::PreviewComplete);
        } else if (loading->Ready()) {
            loading->Wake();
        }
        if (!current) Watch();
    }

    bool Show(const DockWindowPreviewRequest& r, bool as_picker = false) {
        if (picking) Close();
        times.Begin();
        icons.Clear();
        bool resume = reuse_until && GetTickCount64() < reuse_until && !as_picker && !r.headless &&
                      req.key == r.key && req.windows == r.windows;
        if (resume) {
            KillTimer(hwnd, kTimerWatch);
            reuse_until = 0;
        } else {
            ReleaseThumbnails();
        }
        req = r;
        if (req.scale < 0.5f) req.scale = 1.0f;
        req.scale = std::min(req.scale, 4.0f);
        hover = -1;
        hover_close = false;
        if (req.windows.empty() || (!req.headless && !EnsureWindow())) {
            Close();
            return false;
        }
        if (!req.headless) {
            dock_trace::Scope elapsed(dock_trace::Stage::PreviewStyle);
            const BOOL dark = req.dark ? TRUE : FALSE;
            DwmSetWindowAttribute(hwnd, kDwmaUseDarkMode, &dark, sizeof(dark));
        }
        if (as_picker) {
            snaps.clear();
            layout = {};
            layout.panel = picker.Layout(req);
            ReadPickerTitles();
            if (IsRectEmpty(&layout.panel) || (!req.headless && !picker.Open(hwnd, req, titles))) {
                Close();
                return false;
            }
            open = picking = true;
            if (req.headless) return true;
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & ~WS_EX_NOACTIVATE);
            const RECT& p = layout.panel;
            SetWindowPos(hwnd, HWND_TOPMOST, p.left, p.top, p.right - p.left, p.bottom - p.top,
                         SWP_FRAMECHANGED | SWP_SHOWWINDOW);
            SetForegroundWindow(hwnd);
            picker.Focus();
            InvalidateRect(hwnd, nullptr, FALSE);
            SetTimer(hwnd, kTimerWatch, 600, nullptr);
            return true;
        }

        // Card capacity depends only on the available space. Load snapshots, icons and DWM
        // thumbnails only for visible cards, keeping every HWND for the list and subsequent closes.
        // One extra entry signals overflow even when the monitor could fit more than the DWM budget.
        std::vector<SIZE> sizes(std::min(req.windows.size(), kMaxThumbnails + 1), SIZE{0, 0});
        auto compute = [&] {
            return LayoutDockWindowPreview(sizes, req.icon_screen, req.work_screen, req.scale, req.dock_edge,
                                           req.thumb_factor);
        };
        const size_t shown = compute().shown;
        iconic.assign(shown, false);
        snaps.assign(shown, DockPreviewImage{});
        titles.assign(shown, std::wstring{});
        if (resume && !ResumeSources(sizes, shown)) {
            ReleaseThumbnails();
            resume = false;
        }
        if (!resume) thumbs.assign(shown, nullptr);
        for (size_t i = 0; i < shown; ++i) {
            HWND w = req.windows[i];
            iconic[i] = IsIconic(w) != FALSE;
            if (!req.headless) {
                dock_trace::Scope elapsed(dock_trace::Stage::PreviewSource);
                titles[i] = Title(w);
                if (resume) continue;
                sizes[i] = NormalSize(w);
            }
            // A minimised window has nothing live to show. Its last frame does: the one the host captured
            // before it went down, else the one DWM keeps (the taskbar's previews show that), else its icon.
            if (iconic[i] && req.snapshot_fn && req.snapshot_fn(w, snaps[i]) && snaps[i].Valid()) {
                sizes[i] = SIZE{snaps[i].width, snaps[i].height};
                continue;
            }
            snaps[i] = DockPreviewImage{};
        }
        if (!resume && !req.headless && shown > 2) {
            auto batch = std::make_shared<DockPreviewQueue>();
            for (size_t i = 0; i < shown; ++i)
                if (!snaps[i].Valid()) batch->Add(i, req.windows[i]);
            if (batch->Count() > 2 && DockPreviewQueue::Start(batch, hwnd)) loading = std::move(batch);
        }
        // A small group and machines without an available pool keep the direct path.
        for (size_t i = 0; i < shown && !req.headless && !resume && !loading; ++i) {
            if (snaps[i].Valid()) continue;
            const HWND w = req.windows[i];
            dock_trace::Scope elapsed(dock_trace::Stage::PreviewRegister);
            HTHUMBNAIL t = nullptr;
            if (SUCCEEDED(DwmRegisterThumbnail(hwnd, w, &t)) && t) {
                SIZE src{};
                const bool sized = SUCCEEDED(DwmQueryThumbnailSourceSize(t, &src)) && src.cx > 0 && src.cy > 0;
                if (iconic[i] && (!sized || src.cx < kMinIconicFrameW || src.cy < kMinIconicFrameH)) {
                    DwmUnregisterThumbnail(t);   // only the minimised caption: the icon card stands in
                } else {
                    thumbs[i] = t;
                    if (sized) sizes[i] = src;
                }
            }
        }
        const auto previous = resume ? std::move(layout) : DockPreviewLayout{};
        layout = compute();
        open = true;
        if (req.headless) return true;
        const RECT& p = layout.panel;
        {
            dock_trace::Scope elapsed(dock_trace::Stage::PreviewPresent);
            SetWindowPos(hwnd, HWND_TOPMOST, p.left, p.top, p.right - p.left, p.bottom - p.top,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        live_group = thumbs.size() > 1 && layout.shown == thumbs.size();
        for (size_t i = 0; i < layout.shown && i < thumbs.size(); ++i) {
            if (iconic[i] || !thumbs[i]) live_group = false;
            if (!thumbs[i]) continue;
            const RECT destination = Destination(layout, i);
            if (resume) {
                const RECT old = Destination(previous, i);
                if (EqualRect(&old, &destination)) {
                    times.Mark(dock_trace::Stage::PreviewFirst);
                    continue;
                }
            }
            if (!PresentThumbnail(i, destination)) live_group = false;
        }
        if (!loading) times.Mark(dock_trace::Stage::PreviewComplete);
        std::vector<DockPreviewIcons::Source> icon_sources;
        icon_sources.reserve(layout.shown);
        for (size_t i = 0; i < layout.shown; ++i) {
            const bool large = !snaps[i].Valid() && (iconic[i] || (!loading && !thumbs[i]));
            RECT damage = layout.cards[i];
            if (!large) damage.bottom = layout.closes[i].bottom;
            OffsetRect(&damage, -p.left, -p.top);
            icon_sources.push_back({req.windows[i], large, damage});
        }
        {
            dock_trace::Scope elapsed(dock_trace::Stage::PreviewIcons);
            icons.Load(hwnd, icon_sources);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        if (loading) UpdateWindow(hwnd);
        SetTimer(hwnd, kTimerWatch, 600, nullptr);
        return true;
    }

    void Close(bool hover_exit = false) noexcept {
        const bool retain = hover_exit && open && live_group && hwnd && !picking && !req.headless;
        open = false;   // hiding an active picker sends WM_ACTIVATE synchronously
        icons.Clear();
        if (!retain) ReleaseThumbnails();
        snaps.clear();
        if (hwnd) {
            KillTimer(hwnd, kTimerWatch);
            ShowWindow(hwnd, SW_HIDE);
            if (retain) {
                if (!IsWindowVisible(hwnd) && SetTimer(hwnd, kTimerWatch, kHoverReuseMs, nullptr))
                    reuse_until = GetTickCount64() + kHoverReuseMs;
                else
                    ReleaseThumbnails();
            }
            if (picking) {
                picker.Hide();
                SetWindowLongPtrW(hwnd, GWL_EXSTYLE, GetWindowLongPtrW(hwnd, GWL_EXSTYLE) | WS_EX_NOACTIVATE);
            }
        }
        picking = false;
        hover = -1;
        hover_close = false;
        tracking = false;
    }

    // Closed windows leave; changed titles repaint.
    void Watch() {
        if (!open) {
            if (reuse_until) ReleaseThumbnails();
            return;
        }
        auto& windows = req.windows;
        const bool removed = std::erase_if(windows, [](HWND w) { return !IsWindow(w) || !IsWindowVisible(w); }) != 0;
        if (windows.empty()) {
            Close();
            return;
        }
        if (removed) {
            if (picking) {
                ReadPickerTitles();
                picker.Filter(windows, titles, picker.Selection());
            } else Show(req);
            return;
        }
        bool changed = false;
        for (size_t i = 0; i < titles.size(); ++i) {
            if (!picking && (IsIconic(windows[i]) != FALSE) != iconic[i]) {
                Show(req);
                return;
            }
            std::wstring t = picking ? PickerTitle(i) : Title(windows[i]);
            if (t != titles[i]) {
                titles[i] = std::move(t);
                changed = true;
            }
        }
        if (changed && picking) picker.Filter(windows, titles, picker.Selection());
        else if (changed) InvalidateRect(hwnd, nullptr, FALSE);
    }

    int HitCard(POINT client, bool* on_close) const {
        const POINT sp{client.x + layout.panel.left, client.y + layout.panel.top};
        for (size_t i = 0; i < layout.shown; ++i) {
            if (!PtInRect(&layout.cards[i], sp)) continue;
            if (on_close) *on_close = PtInRect(&layout.closes[i], sp) != FALSE;
            return static_cast<int>(i);
        }
        if (on_close) *on_close = false;
        if (PtInRect(&layout.all_windows, sp)) return kHitAll;
        return -1;
    }

    void RemoveWindow(size_t i) {
        req.windows.erase(req.windows.begin() + static_cast<std::ptrdiff_t>(i));
        Show(req);
    }

    void InvalidateItem(int hit) const {
        RECT dirty{};
        if (hit == kHitAll) dirty = layout.all_windows;
        else if (hit >= 0 && static_cast<size_t>(hit) < layout.cards.size()) dirty = layout.cards[hit];
        else return;
        OffsetRect(&dirty, -layout.panel.left, -layout.panel.top);
        InvalidateRect(hwnd, &dirty, FALSE);
    }

    void Paint(HDC dc, const RECT* update = nullptr) {
        const RECT& p = layout.panel;
        const int w = p.right - p.left, h = p.bottom - p.top;
        if (w <= 0 || h <= 0) return;
        const RECT all{0, 0, w, h};
        RECT dirty = all;
        if (update && !IntersectRect(&dirty, &all, update)) return;
        const int dw = dirty.right - dirty.left, dh = dirty.bottom - dirty.top;
        HDC mem = CreateCompatibleDC(dc);
        if (!mem) return;
        HBITMAP bmp = CreateCompatibleBitmap(dc, dw, dh);
        if (!bmp) {
            DeleteDC(mem);
            return;
        }
        HGDIOBJ old_bmp = SelectObject(mem, bmp);
        SetViewportOrgEx(mem, -dirty.left, -dirty.top, nullptr);
        const float s = req.scale;
        const DockPreviewPalette colors{req.dark};
        SetDCBrushColor(mem, colors.background);
        FillRect(mem, &dirty, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));

        const COLORREF accent = RGB(req.accent_argb >> 16, req.accent_argb >> 8, req.accent_argb);
        const auto tint = [accent](COLORREF base, int weight) {
            auto mix = [weight](int a, int b) { return (a * (100 - weight) + b * weight + 50) / 100; };
            return RGB(mix(GetRValue(base), GetRValue(accent)), mix(GetGValue(base), GetGValue(accent)),
                       mix(GetBValue(base), GetBValue(accent)));
        };
        const auto tile = [mem](RECT rc, int radius, COLORREF color) {
            auto ob = SelectObject(mem, GetStockObject(DC_BRUSH));
            auto op = SelectObject(mem, GetStockObject(NULL_PEN));
            SetDCBrushColor(mem, color);
            RoundRect(mem, rc.left, rc.top, rc.right, rc.bottom, radius, radius);
            SelectObject(mem, op);
            SelectObject(mem, ob);
        };

        NONCLIENTMETRICSW ncm{sizeof(ncm)};
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
        LOGFONTW lf = ncm.lfMessageFont;
        lf.lfHeight = -Px(12.0f * s);
        lf.lfWeight = FW_NORMAL;
        lf.lfQuality = CLEARTYPE_QUALITY;
        HFONT font = CreateFontIndirectW(&lf);
        HGDIOBJ old_font = SelectObject(mem, font);
        SetBkMode(mem, TRANSPARENT);

        auto local = [&](const RECT& r) { return RECT{r.left - p.left, r.top - p.top, r.right - p.left, r.bottom - p.top}; };
        const int radius = Px(12.0f * s);
        const auto& windows = req.windows;
        RECT more = local(layout.all_windows), intersection{};
        if (picking) {
            picker.Paint(mem, windows.size());
        } else if (IntersectRect(&intersection, &more, &dirty)) {
            tile(more, radius, hover == kHitAll ? tint(colors.highlight, 14) : colors.field);
            const auto label = l10n::Get(l10n::StringId::DesktopDockAllWindows) + L" (" + std::to_wstring(windows.size()) + L")";
            SetTextColor(mem, colors.ink);
            DrawTextW(mem, label.c_str(), -1, &more, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
        if (!picking && EqualRect(&all, &dirty)) PreviewScaleBatch{snaps, layout.thumbs}.Prepare();
        std::vector<uint32_t> scratch;
        for (size_t i = 0; i < layout.shown && i < windows.size(); ++i) {
            const RECT card = local(layout.cards[i]);
            if (!IntersectRect(&intersection, &dirty, &card)) continue;
            const bool hot = static_cast<int>(i) == hover;
            if (hot) tile(card, radius, tint(colors.highlight, 14));
            const int icon_px = Px(16.0f * s);
            const RECT title = local(layout.titles[i]);
            DrawIconEx(mem, title.left - Px(22.0f * s), (title.top + title.bottom - icon_px) / 2, icons.ForPaint(i, windows[i], false),
                       icon_px, icon_px, 0, nullptr, DI_NORMAL);
            RECT tr = title;
            SetTextColor(mem, colors.ink);
            const std::wstring& t = titles[i];
            DrawTextW(mem, t.c_str(), static_cast<int>(t.size()), &tr, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);

            const auto& box = layout.boxes[i];
            const RECT frame = local({Px(box.left), Px(box.top), Px(box.left + box.width), Px(box.top + box.height)});
            const bool pending = loading && loading->Pending(i) && !snaps[i].Valid();
            tile(frame, Px(10.f * s), pending ? tint(colors.field, hot ? 16 : 6) : colors.field);
            const RECT thumb = local(layout.thumbs[i]);
            const auto* pixels = i < snaps.size() ? snaps[i].PixelsFor(thumb, scratch) : nullptr;
            if (pixels) {
                const DockPreviewImage& im = snaps[i];
                const auto bi = PreviewBitmapInfo(im.width, im.height);
                HRGN clip = CreateRoundRectRgn(thumb.left, thumb.top, thumb.right + 1, thumb.bottom + 1, Px(8.0f * s), Px(8.0f * s));
                if (clip) OffsetRgn(clip, -dirty.left, -dirty.top);
                SelectClipRgn(mem, clip);
                const int tw = thumb.right - thumb.left, th = thumb.bottom - thumb.top;
                if (tw == im.width && th == im.height) {
                    SetDIBitsToDevice(mem, thumb.left, thumb.top, tw, th, 0, 0, 0, th, pixels, &bi, DIB_RGB_COLORS);
                } else {
                    const int old_mode = SetStretchBltMode(mem, HALFTONE);
                    SetBrushOrgEx(mem, 0, 0, nullptr);
                    StretchDIBits(mem, thumb.left, thumb.top, tw, th, 0, 0, im.width, im.height, pixels, &bi, DIB_RGB_COLORS, SRCCOPY);
                    SetStretchBltMode(mem, old_mode);
                }
                SelectClipRgn(mem, nullptr);
                DeleteObject(clip);
            } else if (pending && !iconic[i]) {
                // Static waiting state. No animation timer or placeholder icons competing with the title.
                const int x = (frame.left + frame.right) / 2, y = (frame.top + frame.bottom) / 2;
                const int d = std::max(2, Px(5.f * s));
                for (int j = -1; j <= 1; ++j) {
                    const int l = x + Px(10.f * s) * j - d / 2;
                    tile({l, y - d / 2, l + d, y - d / 2 + d}, d, tint(colors.muted, j == 0 ? 60 : 25));
                }
            } else if (iconic[i] || !thumbs[i]) {
                const int label_h = iconic[i] ? Px(20.f * s) : 0;
                const int big = std::clamp(static_cast<int>(frame.bottom - frame.top) - label_h - Px(4.f * s),
                                           Px(10.f * s), Px(32.f * s));
                const int cx = (frame.left + frame.right) / 2, cy = (frame.top + frame.bottom - label_h) / 2;
                DrawIconEx(mem, cx - big / 2, cy - big / 2, icons.ForPaint(i, windows[i], true), big, big, 0, nullptr, DI_NORMAL);
                if (iconic[i]) {
                    RECT mr{frame.left, cy + big / 2 + Px(2.f * s), frame.right, frame.bottom};
                    SetTextColor(mem, colors.muted);
                    const std::wstring& m = l10n::Get(l10n::StringId::DockPreviewMinimized);
                    DrawTextW(mem, m.c_str(), static_cast<int>(m.size()), &mr, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
                }
            }
            if (static_cast<int>(i) == hover) {   // × only on the card under the pointer, as on the taskbar
                const RECT cr = local(layout.closes[i]);
                if (hover_close) tile(cr, Px(8.f * s), RGB(0xC4, 0x2B, 0x1C));
                HPEN pen = CreatePen(PS_SOLID, std::max(1, Px(1.2f * s)), hover_close ? RGB(255, 255, 255) : colors.ink);
                HGDIOBJ op = SelectObject(mem, pen);
                const int cx = (cr.left + cr.right) / 2, cy = (cr.top + cr.bottom) / 2, k = Px(4.5f * s);
                MoveToEx(mem, cx - k, cy - k, nullptr);
                LineTo(mem, cx + k + 1, cy + k + 1);
                MoveToEx(mem, cx + k, cy - k, nullptr);
                LineTo(mem, cx - k - 1, cy + k + 1);
                SelectObject(mem, op);
                DeleteObject(pen);
            }
        }
        BitBlt(dc, dirty.left, dirty.top, dw, dh, mem, dirty.left, dirty.top, SRCCOPY);
        SelectObject(mem, old_font);
        DeleteObject(font);
        SelectObject(mem, old_bmp);
        DeleteObject(bmp);
        DeleteDC(mem);
    }

    void OnMouse(UINT msg, POINT pt) {
        if (!open || picking) return;
        const auto& windows = req.windows;
        bool on_close = false;
        const int hit = HitCard(pt, &on_close);
        switch (msg) {
        case WM_MOUSEMOVE:
            if (!tracking) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                tracking = TrackMouseEvent(&tme) != FALSE;
            }
            if (hit != hover || on_close != hover_close) {
                InvalidateItem(hover);
                hover = hit;
                hover_close = on_close;
                InvalidateItem(hover);
            }
            break;
        case WM_LBUTTONUP:
            if (hit == kHitAll) {
                Show(req, true);
                break;
            }
            if (hit < 0) break;
            if (on_close) {
                const HWND w = windows[static_cast<size_t>(hit)];
                if (close_fn) close_fn(w);
                RemoveWindow(static_cast<size_t>(hit));
            } else {
                const HWND w = windows[static_cast<size_t>(hit)];
                Close();
                if (activate_fn) activate_fn(w);
            }
            break;
        case WM_MBUTTONUP:
            if (hit < 0) break;
            {
                const HWND w = windows[static_cast<size_t>(hit)];
                if (close_fn) close_fn(w);
                RemoveWindow(static_cast<size_t>(hit));
            }
            break;
        default:
            break;
        }
    }

    static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (!self) return DefWindowProcW(h, msg, wp, lp);
        switch (msg) {
        case WM_COMMAND:
            if (!self->open || !self->picking) break;
            if (LOWORD(wp) == DockWindowPicker::kEdit && HIWORD(wp) == EN_CHANGE) {
                self->picker.Filter(self->req.windows, self->titles);
            } else if (LOWORD(wp) == IDCANCEL) {
                self->Close();
            } else if (LOWORD(wp) == IDOK) {
                const HWND w = self->picker.Selection();
                if (!w) return 0;
                if (!IsWindow(w) || !IsWindowVisible(w)) {
                    self->Watch();
                    return 0;
                }
                self->Close();
                if (self->activate_fn) self->activate_fn(w);
            }
            return 0;
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX:
            return self->picker.ControlColor(reinterpret_cast<HDC>(wp), reinterpret_cast<HWND>(lp));
        case WM_DRAWITEM:
            if (wp != DockWindowPicker::kList) break;
            self->picker.DrawRow(*reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
            return TRUE;
        case WM_ACTIVATE:
            if (self->picking && self->open && LOWORD(wp) == WA_INACTIVE) self->Close();
            break;
        case WM_CLOSE:
            self->Close();
            return 0;
        case WM_PRINTCLIENT:
            if (self->open && !self->picking && wp) {
                const HDC dc = reinterpret_cast<HDC>(wp);
                RECT dirty{};
                if (GetClipBox(dc, &dirty) > NULLREGION) self->Paint(dc, &dirty);
            }
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(h, &ps);
            if (self->open) self->Paint(dc, &ps.rcPaint);
            EndPaint(h, &ps);
            if (self->open && !self->picking) self->times.Mark(dock_trace::Stage::PreviewPanel);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case DockPreviewQueue::kReady:
            self->DeliverThumbnail();
            return 0;
        case WM_TIMER:
            if (wp == kTimerDeliver) {
                KillTimer(h, kTimerDeliver);
                self->DeliverThumbnail(true);
            } else if (wp == kTimerWatch) {
                self->Watch();
                if (self->loading && self->loading->Ready()) self->loading->Wake();
            }
            return 0;
        case WM_MOUSEMOVE:
        case WM_LBUTTONUP:
        case WM_MBUTTONUP:
            self->OnMouse(msg, POINT{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))});
            return 0;
        case WM_LBUTTONDOWN:
        case WM_MBUTTONDOWN:
            return 0;
        case WM_MOUSELEAVE:
            self->tracking = false;
            if (self->hover != -1) {
                self->InvalidateItem(self->hover);
                self->hover = -1;
                self->hover_close = false;
            }
            return 0;
        case WM_MOUSEACTIVATE: {
            if (self->picking) return MA_ACTIVATE;
            // Hover, close and middle-click never take focus. Route an explicit left click
            // through Windows' normal activation path before handing off to the selected app.
            if (self->open && HIWORD(lp) == WM_LBUTTONDOWN && LOWORD(lp) == HTCLIENT) {
                const DWORD pos = GetMessagePos();
                POINT client{static_cast<short>(LOWORD(pos)), static_cast<short>(HIWORD(pos))};
                bool close = false;
                if (ScreenToClient(h, &client) && self->HitCard(client, &close) >= 0 && !close)
                    return MA_ACTIVATE;
            }
            return MA_NOACTIVATE;
        }
        default:
            break;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }
};

DockWindowPreview::DockWindowPreview() : impl_(std::make_unique<Impl>()) {}
DockWindowPreview::~DockWindowPreview() = default;
void DockWindowPreview::SetActivateHandler(WindowFn fn) { impl_->activate_fn = std::move(fn); }
void DockWindowPreview::SetCloseHandler(WindowFn fn) { impl_->close_fn = std::move(fn); }
bool DockWindowPreview::Show(const DockWindowPreviewRequest& request) { return impl_->Show(request); }
bool DockWindowPreview::ShowPicker(const DockWindowPreviewRequest& request) { return impl_->Show(request, true); }
bool DockWindowPreview::IsPickerOpen() const noexcept { return impl_->open && impl_->picking; }
void DockWindowPreview::HideAfterHover() noexcept { impl_->Close(true); }
void DockWindowPreview::Close() noexcept { impl_->Close(); }
bool DockWindowPreview::IsOpen() const noexcept { return impl_->open; }
bool DockWindowPreview::IsOpenFor(std::wstring_view key) const noexcept { return impl_->open && impl_->req.key == key; }
bool DockWindowPreview::KeepsHoverAtScreenPoint(POINT pt) const noexcept {
    if (!impl_->open) return false;
    const RECT& panel = impl_->layout.panel;
    if (PtInRect(&panel, pt)) return true;
    // Crossing the gap may deliver mouse messages to another app. Keep the popup
    // open on that short path without enlarging its HWND or taking the app's clicks.
    const RECT& icon = impl_->req.icon_screen;
    RECT gap{};
    if (impl_->req.dock_edge == 1 || impl_->req.dock_edge == 2) {
        const bool left_dock = impl_->req.dock_edge == 1;
        gap = {left_dock ? icon.right : panel.right, std::max(icon.top, panel.top),
               left_dock ? panel.left : icon.left, std::min(icon.bottom, panel.bottom)};
    } else {
        gap = {std::max(icon.left, panel.left), panel.bottom,
               std::min(icon.right, panel.right), icon.top};
    }
    return PtInRect(&gap, pt) != FALSE;
}
HWND DockWindowPreview::Hwnd() const noexcept { return impl_->hwnd; }
const DockPreviewLayout& DockWindowPreview::Layout() const noexcept { return impl_->layout; }
const std::vector<HWND>& DockWindowPreview::Windows() const noexcept { return impl_->req.windows; }
bool DockWindowPreview::ShowsSnapshot(size_t index) const noexcept {
    return impl_->open && index < impl_->snaps.size() && impl_->snaps[index].Valid();
}

} // namespace pulse::desktop::overlays
