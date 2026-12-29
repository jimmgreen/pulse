#pragma once
#include "ui_compositor.h"
#include "ui_motion.h"
#include "operation_resample.h"
#include "../common/windows_compat.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <d2d1effects.h>
#include <wincodec.h>

namespace pulse::ui {
inline float OperationFlightEase(float progress, bool opening) {
    if (progress <= 0) return 0;
    if (progress >= 1) return 1;
    const float x1 = opening ? .2f : .4f, x2 = .6f;
    const float y1 = opening ? .8f : 0.0f;
    const auto curve = [](float t, float a, float b) {
        const float u = 1-t;
        return 3*u*u*t*a + 3*u*t*t*b + t*t*t;
    };
    float lo=0, hi=1;
    for(int i=0;i<18;++i) {
        const float mid=(lo+hi)*.5f;
        if(curve(mid,x1,opening?.2f:x2)<progress)lo=mid;else hi=mid;
    }
    return curve((lo+hi)*.5f,y1,1.0f);
}

// The flight visual is a screen-space popup: the source card is clipped by its
// own window, so the card must move in a window that spans the whole path.
//
// The preferred backend copies the card's already-rendered D2D target into a
// GPU bitmap and draws it once into a reused DirectComposition overlay. Scale
// and opacity then run on the compositor thread; the UI thread does no
// per-frame resampling and needs only one timer at the end of the flight. The
// original layered-window path remains as a fallback when capture or
// composition is unavailable (and is used by the pixel-regression probe).
class OperationFlightLayer {
public:
    ~OperationFlightLayer() { Shutdown(); }
    OperationFlightLayer() = default;
    OperationFlightLayer(const OperationFlightLayer&) = delete;
    OperationFlightLayer& operator=(const OperationFlightLayer&) = delete;

    bool Active() const { return gpu_ ? true : window_ != nullptr; }
    HWND Window() const { return gpu_ ? overlay_hwnd_ : window_; }
    RECT Bounds() const { return gpu_ ? GpuBounds() : current_; }
    float Opacity() const { return gpu_ ? GpuOpacity() : alpha_; }
    bool GpuActive() const { return gpu_; }
    bool GpuPrepared() const {
        return gpu_enabled_ && overlay_ready_ && overlay_hwnd_ && !overlay_compositor_.NeedsRecovery();
    }
    bool OverlayFrameStatistics(DCOMPOSITION_FRAME_STATISTICS* stats) const {
        return GpuPrepared() && overlay_compositor_.FrameStatistics(stats);
    }
    void SetGpuEnabledForTest(bool enabled) {
        gpu_enabled_ = enabled;
        if (!enabled) StopGpu();
    }

    // Create the overlay once, while the card is being shown, so the first
    // minimize does not pay window/swap-chain creation on the click path.
    bool Prepare(HWND owner, int width, int height) {
        if (!gpu_enabled_) return false;
        return EnsureOverlay(owner, width, height);
    }

    void Shutdown() {
        Stop();
        DestroyOverlay();
    }

    void Stop() {
        StopGpu();
        if(window_)DestroyWindow(window_);
        window_=nullptr;
        if(source_)DeleteObject(source_);
        if(frame_)DeleteObject(frame_);
        source_=frame_=nullptr;
        source_bits_=nullptr;
    }

    bool Start(Compositor& compositor, HWND owner, RECT full, POINT anchor,
               bool opening, UINT duration, D2D1_COLOR_F background,
               const RECT* initial=nullptr, float initial_alpha=1) {
        Stop();
        if (gpu_enabled_ &&
            StartGpu(compositor, owner, full, anchor, opening, duration, background,
                     initial, initial_alpha)) {
            return true;
        }
        return StartCpu(compositor, owner, full, anchor, opening, duration, background,
                        initial, initial_alpha);
    }

