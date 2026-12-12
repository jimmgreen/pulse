#include "host/overlays/dock_name_tip.h"
#include "host/overlays/dock_trace.h"
#include "host/render/dock_name_tip_paint.h"

#include <dwrite.h>
#include <atomic>
#include <cmath>
#include <cstring>
#include <list>
#include <vector>

namespace pulse::desktop::overlays {
namespace {
using Microsoft::WRL::ComPtr;
constexpr wchar_t kTipClass[] = L"PulseDesktopDockNameTip";

BYTE TipAlpha(float opacity) noexcept {
    return static_cast<BYTE>(std::lround(std::clamp(opacity, 0.f, 1.f) * 255));
}

LRESULT CALLBACK TipProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(hwnd, msg, wp, lp);
}
}

struct DockNameTip::Impl {
    HDC dc{};
    HBITMAP dib{};
    HGDIOBJ old_bitmap{};
    ComPtr<ID2D1Factory> d2d;
    ComPtr<ID2D1DCRenderTarget> rt;
    ComPtr<IDWriteFactory> dw;
    ComPtr<IDWriteTextFormat> font;
    struct Geometry {
        UINT dpi;
        uint8_t side;
        float width, notch;
        bool operator==(const Geometry&) const = default;
    };
    struct Label {
        std::wstring title;
        ComPtr<IDWriteTextLayout> layout;
        float measured = 0;
        Geometry geometry{};
        std::vector<uint32_t> pixels;
    };
    // Only the front label may match the live DIB. Keep one DC and one bitmap even
    // after visiting many applications, monitors or sides of the screen.
    std::list<Label> labels;
    static constexpr size_t kMaxLabels = 8, kPixelBudget = 768 * 1024 / sizeof(uint32_t);
    void* bits = nullptr;
    int width = 0, height = 0;
    bool current = false;
    RECT last_icon{};
    POINT last_origin{};
    BYTE last_alpha = 0;

    ~Impl() {
        ReleaseSurface();
    }

    void ReleaseSurface() noexcept {
        if (old_bitmap) SelectObject(dc, old_bitmap);
        if (dib) DeleteObject(dib);
        if (dc) DeleteDC(dc);
        old_bitmap = nullptr;
        dib = nullptr;
        bits = nullptr;
        dc = nullptr;
        current = false;
    }

