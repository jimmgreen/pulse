// dock_window_preview.cpp - see dock_window_preview.h. A minimised window shows its last frame, not just its icon.
#include "host/overlays/dock_window_preview.h"
#include "host/overlays/dock_preview_icons.h"
#include "host/overlays/dock_window_picker.h"

#include <dwmapi.h>

#include <algorithm>
#include <cmath>
#include <iterator>

namespace pulse::desktop::overlays {

namespace {

constexpr wchar_t kClassName[] = L"PulseDockWindowPreview";
constexpr UINT_PTR kTimerWatch = 1;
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

} // namespace

// ---------------------------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------------------------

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
        // The thumbnail keeps the window's shape inside its box.
        const SIZE src = source_sizes[i];
        const float aspect = (src.cx > 0 && src.cy > 0) ? static_cast<float>(src.cx) / static_cast<float>(src.cy) : 1.6f;
        float tw = box_w, th = box_w / aspect;
        if (th > box_h) { th = box_h; tw = box_h * aspect; }
        tw = std::max(tw, 8.0f);
        th = std::max(th, 8.0f);
        const float bx = cl + cp + (box_w - tw) * 0.5f;
        const float by = ct + cp + title_h + (box_h - th) * 0.5f;
        out.thumbs.push_back(RECT{Px(bx), Px(by), Px(bx + tw), Px(by + th)});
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