    bool Tick() {
        if (gpu_) {
            manual_ = false;
            const float progress = GpuProgress();
            if (overlay_compositor_.NeedsRecovery()) {
                Stop();
                return true;
            }
            return progress >= 1.0f;
        }
        const auto elapsed = motion::NowMs() - started_;
        if (elapsed >= duration_) return true;
        Sample(static_cast<float>(elapsed) / duration_);
        return false;
    }

    void Sample(float progress) {
        if (gpu_) {
            manual_ = true;
            manual_progress_ = std::clamp(progress, 0.0f, 1.0f);
            current_ = GpuBounds();
            alpha_ = GpuOpacity();
            return;
        }
        if(!window_)return;
        frame_valid_=false;
        const float t=OperationFlightEase(std::clamp(progress,0.0f,1.0f),opening_);
        const auto lerp=[&](LONG a,LONG b){return static_cast<LONG>(std::lround(a+(b-a)*t));};
        current_={lerp(from_.left,to_.left),lerp(from_.top,to_.top),lerp(from_.right,to_.right),lerp(from_.bottom,to_.bottom)};
        alpha_=from_alpha_+(to_alpha_-from_alpha_)*(opening_ ? t : FlightFadeClosing(progress));
        const int w=std::max(1L,current_.right-current_.left),h=std::max(1L,current_.bottom-current_.top);
        if(frame_)DeleteObject(frame_);
        void* bits=nullptr;frame_=Dib(w,h,&bits);if(!frame_)return;
        resampler_.Scale(source_bits_, source_w_, source_h_, static_cast<BYTE*>(bits), w, h);
        HDC frame_dc=CreateCompatibleDC(nullptr);
        const auto old_frame=SelectObject(frame_dc,frame_);
        POINT pos{current_.left,current_.top},origin{};SIZE size{w,h};
        BLENDFUNCTION blend{AC_SRC_OVER,0,static_cast<BYTE>(std::lround(alpha_*255)),AC_SRC_ALPHA};
        frame_valid_=UpdateLayeredWindow(window_,nullptr,&pos,&size,frame_dc,&origin,0,&blend,ULW_ALPHA)!=FALSE;
        SelectObject(frame_dc,old_frame);DeleteDC(frame_dc);
    }

    bool SaveSnapshot(const wchar_t* path) {
        if (gpu_) return overlay_compositor_.SaveSnapshot(path);
        if(!frame_)return false;
        GdiFlush();
        DIBSECTION dib{};if(!GetObjectW(frame_,sizeof(dib),&dib))return false;
        ComPtr<IWICImagingFactory> factory;
        if(FAILED(CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&factory))))return false;
        ComPtr<IWICBitmap> bitmap;ComPtr<IWICStream> stream;ComPtr<IWICBitmapEncoder> encoder;ComPtr<IWICBitmapFrameEncode> frame;
        if(FAILED(factory->CreateBitmapFromMemory(static_cast<UINT>(dib.dsBm.bmWidth),static_cast<UINT>(dib.dsBm.bmHeight),
            GUID_WICPixelFormat32bppPBGRA,static_cast<UINT>(dib.dsBm.bmWidthBytes),
            static_cast<UINT>(dib.dsBm.bmWidthBytes*dib.dsBm.bmHeight),static_cast<BYTE*>(dib.dsBm.bmBits),&bitmap)) ||
           FAILED(factory->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(path,GENERIC_WRITE)) ||
           FAILED(factory->CreateEncoder(GUID_ContainerFormatPng,nullptr,&encoder)) ||
           FAILED(encoder->Initialize(stream.get(),WICBitmapEncoderNoCache)) || FAILED(encoder->CreateNewFrame(&frame,nullptr)) ||
           FAILED(frame->Initialize(nullptr)))return false;
        WICPixelFormatGUID format=GUID_WICPixelFormat32bppBGRA;
        if(FAILED(frame->SetSize(static_cast<UINT>(dib.dsBm.bmWidth),static_cast<UINT>(dib.dsBm.bmHeight))) ||
           FAILED(frame->SetPixelFormat(&format)) || FAILED(frame->WriteSource(bitmap.get(),nullptr)))return false;
        return SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
    }