    bool Ensure(bool prepare) {
        if (!dc) {
            dock_trace::Scope dc_time(dock_trace::Stage::DC);
            if (!(dc = CreateCompatibleDC(nullptr))) return false;
        }
        if (!d2d) {
            dock_trace::Scope factory_time(dock_trace::Stage::Factory);
            const auto threading = prepare ? D2D1_FACTORY_TYPE_MULTI_THREADED : D2D1_FACTORY_TYPE_SINGLE_THREADED;
            if (FAILED(D2D1CreateFactory(threading, d2d.GetAddressOf()))) return false;
        }
        if (!rt) {
            dock_trace::Scope target_time(dock_trace::Stage::Target);
            // This tiny, CPU-readable surface goes directly to UpdateLayeredWindow.
            auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
            if (FAILED(d2d->CreateDCRenderTarget(&props, &rt))) {
                props.type = D2D1_RENDER_TARGET_TYPE_DEFAULT;
                if (FAILED(d2d->CreateDCRenderTarget(&props, &rt))) return false;
            }
            rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        }
        if (!dw) {
            dock_trace::Scope write_time(dock_trace::Stage::Write);
            if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                           reinterpret_cast<IUnknown**>(dw.GetAddressOf())))) return false;
        }
        if (!font) {
            dock_trace::Scope font_time(dock_trace::Stage::Font);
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
        dock_trace::Scope bitmap_time(dock_trace::Stage::Bitmap);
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
        bits = pixels;
        width = w;
        height = h;
        return true;
    }
    bool SelectLabel(const std::wstring& title) {
        if (!labels.empty() && labels.front().title == title) return true;
        current = false;
        if (!labels.empty() && labels.front().title.size() > 512) labels.pop_front();
        const auto hit = std::find_if(labels.begin(), labels.end(), [&](const Label& e) { return e.title == title; });
        if (hit != labels.end()) {
            labels.splice(labels.begin(), labels, hit);
            return true;
        }
        dock_trace::Scope layout_time(dock_trace::Stage::Layout);
        Label next;
        if (FAILED(dw->CreateTextLayout(title.data(), static_cast<UINT32>(title.size()), font.Get(),
                                        4096, 24, &next.layout))) return false;
        DWRITE_TEXT_METRICS tm{};
        if (FAILED(next.layout->GetMetrics(&tm))) return false;
        next.measured = std::max(28.f, tm.widthIncludingTrailingWhitespace);
        next.title = title;
        if (labels.size() == kMaxLabels) labels.pop_back();
        labels.push_front(std::move(next));
        return true;
    }

    void RememberPixels(Label& label, size_t count) {
        std::vector<uint32_t>().swap(label.pixels);
        if (count > kPixelBudget || label.title.size() > 512) return;
        size_t total = count;
        for (const auto& entry : labels) total += entry.pixels.size();
        while (total > kPixelBudget) {
            total -= labels.back().pixels.size();
            labels.pop_back();
        }
        GdiFlush();
        const auto* data = static_cast<const uint32_t*>(bits);
        label.pixels.assign(data, data + count);
    }

    bool Render(RECT icon, RECT wa, UINT dpi, uint8_t side, const std::wstring& title, float opacity,
                HWND hwnd) {
        const bool prepare = hwnd == nullptr;
        if (title.empty() || opacity <= 0.01f || IsRectEmpty(&icon) || IsRectEmpty(&wa) ||
            !Ensure(prepare) || !SelectLabel(title)) return false;
        auto& label = labels.front();
        if (!dpi) dpi = 96;
        const float scale = static_cast<float>(dpi) / 96.f;
        const float cx = ((icon.left - wa.left) + (icon.right - icon.left) * 0.5f) / scale;
        const float cy = ((icon.top - wa.top) + (icon.bottom - icon.top) * 0.5f) / scale;
        const float size = static_cast<float>(side ? icon.right - icon.left : icon.bottom - icon.top) / scale;
        const float canvas_w = (wa.right - wa.left) / scale;
        const auto body = render::DockNameTipBody(cx, cy, size, canvas_w, (wa.bottom - wa.top) / scale,
                                                 side, label.measured);
        // Derive the extent from the text, never by subtracting large screen coordinates.
        const float body_w = render::DockNameTipWidth(label.measured, canvas_w);
        constexpr float pad = 12.f, body_h = render::kDockTipHeight;
        const D2D1_RECT_F local{pad, pad, pad + body_w, pad + body_h};
        const int w = static_cast<int>(std::ceil((local.right + pad) * scale));
        const int h = static_cast<int>(std::ceil((local.bottom + pad) * scale));
        POINT origin{wa.left + static_cast<LONG>(std::lround((body.left - pad) * scale)),
                     wa.top + static_cast<LONG>(std::lround((body.top - pad) * scale))};
        const float offset = std::round((side ? cy - body.top : cx - body.left) * scale) / scale;
        const float notch = render::DockNameTipNotch(offset, side ? body_h : body_w, side);
        const Geometry geometry{dpi, side, body_w, notch};
        const BYTE alpha = TipAlpha(opacity);
        const bool same = label.geometry == geometry;
        const bool redraw = !current || !same;
        const bool visible = !prepare && IsWindowVisible(hwnd) != FALSE;
        if (visible && !redraw && last_alpha == alpha) {
            if (origin.x == last_origin.x && origin.y == last_origin.y) return true;
            dock_trace::Scope move_time(dock_trace::Stage::Move);
            if (SetWindowPos(hwnd, nullptr, origin.x, origin.y, 0, 0,
                             SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOSIZE)) {
                last_origin = origin;
                return true;
            }
        }
        if (redraw && !Resize(w, h)) return false;
        const size_t count = static_cast<size_t>(w) * static_cast<size_t>(h);
        if (redraw && same && label.pixels.size() == count) {
            GdiFlush();
            std::memcpy(bits, label.pixels.data(), count * sizeof(uint32_t));
        } else if (redraw) {
            dock_trace::Scope draw_time(dock_trace::Stage::Draw);
            ComPtr<ID2D1SolidColorBrush> br;
            {
                dock_trace::Scope bind_time(dock_trace::Stage::Bind);
                RECT rc{0, 0, w, h};
                if (FAILED(rt->BindDC(dc, &rc))) return false;
                if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &br))) return false;
            }
            {
                dock_trace::Scope body_time(dock_trace::Stage::Body);
                rt->BeginDraw();
                rt->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale));
                rt->Clear(D2D1::ColorF(0, 0, 0, 0));
                render::PaintDockNameTipBody(d2d.Get(), rt.Get(), br.Get(), local, pad + notch, pad + notch, side, 1.f);
            }
            {
                dock_trace::Scope glyphs_time(dock_trace::Stage::Glyphs);
                if (FAILED(label.layout->SetMaxWidth(body_w - 8.f)) || FAILED(label.layout->SetMaxHeight(body_h - 1.f))) {
                    rt->EndDraw();
                    return false;
                }
                br->SetColor(D2D1::ColorF(1, 1, 1, 248.f / 255.f));
                rt->DrawTextLayout({local.left + 4.f, local.top + 0.5f}, label.layout.Get(), br.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            {
                dock_trace::Scope finish_time(dock_trace::Stage::Finish);
                if (FAILED(rt->EndDraw())) { rt.Reset(); return false; }
            }
            label.geometry = geometry;
            {
                dock_trace::Scope store_time(dock_trace::Stage::Store);
                RememberPixels(label, count);
            }
        }
        if (prepare) return !label.pixels.empty();
        dock_trace::Scope upload_time(dock_trace::Stage::Upload);
        SIZE extent{w, h};
        POINT src{};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
        {
            dock_trace::Scope layer_time(dock_trace::Stage::Layer);
            if (!UpdateLayeredWindow(hwnd, nullptr, &origin, &extent, dc, &src, 0, &blend, ULW_ALPHA)) return false;
        }
        if (!visible) {
            dock_trace::Scope reveal_time(dock_trace::Stage::Reveal);
            if (!SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                              SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW)) return false;
        }
        current = true;
        last_origin = origin;
        last_alpha = alpha;
        return true;
    }
};

