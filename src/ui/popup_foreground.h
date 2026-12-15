#pragma once
#include "dialog_glass_link.h"
#include <wrl/client.h>
#include <algorithm>

// These three panels normally upload a premultiplied DIB to a layered HWND.
// A live HostBackdrop needs its own composition target on the actual popup;
// never attach one to the owner just because its D2D canvas was borrowed.
namespace pulse::ui {
class PopupForeground {
    std::unique_ptr<Compositor> compositor_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> frame_;
    D2D1_RECT_F card_{};
    float radius_ = 0;
    static LRESULT CALLBACK HitTest(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) {
        auto* self = reinterpret_cast<PopupForeground*>(data);
        if (msg == WM_NCHITTEST) {
            POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            ScreenToClient(hwnd, &pt);
            const auto& b = self->card_;
            const float r = self->radius_;
            if (b.right > b.left && b.bottom > b.top) {
                const float x = static_cast<float>(pt.x), y = static_cast<float>(pt.y);
                if (x < b.left || x >= b.right || y < b.top || y >= b.bottom) return HTTRANSPARENT;
                const float dx = x - std::clamp(x, b.left+r, b.right-r);
                const float dy = y - std::clamp(y, b.top+r, b.bottom-r);
                if (dx*dx+dy*dy > r*r) return HTTRANSPARENT;
            }
        } else if (msg == WM_NCDESTROY) RemoveWindowSubclass(hwnd, HitTest, id);
        return DefSubclassProc(hwnd, msg, wp, lp);
    }
public:
    template<class Create>
    HWND Open(HWND owner, float scale, Create create) {
        if (dialog_glass::Realtime(nullptr, owner)) {
            if (HWND popup = create(WS_EX_NOREDIRECTIONBITMAP)) {
                auto c = std::make_unique<Compositor>();
                c->SetSyncInterval(0);
                if (c->Init(popup) && c->UsesTransparentComposition() &&
                    SetWindowSubclass(popup, HitTest, 1, reinterpret_cast<DWORD_PTR>(this))) {
                    c->RecreateTextFormats(scale);
                    compositor_ = std::move(c);
                    return popup;
                }
                c.reset();
                DestroyWindow(popup);
            }
        }
        return create(WS_EX_LAYERED);
    }
    Compositor* Get() const { return compositor_.get(); }
    void SetFrame(ID2D1Bitmap1* frame, const D2D1_RECT_F& card, float radius) {
        frame_ = frame;
        card_ = card;
        radius_ = std::max(0.0f, std::min({radius, (card.right-card.left)*0.5f, (card.bottom-card.top)*0.5f}));
    }
    void Present(HWND hwnd, int x, int y, int width, int height, BYTE alpha) {
        if (!compositor_ || !frame_) return;
        RECT r{};
        GetWindowRect(hwnd, &r);
        if (r.left != x || r.top != y || r.right-r.left != width || r.bottom-r.top != height)
            SetWindowPos(hwnd, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
        if (compositor_->Width() != width || compositor_->Height() != height)
            compositor_->Resize(width, height);
        if (auto* dc = compositor_->Dc()) {
            dc->BeginDraw();
            dc->Clear(D2D1::ColorF(0, 0.0f));
            dc->DrawBitmap(frame_.Get(), nullptr, static_cast<float>(alpha) / 255.0f);
            if (SUCCEEDED(dc->EndDraw())) compositor_->Present(nullptr, true);
        }
    }
    void Recover(HWND hwnd, float scale) {
        if (!compositor_ || !compositor_->NeedsRecovery()) return;
        dialog_glass::Reset(hwnd);
        frame_.Reset();
        if (compositor_->Recover()) compositor_->RecreateTextFormats(scale);
    }
};
}
