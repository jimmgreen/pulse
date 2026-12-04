#include "host/overlays/dock_name_tip.h"
#include "host/render/dock_name_tip_paint.h"

#include <dwrite.h>
#include <cmath>

namespace pulse::desktop::overlays {
namespace {
using Microsoft::WRL::ComPtr;
constexpr wchar_t kTipClass[] = L"PulseDesktopDockNameTip";

LRESULT CALLBACK TipProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(hwnd, msg, wp, lp);
}
}

struct DockNameTip::Impl {
    HWND hwnd{};
    HDC dc{};
    HBITMAP dib{};
    HGDIOBJ old_bitmap{};
    ComPtr<ID2D1Factory> d2d;
    ComPtr<ID2D1DCRenderTarget> rt;
    ComPtr<IDWriteFactory> dw;
    ComPtr<IDWriteTextFormat> font;
    ComPtr<IDWriteTextLayout> layout;
    std::wstring last_title;
    float measured = 0;
    int width = 0, height = 0;
    UINT last_dpi = 0;
    uint8_t last_side = 0;
    float last_notch = 0;
    POINT last_origin{};
    BYTE last_alpha = 0;

    ~Impl() {
        if (hwnd) DestroyWindow(hwnd);
        if (old_bitmap) SelectObject(dc, old_bitmap);
        if (dib) DeleteObject(dib);
        if (dc) DeleteDC(dc);
    }

    bool Ensure() {
        if (!hwnd) {
            WNDCLASSW wc{};
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = kTipClass;
            wc.lpfnWndProc = TipProc;
            if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
            hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
                                   kTipClass, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
            if (!hwnd) return false;
        }
        if (!dc && !(dc = CreateCompatibleDC(nullptr))) return false;
        if (!d2d && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.GetAddressOf()))) return false;
        if (!rt) {
            const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
            if (FAILED(d2d->CreateDCRenderTarget(&props, &rt))) return false;
            rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        }
        if (!dw && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                              reinterpret_cast<IUnknown**>(dw.GetAddressOf())))) return false;
        if (!font) {
            if (FAILED(dw->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                       DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 11.8f, L"", &font))) return false;
            font->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            font->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            font->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            DWRITE_TRIMMING trimming{};
            trimming.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(dw->CreateEllipsisTrimmingSign(font.Get(), &ellipsis))) font->SetTrimming(&trimming, ellipsis.Get());
        }
        return true;
    }

    bool Resize(int w, int h) {
        if (dib && w == width && h == height) return true;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* pixels = nullptr;
        HBITMAP next = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &pixels, nullptr, 0);
        if (!next) return false;
        auto prev = SelectObject(dc, next);
        if (!prev || prev == HGDI_ERROR) { DeleteObject(next); return false; }
        if (dib) DeleteObject(dib);
        else old_bitmap = prev;
        dib = next;
        width = w;
        height = h;
        return true;
    }
    bool Show(RECT icon, RECT wa, UINT dpi, uint8_t side, const std::wstring& title, float opacity) {
        if (title.empty() || opacity <= 0.01f || IsRectEmpty(&icon) || IsRectEmpty(&wa) || !Ensure()) return false;
        const bool new_text = !layout || last_title != title;
        if (new_text) {
            layout.Reset();
            if (FAILED(dw->CreateTextLayout(title.data(), static_cast<UINT32>(title.size()), font.Get(),
                                            4096, 24, &layout))) return false;
            DWRITE_TEXT_METRICS tm{};
            if (FAILED(layout->GetMetrics(&tm))) { layout.Reset(); return false; }
            measured = std::max(28.f, tm.widthIncludingTrailingWhitespace);
            last_title = title;
        }
        const float scale = static_cast<float>(dpi ? dpi : 96) / 96.f;
        const float cx = ((icon.left - wa.left) + (icon.right - icon.left) * 0.5f) / scale;
        const float cy = ((icon.top - wa.top) + (icon.bottom - icon.top) * 0.5f) / scale;
        const float size = static_cast<float>(side ? icon.right - icon.left : icon.bottom - icon.top) / scale;
        const auto body = render::DockNameTipBody(cx, cy, size, (wa.right - wa.left) / scale,
                                                 (wa.bottom - wa.top) / scale, side, measured);
        constexpr float pad = 12.f; // room for the original soft shadow and pointer
        const D2D1_RECT_F local{pad, pad, pad + (body.right - body.left), pad + (body.bottom - body.top)};
        const int w = static_cast<int>(std::ceil((local.right + pad) * scale));
        const int h = static_cast<int>(std::ceil((local.bottom + pad) * scale));
        POINT origin{wa.left + static_cast<LONG>(std::lround((body.left - pad) * scale)),
                     wa.top + static_cast<LONG>(std::lround((body.top - pad) * scale))};
        const float notch = std::round((side ? cy - body.top : cx - body.left) * scale) / scale;
        const BYTE alpha = static_cast<BYTE>(std::lround(std::clamp(opacity, 0.f, 1.f) * 255));
        const bool redraw = new_text || width != w || height != h || last_dpi != dpi ||
                            last_side != side || last_notch != notch;
        const bool visible = IsWindowVisible(hwnd) != FALSE;
        if (visible && !redraw && origin.x == last_origin.x && origin.y == last_origin.y && last_alpha == alpha)
            return true;
        if (redraw) {
            if (!Resize(w, h)) return false;
            RECT rc{0, 0, w, h};
            if (FAILED(rt->BindDC(dc, &rc))) return false;
            ComPtr<ID2D1SolidColorBrush> br;
            if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &br))) return false;
            rt->BeginDraw();
            rt->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale));
            rt->Clear(D2D1::ColorF(0, 0, 0, 0));
            render::PaintDockNameTipBody(d2d.Get(), rt.Get(), br.Get(), local, pad + notch, pad + notch, side, 1.f);
            layout->SetMaxWidth(local.right - local.left - 8.f);
            layout->SetMaxHeight(local.bottom - local.top - 1.f);
            br->SetColor(D2D1::ColorF(1, 1, 1, 248.f / 255.f));
            rt->DrawTextLayout({local.left + 4.f, local.top + 0.5f}, layout.Get(), br.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            if (FAILED(rt->EndDraw())) { rt.Reset(); return false; }
        }
        SIZE extent{w, h};
        POINT src{};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
        if (!UpdateLayeredWindow(hwnd, nullptr, &origin, &extent, dc, &src, 0, &blend, ULW_ALPHA)) return false;
        if (!visible && !SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
              SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW)) return false;
        last_dpi = dpi;
        last_side = side;
        last_notch = notch;
        last_origin = origin;
        last_alpha = alpha;
        return true;
    }
};

DockNameTip::DockNameTip() = default;
DockNameTip::~DockNameTip() = default;
HWND DockNameTip::Hwnd() const noexcept { return impl_ ? impl_->hwnd : nullptr; }

bool DockNameTip::Show(RECT icon, RECT wa, UINT dpi, uint8_t side, const std::wstring& title, float opacity) {
    if (!impl_) impl_ = std::make_unique<Impl>();
    if (impl_->Show(icon, wa, dpi, side, title, opacity)) return true;
    impl_->layout.Reset(); // retry even when the next frame has identical geometry
    Hide();
    return false;
}

void DockNameTip::Hide() noexcept {
    if (auto hwnd = Hwnd(); hwnd && IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_HIDE);
}

} // namespace pulse::desktop::overlays
