#pragma once
#include "../../../src/ui/edit_host.h"

namespace pulse::desktop::overlays {

// Inspect the overlay's actual swap-chain target, including its separate child EDIT pass.
struct DesktopAppDrawerUiTestPeer {
    static bool Frame(DesktopOverlayController& ctrl, const std::wstring& name) {
        using Microsoft::WRL::ComPtr;
        HWND edit = ctrl.popup_edit_hwnd_;
        auto* dc = ctrl.d2d_dc_.Get();
        auto* target = ctrl.target_bitmap_.Get();
        if (!edit || !dc || !target || !ctrl.shared_menu_compositor_) return false;
        RECT bounds{};
        GetClientRect(edit, &bounds);
        MapWindowPoints(edit, ctrl.hwnd_, reinterpret_cast<POINT*>(&bounds), 2);
        const auto size = target->GetPixelSize();
        const UINT width = size.width, height = std::min<UINT>(size.height, static_cast<UINT>(bounds.bottom + 36));
        if (bounds.left < 0 || bounds.top < 0 || bounds.right > LONG(width) || bounds.bottom > LONG(height)) return false;
        const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                                   target->GetPixelFormat());
        ComPtr<ID2D1Bitmap1> readable;
        if (FAILED(dc->CreateBitmap({width, height}, nullptr, 0, &props, &readable))) return false;
        auto read = [&](std::vector<uint32_t>& frame) {
            const D2D1_RECT_U area{0, 0, width, height};
            if (FAILED(readable->CopyFromBitmap(nullptr, target, &area))) return false;
            D2D1_MAPPED_RECT map{};
            if (FAILED(readable->Map(D2D1_MAP_OPTIONS_READ, &map))) return false;
            frame.resize(width * height);
            for (UINT y = 0; y < height; ++y)
                std::memcpy(frame.data() + y * width, map.bits + y * map.pitch, width * 4);
            readable->Unmap();
            return true;
        };

