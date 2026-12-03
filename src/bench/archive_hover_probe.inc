// Included by quick_preview_audit_test.cpp to observe its existing friend surfaces.
#include "../app/app_internal.h"
#include "../app/app_hover_preview.h"

int pulse::ui::QuickPreviewAuditTest::HoverArchive(AppState& s, const wchar_t* report) {
    const auto out = std::filesystem::path(report).parent_path();
    std::ofstream log{std::filesystem::path(report)};
    if (!log) return 2;
    bool passed = true;
    auto check = [&](bool condition, const char* label) {
        log << (condition ? "[PASS] " : "[FAIL] ") << label << std::endl;
        passed &= condition;
        return condition;
    };
    // Captures use the normal archive loader/renderer. As in --shot, the cursor is
    // not sampled on the never-activated desktop; send actual HWND input instead.
    s.appPrefs.preview_trigger = app::kPreviewTriggerHover;
    s.shot.active = true;
    auto paint = [&](HWND h) { RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW); };
    auto wait = [&](auto predicate, DWORD timeout = 10000) {
        const auto until = GetTickCount64() + timeout;
        do {
            MSG msg{};
            while (GetTickCount64() < until && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) { PostQuitMessage(static_cast<int>(msg.wParam)); return false; }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (predicate()) return true;
            MsgWaitForMultipleObjectsEx(0, nullptr, 16, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        } while (GetTickCount64() < until);
        return false;
    };
    auto stage = [&](const wchar_t* name) -> QuickPreviewWindow* {
        auto* tab = ActiveTab(s);
        if (!tab) return nullptr;
        int n = 0;
        for (size_t i = 0; i < tab->EntryCount(); ++i) {
            const auto& entry = tab->EntryAt(i);
            if (entry.is_dir || entry.change_record_only) continue;
            if (entry.name == name) {
                if (!StageHoverPreviewShot(s, n)) return nullptr;
                paint(s.hwnd);
                auto* host = s.hoverArchivePreview.get();
                return host && host->visible() && host->item().name == name ? host : nullptr;
            }
            ++n;
        }
        return nullptr;
    };
    auto ready = [&](QuickPreviewWindow* q) {
        return q && wait([&] {
            paint(q->hwnd());
            return q->visible() && q->native_kind_ == QuickPreviewWindow::NativeKind::Archive &&
                q->archive_.HasData() && q->archive_.tree_rect_.bottom > q->archive_.tree_rect_.top;
        });
    };
    auto snap = [&](QuickPreviewWindow& q, const wchar_t* file) {
        q.compositor_.CaptureNextFrame();
        q.Render();
        return q.compositor_.SaveSnapshot((out / file).c_str());
    };
    auto* q = stage(L"01-many.zip");
    if (!check(ready(q), "hover on real ZIP draws an archive tree in the main window")) return 1;
    auto& a = q->archive_;
    const HWND child = q->hwnd();
    const HWND focus_before = GetFocus();
    auto row = [&](const wchar_t* name) {
        for (size_t i = 0; i < a.visible_.size(); ++i)
            if (a.nodes_[a.visible_[i]].name == name) return static_cast<int>(i);
        return -1;
    };
    auto click = [&](const wchar_t* name, bool arrow = false) {
        const int i = row(name);
        if (i < 0) return false;
        const auto r = a.ItemRect(i);
        const LONG y = static_cast<LONG>((r.top + r.bottom) * .5f);
        for (LONG x = static_cast<LONG>(r.left); x < static_cast<LONG>(r.right); ++x) {
            if (a.RowAt(static_cast<float>(x), static_cast<float>(y)) != i ||
                (arrow ? !a.AtChevron(i, static_cast<float>(x)) : x < (r.left + r.right) * .5f)) continue;
            SendMessageW(child, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
            SendMessageW(child, WM_LBUTTONUP, 0, MAKELPARAM(x, y));
            paint(child);
            return true;
        }
        return false;
    };
    auto wheel = [&](int delta) {
        POINT p{static_cast<LONG>((a.tree_rect_.left + a.tree_rect_.right) * .5f),
                static_cast<LONG>((a.tree_rect_.top + a.tree_rect_.bottom) * .5f)};
        ClientToScreen(child, &p);
        SendMessageW(child, WM_MOUSEWHEEL, MAKEWPARAM(0, delta), MAKELPARAM(p.x, p.y));
        paint(child);
    };
    RECT actual{};
    GetWindowRect(child, &actual);
    MapWindowPoints(nullptr, s.hwnd, reinterpret_cast<POINT*>(&actual), 2);
    const auto assigned = s.renderer.HoverEmbeddedArchiveRect();
    check(GetParent(child) == s.hwnd && EqualRect(&actual, &assigned) && !IsRectEmpty(&actual),
        "visible child uses the card rectangle in its real parent");
    check(a.file_count_ == 162 && a.dir_count_ == 3 && !a.incomplete_, "all 162 files and three folders parsed");
    check(snap(*q, L"zip-top.png"), "capture first archive viewport");
    check(row(L"deep-leaf.txt") == -1 && click(L"level", true) && click(L"deeper", true) &&
        click(L"deep-leaf.txt") && a.SelectedPath() == L"branch\\level\\deeper\\deep-leaf.txt",
        "two real chevron clicks reveal a selectable third-level member");
    wheel(-WHEEL_DELTA);
    check(a.scroll_ > 0.0f, "one real wheel notch moves the archive viewport");
    wheel(-120 * WHEEL_DELTA);
    check(click(L"zz-last.txt") && a.SelectedPath() == L"zz-last.txt",
        "last member is inside the viewport and selectable after scrolling");
    log << "files=" << a.file_count_ << " dirs=" << a.dir_count_ << " scroll=" << a.scroll_
        << " client=" << actual.right-actual.left << "x" << actual.bottom-actual.top << std::endl;
    check(snap(*q, L"zip-bottom.png"), "capture archive scrolled to last member");
    auto* next = stage(L"03-partial.zip");
    auto* latest = stage(L"02-second.zip");
    if (!check(next && ready(latest), "rapid change from large pending archive to second ZIP")) return 1;
    const auto deadline = GetTickCount64() + 500;
    bool clean = true;
    wait([&] {
        clean &= latest->item().name == L"02-second.zip" && latest->archive_.nodes_.size() == 1 &&
                 latest->archive_.nodes_.front().name == L"only-second.txt";
        return !clean || GetTickCount64() >= deadline;
    }, 800);
    check(clean, "late completions do not replace second ZIP or preserve old scroll/selection");
    check(latest->archive_.scroll_ == 0 && !latest->archive_.HasSelection(), "new archive resets viewport and selection");
    next = stage(L"03-partial.zip");
    if (check(ready(next), "over-limit archive renders a bounded listing")) {
        check(next->archive_.incomplete_ && !next->archive_.StateNote().empty() &&
            next->archive_.file_count_ < 20100 && !next->archive_.nodes_.empty(), "incomplete list has a visible explanation");
        log << "partial_files=" << next->archive_.file_count_ << std::endl;
        check(snap(*next, L"partial.png"), "capture partial-list explanation");
    }
    const bool plugin = GetEnvironmentVariableW(L"PULSE_TEST_HOVER_PLUGIN", nullptr, 0) != 0;
    for (auto [name, member, path] : {std::tuple{L"04-seven.7z", L"seven.txt", L"seven.png"},
                                     std::tuple{L"05-rar.rar", L"rar-member.txt", L"rar.png"}}) {
        auto* v = stage(name);
        if (!check(v != nullptr, "plugin-backed format creates a hover host")) continue;
        if (plugin) {
            check(ready(v) && v->native_preview_.HasResult() && v->archive_.nodes_.size() == 1 &&
                v->archive_.nodes_[0].name == member, "installed native provider displays the expected member");
        } else {
            check(wait([&] {
                paint(v->hwnd());
                std::lock_guard lock(v->thumbnails_.mutex_);
                for (const auto& [key, item] : v->thumbnails_.items_) {
                    if (key.starts_with(v->item().path + L"\n") && item.error == L"archive-plugin-required")
                        return v->native_kind_ == QuickPreviewWindow::NativeKind::None && !v->archive_.HasData();
                }
                return false;
            }), "missing provider reports archive-plugin-required instead of an empty listing");
        }
        check(snap(*v, path), "capture provider result or missing-provider message");
    }
    if (plugin) {
        // Switch provider families while the 7z load is in flight, not only after it finished.
        check(stage(L"04-seven.7z") && ready(stage(L"02-second.zip")) &&
            q->archive_.nodes_.size() == 1 && q->archive_.nodes_[0].name == L"only-second.txt" &&
            !q->native_preview_.HasResult(), "ZIP supersedes pending native 7z result");
        check(stage(L"03-partial.zip") && ready(stage(L"04-seven.7z")) &&
            q->native_preview_.HasResult() && q->archive_.nodes_.size() == 1 &&
            q->archive_.nodes_[0].name == L"seven.txt", "native 7z supersedes pending built-in ZIP result");
    }
    SetFocus(child);
    check(GetFocus() == child && q->visible(), "focus can enter the live archive before dismissal");
    s.shot.active = false;
    SendMessageW(s.hwnd, WM_MOUSELEAVE, 0, 0);
    paint(s.hwnd);
    check(!s.hoverPreview.visible && !q->visible(), "leaving archive card dismisses the child and card");
    check(!IsChild(child, GetFocus()) && GetFocus() != child && GetCapture() != child, "dismissal releases child focus and capture");
    log << "focus_before=" << focus_before << " focus_after=" << GetFocus() << std::endl;
    s.shot.active = true;
    if (!check(stage(L"01-many.zip") != nullptr, "locate a real list row for the dwell input")) return 1;
    const POINT row_point = s.hoverPoint;
    HideHoverPreview(s);
    s.shot.active = false;
    SendMessageW(s.hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(row_point.x, row_point.y));
    const bool foreground = GetForegroundWindow() == s.hwnd;
    SendMessageW(s.hwnd, WM_TIMER, kTimerHoverPreview, 0);
    paint(s.hwnd);
    if (foreground)
        check(s.hoverPreview.visible && s.hoverPreview.archive_open, "production row input and dwell timer open archive");
    else
        log << "[SKIP] physical dwell: non-input private desktop does not own foreground" << std::endl;
    return passed ? 0 : 1;
}

int RunArchiveHoverProbe(pulse::AppState& s, const wchar_t* report) {
    return pulse::ui::QuickPreviewAuditTest::HoverArchive(s, report);
}