private:
    static constexpr float kEndScale = 0.08f;
    static float FlightEaseClosing(float progress) { return OperationFlightEase(progress, false); }
    // Keep the departing card legible, then fade with zero endpoint velocities.
    static float FlightFadeClosing(float progress) {
        const float t = std::clamp((progress - 0.40f) / 0.60f, 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }
    static float FlightEaseOpening(float progress) { return OperationFlightEase(progress, true); }

    static HBITMAP Dib(int w,int h,void** bits) {
        BITMAPINFO info{};info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);info.bmiHeader.biWidth=w;
        info.bmiHeader.biHeight=-h;info.bmiHeader.biPlanes=1;info.bmiHeader.biBitCount=32;info.bmiHeader.biCompression=BI_RGB;
        return CreateDIBSection(nullptr,&info,DIB_RGB_COLORS,bits,nullptr,0);
    }

    static LRESULT CALLBACK OverlayProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCHITTEST) return HTTRANSPARENT;
        if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PAINT) {
            PAINTSTRUCT paint{};
            BeginPaint(hwnd, &paint);
            EndPaint(hwnd, &paint);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    bool EnsureOverlay(HWND owner, int width, int height) {
        if (!owner) return false;
        if (overlay_ready_ && overlay_owner_ == owner &&
            !overlay_compositor_.NeedsRecovery()) return true;
        DestroyOverlay();
        static const bool registered = [] {
            WNDCLASSW wc{};
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"PulseOperationFlightComposite";
            wc.lpfnWndProc = OverlayProc;
            return RegisterClassW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
        }();
        if (!registered) return false;
        // Own the whole owner client area up front. The card and the status
        // pill are normally both inside it, so the first minimize does not
        // pay a swap-chain resize at the click.
        RECT owner_client{};
        GetClientRect(owner, &owner_client);
        POINT owner_origin{0, 0};
        ClientToScreen(owner, &owner_origin);
        RECT cover{owner_origin.x, owner_origin.y,
                   owner_origin.x + (std::max)(1L, owner_client.right),
                   owner_origin.y + (std::max)(1L, owner_client.bottom)};
        cover.right = (std::max)(cover.right, cover.left + (std::max)(1, width));
        cover.bottom = (std::max)(cover.bottom, cover.top + (std::max)(1, height));
        overlay_hwnd_ = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            L"PulseOperationFlightComposite", L"", WS_POPUP,
            cover.left, cover.top, cover.right - cover.left, cover.bottom - cover.top,
            owner, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!overlay_hwnd_) return false;
        overlay_rect_ = cover;
        overlay_compositor_.SetSyncInterval(0);
        if (!overlay_compositor_.Init(overlay_hwnd_)) {
            DestroyOverlay();
            return false;
        }
        overlay_ready_ = true;
        overlay_owner_ = owner;
        // Commit one empty frame and touch the window while it is still
        // hidden. The first real flight then only updates an existing DComp
        // target instead of initializing window composition on the click.
        if (auto* dc = overlay_compositor_.Dc()) {
            dc->BeginDraw();
            dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
            if (SUCCEEDED(dc->EndDraw())) overlay_compositor_.Present();
        }
        ShowWindow(overlay_hwnd_, SW_SHOWNOACTIVATE);
        ShowWindow(overlay_hwnd_, SW_HIDE);
        return true;
    }

    void DestroyOverlay() {
        if (overlay_hwnd_) {
            overlay_compositor_.Shutdown();
            DestroyWindow(overlay_hwnd_);
            overlay_hwnd_ = nullptr;
        }
        overlay_ready_ = false;
        overlay_owner_ = nullptr;
        overlay_rect_ = {};
    }

    void StopGpu() {
        if (overlay_hwnd_) ShowWindow(overlay_hwnd_, SW_HIDE);
        overlay_compositor_.ClearZoom();
        gpu_ = false;
        manual_ = false;
    }

    float GpuProgress() const {
        if (manual_) return manual_progress_;
        if (gpu_started_qpc_.QuadPart == 0 || qpc_freq_.QuadPart == 0 || gpu_duration_ == 0) return 0.0f;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const double elapsed_ms = static_cast<double>(now.QuadPart - gpu_started_qpc_.QuadPart) * 1000.0 /
                                  static_cast<double>(qpc_freq_.QuadPart);
        return std::clamp(static_cast<float>(elapsed_ms / gpu_duration_), 0.0f, 1.0f);
    }

    RECT GpuBounds() const {
        const float progress = GpuProgress();
        const float t = OperationFlightEase(progress, gpu_opening_);
        const float scale = gpu_from_scale_ + (gpu_to_scale_ - gpu_from_scale_) * t;
        const float width = static_cast<float>(full_.right - full_.left);
        const float height = static_cast<float>(full_.bottom - full_.top);
        const float full_cx = (full_.left + full_.right) * 0.5f;
        const float full_cy = (full_.top + full_.bottom) * 0.5f;
        const float cx = scale_center_.x + (full_cx - scale_center_.x) * scale;
        const float cy = scale_center_.y + (full_cy - scale_center_.y) * scale;
        return RECT{
            static_cast<LONG>(std::lround(cx - width * scale * 0.5f)),
            static_cast<LONG>(std::lround(cy - height * scale * 0.5f)),
            static_cast<LONG>(std::lround(cx + width * scale * 0.5f)),
            static_cast<LONG>(std::lround(cy + height * scale * 0.5f))};
    }

    float GpuOpacity() const {
        const float progress = GpuProgress();
        const float t = gpu_opening_ ? FlightEaseOpening(progress) : FlightFadeClosing(progress);
        return gpu_from_alpha_ + (gpu_to_alpha_ - gpu_from_alpha_) * t;
    }

    bool StartGpu(Compositor& compositor, HWND owner, RECT full, POINT anchor,
                  bool opening, UINT duration, D2D1_COLOR_F background,
                  const RECT* initial, float initial_alpha) {
        auto* source = compositor.HeldFrame();
        if (!source || full.right <= full.left || full.bottom <= full.top) return false;
        if (!EnsureOverlay(owner, full.right - full.left, full.bottom - full.top)) return false;

        const LONG small_w = (std::max)(1L, static_cast<LONG>(std::lround((full.right - full.left) * kEndScale)));
        const LONG small_h = (std::max)(1L, static_cast<LONG>(std::lround((full.bottom - full.top) * kEndScale)));
        const RECT small_rect{anchor.x - small_w / 2, anchor.y - small_h / 2,
                              anchor.x - small_w / 2 + small_w, anchor.y - small_h / 2 + small_h};
        RECT flight_union{};
        UnionRect(&flight_union, &full, &small_rect);
        RECT cover = overlay_rect_;
        if (cover.right <= cover.left || cover.bottom <= cover.top) cover = flight_union;
        RECT merged{};
        UnionRect(&merged, &cover, &flight_union);
        cover = merged;
        const int width = cover.right - cover.left;
        const int height = cover.bottom - cover.top;
        if (width <= 0 || height <= 0) return false;
        if (!EqualRect(&cover, &overlay_rect_)) {
            SetWindowPos(overlay_hwnd_, HWND_TOP, cover.left, cover.top, width, height,
                         SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            if (overlay_compositor_.Width() != width || overlay_compositor_.Height() != height) {
                overlay_compositor_.Resize(width, height);
            }
            overlay_rect_ = cover;
        }
        union_ = overlay_rect_;
        auto* dc = overlay_compositor_.Dc();
        if (!dc) return false;

        const D2D1_RECT_F card_rect{
            static_cast<float>(full.left - union_.left), static_cast<float>(full.top - union_.top),
            static_cast<float>(full.right - union_.left), static_cast<float>(full.bottom - union_.top)};
        const float radius = 8.0f * static_cast<float>(pulse::compat::WindowDpi(compositor.Hwnd())) / 96.0f;
        ComPtr<ID2D1SolidColorBrush> backdrop;
        dc->CreateSolidColorBrush(D2D1::ColorF(background.r, background.g, background.b, 1.0f), &backdrop);
        // The captured target may carry an opaque alpha mode; clip the overlay
        // itself so the flight keeps the card's rounded silhouette.
        ComPtr<ID2D1RoundedRectangleGeometry> silhouette;
        ComPtr<ID2D1Layer> silhouette_layer;
        ComPtr<ID2D1Factory> factory;
        dc->GetFactory(&factory);
        if (factory.get()) {
            factory->CreateRoundedRectangleGeometry(
                D2D1::RoundedRect(card_rect, radius, radius), &silhouette);
        }
        dc->CreateLayer(&silhouette_layer);
        // The real card gets its drop shadow from the DWM frame. The flyout
        // overlay is a borderless DirectComposition surface, so reproduce the
        // same soft elevation once while building the held frame; this adds no
        // per-frame work and keeps the flight from looking pasted on.
        ComPtr<ID2D1CommandList> shadow_commands;
        ComPtr<ID2D1Effect> shadow_effect;
        if (SUCCEEDED(dc->CreateCommandList(&shadow_commands))) {
            ComPtr<ID2D1Image> previous_target;
            dc->GetTarget(&previous_target);
            ComPtr<ID2D1SolidColorBrush> shadow_brush;
            if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &shadow_brush))) {
                dc->SetTarget(shadow_commands.get());
                dc->BeginDraw();
                dc->Clear(D2D1::ColorF(0, 0, 0, 0));
                dc->FillRoundedRectangle(D2D1::RoundedRect(card_rect, radius, radius), shadow_brush.get());
                dc->EndDraw();
                shadow_commands->Close();
            }
            if (previous_target.get()) dc->SetTarget(previous_target.get());
            if (SUCCEEDED(dc->CreateEffect(CLSID_D2D1Shadow, &shadow_effect))) {
                shadow_effect->SetInput(0, shadow_commands.get());
                const float dpi_scale = static_cast<float>(pulse::compat::WindowDpi(compositor.Hwnd())) / 96.0f;
                shadow_effect->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, 4.0f * dpi_scale);
                shadow_effect->SetValue(D2D1_SHADOW_PROP_COLOR,
                    D2D1::Vector4F(0.0f, 0.0f, 0.0f, 0.28f));
            }
        }
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
        if (shadow_effect.get()) {
            dc->DrawImage(shadow_effect.get(), D2D1::Point2F(0, 0));
        }
        bool layer_pushed = false;
        if (silhouette.get() && silhouette_layer.get()) {
            D2D1_LAYER_PARAMETERS1 layer = D2D1::LayerParameters1();
            layer.geometricMask = silhouette.get();
            layer.maskAntialiasMode = D2D1_ANTIALIAS_MODE_PER_PRIMITIVE;
            dc->PushLayer(layer, silhouette_layer.get());
            layer_pushed = true;
        }
        if (backdrop.get()) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(card_rect, radius, radius), backdrop.get());
        }
        dc->DrawBitmap(source, card_rect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        if (layer_pushed) dc->PopLayer();
        if (FAILED(dc->EndDraw())) {
            ShowWindow(overlay_hwnd_, SW_HIDE);
            return false;
        }
        if (FAILED(overlay_compositor_.Present())) {
            ShowWindow(overlay_hwnd_, SW_HIDE);
            return false;
        }

        full_ = full;
        const float full_cx = (full.left + full.right) * 0.5f;
        const float full_cy = (full.top + full.bottom) * 0.5f;
        scale_center_ = POINT{
            static_cast<LONG>(std::lround((anchor.x - kEndScale * full_cx) / (1.0f - kEndScale))),
            static_cast<LONG>(std::lround((anchor.y - kEndScale * full_cy) / (1.0f - kEndScale)))};
        gpu_from_scale_ = opening ? kEndScale : 1.0f;
        if (initial && full.right > full.left) {
            gpu_from_scale_ = std::clamp(
                static_cast<float>(initial->right - initial->left) / (full.right - full.left),
                kEndScale, 1.0f);
        }
        gpu_to_scale_ = opening ? 1.0f : kEndScale;
        gpu_from_alpha_ = initial ? std::clamp(initial_alpha, 0.0f, 1.0f) : (opening ? 0.2f : 1.0f);
        gpu_to_alpha_ = opening ? 1.0f : 0.0f;
        gpu_opening_ = opening;
        gpu_duration_ = (std::max)(1u, duration);
        manual_ = false;
        const float origin_x = static_cast<float>(scale_center_.x - union_.left);
        const float origin_y = static_cast<float>(scale_center_.y - union_.top);
        if (!overlay_compositor_.PlayZoomEased(
                origin_x, origin_y, gpu_from_scale_, gpu_to_scale_,
                gpu_from_alpha_, gpu_to_alpha_, static_cast<double>(gpu_duration_) / 1000.0,
                opening ? FlightEaseOpening : FlightEaseClosing,
                opening ? FlightEaseOpening : FlightFadeClosing)) {
            ShowWindow(overlay_hwnd_, SW_HIDE);
            return false;
        }
        // The composition animation starts at Commit(); timestamp after it so
        // the UI-side end timer does not cut the last composed frame.
        QueryPerformanceFrequency(&qpc_freq_);
        QueryPerformanceCounter(&gpu_started_qpc_);
        gpu_ = true;
        ShowWindow(overlay_hwnd_, SW_SHOWNOACTIVATE);
        return true;
    }

    bool StartCpu(Compositor& compositor, HWND owner, RECT full, POINT anchor,
                  bool opening, UINT duration, D2D1_COLOR_F background,
                  const RECT* initial, float initial_alpha) {
        auto* dc=compositor.Dc();
        if(!dc)return false;
        ComPtr<ID2D1Image> image;
        dc->GetTarget(&image);
        ComPtr<ID2D1Bitmap1> target;
        if(!image.get() || FAILED(image->QueryInterface(IID_PPV_ARGS(&target))))return false;
        const auto size=target->GetPixelSize();
        source_w_=static_cast<int>(size.width);source_h_=static_cast<int>(size.height);
        if(!source_w_ || !source_h_)return false;
        D2D1_BITMAP_PROPERTIES1 props{};
        props.pixelFormat=target->GetPixelFormat();props.dpiX=props.dpiY=96;
        props.bitmapOptions=D2D1_BITMAP_OPTIONS_CPU_READ|D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
        ComPtr<ID2D1Bitmap1> cpu;
        if(FAILED(dc->CreateBitmap(size,nullptr,0,&props,&cpu)) || FAILED(cpu->CopyFromBitmap(nullptr,target.get(),nullptr)))return false;
        D2D1_MAPPED_RECT map{};
        if(FAILED(cpu->Map(D2D1_MAP_OPTIONS_READ,&map)))return false;
        void* bits=nullptr;
        source_=Dib(source_w_,source_h_,&bits);
        if(bits)for(int y=0;y<source_h_;++y)
            std::memcpy(static_cast<BYTE*>(bits)+y*source_w_*4,map.bits+y*map.pitch,static_cast<size_t>(source_w_)*4);
        cpu->Unmap();
        if(!source_)return false;
        source_bits_=static_cast<BYTE*>(bits);
        const bool opaque=target->GetPixelFormat().alphaMode==D2D1_ALPHA_MODE_IGNORE;
        const float radius=8.0f*static_cast<float>(pulse::compat::WindowDpi(compositor.Hwnd()))/96.0f;
        for(int y=0;y<source_h_;++y)for(int x=0;x<source_w_;++x) {
            BYTE* pixel=source_bits_+(static_cast<size_t>(y)*source_w_+x)*4;
            // Acrylic is premultiplied over the live desktop in the real
            // window. Flatten its captured tint onto the card's theme surface
            // before applying the independent flight opacity.
            const float missing=opaque?0.0f:1.0f-pixel[3]/255.0f;
            const float bg[3]{background.b,background.g,background.r};
            for(int c=0;c<3;++c)
                pixel[c]=static_cast<BYTE>(std::clamp(std::lround(pixel[c]+255.0f*bg[c]*missing),0L,255L));
            pixel[3]=255;
            const float cx=std::clamp(x+.5f,radius,source_w_-radius);
            const float cy=std::clamp(y+.5f,radius,source_h_-radius);
            const float dx=x+.5f-cx,dy=y+.5f-cy;
            const float coverage=std::clamp(radius+.5f-std::sqrt(dx*dx+dy*dy),0.0f,1.0f);
            for(int c=0;c<4;++c)pixel[c]=static_cast<BYTE>(std::lround(pixel[c]*coverage));
        }
        RECT small_bounds{};
        const LONG w=std::max(1L,static_cast<LONG>(std::lround((full.right-full.left)*.08)));
        const LONG h=std::max(1L,static_cast<LONG>(std::lround((full.bottom-full.top)*.08)));
        small_bounds={anchor.x-w/2,anchor.y-h/2,anchor.x-w/2+w,anchor.y-h/2+h};
        from_=initial?*initial:(opening?small_bounds:full);to_=opening?full:small_bounds;
        from_alpha_=initial?initial_alpha:(opening?.2f:1.0f);to_alpha_=opening?1.0f:0.0f;
        opening_=opening;duration_=duration;
        static const bool registered=[] {
            WNDCLASSW wc{};wc.hInstance=GetModuleHandleW(nullptr);wc.lpszClassName=L"PulseOperationFlight";
            wc.lpfnWndProc=[](HWND hwnd,UINT msg,WPARAM wp,LPARAM lp)->LRESULT {
                if(msg==WM_NCHITTEST)return HTTRANSPARENT;
                if(msg==WM_MOUSEACTIVATE)return MA_NOACTIVATE;
                return DefWindowProcW(hwnd,msg,wp,lp);
            };
            return RegisterClassW(&wc)!=0 || GetLastError()==ERROR_CLASS_ALREADY_EXISTS;
        }();
        if(!registered){Stop();return false;}
        window_=CreateWindowExW(WS_EX_LAYERED|WS_EX_TRANSPARENT|WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW,
            L"PulseOperationFlight",L"",WS_POPUP,0,0,1,1,owner,nullptr,GetModuleHandleW(nullptr),nullptr);
        if(!window_){Stop();return false;}
        Sample(0);
        if(!frame_valid_){Stop();return false;}
        started_ = motion::NowMs();
        ShowWindow(window_,SW_SHOWNOACTIVATE);return true;
    }

    HWND window_=nullptr;HBITMAP source_=nullptr,frame_=nullptr;
    OperationResampler resampler_;
    BYTE* source_bits_=nullptr;
    int source_w_=0,source_h_=0;RECT from_{},to_{},current_{};
    float from_alpha_=1,to_alpha_=1,alpha_=1;bool opening_=false,frame_valid_=false;
    ULONGLONG started_=0;UINT duration_=1;

    bool gpu_enabled_=true;
    bool gpu_=false;
    HWND overlay_hwnd_=nullptr;
    HWND overlay_owner_=nullptr;
    bool overlay_ready_=false;
    Compositor overlay_compositor_;
    RECT overlay_rect_{};
    RECT full_{}, union_{};
    POINT scale_center_{};
    float gpu_from_scale_=1.0f, gpu_to_scale_=1.0f;
    float gpu_from_alpha_=1.0f, gpu_to_alpha_=1.0f;
    LARGE_INTEGER gpu_started_qpc_{};
    LARGE_INTEGER qpc_freq_{};
    UINT gpu_duration_=1;
    bool gpu_opening_=false;
    bool manual_=false;
    float manual_progress_=0.0f;
};
}
