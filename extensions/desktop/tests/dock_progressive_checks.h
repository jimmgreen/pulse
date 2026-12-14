#pragma once

// Capture the window's own GDI layer before any preview handoffs. DWM's
// composited surface is deliberately not part of this bitmap.
static bool CapturePreviewPanel(HWND hwnd, const wchar_t* name, const RECT* repaint = nullptr) {
    wchar_t dir[MAX_PATH]{};
    const auto len = GetEnvironmentVariableW(L"PULSE_PREVIEW_ART", dir, MAX_PATH);
    if (!len && !repaint) return true;
    RECT rc{};
    if (len >= MAX_PATH || !GetClientRect(hwnd, &rc) || IsRectEmpty(&rc)) return false;
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return false;
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), rc.right, -rc.bottom, 1, 32, BI_RGB};
    void* bits{};
    HBITMAP image = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!image) {
        DeleteDC(dc);
        return false;
    }
    const auto previous = SelectObject(dc, image);
    SendMessageW(hwnd, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT);
    GdiFlush();
    bool saved = true;
    if (repaint) {
        // A non-origin clip exercises device coordinates in the snapshot's round mask.
        auto* pixels = static_cast<uint32_t*>(bits);
        const size_t size = static_cast<size_t>(rc.right) * rc.bottom;
        const std::vector<uint32_t> before(pixels, pixels + size);
        const RECT clip = *repaint;
        // The DC may report COMPLEXREGION even for a rectangular intersection.
        // Check the actual clip and its bounds, then verify the pixels were erased.
        HRGN requested = CreateRectRgnIndirect(&clip), applied = CreateRectRgn(0, 0, 0, 0);
        RECT bounds{};
        const bool selected = requested && applied && SelectClipRgn(dc, requested) != ERROR &&
                              GetClipRgn(dc, applied) == 1 && EqualRgn(requested, applied);
        const int kind = selected ? GetRgnBox(applied, &bounds) : ERROR;
        if (requested) DeleteObject(requested);
        if (applied) DeleteObject(applied);
        const size_t center = static_cast<size_t>((clip.top + clip.bottom) / 2) * rc.right + (clip.left + clip.right) / 2;
        const bool erased = PatBlt(dc, 0, 0, rc.right, rc.bottom, BLACKNESS) && GdiFlush() &&
                            (pixels[center] & 0xFFFFFFu) == 0 && before[center] != pixels[center];
        SendMessageW(hwnd, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT);
        GdiFlush();
        const auto colored = std::count_if(before.begin(), before.end(), [](uint32_t rgb) {
            return (rgb & 0xFFFFFFu) == 0x4573B4u;
        });
        const auto diff = std::mismatch(before.begin(), before.end(), pixels);
        saved = selected && kind == SIMPLEREGION && EqualRect(&clip, &bounds) && erased &&
                diff.first == before.end() && colored > 100;
        if (!saved) {
            const auto off = static_cast<size_t>(diff.first - before.begin());
            std::printf("[SNAPSHOT] clip=%ld,%ld,%ld,%ld kind=%d filled=%lld center=%08x delta=%zu,%zu %08x/%08x\n",
                        clip.left, clip.top, clip.right, clip.bottom, kind, static_cast<long long>(colored),
                        before[center],
                        off % rc.right, off / rc.right, off < size ? before[off] : 0, off < size ? pixels[off] : 0);
        }
    }
    SelectObject(dc, previous);
    DeleteDC(dc);
    if (name && len) saved = saved && overlays::DockNameTipTestAccess::WritePng(
        image, WICBitmapIgnoreAlpha, std::filesystem::path(dir) / name);
    DeleteObject(image);
    return saved;
}

