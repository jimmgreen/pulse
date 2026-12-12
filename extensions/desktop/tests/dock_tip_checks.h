#pragma once

#include <wincodec.h>
#include <filesystem>

namespace pulse::desktop::overlays {

struct DockNameTipTestAccess {
    static bool Check(bool ok, const char* what) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
        return ok;
    }

    static bool Dwell() {
        using Hover = DockPreviewHover;
        using A = Hover::Action;
        Hover h;
        const auto enter = [&] {
            h.Reset();
            return h.Update(L"A", false, 10) == A::None &&
                   h.Update(L"A", false, 10 + Hover::kEnterMs - 1) == A::None &&
                   h.Update(L"A", false, 10 + Hover::kEnterMs) == A::Show;
        };
        if (!Check(enter() && h.Shown() == L"A", "initial preview still waits for full dwell")) return false;
        if (!Check(h.Update(L"B", false, 200) == A::None &&
                   h.Update(L"C", false, 240) == A::None && h.Shown() == L"A" &&
                   h.Update(L"C", false, 240 + Hover::kSwitchMs - 1) == A::None &&
                   h.Update(L"C", false, 240 + Hover::kSwitchMs) == A::Show && h.Shown() == L"C",
                   "glide skips intermediate icons and opens only the settled target")) return false;
        if (!Check(h.Update(L"D", false, 360) == A::None && h.Update(L"C", false, 400) == A::None &&
                   h.Update(L"D", false, 500) == A::None && h.Update(L"D", true, 600) == A::None &&
                   h.Update(L"D", false, 700) == A::None && h.Shown() == L"C",
                   "returning or crossing into the preview cancels pending switches")) return false;
        h.Dismissed(h.Shown());
        if (!Check(!h.NeedsTick() && h.Update(L"C", false, 800) == A::None &&
                   h.Update(L"C", false, 1200) == A::None && !h.NeedsTick() &&
                   h.Update(L"", false, 1210) == A::None && h.Update(L"C", false, 1220) == A::None &&
                   h.Update(L"C", false, 1500) == A::Show, "closing the last window suppresses reopening until exit"))
            return false;
        if (!Check(h.Update(L"B", false, 1510) == A::None && h.Update(L"", false, 1540) == A::None &&
                   h.Update(L"", true, 1740) == A::None && h.Update(L"", false, 1800) == A::None &&
                   h.Update(L"", false, 1800 + Hover::kLeaveMs - 1) == A::None &&
                   h.Update(L"", false, 1800 + Hover::kLeaveMs) == A::Close && !h.NeedsTick(),
                   "gap grace survives a cancelled switch and stops ticking on exit")) return false;
        if (!enter()) return false;
        for (unsigned i = 0; i < Hover::kLeaveMs; i += 40) {
            if (h.Update(std::to_wstring(i), false, 200 + i) != A::None) return false;
        }
        if (!Check(h.Update(L"last", false, 200 + Hover::kLeaveMs) == A::Close && h.Shown().empty() &&
                   h.Update(L"last", false, 200 + Hover::kLeaveMs + Hover::kSwitchMs) == A::Show &&
                   h.Shown() == L"last", "long glide expires stale panel and retains final dwell")) return false;
        if (!Check(h.Update(L"hidden", false, 750) == A::None && h.Update(L"hidden", false, 900, false) == A::None &&
                   h.Update(L"hidden", false, 920) == A::None && h.Shown() == L"last",
                   "unrevealed Dock cannot finish a pending switch")) return false;
        h.Reset();
        return !h.NeedsTick();
    }

    static std::vector<uint32_t> Pixels(const DockNameTip& tip) {
        BITMAP bm{};
        GdiFlush();
        if (!GetObjectW(tip.SurfaceBitmap(), sizeof(bm), &bm) || !bm.bmBits || bm.bmBitsPixel != 32) return {};
        const auto* data = static_cast<const uint32_t*>(bm.bmBits);
        return {data, data + static_cast<size_t>(bm.bmWidth) * bm.bmHeight};
    }