        dc->SetTarget(target);
        dc->SetDpi(96.f * ctrl.scale_, 96.f * ctrl.scale_);
        ctrl.click_regions_.clear();
        ctrl.pulse_buttons_.clear();
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0, 0.f));
        const auto pad = ctrl.using_dcomp_ ? float(DesktopOverlayController::kShadowMargin) : 0.f;
        ctrl.DrawMainContent(dc, pad, pad, ctrl.using_dcomp_);
        const HRESULT hr = dc->EndDraw();
        std::vector<uint32_t> before, after;
        if (FAILED(hr) || !read(before)) return false;
        ctrl.PaintPulseControls();
        if (!read(after)) return false;
        POINT caret{};
        GetCaretPos(&caret);
        int ink = 0, stem = 0, after_caret = 0;
        for (LONG x = bounds.left; x < bounds.right; ++x) {
            int changed = 0;
            for (LONG y = bounds.top; y < bounds.bottom; ++y) {
                const auto i = static_cast<size_t>(y) * width + x;
                if (std::abs(int(before[i] & 255) - int(after[i] & 255)) >= 48) ++changed;
            }
            if (std::abs(x - bounds.left - caret.x) <= 2) stem = std::max(stem, changed);
            else ink += changed;
            if (x > bounds.left + caret.x + 2) after_caret += changed;
        }
        std::printf("[DRAWER] %ls scale=%.2f glass=%d focused=%d len=%d rect=%ld,%ld,%ld,%ld caret=%ld,%ld ink=%d stem=%d error=%lu\n",
                    name.c_str(), ctrl.scale_, int(ctrl.dock_panel_drew_live_glass_), int(GetFocus() == edit), GetWindowTextLengthW(edit),
                    bounds.left, bounds.top, bounds.right, bounds.bottom, caret.x, caret.y, ink, stem,
                    ui::PulsePaintedChildEditError(edit));
        wchar_t dir[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"PULSE_DRAWER_FRAMES", dir, MAX_PATH)) {
            BITMAPINFO b{};
            b.bmiHeader = {sizeof(BITMAPINFOHEADER), LONG(width), -LONG(height), 1, 32, BI_RGB};
            void* bits = nullptr;
            const auto bitmap = CreateDIBSection(nullptr, &b, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (!bitmap) return false;
            std::memcpy(bits, after.data(), after.size() * 4);
            const auto path = std::filesystem::path(dir) / (std::wstring(name) + L".png");
            const bool saved = DockNameTipTestAccess::WritePng(bitmap, WICBitmapUsePremultipliedAlpha, path);
            DeleteObject(bitmap);
            if (!saved) return false;
        }
        if (GetWindowTextLengthW(edit) && after_caret) {
            std::printf("[FAIL] %d pixels beyond the end caret\n", after_caret);
            return false;
        }
        return ink > 35 && stem >= (bounds.bottom - bounds.top) / 2 && GetFocus() == edit;
    }

    // A parent that does not supply the two native raster mattes used to lose both text and caret.
    static LRESULT CALLBACK IgnoreMatte(HWND window, UINT message, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
        if (message == WM_CTLCOLOREDIT || message == WM_CTLCOLORSTATIC)
            return reinterpret_cast<LRESULT>(GetStockObject(NULL_BRUSH));
        return DefSubclassProc(window, message, wp, lp);
    }

    static bool Run(render::DesktopRenderer& renderer) {
        bool ok = true;
        for (int i = 0; i < 4; ++i) {
            const bool dark = (i & 1) != 0;
            const bool ignore_matte = i >= 2;
            const std::wstring name = std::wstring(dark ? L"dark" : L"light") + (ignore_matte ? L"-fallback" : L"");
            DesktopOverlayController ctrl;
            if (!ctrl.Initialize({})) return false;
            model::BeautifySettings cfg{};
            cfg.dark_mode = dark;
            cfg.default_material = model::CardMaterial::LiquidGlass;
            cfg.wallpaper_preset = dark ? model::WallpaperPreset::Bloom : model::WallpaperPreset::Dusk;
            ctrl.SetDipScale(dark ? 1.f : 1.5f);
            ctrl.SetAppearance(dark, 0xFFAC8235u);
            ctrl.SetBeautifySettings(cfg);
            if (!renderer.ReloadWallpaper(cfg.wallpaper_preset, dark)) return false;
            ctrl.SetBackdropSource(&renderer.Backdrop(), render::DesktopRendererTestAccess::Context(renderer));
            ctrl.SetLiveWallpaperSource(&renderer.LiveWallpaper(), renderer.D2dDevice());
            if (ignore_matte && !SetWindowSubclass(ctrl.hwnd_, &IgnoreMatte, 338, 0)) return false;
            if (!ctrl.OpenDockAppDrawer({0, 0, 1100, 760}, {504, 702, 560, 748}, 0)) return false;
            const auto edit = ctrl.popup_edit_hwnd_;
            if (!edit) return false;
            ok &= Frame(ctrl, name + L"-empty");
            for (const wchar_t ch : std::wstring_view(L"东方大厦"))
                SendMessageW(edit, WM_CHAR, ch, 1);
            SendMessageW(edit, WM_KEYDOWN, VK_END, 1);
            POINT pos{};
            ok &= GetCaretPos(&pos) && pos.x > 32;
            ok &= Frame(ctrl, name);
            ok &= ctrl.app_drawer_.search_query == L"东方大厦";
            SendMessageW(edit, WM_KEYDOWN, VK_LEFT, 1);
            POINT moved{};
            ok &= GetCaretPos(&moved) && moved.x > 0 && moved.x < pos.x;
            SendMessageW(edit, EM_SETSEL, 0, -1);
            SendMessageW(edit, WM_CLEAR, 0, 0);
            ok &= ctrl.app_drawer_.search_query.empty() && Frame(ctrl, name + L"-cleared");
            if (!ignore_matte) ok &= ui::PulsePaintedChildEditError(edit) == ERROR_SUCCESS;
            if (ignore_matte) RemoveWindowSubclass(ctrl.hwnd_, &IgnoreMatte, 338);
            ctrl.Dismiss();
        }
        return ok;
    }
};

} // namespace pulse::desktop::overlays