// The first icon can start its software renderer during the compositor wait.
// Only the UI thread owns a window. The pool callback owns all input by value
// and releases its GDI handles before publishing the prepared renderer.
struct DockNameTip::Preparation {
    static constexpr unsigned kReady = 1, kRequested = 2;
    std::atomic<unsigned> flags{0};
    std::unique_ptr<Impl> result;
    HWND notify;
    UINT message;
    RECT icon, work;
    UINT dpi;
    uint8_t side;
    std::wstring title;
    std::unique_ptr<dock_trace::Counters> counters;

    static void CALLBACK Run(PTP_CALLBACK_INSTANCE, void* raw) noexcept {
        std::unique_ptr<std::shared_ptr<Preparation>> job(static_cast<std::shared_ptr<Preparation>*>(raw));
        auto& task = **job;
        auto* previous = dock_trace::active;
        dock_trace::active = task.counters.get();
        try {
            dock_trace::Scope elapsed(dock_trace::Stage::Prepare);
            auto prepared = std::make_unique<Impl>();
            if (prepared->Render(task.icon, task.work, task.dpi, task.side, task.title, 1.f, nullptr)) {
                prepared->ReleaseSurface();
                task.result = std::move(prepared);
            }
        } catch (...) {
            // A failed preparation is retried by the normal synchronous path.
        }
        dock_trace::active = previous;
        if (task.flags.fetch_or(kReady) & kRequested)
            PostMessageW(task.notify, task.message, 0, 0);
    }
};

