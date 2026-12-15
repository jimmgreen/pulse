// tray_sidebar_probe.cpp - live check of the sidebar v3 staging tray
// (pulse_staging_tray_v3: hidden / hint strip / drop layer / compact card /
// floated strip). Isolated instances only:
//   pulse.exe --test-instance with PULSE_TEST_DATA_DIR, PULSE_TEST_STAGING_SHELF=1
//   and PULSE_TEST_TRAY_SIDEBAR=<log path>.
// Drives the real window: StagePaths, the renderer's hit test, WM_LBUTTONDOWN
// through the press handler, ResolveDropTarget / DropExecute for the drop
// layer, the Floating Shelf controller. Saves one PNG per state beside the log.
#include "app_internal.h"
#include "app_input.h"
#include "app_navigation.h"
#include "app_ops_ui.h"
#include "app_runtime.h"
#include "app_messages.h"
#include "staging_shelf_controller.h"
#include "../ui/ui_renderer.h"
#include <dwmapi.h>
#include <wincodec.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <type_traits>
#include <vector>

// Like button_release_test.cpp: compiled unconditionally (the hooks define is
// per-source), dispatched from app_main only under PULSE_WITH_TEST_HOOKS.
using namespace pulse;
void Render(pulse::AppState&);

namespace {
// This process's Floating Shelf window (the user's own Pulse has one too).
HWND OwnFloatingShelf() {
    struct Find { HWND hwnd = nullptr; } f;
    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        wchar_t cls[64]{};
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid != GetCurrentProcessId() || !IsWindowVisible(hwnd) || !GetClassNameW(hwnd, cls, 64) ||
            wcscmp(cls, L"PulseFloatingShelfWindow") != 0) return TRUE;
        reinterpret_cast<Find*>(lp)->hwnd = hwnd;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&f));
    return f.hwnd;
}
// Screen pixels of a visible top-level window into a PNG (as search_flow_test).
bool CaptureWindowPng(HWND hwnd, const std::filesystem::path& path) {
    RECT r{};
    if (!hwnd || !IsWindowVisible(hwnd) || !GetWindowRect(hwnd, &r)) return false;
    const int w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return false;
    DwmFlush();
    HDC screen = GetDC(nullptr);
    HDC memory = CreateCompatibleDC(screen);
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = w;
    info.bmiHeader.biHeight = -h;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (memory && bitmap) {
        const auto previous = SelectObject(memory, bitmap);
        ok = BitBlt(memory, 0, 0, w, h, screen, r.left, r.top, SRCCOPY | CAPTUREBLT) != FALSE;
        SelectObject(memory, previous);
        if (ok) {
            ui::ComPtr<IWICImagingFactory> factory;
            ui::ComPtr<IWICBitmap> source;
            ui::ComPtr<IWICStream> stream;
            ui::ComPtr<IWICBitmapEncoder> encoder;
            ui::ComPtr<IWICBitmapFrameEncode> frame;
            WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
            ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                            IID_PPV_ARGS(&factory))) &&
                SUCCEEDED(factory->CreateBitmapFromHBITMAP(bitmap, nullptr, WICBitmapIgnoreAlpha, &source)) &&
                SUCCEEDED(factory->CreateStream(&stream)) &&
                SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
                SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
                SUCCEEDED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache)) &&
                SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
                SUCCEEDED(frame->SetSize(static_cast<UINT>(w), static_cast<UINT>(h))) &&
                SUCCEEDED(frame->SetPixelFormat(&format)) && SUCCEEDED(frame->WriteSource(source.get(), nullptr)) &&
                SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
        }
    }
    if (bitmap) DeleteObject(bitmap);
    if (memory) DeleteDC(memory);
    if (screen) ReleaseDC(nullptr, screen);
    return ok;
}
}  // namespace

