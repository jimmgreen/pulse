// Hold the drag source outside its message pump, just like a slow DragEnter.
// Exercise the real layered window and renderer without showing a popup,
// moving the user's cursor or changing the system animation setting.
#include "../ui/drag_drop.h"

#include <atomic>
#include <cstdio>

namespace {
std::atomic<LONG> pointer_x{};
std::atomic<HWND> window{};
std::atomic<LONG> layer_x{};
std::atomic<int> frames{};
std::atomic<int> shows{};
std::atomic<BYTE> layer_alpha{};
std::atomic<bool> animate{true};
std::atomic<bool> fail_layer{false};
std::atomic<bool> hold_layer{false};

BOOL WINAPI TestCursor(POINT* pt) {
    *pt = {pointer_x.load(), 300};
    return TRUE;
}

BOOL WINAPI TestMonitor(HMONITOR, MONITORINFO* monitor) {
    monitor->rcWork = {0, 0, 4096, 2160};
    return TRUE;
}

BOOL WINAPI TestSettings(UINT action, UINT param, PVOID value, UINT flags) {
    if (action != SPI_GETCLIENTAREAANIMATION) return SystemParametersInfoW(action, param, value, flags);
    *static_cast<BOOL*>(value) = animate.load();
    return TRUE;
}

BOOL WINAPI TestLayer(HWND hwnd, HDC dst, POINT* pos, SIZE* size, HDC src, POINT* origin,
                      COLORREF key, BLENDFUNCTION* blend, DWORD flags) {
    if (fail_layer) return FALSE;
    if (hold_layer) {
        window = hwnd;
        const auto end = GetTickCount64() + 5000;
        while (hold_layer && GetTickCount64() < end) Sleep(1);
    }
    if (!UpdateLayeredWindow(hwnd, dst, pos, size, src, origin, key, blend, flags)) return FALSE;
    layer_x = pos->x;
    layer_alpha = blend->SourceConstantAlpha;
    window = hwnd;
    ++frames;
    return TRUE;
}

BOOL WINAPI StayHidden(HWND, int) {
    ++shows;
    return FALSE;
}
} // namespace

// As in drag_drop_test_main.cpp, substitute Win32 calls in this test only.
#define GetCursorPos TestCursor
#define GetMonitorInfoW TestMonitor
#define SystemParametersInfoW TestSettings
#define UpdateLayeredWindow TestLayer
#define ShowWindow StayHidden
#include "../ui/drag_stack.cpp"
#undef ShowWindow
#undef UpdateLayeredWindow
#undef SystemParametersInfoW
#undef GetMonitorInfoW
#undef GetCursorPos

namespace {
int failures = 0;
void Check(bool ok, const char* what) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++failures;
}

template<class Ready>
bool WaitFor(Ready ready) {
    const auto end = GetTickCount64() + 5000;
    while (!ready() && GetTickCount64() < end) {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        Sleep(5);
    }
    return ready();
}

pulse::ui::DragVisual* Start(bool animations) {
    animate = animations;
    pointer_x = 500;
    frames = 0;
    shows = 0;
    window = nullptr;
    auto* visual = pulse::ui::CreateDragStack({L"drag-stack-test.txt"}, false);
    if (visual && WaitFor([] { return frames > 0 && shows > 0; })) return visual;
    if (visual) visual->Finish(DROPEFFECT_NONE, true);
    Check(false, "create a hidden stack and submit the first frame");
    return nullptr;
}

void Follow(bool animations) {
    using namespace pulse::ui;
    auto* visual = Start(animations);
    if (!visual) return;
    // Start at rest so waking up cannot depend on an unfinished spring.
    const auto settle = GetTickCount64() + 650;
    WaitFor([&] { return GetTickCount64() >= settle; });
    const int before = frames;
    Sleep(60);
    Check(frames == before, "no repaint at rest");
    const LONG start = layer_x;
    const auto begin = GetTickCount64();
    // Advance on an absolute timeline so timer rounding doesn't accumulate.
    // No Track, GiveFeedback or message dispatch for about 400 ms.
    for (int i = 1; i <= 20; ++i) {
        pointer_x += 6;
        const auto due = begin + i * 20;
        const auto now = GetTickCount64();
        if (now < due) Sleep(static_cast<DWORD>(due - now));
    }
    std::printf("time=%llu ms frames=%d travel=%ld px\n",
                GetTickCount64() - begin, frames.load() - before, layer_x.load() - start);
    Check(frames - before > 1 && layer_x > start + 30,
          animations ? "cards follow during a stalled DragEnter" : "reduced motion still tracks the pointer");
    visual->Effect(DROPEFFECT_NONE);
    Check(WaitFor([] { return layer_alpha < 180; }), "refusal dims the card");
    visual->Feedback(L"Copy");
    visual->Effect(DROPEFFECT_COPY);
    Check(WaitFor([] { return layer_alpha > 235; }), "a new effect restores opacity without pointer motion");
    const HWND hwnd = window;
    ExpectDragLanding();
    visual->Finish(DROPEFFECT_NONE, true);
    Check(!DragLandingAwaiting(), "cancel does not wait for rows");
    Check(WaitFor([&] { return !IsWindow(hwnd); }), "cancel releases the window");
}