DockNameTip::DockNameTip() = default;
DockNameTip::~DockNameTip() {
    Hide();
    if (hwnd_) DestroyWindow(hwnd_);
}

// The UI thread owns a single window independently of the renderer prepared by the pool.
bool DockNameTip::EnsureWindow() noexcept {
    if (hwnd_) return true;
    dock_trace::Scope window_time(dock_trace::Stage::Window);
    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kTipClass;
    wc.lpfnWndProc = TipProc;
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
                            kTipClass, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
    return hwnd_ != nullptr;
}

bool DockNameTip::CanPrepare() const noexcept { return !impl_ && !pending_; }
bool DockNameTip::PreparationReady() const noexcept {
    return pending_ && (pending_->flags.load() & Preparation::kReady);
}
bool DockNameTip::WantsPreparedTip() const noexcept {
    return pending_ && pending_->flags.load() == (Preparation::kRequested | Preparation::kReady);
}

void DockNameTip::Prepare(HWND notify, UINT message, RECT icon, RECT work, UINT dpi, uint8_t side,
                          const std::wstring& title) {
    if (!CanPrepare() || !notify || title.empty() || title.size() > 512) return;
    auto task = std::make_shared<Preparation>();
    task->notify = notify;
    task->message = message;
    task->icon = icon;
    task->work = work;
    task->dpi = dpi;
    task->side = side;
    task->title = title;
    if (dock_trace::active) task->counters = std::make_unique<dock_trace::Counters>();
    auto* job = new std::shared_ptr<Preparation>(task);
    if (!TrySubmitThreadpoolCallback(Preparation::Run, job, nullptr)) {
        delete job;
        return;
    }
    pending_ = std::move(task);
}

HBITMAP DockNameTip::SurfaceBitmap() const noexcept { return impl_ ? impl_->dib : nullptr; }
HWND DockNameTip::Hwnd() const noexcept { return hwnd_; }

bool DockNameTip::Show(RECT icon, RECT wa, UINT dpi, uint8_t side, const std::wstring& title, float opacity) {
    if (pending_) {
        // Publish a wake request atomically with checking readiness. A late
        // notification carries no title, coordinates or pointers.
        if (!(pending_->flags.fetch_or(Preparation::kRequested) & Preparation::kReady)) {
            dock_trace::Scope deferred(dock_trace::Stage::Deferred);
            return false;
        }
        if (pending_->counters && dock_trace::prepared) *dock_trace::prepared = *pending_->counters;
        impl_ = std::move(pending_->result);
        pending_.reset();
    }
    if (!impl_) impl_ = std::make_unique<Impl>();
    if (!title.empty() && opacity > 0.01f && !IsRectEmpty(&icon) && !IsRectEmpty(&wa) &&
        EnsureWindow() && impl_->Render(icon, wa, dpi, side, title, opacity, hwnd_)) {
        impl_->last_icon = icon;
        return true;
    }
    impl_->current = false; // retry even when the next frame has identical geometry
    Hide();
    return false;
}

bool DockNameTip::MatchesVisible(RECT icon, UINT dpi, uint8_t side,
                                 const std::wstring& title, float opacity) const noexcept {
    if (!impl_ || !impl_->current || impl_->labels.empty() || opacity <= 0.01f) return false;
    const auto& label = impl_->labels.front();
    return EqualRect(&impl_->last_icon, &icon) && label.geometry.dpi == (dpi ? dpi : 96) &&
           label.geometry.side == side && impl_->last_alpha == TipAlpha(opacity) &&
           label.title == title && IsWindowVisible(hwnd_);
}

void DockNameTip::Hide() noexcept {
    if (pending_) pending_->flags.fetch_and(~Preparation::kRequested);
    if (auto hwnd = Hwnd(); hwnd && IsWindowVisible(hwnd)) {
        dock_trace::Scope hide_time(dock_trace::Stage::Hide);
        ShowWindow(hwnd, SW_HIDE);
    }
}

} // namespace pulse::desktop::overlays