    // Optional visual evidence from the same premultiplied surface sent to the layered HWND.
    static bool Capture(const DockNameTip& tip, const wchar_t* name) {
        wchar_t dir[MAX_PATH]{};
        const auto len = GetEnvironmentVariableW(L"PULSE_DESKTOP_BENCH_TIP_DIR", dir, MAX_PATH);
        if (!len) return true;
        if (len >= MAX_PATH) return false;
        const auto path = std::filesystem::path(dir) / name;
        using Microsoft::WRL::ComPtr;
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapEncoder> enc;
        ComPtr<IWICBitmapFrameEncode> frame;
        ComPtr<IWICBitmap> source;
        GdiFlush();
        return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                          IID_PPV_ARGS(&wic))) &&
               SUCCEEDED(wic->CreateBitmapFromHBITMAP(tip.SurfaceBitmap(), nullptr, WICBitmapUsePremultipliedAlpha,
                                                      &source)) &&
               SUCCEEDED(wic->CreateStream(&stream)) &&
               SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
               SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
               SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
               SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
               SUCCEEDED(frame->WriteSource(source.Get(), nullptr)) && SUCCEEDED(frame->Commit()) &&
               SUCCEEDED(enc->Commit());
    }

    static bool Run() {
        if (!Dwell() || !dock_trace::active) return false;
        using Stage = dock_trace::Stage;
        const auto calls = [](Stage s) { return (*dock_trace::active)[static_cast<size_t>(s)].calls; };
        const auto gdi = [] { return GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS); };
        const RECT work{0, 0, 1200, 900};
        const RECT center{470, 760, 534, 824};
        const std::wstring title = L"Pulse 文件管理";
        HWND window = nullptr;
        DWORD warmed = 0;
        {
            DockNameTip tip;
            const HWND active = GetActiveWindow();
            if (!tip.Show(center, work, 144, 0, title, 1)) return false;
            window = tip.Hwnd();
            const auto first = Pixels(tip);
            const auto layouts = calls(Stage::Layout), draws = calls(Stage::Draw), uploads = calls(Stage::Upload);
            const auto moves = calls(Stage::Move);
            RECT before{}, after{};
            if (!Check(IsWindowVisible(window) && GetWindowRect(window, &before) && !first.empty() &&
                       std::count_if(first.begin(), first.end(), [](uint32_t c) { return c >> 24; }) > 300 &&
                       SendMessageW(window, WM_NCHITTEST, 0, 0) == HTTRANSPARENT &&
                       Capture(tip, L"tip-bottom.png"), "layered name tip paints a transparent hit target")) return false;
            RECT moved = center;
            OffsetRect(&moved, 90, -15);
            if (!Check(tip.Show(center, work, 144, 0, title, 1) && tip.Show(moved, work, 144, 0, title, 1) &&
                       GetWindowRect(window, &after) && after.left == before.left + 90 && after.top == before.top - 15 &&
                       calls(Stage::Move) == moves + 1 && calls(Stage::Upload) == uploads &&
                       calls(Stage::Draw) == draws && GetActiveWindow() == active,
                       "unchanged tip stays idle and motion only repositions the window")) return false;
            if (!Check(tip.Show(moved, work, 144, 0, title, .55f) && calls(Stage::Upload) == uploads + 1 &&
                       calls(Stage::Draw) == draws && Pixels(tip) == first,
                       "opacity updates preserve the exact source pixels")) return false;
            if (!Check(tip.Show(moved, work, 144, 0, L"Mail", 1) && Pixels(tip) != first &&
                       tip.Show(center, work, 144, 0, title, 1) && Pixels(tip) == first &&
                       calls(Stage::Draw) == draws + 1 && calls(Stage::Layout) == layouts + 1,
                       "returning to a previous title restores its pixels without layout or draw")) return false;
            const RECT negative{-1200, -900, 0, 0}, left{-1200, -500, -1136, -436}, right{-64, -500, 0, -436};
            if (!Check(tip.Show(left, negative, 120, 1, title, 1) && GetWindowRect(window, &after) &&
                       after.left >= left.right && after.top < 0 && Capture(tip, L"tip-left.png"),
                       "left Dock at 125 percent points into a negative-coordinate screen")) return false;
            const auto side = Pixels(tip);
            if (!Check(tip.Show(right, negative, 120, 2, title, 1) && GetWindowRect(window, &after) &&
                       after.right <= right.left + 1 && side != Pixels(tip) && Capture(tip, L"tip-right.png") &&
                       tip.Show(right, negative, 192, 2, title, 1) && GetWindowRect(window, &after) &&
                       after.bottom - after.top == 96 && Pixels(tip).size() > side.size(),
                       "opposite edge and 200 percent DPI refresh the notch and extent")) return false;
            const RECT narrow{0, 0, 180, 540}, edge{0, 460, 44, 504};
            const std::wstring long_name = L"Pulse 桌面整理与窗口预览 — Long application title";
            if (!Check(tip.Show(edge, narrow, 96, 0, long_name, 1) && GetWindowRect(window, &after) &&
                       after.left + 12 >= 8 && after.right - 12 <= narrow.right - 8 && Capture(tip, L"tip-edge.png"),
                       "long title keeps both text margins in narrow work area")) return false;
            const auto edge_pixels = Pixels(tip);
            if (!Check(tip.Show({136, 460, 180, 504}, narrow, 96, 0, long_name, 1) && Pixels(tip) != edge_pixels,
                       "opposite screen corner never reuses a stale pointer notch")) return false;
            if (!Check(!tip.Show({}, work, 144, 0, title, 1) && !IsWindowVisible(window) &&
                       tip.Show(center, work, 144, 0, title, 1) && IsWindowVisible(window) && Pixels(tip) == first,
                       "invalid anchor hides and the following frame restores the tip")) return false;
            for (int i = 0; i < 120; ++i) {
                if (!tip.Show(center, work, 144, 0, (i % 2 ? long_name : title) + std::to_wstring(i), 1)) return false;
                if (i == 19) warmed = gdi();
            }
            const auto old_layouts = calls(Stage::Layout);
            if (!Check(tip.Show(center, work, 144, 0, title, 1) && calls(Stage::Layout) == old_layouts + 1 &&
                       Pixels(tip) == first && gdi() <= warmed + 1, "120 title changes evict old entries without GDI growth"))
                return false;
            tip.Hide();
            if (IsWindowVisible(window)) return false;
        }
        return Check(!IsWindow(window) && gdi() < warmed, "destroying a tip releases its window and GDI surface");
    }
};

} // namespace pulse::desktop::overlays