void Landing(bool deliver) {
    using namespace pulse::ui;
    auto* visual = Start(true);
    if (!visual) return;
    const HWND hwnd = window;
    const LONG start = layer_x;
    ExpectDragLanding();
    visual->Finish(DROPEFFECT_COPY, false);
    Check(DragLandingAwaiting(), "the drop can accept rows as soon as Finish returns");
    const RECT row{pointer_x + 160, 100, pointer_x + 300, 130};
    if (!deliver) {
        pointer_x += 480;
        Check(WaitFor([&] { return !IsWindow(hwnd); }) && !LandDragStack({row}),
              "timeout closes the stack and rejects late rows");
        Check(layer_x <= start, "timeout gulps at the drop point after the pointer moves away");
        return;
    }
    Check(LandDragStack({row}) && !LandDragStack({row}), "accept rows exactly once");
    Check(WaitFor([&] { return !IsWindow(hwnd); }) && layer_x > start + 30,
          "cards land on the delivered row and close");
}

void FailedSurface() {
    using namespace pulse::ui;
    fail_layer = true;
    auto* visual = CreateDragStack({L"drag-stack-test.txt"}, true);
    Check(visual && WaitFor([&] { return !visual->Active(); }), "failed first frame restores the fallback badge");
    if (visual) {
        ExpectDragLanding();
        visual->Finish(DROPEFFECT_COPY, false);
        Check(!DragLandingAwaiting(), "a failed visual does not hide new rows");
    }
    fail_layer = false;
}

void FinishDuringFirstFrame() {
    using namespace pulse::ui;
    animate = true;
    window = nullptr;
    shows = 0;
    hold_layer = true;
    auto* visual = CreateDragStack({L"drag-stack-test.txt"}, true);
    Check(visual && WaitFor([] { return window.load() != nullptr; }), "reach the first layer update");
    const HWND hwnd = window;
    if (visual) {
        ExpectDragLanding();
        visual->Finish(DROPEFFECT_COPY, false);
        Check(!DragLandingAwaiting(), "unfinished first frame does not reserve rows");
    }
    hold_layer = false;
    Check(WaitFor([&] { return !IsWindow(hwnd); }) && shows == 0,
          "release during the first frame never shows a late popup");
}

void DelayedDrop() {
    using namespace pulse::ui;
    auto* visual = Start(false);
    if (!visual) return;
    const HWND hwnd = window;
    ListDropSource source;
    source.SetVisual(visual);
    source.SetEscHook([] { return true; });
    const LONG start = layer_x;
    Check(source.QueryContinueDrag(TRUE, MK_LBUTTON) == S_OK, "spring-back consumes Esc");
    pointer_x += 80;
    Check(WaitFor([&] { return layer_x == start + 80; }), "consumed Esc keeps tracking");
    Check(source.QueryContinueDrag(FALSE, 0) == DRAGDROP_S_DROP, "release requests a drop");
    // OLE can spend time in the target's Drop before returning to the source.
    pointer_x += 160;
    // Force a frame so the check cannot pass on the stale pre-release image.
    visual->Effect(DROPEFFECT_NONE);
    Check(WaitFor([] { return layer_alpha < 180; }) && layer_x == start + 80,
          "the card stays at the release point while Drop is pending");
    source.SetVisual(nullptr);
    visual->Finish(DROPEFFECT_COPY, false);
    Check(WaitFor([&] { return !IsWindow(hwnd); }), "a delayed drop closes the window");
}
} // namespace

int wmain() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    pulse::l10n::Initialize(GetModuleHandleW(nullptr), L"en-US");
    Follow(true);
    Follow(false);
    Landing(true);
    Landing(false);
    FailedSurface();
    FinishDuringFirstFrame();
    DelayedDrop();
    CoUninitialize();
    return failures ? 1 : 0;
}