    void ReleaseThumbnails() {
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

    bool Show(const DockWindowPreviewRequest& r, bool as_picker = false) {
        if (picking) Close();
        icons.Clear();
        ReleaseThumbnails();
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
        thumbs.assign(shown, nullptr);
        for (size_t i = 0; i < shown; ++i) {
            HWND w = req.windows[i];
            iconic[i] = IsIconic(w) != FALSE;
            if (!req.headless) {
                titles[i] = Title(w);
                sizes[i] = NormalSize(w);
            }
            // A minimised window has nothing live to show. Its last frame does: the one the host captured
            // before it went down, else the one DWM keeps (the taskbar's previews show that), else its icon.
            if (iconic[i] && req.snapshot_fn && req.snapshot_fn(w, snaps[i]) && snaps[i].Valid()) {
                sizes[i] = SIZE{snaps[i].width, snaps[i].height};
                continue;
            }
            snaps[i] = DockPreviewImage{};
            if (req.headless) continue;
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
        layout = compute();
        open = true;
        if (req.headless) return true;
        const RECT& p = layout.panel;
        SetWindowPos(hwnd, HWND_TOPMOST, p.left, p.top, p.right - p.left, p.bottom - p.top,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        for (size_t i = 0; i < layout.shown && i < thumbs.size(); ++i) {
            if (!thumbs[i]) continue;
            DWM_THUMBNAIL_PROPERTIES tp{};
            tp.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
            const RECT& t = layout.thumbs[i];
            tp.rcDestination = RECT{t.left - p.left, t.top - p.top, t.right - p.left, t.bottom - p.top};
            tp.fVisible = TRUE;
            tp.opacity = 255;
            tp.fSourceClientAreaOnly = FALSE;
            DwmUpdateThumbnailProperties(thumbs[i], &tp);
        }
        std::vector<DockPreviewIcons::Source> icon_sources;
        for (size_t i = 0; i < layout.shown; ++i)
            icon_sources.push_back({req.windows[i], !snaps[i].Valid() && (iconic[i] || !thumbs[i])});
        icons.Load(hwnd, icon_sources);
        InvalidateRect(hwnd, nullptr, FALSE);
        SetTimer(hwnd, kTimerWatch, 600, nullptr);
        return true;
    }

    void Close() noexcept {
        open = false;   // hiding an active picker sends WM_ACTIVATE synchronously
        icons.Clear();
        ReleaseThumbnails();
        snaps.clear();
        if (hwnd) {
            KillTimer(hwnd, kTimerWatch);
            ShowWindow(hwnd, SW_HIDE);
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
        if (!open) return;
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

    void Paint(HDC dc) {
        const RECT& p = layout.panel;
        const int w = p.right - p.left, h = p.bottom - p.top;
        if (w <= 0 || h <= 0) return;
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, w, h);
        HGDIOBJ old_bmp = SelectObject(mem, bmp);
        const float s = req.scale;
        const DockPreviewPalette colors{req.dark};
        HBRUSH bg_brush = CreateSolidBrush(colors.background);
        const RECT all{0, 0, w, h};
        FillRect(mem, &all, bg_brush);
        DeleteObject(bg_brush);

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
        if (picking) {
            picker.Paint(mem, windows.size());
        } else if (!IsRectEmpty(&layout.all_windows)) {
            RECT more = local(layout.all_windows);
            auto ob = SelectObject(mem, GetStockObject(DC_BRUSH));
            auto op = SelectObject(mem, GetStockObject(NULL_PEN));
            SetDCBrushColor(mem, hover == kHitAll ? colors.highlight : colors.field);
            RoundRect(mem, more.left, more.top, more.right, more.bottom, radius, radius);
            SelectObject(mem, op);
            SelectObject(mem, ob);
            const auto label = l10n::Get(l10n::StringId::DesktopDockAllWindows) + L" (" + std::to_wstring(windows.size()) + L")";
            SetTextColor(mem, colors.ink);
            DrawTextW(mem, label.c_str(), -1, &more, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
        for (size_t i = 0; i < layout.shown && i < windows.size(); ++i) {
            const RECT card = local(layout.cards[i]);
            if (static_cast<int>(i) == hover) {
                HBRUSH hb = CreateSolidBrush(colors.highlight);
                HGDIOBJ ob = SelectObject(mem, hb);
                HGDIOBJ op = SelectObject(mem, GetStockObject(NULL_PEN));
                RoundRect(mem, card.left, card.top, card.right, card.bottom, radius, radius);
                SelectObject(mem, op);
                SelectObject(mem, ob);
                DeleteObject(hb);
            }
            const int icon_px = Px(16.0f * s);
            const RECT title = local(layout.titles[i]);
            DrawIconEx(mem, title.left - Px(22.0f * s), (title.top + title.bottom - icon_px) / 2, icons.ForPaint(i, windows[i], false),
                       icon_px, icon_px, 0, nullptr, DI_NORMAL);
            RECT tr = title;
            SetTextColor(mem, colors.ink);
            const std::wstring& t = titles[i];
            DrawTextW(mem, t.c_str(), static_cast<int>(t.size()), &tr, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);

            const RECT thumb = local(layout.thumbs[i]);
            if (i < snaps.size() && snaps[i].Valid()) {
                // Minimised, with the frame the host captured before it went down.
                const DockPreviewImage& im = snaps[i];
                BITMAPINFO bi{};
                bi.bmiHeader = {sizeof(BITMAPINFOHEADER), im.width, -im.height, 1, 32, BI_RGB};
                HRGN clip = CreateRoundRectRgn(thumb.left, thumb.top, thumb.right + 1, thumb.bottom + 1, Px(8.0f * s), Px(8.0f * s));
                SelectClipRgn(mem, clip);
                const int old_mode = SetStretchBltMode(mem, HALFTONE);
                SetBrushOrgEx(mem, 0, 0, nullptr);
                StretchDIBits(mem, thumb.left, thumb.top, thumb.right - thumb.left, thumb.bottom - thumb.top, 0, 0, im.width,
                              im.height, im.bgra.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
                SetStretchBltMode(mem, old_mode);
                SelectClipRgn(mem, nullptr);
                DeleteObject(clip);
            } else if (iconic[i] || !thumbs.size() || !thumbs[i]) {
                // Minimised (or DWM refused): a quiet tile with the app's big icon. DWM's kept frame of a
                // minimised window, when it has one, is composed over it.
                HBRUSH bb = CreateSolidBrush(colors.field);
                HGDIOBJ ob = SelectObject(mem, bb);
                HGDIOBJ op = SelectObject(mem, GetStockObject(NULL_PEN));
                RoundRect(mem, thumb.left, thumb.top, thumb.right, thumb.bottom, Px(8.0f * s), Px(8.0f * s));
                SelectObject(mem, op);
                SelectObject(mem, ob);
                DeleteObject(bb);
                const int big = Px(32.0f * s);
                const int cx = (thumb.left + thumb.right) / 2, cy = (thumb.top + thumb.bottom) / 2 - Px(8.0f * s);
                DrawIconEx(mem, cx - big / 2, cy - big / 2, icons.ForPaint(i, windows[i], true), big, big, 0, nullptr, DI_NORMAL);
                if (iconic[i]) {
                    RECT mr{thumb.left, cy + big / 2 + Px(4.0f * s), thumb.right, cy + big / 2 + Px(22.0f * s)};
                    SetTextColor(mem, colors.muted);
                    const std::wstring& m = l10n::Get(l10n::StringId::DockPreviewMinimized);
                    DrawTextW(mem, m.c_str(), static_cast<int>(m.size()), &mr, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
                }
            }
            if (static_cast<int>(i) == hover) {   // × only on the card under the pointer, as on the taskbar
                const RECT cr = local(layout.closes[i]);
                if (hover_close) {
                    HBRUSH rb = CreateSolidBrush(RGB(0xC4, 0x2B, 0x1C));
                    HGDIOBJ ob = SelectObject(mem, rb);
                    HGDIOBJ op = SelectObject(mem, GetStockObject(NULL_PEN));
                    RoundRect(mem, cr.left, cr.top, cr.right, cr.bottom, Px(6.0f * s), Px(6.0f * s));
                    SelectObject(mem, op);
                    SelectObject(mem, ob);
                    DeleteObject(rb);
                }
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
        BitBlt(dc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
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
                hover = hit;
                hover_close = on_close;
                InvalidateRect(hwnd, nullptr, FALSE);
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
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(h, &ps);
            self->Paint(dc);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_TIMER:
            if (wp == kTimerWatch) self->Watch();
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
                self->hover = -1;
                self->hover_close = false;
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        case WM_MOUSEACTIVATE:
            return self->picking ? MA_ACTIVATE : MA_NOACTIVATE;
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