int RunTraySidebarTest(AppState& s, const wchar_t* output) {
    namespace fsys = std::filesystem;
    std::ofstream log{fsys::path(output)};
    int failures = 0;
    auto check = [&](bool ok, const std::string& label) {
        log << (ok ? "[PASS] " : "[FAIL] ") << label << std::endl;
        if (!ok) ++failures;
    };
    if (!s.isolatedTest) { check(false, "isolated instance required"); return 1; }
    // --shot skips StartStagingShelf at WM_CREATE; this fixture asks for it.
    if (!s.core.staging_shelf && GetEnvironmentVariableW(L"PULSE_TEST_STAGING_SHELF", nullptr, 0)) StartStagingShelf(s);
    if (!s.core.staging_shelf) { check(false, "PULSE_TEST_STAGING_SHELF started the Floating Shelf controller"); return 1; }
    // New profile (no app.json): the empty tray hides. An existing app.json keeps
    // its value: FromJson reads a missing key as false. Without SELFTEST the test
    // instance reads the real app.json read-only, so only log what it loaded.
    check(std::remove_cvref_t<decltype(s.appPrefs)>{}.tray_hide_when_empty, "new profiles default to a hidden empty tray");
    {
        auto legacy = std::remove_cvref_t<decltype(s.appPrefs)>{};
        legacy.persist = false;
        check(legacy.FromJson(L"{\"version\":1}") && !legacy.tray_hide_when_empty,
              "an existing app.json without the key keeps the visible hint strip");
    }
    log << "loaded tray_hide_when_empty=" << (s.appPrefs.tray_hide_when_empty ? 1 : 0)
        << " had_file=" << (s.appPrefs.had_file ? 1 : 0) << std::endl;
    s.appPrefs.persist = false;  // nothing below saves app.json
    s.appPrefs.tray_hide_when_empty = true;

    const fsys::path dir = fsys::path(output).parent_path();
    const fsys::path fixture = dir / L"tray_fixture";
    std::error_code ec;
    fsys::remove_all(fixture, ec);
    fsys::create_directories(fixture / L"src", ec);
    fsys::create_directories(fixture / L"dest", ec);
    auto touch = [&](const wchar_t* name) {
        const fsys::path p = fixture / L"src" / name;
        std::ofstream(p) << "pulse tray fixture";
        return p.wstring();
    };
    const std::vector<std::wstring> staged = {touch(L"brief.docx"), touch(L"cover.psd"), touch(L"notes.txt")};
    const std::wstring moved = touch(L"draft.pdf");
    const std::vector<std::wstring> dropped = {touch(L"drop-a.xlsx"), touch(L"drop-b.zip")};
    const std::vector<std::wstring> dropped_move = {touch(L"drop-c.txt")};

    auto pump = [&](int ms) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        MSG msg{};
        while (std::chrono::steady_clock::now() < until) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            ProcessPendingResults(s);
            Render(s);
            Sleep(12);
        }
    };
    const float sc = s.scale;
    auto tray = [&] {
        const ui::WindowViewModel vm = BuildVm(s, false);
        return s.renderer.StagingTrayRect(vm, static_cast<float>(s.compositor.Width()),
                                          static_cast<float>(s.compositor.Height()));
    };
    auto hit_at = [&](float x, float y) {
        const ui::WindowViewModel vm = BuildVm(s, false);
        const D2D1_RECT_F rect = D2D1::RectF(0, 0, static_cast<float>(s.compositor.Width()),
                                             static_cast<float>(s.compositor.Height()));
        return s.renderer.HitTest(vm, rect, x, y);
    };
    auto is_hit = [&](float x, float y, ui::TrayShelfHit want) {
        const auto h = hit_at(x, y);
        return h.region == ui::HitTestResult::TrayShelf && h.index == static_cast<int>(want);
    };
    auto move_to = [&](float x, float y) {
        SendMessageW(s.hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(static_cast<int>(x), static_cast<int>(y)));
    };
    auto click = [&](float x, float y) {
        const LPARAM at = MAKELPARAM(static_cast<int>(x), static_cast<int>(y));
        SendMessageW(s.hwnd, WM_MOUSEMOVE, 0, at);
        SendMessageW(s.hwnd, WM_LBUTTONDOWN, MK_LBUTTON, at);
        SendMessageW(s.hwnd, WM_LBUTTONUP, 0, at);
    };
    auto shot = [&](const wchar_t* name) {
        Render(s);
        Render(s);  // both flip-model buffers
        const fsys::path png = dir / name;
        check(s.compositor.SaveSnapshot(png.c_str()), "capture " + png.filename().string());
        const auto r = tray();
        log << "screenshot=" << png.string() << " tray=" << r.left << "," << r.top << "," << r.right << ","
            << r.bottom << " scale=" << sc << std::endl;
    };
    auto stage_is = [&](ui::TrayStage st) { return s.trayShelf.stage == static_cast<int>(st); };
    auto height_near = [&](float dip) { return std::abs(s.trayShelf.height - dip) < 0.6f; };

    NavigateTo(s, (fixture / L"dest").wstring());
    pump(900);
    move_to(5.0f, 5.0f);

    // 1. Empty, default: no tray at all.
    pump(500);
    check(stage_is(ui::TrayStage::Strip) && height_near(0.0f), "empty tray folds to 0 dip by default");
    {
        const auto r = tray();
        check(r.bottom - r.top < 1.0f, "hidden tray takes no sidebar space");
    }
    shot(L"tray-1-hidden.png");

    // 2. Setting: keep the 32 dip hint strip (42 with padding).
    s.appPrefs.tray_hide_when_empty = false;
    pump(700);
    check(stage_is(ui::TrayStage::Strip) && height_near(42.0f), "hint strip is 32 dip + 5 dip padding");
    {
        const auto r = tray();
        check(is_hit((r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f, ui::TrayShelfHit::Strip),
              "hit test: hint strip");
    }
    shot(L"tray-2-hint.png");

    // 3. Compact card: three copies + one move.
    StagePaths(s, staged, false);
    StagePaths(s, {moved}, true);
    pump(900);
    check(stage_is(ui::TrayStage::Shelf) && height_near(98.0f), "compact card is 88 dip + padding");
    check(!s.trayView.open, "sidebar never opens the old in-panel list");
    {
        const ui::WindowViewModel vm = BuildVm(s, false);
        check(vm.tray_deck.total_count == 4, "card counts 4 staged items");
        check(vm.tray_deck.staged_move_count == 1, "card shows 1 move-staged item");
        check(vm.tray_deck.fan.size() == 3, "stack shows the newest three");
        check(!vm.tray_deck.target.empty(), "release names the current folder");
    }
    D2D1_RECT_F r = tray();
    const float L = r.left + 5.0f * sc, R = r.right - 5.0f * sc, T = r.top + 5.0f * sc;
    const float il = L + 8.0f * sc, ir = R - 7.0f * sc, r1 = T + 7.0f * sc, r2 = r1 + 44.0f * sc;
    const float fan_x = il + 22.0f * sc, fan_y = r1 + 19.0f * sc;
    const float clear_x = ir + 2.0f * sc - 12.0f * sc, act_y = r1 + 11.0f * sc;
    const float popout_x = clear_x - 24.0f * sc, expand_x = clear_x - 48.0f * sc;
    const float go_x = (il + ir - 30.0f * sc) * 0.5f, dd_x = ir - 15.0f * sc, row2_y = r2 + 15.0f * sc;
    check(is_hit(fan_x, fan_y, ui::TrayShelfHit::Fan), "hit test: stack");
    check(is_hit(clear_x, act_y, ui::TrayShelfHit::Clear), "hit test: clear");
    check(is_hit(popout_x, act_y, ui::TrayShelfHit::Popout), "hit test: tear off");
    check(is_hit(expand_x, act_y, ui::TrayShelfHit::Expand), "hit test: expand");
    check(is_hit(go_x, row2_y, ui::TrayShelfHit::Release), "hit test: release");
    check(is_hit(dd_x, row2_y, ui::TrayShelfHit::ReleaseMenu), "hit test: release menu");
    shot(L"tray-3-card.png");
    // The real cursor is elsewhere, so pumping would deliver WM_MOUSELEAVE and
    // drop the hover; check and capture right after the synthetic move.
    move_to(go_x, row2_y);
    check(s.hoverRegion == static_cast<int>(ui::HitTestResult::TrayShelf),
          "hovering the card hovers the tray shelf");
    shot(L"tray-4-card-hover.png");
    pump(200);

    // ✕ clears (undoable); the snack's 撤销 puts the items back.
    click(clear_x, act_y);
    pump(700);
    check(TrayItemTotalCount(s.tray) == 0, "clear button empties the active shelf");
    check(stage_is(ui::TrayStage::Strip), "cleared tray returns to the hint strip");
    SendMessageW(s.hwnd, WM_TRAY_RESTORE, 0, 0);
    pump(700);
    check(TrayItemTotalCount(s.tray) == 4, "undo restores the 4 items");
    move_to(5.0f, 5.0f);
    pump(200);

    // 4. Drop layer through the real OLE target path (client coordinates).
    r = tray();
    const POINT over{static_cast<LONG>((r.left + r.right) * 0.5f), static_cast<LONG>(r.top + 30.0f * sc)};
    const DWORD allowed = DROPEFFECT_COPY | DROPEFFECT_MOVE;
    ResolveDropTarget(s, dropped, over, 0, allowed, DROPEFFECT_COPY);
    pump(500);
    ResolveDropTarget(s, dropped, over, 0, allowed, DROPEFFECT_COPY);
    pump(400);
    check(stage_is(ui::TrayStage::Drop), "dragging files over the window shows the drop layer");
    check(s.trayShelf.height >= 91.5f, "drop layer has room for halves + shelf chips");
    r = tray();
    const POINT left_half{static_cast<LONG>(r.left + (r.right - r.left) * 0.25f), static_cast<LONG>(r.top + 30.0f * sc)};
    const POINT right_half{static_cast<LONG>(r.left + (r.right - r.left) * 0.75f), static_cast<LONG>(r.top + 30.0f * sc)};
    const POINT new_chip{static_cast<LONG>(r.left + 5.0f * sc + 6.0f * sc + 12.0f * sc),
                         static_cast<LONG>(r.bottom - 5.0f * sc - 13.0f * sc)};
    ResolveDropTarget(s, dropped, left_half, 0, allowed, DROPEFFECT_COPY);
    pump(250);
    check(s.dropTray && !s.dropTrayMove && s.dropTrayShelf == 0, "left half = copy into the active shelf");
    shot(L"tray-5-drop.png");
    ResolveDropTarget(s, dropped, right_half, 0, allowed, DROPEFFECT_COPY);
    pump(250);
    check(s.dropTray && s.dropTrayMove, "right half = stage as move");
    ResolveDropTarget(s, dropped, new_chip, 0, allowed, DROPEFFECT_COPY);
    pump(250);
    check(s.dropTray && s.dropTrayShelf == 2, "chip row: ＋ 新架 under the cursor");
    {
        const auto h = hit_at(static_cast<float>(new_chip.x), static_cast<float>(new_chip.y));
        check(h.region == ui::HitTestResult::TrayShelf && h.index == static_cast<int>(ui::TrayShelfHit::DropNewShelf) &&
              h.sub_index == 2, "hit test: ＋ 新架 chip");
    }
    shot(L"tray-6-drop-newshelf.png");
    const size_t shelves_before = s.tray.shelves().size();
    const uint64_t active_before = s.tray.active_shelf_id();
    DropExecute(s, dropped, new_chip, 0, allowed, DROPEFFECT_COPY);
    ClearDropFeedback(s);
    pump(700);
    check(s.tray.shelves().size() == shelves_before + 1, "drop on ＋ 新架 creates a shelf");
    check(s.tray.active_shelf_id() == active_before && TrayItemTotalCount(s.tray) == 4,
          "the active shelf stays and keeps its 4 items");
    if (s.tray.shelves().size() == shelves_before + 1) {
        int in_new = 0;
        for (const auto& b : s.tray.shelves().back().batches) in_new += static_cast<int>(b.items.size());
        check(in_new == 2, "the new shelf holds the 2 dropped files");
    }
    // Into the active shelf as move (right half).
    ResolveDropTarget(s, dropped_move, over, 0, allowed, DROPEFFECT_COPY);
    pump(500);
    r = tray();
    const POINT right_now{static_cast<LONG>(r.left + (r.right - r.left) * 0.75f), static_cast<LONG>(r.top + 30.0f * sc)};
    ResolveDropTarget(s, dropped_move, right_now, 0, allowed, DROPEFFECT_COPY);
    pump(250);
    check(s.dropTray && s.dropTrayShelf == 0 && s.dropTrayMove, "now over the move half");
    shot(L"tray-7-drop-chips.png");
    DropExecute(s, dropped_move, right_now, 0, allowed, DROPEFFECT_COPY);
    ClearDropFeedback(s);
    pump(800);
    check(TrayItemTotalCount(s.tray) == 5 && !s.tray.batches().empty() && s.tray.batches().back().move_intent,
          "move half stages a move batch in the active shelf");
    check(stage_is(ui::TrayStage::Shelf) && height_near(98.0f), "after the drop the card is back at 88 dip");

    // 5. Tear off (↗ on the card): the sidebar keeps the 32 dip floated strip.
    r = tray();
    move_to(fan_x, fan_y);
    pump(200);
    click(popout_x, act_y);
    pump(900);
    check(StagingShelfVisible(s), "tear-off shows the Floating Shelf");
    check(stage_is(ui::TrayStage::Floated) && height_near(42.0f), "sidebar shows the floated strip (32 dip)");
    r = tray();
    check(is_hit((r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f, ui::TrayShelfHit::Dock), "hit test: dock strip");
    shot(L"tray-8-floated.png");
    click(r.right - 5.0f * sc - 16.0f * sc, (r.top + r.bottom) * 0.5f);
    pump(900);
    check(!StagingShelfVisible(s), "dock button hides the Floating Shelf");
    check(stage_is(ui::TrayStage::Shelf), "docked: the compact card is back");

    // 6. Expand opens the Floating Shelf expanded, never the old sidebar list.
    r = tray();
    move_to(fan_x, fan_y);
    pump(200);
    click(expand_x, act_y);
    pump(900);
    check(StagingShelfVisible(s) && !s.trayView.open, "expand opens the Floating Shelf, not the sidebar list");
    {
        // The Floating Shelf's two-tone release button (mixed batch: copy + move).
        const HWND shelf = OwnFloatingShelf();
        const fsys::path png = dir / L"tray-9-floating-shelf.png";
        check(CaptureWindowPng(shelf, png), "capture " + png.filename().string());
        RECT wr{};
        if (shelf) GetWindowRect(shelf, &wr);
        log << "floating_shelf=" << wr.left << "," << wr.top << "," << wr.right << "," << wr.bottom << std::endl;
    }
    DockStagingShelf(s);
    pump(600);
    check(!StagingShelfVisible(s), "docked again");

    // Clean up: empty every shelf so the isolated data dir keeps nothing.
    ClearTrayWithUndo(s);
    pump(300);
    log << "failures=" << failures << std::endl;
    return failures == 0 ? 0 : 2;
}