bool DesktopPreviewHostTestPeer::ProgressiveChecks(DesktopHostSession& host, const std::vector<HWND>& sources) {
    const auto check = [](bool ok, const char* what) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
        return ok;
    };
    const auto calls = [](trace::Stage stage) {
        return (*trace::active)[static_cast<size_t>(stage)].calls;
    };
    using Stage = trace::Stage;
    const auto geo = host.BuildDockStackRequest(0);
    overlays::DockWindowPreviewRequest req{};
    req.key = L"sample:many";
    req.work_screen = geo.work_screen;
    req.icon_screen = geo.icon_screen;
    req.windows.assign(sources.begin(), sources.begin() + 15);
    // Exercise the full visible budget even if the machine has a small monitor.
    req.work_screen.right = req.work_screen.left + 2200;
    req.scale = 1.f;
    auto& preview = host.dock_preview_;
    preview.Close();
    const auto active = GetActiveWindow(), focus = GetFocus();
    const auto panel = calls(Stage::PreviewPanel), first = calls(Stage::PreviewFirst);
    const auto complete = calls(Stage::PreviewComplete), steps = calls(Stage::PreviewStep);
    const auto registered = calls(Stage::PreviewRegister), updated = calls(Stage::PreviewUpdate);
    if (!check(preview.Show(req) && preview.IsOpenFor(req.key) && IsWindowVisible(preview.Hwnd()) &&
               preview.Layout().shown == 12 && !IsRectEmpty(&preview.Layout().all_windows) &&
               calls(Stage::PreviewPanel) == panel + 1 && calls(Stage::PreviewUpdate) == updated &&
               calls(Stage::PreviewComplete) == complete, "12-card panel paints before any live thumbnail update"))
        return false;
    const auto layout = preview.Layout();
    const HWND hwnd = preview.Hwnd();
    const auto pump = [&](auto finished, DWORD ms = 5000) {
        const auto end = GetTickCount64() + ms;
        while (!finished() && GetTickCount64() < end) {
            MSG msg{};
            if (PeekMessageW(&msg, hwnd, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
            else Sleep(1);
        }
        return finished();
    };
    if (!check(pump([&] { return calls(Stage::PreviewStep) > steps; }) &&
               calls(Stage::PreviewUpdate) == updated + 1 && calls(Stage::PreviewFirst) == first + 1 &&
               calls(Stage::PreviewComplete) == complete, "first DWM frame yields to input before the group finishes"))
        return false;
    const auto center = [](const RECT& rect, const RECT& p) {
        return MAKELPARAM((rect.left + rect.right) / 2 - p.left, (rect.top + rect.bottom) / 2 - p.top);
    };
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, center(layout.cards[8], layout.panel));
    if (!check(pump([&] { return calls(Stage::PreviewComplete) > complete; }) &&
               calls(Stage::PreviewRegister) == registered + 12 && calls(Stage::PreviewUpdate) == updated + 12 &&
               calls(Stage::PreviewStep) == steps + 12 && calls(Stage::PreviewFirst) == first + 1 &&
               preview.Windows() == req.windows && GetActiveWindow() == active && GetFocus() == focus,
               "only visible sources reach DWM and completion does not take focus")) return false;
    const auto& live = preview.Layout();
    bool fixed = live.shown == layout.shown && EqualRect(&layout.panel, &live.panel);
    for (size_t i = 0; fixed && i < live.shown; ++i) {
        RECT clipped{};
        fixed = EqualRect(&layout.cards[i], &live.cards[i]) && EqualRect(&layout.closes[i], &live.closes[i]) &&
                IntersectRect(&clipped, &live.cards[i], &live.thumbs[i]) && EqualRect(&clipped, &live.thumbs[i]);
    }
    if (!check(fixed, "all preview targets stay fixed while aspect ratios arrive")) return false;
    const auto reuse = calls(Stage::PreviewReuse);
    preview.HideAfterHover();
    if (!check(preview.Show(req) && calls(Stage::PreviewReuse) == reuse + 1 &&
               calls(Stage::PreviewRegister) == registered + 12 && calls(Stage::PreviewUpdate) == updated + 12,
               "a complete progressive group reopens without any new DWM registrations or updates")) return false;
    preview.Close();

    const auto cancel = calls(Stage::PreviewCancel);
    auto next = req;
    next.key = L"sample:replacement";
    next.windows = {sources[4], sources[3]};
    for (int i = 0; i < 10; ++i) {
        if (!preview.Show(req) || !preview.Show(next)) return false;
    }
    const auto drain = [&] {
        const auto end = GetTickCount64() + 80;
        return pump([&] { return GetTickCount64() >= end; });
    };
    const auto current = calls(Stage::PreviewUpdate);
    if (!check(drain() && calls(Stage::PreviewCancel) == cancel + 10 && preview.IsOpenFor(next.key) &&
               preview.Windows() == next.windows && calls(Stage::PreviewUpdate) == current,
               "ten rapid replacements ignore deliveries from older groups")) return false;
    if (!preview.Show(req)) return false;
    preview.HideAfterHover();
    if (!check(drain() && !preview.IsOpen() && !IsWindowVisible(hwnd) &&
               calls(Stage::PreviewCancel) == cancel + 11 && calls(Stage::PreviewUpdate) == current,
               "leaving a pending preview cancels work without retaining or reopening it")) return false;

    const HWND transient = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"Transient", WS_OVERLAPPEDWINDOW,
                                            48, 48, 320, 240, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!transient) return false;
    ShowWindow(transient, SW_SHOWNOACTIVATE);
    auto vanishing = req;
    vanishing.windows.insert(vanishing.windows.begin(), transient);
    const bool opened = preview.Show(vanishing);
    const auto before_refresh = calls(Stage::PreviewComplete);
    if (!check(DestroyWindow(transient) && opened &&
               pump([&] { return calls(Stage::PreviewComplete) > before_refresh; }) &&
               preview.Windows() == req.windows && calls(Stage::PreviewUpdate) == current + 12,
               "a destroyed pending source is removed before display and its neighbors are rebuilt")) return false;
    preview.Close();

    // Own the callbacks so no test click can activate or close another program.
    HWND activated{}, closed{};
    overlays::DockWindowPreview click;
    click.SetActivateHandler([&](HWND w) { activated = w; });
    click.SetCloseHandler([&](HWND w) { closed = w; });
    if (!click.Show(req)) return false;
    SendMessageW(click.Hwnd(), WM_MBUTTONUP, 0, center(layout.cards[4], layout.panel));
    if (!check(closed == req.windows[4] && click.Windows().size() + 1 == req.windows.size() &&
               click.Windows()[4] == req.windows[5], "middle click targets the pending card and refills the gap")) return false;
    SendMessageW(click.Hwnd(), WM_LBUTTONUP, 0, center(layout.cards[4], layout.panel));
    if (!check(activated == req.windows[5] && !click.IsOpen(), "clicking before delivery activates the new occupant")) return false;

    SetWindowTextW(sources[0], L"项目计划 · 进度与任务分配 — December.xlsx");
    SetWindowTextW(sources[1], L"Design & review");
    SetWindowTextW(sources[2], L"会议纪要.docx");
    req.windows.resize(5);
    for (const auto edge : {0, 1, 2}) {
        req.dock_edge = static_cast<uint8_t>(edge);
        req.scale = 1.f + .5f * edge;
        req.dark = edge != 1;
        req.work_screen = {0, 0, 1080, 1080};
        req.icon_screen = edge == 0 ? RECT{510, 1000, 570, 1060} :
                          edge == 1 ? RECT{0, 510, 60, 570} : RECT{1020, 510, 1080, 570};
        if (!preview.Show(req)) return false;
        const auto& pending = preview.Layout();
        RECT clip{};
        bool fit = pending.shown > 2 && IntersectRect(&clip, &req.work_screen, &pending.panel) &&
                   EqualRect(&clip, &pending.panel);
        for (size_t i = 0; fit && i < pending.shown; ++i)
            fit = pending.titles[i].right < pending.closes[i].left && !IsRectEmpty(&pending.titles[i]) &&
                  pending.titles[i].bottom < pending.thumbs[i].top;
        if (!check(fit && pending.shown <= req.windows.size() &&
                   (pending.shown == req.windows.size()) == (IsRectEmpty(&pending.all_windows) != FALSE),
                   edge == 0 ? "96 DPI dark bottom panel fits mixed long titles" :
                   edge == 1 ? "144 DPI light left panel protects the close button" :
                               "192 DPI dark right panel reserves overflow space")) return false;
        SendMessageW(hwnd, WM_MOUSEMOVE, 0, center(edge == 1 ? pending.closes[1] : pending.cards[1], pending.panel));
        if (!CapturePreviewPanel(hwnd, edge == 0 ? L"bottom-96.png" : edge == 1 ? L"left-144.png" : L"right-192.png"))
            return false;
        preview.Close();
    }

    // Four live neighbors and a cached, minimized card use different aspect ratios.
    req.work_screen = {0, 0, 1600, 1080};
    req.icon_screen = {770, 1000, 830, 1060};
    req.dock_edge = 0;
    req.scale = 1.5f;
    req.snapshot_fn = [&](HWND w, overlays::DockPreviewImage& image) {
        if (w != sources[2]) return false;
        image.width = 80;
        image.height = 100;
        image.bgra.assign(8000, 0xFF4573B4u);
        return true;
    };
    ShowWindow(sources[2], SW_SHOWMINNOACTIVE);
    const auto before_mixed = calls(Stage::PreviewUpdate), ready = calls(Stage::PreviewComplete);
    bool mixed = preview.Show(req) && preview.ShowsSnapshot(2) && preview.Layout().shown == 5;
    if (mixed) {
        const auto& boxes = preview.Layout();
        RECT damage = boxes.cards[2];
        damage.top = boxes.thumbs[2].top;
        OffsetRect(&damage, -boxes.panel.left, -boxes.panel.top);
        mixed = CapturePreviewPanel(hwnd, nullptr, &damage) &&
                pump([&] { return calls(Stage::PreviewComplete) > ready; }) &&
                calls(Stage::PreviewUpdate) == before_mixed + 4 && preview.ShowsSnapshot(2);
    }
    if (!mixed) {
        std::printf("[SNAPSHOT] minimized=%d snapshot=%d shown=%zu completed=%u updates=%u\n",
                    !!IsIconic(sources[2]), preview.ShowsSnapshot(2), preview.Layout().shown,
                    calls(Stage::PreviewComplete) - ready, calls(Stage::PreviewUpdate) - before_mixed);
    }
    preview.Close();
    if (!check(mixed, "clipped snapshot exactly matches full repaint while the other four windows load")) return false;

    render::DockWindowSnapshot frame{1199, 673, {}, {}};
    frame.pixels.assign(1199 * 673, 0xff4573b4u);
    for (size_t i = 0; i < frame.pixels.size(); i += 91) frame.pixels[i] = 0xff97ca62u;
    render::CachedDockSnapshot cached(frame);
    if (!check(cached.CompactAsync() && pump([&] { return !cached.Packing(); }),
               "a minimized preview starts from a compressed, odd-sized frame")) return false;
    overlays::DockPreviewImage card;
    if (!check(cached.ShareTo(card.width, card.height, card.shared) && card.Valid() && card.bgra.empty(),
               "preview layout takes only a shared reference to the full-size picture")) return false;
    const RECT target{63, 51, 354, 214};
    std::vector<uint32_t> buffer;
    const auto* first_pixels = card.PixelsFor(target, buffer);
    if (!check(first_pixels && card.width == 291 && card.height == 163 && !card.shared.Size() &&
                   card.bgra.size() == 291 * 163 && cached.Restore().pixels == frame.pixels,
               "first paint retains only the thumbnail and leaves full-resolution restore intact")) return false;
    buffer.clear();
    if (!check(card.PixelsFor(target, buffer) == first_pixels && buffer.empty(),
               "repainting the same thumbnail needs no decode buffer")) return false;

    req.windows = {sources[2]};
    req.thumb_factor = 1.8f;
    req.snapshot_fn = [&](HWND, overlays::DockPreviewImage& image) {
        return cached.ShareTo(image.width, image.height, image.shared);
    };
    bool enlarged = preview.Show(req) && preview.ShowsSnapshot(0);
    if (enlarged) {
        cached = {};
        const auto& boxes = preview.Layout();
        RECT damage = boxes.thumbs[0];
        OffsetRect(&damage, -boxes.panel.left, -boxes.panel.top);
        enlarged = CapturePreviewPanel(hwnd, nullptr, &damage);
    }
    preview.Close();
    if (!check(enlarged, "a large flow preview repaints identically after the host drops its source")) return false;

    // Several cards borrowing the same source must each retain their own
    // fitted result, even when an uneven row rounds their sizes differently.
    cached = render::CachedDockSnapshot(std::move(frame));
    req.windows = {sources[0], sources[1], sources[2]};
    req.thumb_factor = 1.0f;
    req.scale = 1.35f;
    ShowWindow(sources[0], SW_SHOWMINNOACTIVE);
    ShowWindow(sources[1], SW_SHOWMINNOACTIVE);
    bool group = preview.Show(req) && preview.Layout().shown == 3;
    for (size_t i = 0; group && i < 3; ++i) {
        const auto& boxes = preview.Layout();
        RECT damage = boxes.thumbs[i];
        OffsetRect(&damage, -boxes.panel.left, -boxes.panel.top);
        group = preview.ShowsSnapshot(i) && CapturePreviewPanel(hwnd, nullptr, &damage);
    }
    preview.Close();
    for (size_t i = 0; i < 3; ++i) ShowWindow(sources[i], SW_SHOWNOACTIVATE);
    return check(group, "three minimized cards reuse the same frame and repaint their own clips");
}
