// ui_compositor.h — D3D11 + D2D + DWrite device, Mica, screenshot.
#pragma once
#include "FluentTokens.h"
#include <windows.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <dcomp.h>
#include <d2d1_3.h>
#include <dwrite_3.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <memory>
#include <string>
#include <string_view>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

namespace pulse::ui {

class LumaTextRenderer;
struct LumaTextStats;

template <typename T>
struct ComPtr {
    T* p = nullptr;
    ~ComPtr() { if (p) p->Release(); }
    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ComPtr(ComPtr&& o) noexcept { p = o.p; o.p = nullptr; }
    ComPtr& operator=(ComPtr&& o) noexcept { if (p) p->Release(); p = o.p; o.p = nullptr; return *this; }
    T* operator->() const { return p; }
    T** operator&() { return &p; }
    T* get() const { return p; }
    void reset() { if (p) p->Release(); p = nullptr; }
};

class Compositor {
    friend struct QuickPreviewAuditTest;
    friend struct RenameOverlayTest;
public:
    Compositor();
    ~Compositor();

    bool Init(HWND hwnd);
    void SetCompositionAboveChildren(bool enabled) { composition_above_children_ = enabled; }
    // Secondary tool/progress windows sharing the UI thread's DXGI device use
    // sync_interval=0 so their Present() never VSync-stalls the main window.
    void SetSyncInterval(UINT interval) { sync_interval_ = interval; }
    UINT SyncInterval() const noexcept { return sync_interval_; }
    // Keeps a DirectComposition swap chain's backing height at >= logical height with
    // headroom_px slack and clips the root visual to logical (width_, height_), so
    // frequent height-only resizes (e.g. header_scroll) avoid d3d->Flush()+ResizeBuffers().
    void SetGrowOnlyHeight(bool enabled, int headroom_px = 384);
    struct SharedThreadDevices {
        ID3D11Device* d3d = nullptr;
        IDXGIDevice1* dxgi = nullptr;
        ID2D1Factory1* d2d_factory = nullptr;
        ID2D1Device* d2d = nullptr;
        IDCompositionDevice* dcomp = nullptr;
    };
    // Shares this UI thread's single D3D11 + D2D device with non-Compositor
    // surfaces (such as the desktop layer and transient overlay windows) so the
    // process does not pay ~15-20 MB of GPU driver heaps and worker threads per surface.
    static bool AcquireSharedThreadDevices(SharedThreadDevices& out);
    static void ReleaseSharedThreadDevices(ID3D11Device* d3d) noexcept;
    // Creates a composition-only IDCompositionDevice (safe when the thread's IDXGIDevice
    // is already bound to another IDCompositionDevice, including on Windows 10 where v1
    // DCompositionCreateDevice(nullptr, ...) returns E_INVALIDARG).
    static HRESULT CreateCompositionOnlyDevice(IDCompositionDevice** out) noexcept;

    // Starts creating the process's first D3D11 device on a worker thread;
    // the first Init on any thread takes it (waiting if needed) instead of
    // creating its own. Driver loading dominates that call (about 250 ms on
    // NVIDIA), so calling this early takes it off the startup critical path.
    static void PrefetchSharedDevice();
    const std::wstring& InitializationError() const { return initialization_error_; }
    void Shutdown();
    void TrimIdleTextCaches() noexcept;
    void HibernateHiddenSurface() noexcept;
    void EnsureAwake() noexcept;
    static void TrimThreadGraphicsForBackground() noexcept;
    void Resize(int width, int height);
    // dirty: the only client rect this frame drew (partial redraw); null for
    // a whole frame. Ignored unless CanPresentPartial().
    // Reports swap-chain/DirectComposition submission status; S_OK alone means
    // both succeeded. Existing callers may deliberately ignore the status.
#ifdef PULSE_WITH_SELFTEST
    HRESULT LastPresentCountForTest(UINT* count) const {
        return swapChain_.get() ? swapChain_->GetLastPresentCount(count) : E_FAIL;
    }
#endif
    // Transfer the existing premultiplied chain to a WUC root in the same HWND slot.
    bool IsCurrentForeground(IDXGISwapChain1* chain) const { return chain && chain == swapChain_.get(); }
    IDXGISwapChain1* DetachForeground();
    bool RestoreForeground();
    // Optional second DirectComposition layer below the UI swapchain (e.g. dedicated-thread
    // Liquid Glass swapchain). Passing nullptr detaches and releases the backdrop visual.
    // When defer_commit is true, marks DComp dirty without committing immediately so the
    // upcoming Present() commits backdropVisual_ + compositionVisual_ atomically.
    bool SetBackdropSwapChain(IDXGISwapChain1* sc, bool defer_commit = false);
    void SetBackdropClip(int w, int h, bool defer_commit = false);
    bool HasBackdropSwapChain() const noexcept { return backdropVisual_.get() != nullptr; }
    uint64_t DCompCommitCount() const noexcept { return dcomp_commit_count_; }
    bool DCompDirty() const noexcept { return dcomp_dirty_; }
    UINT SwapChainFlags() const noexcept { return swapchain_flags_; }
    // Non-blocking check against the DXGI waitable latency object so rapid WM_MOUSEMOVE
    // bursts can skip into the next VBlank before BeginDraw() instead of stalling inside EndDraw().
    bool TryAcquireFrameSlot(DWORD timeout_ms = 0) noexcept;
    bool LastPresentSkippedStillDrawing() const noexcept { return last_present_ == DXGI_ERROR_WAS_STILL_DRAWING; }
    HRESULT Present(const RECT* dirty = nullptr, bool skip_frame_copy = false);
    // Partial present supporting 1..N dirty rects (e.g. perimeter rim strips for
    // pointer glare updates without touching interior pixels).
    HRESULT PresentDirtyRects(const RECT* dirty_rects, UINT count, bool skip_frame_copy = false);
    // Partial redraw (plans/Pulse_局部重绘方案.md): the swap chain keeps its
    // buffers (FLIP_SEQUENTIAL) and the last frame reached the screen whole,
    // so the next one may redraw part of it. PULSE_PARTIAL_REDRAW=0 turns it off.
    static bool PartialRedrawEnabled();
    bool CanPresentPartial() const {
        return partial_swap_ && !full_next_ && !device_lost_ && !captureNext_ &&
            (!WantsFrameCopy() || frameCopy_.get());
    }
    void ForceFullFrame() { full_next_ = true; }
    // The last Present: S_OK once DWM took the frame; DXGI_STATUS_OCCLUDED while the window
    // cannot show it (hidden), which drops the frame; E_PENDING before the first.
    HRESULT LastPresent() const { return last_present_; }
    // A lost device, or a swap chain that could not be resized: the next
    // Recover() rebuilds the window's graphics.
    void NotifyDeviceLost(HRESULT reason);
    bool Recover();
    bool NeedsRecovery() const { return device_lost_; }
    bool SaveSnapshot(const wchar_t* path);
    // The frame just drawn (after EndDraw, before Present) inside region, clamped to the window
    // (region is updated): premultiplied BGRA rows.
    bool ReadPixels(RECT& region, std::vector<uint32_t>& out);
    // GPU-only copy of a clamped client-pixel region of the current target bitmap into a
    // device-shared ID2D1Bitmap1 on this compositor's ID2D1Device (zero CPU readback).
    // Reuses `in_out` in place when pixel size and format match; safe inside BeginDraw/EndDraw
    // (flushes pending D2D commands to GPU first when `flush_dc` is true).
    bool CopyTargetRegionToBitmap(RECT& region,
                                  Microsoft::WRL::ComPtr<ID2D1Bitmap1>& in_out,
                                  bool flush_dc = true);
    // Test hook: with PULSE_TEST_FRAME_DUMP naming a folder and a tag set, every
    // Present also saves its frame as <folder>\<tag>-<window class>.png (last frame wins).
    static void SetFrameDumpTag(const std::wstring& tag);

    ID3D11Device* GlassSourceDevice() const noexcept { return d3dDevice_.get(); }
    ID2D1Device* D2DDevice() const noexcept { return d2dDevice_.get(); }
    ID2D1DeviceContext* Dc() const {
        const_cast<Compositor*>(this)->EnsureAwake();
        return dc_.get();
    }
    IDWriteFactory2* DwriteFactory() const { return dwriteFactory_.get(); }
    HWND Hwnd() const { return hwnd_; }
    bool AdapterDescription(DXGI_ADAPTER_DESC& description) const {
        ComPtr<IDXGIAdapter> adapter;
        return dxgiDevice_.get() && SUCCEEDED(dxgiDevice_->GetAdapter(&adapter)) &&
            SUCCEEDED(adapter->GetDesc(&description));
    }

    void RecreateTextFormats(float scale);
    bool UpdateTextRenderingParams(HMONITOR monitor);
    IDWriteTextFormat* TextFormat() const { return textFormat_.get(); }
    IDWriteTextFormat* FileNameFormat() const { return fileNameFormat_.get(); }
    IDWriteTextFormat* SmallFormat() const { return smallFormat_.get(); }
    IDWriteTextFormat* HeaderFormat() const { return headerFormat_.get(); }
    IDWriteTextFormat* TabFormat() const { return tabFormat_.get(); }
    // The active tab's title: TabFormat in SemiBold.
    IDWriteTextFormat* TabActiveFormat() const { return tabActiveFormat_.get() ? tabActiveFormat_.get() : tabFormat_.get(); }
    IDWriteTextFormat* AddressFormat() const { return addressFormat_.get(); }
    IDWriteTextFormat* IconFormat() const { return iconFormat_.get(); }
    bool DrawLumaText(std::wstring_view text, IDWriteTextFormat* format,
                      const D2D1_RECT_F& bounds, const D2D1_COLOR_F& foreground,
                      const D2D1_COLOR_F& background,
                      DWRITE_TEXT_ALIGNMENT alignment = DWRITE_TEXT_ALIGNMENT_LEADING);
    // dc->DrawTextLayout, with LumaText glyphs when the UI text uses LumaText
    // (same look as the file list); DirectWrite draws otherwise.
    void DrawTextLayout(D2D1_POINT_2F origin, IDWriteTextLayout* layout,
                        ID2D1SolidColorBrush* brush,
                        D2D1_DRAW_TEXT_OPTIONS options = D2D1_DRAW_TEXT_OPTIONS_NONE);
    bool DrawLumaTextSplit(std::wstring_view text, IDWriteTextFormat* format,
                           const D2D1_RECT_F& bounds, const D2D1_COLOR_F& foreground,
                           std::uint32_t split, const D2D1_COLOR_F& split_foreground,
                           const D2D1_COLOR_F& background);
    bool MeasureLumaText(std::wstring_view text, IDWriteTextFormat* format,
                         float& width, float* height = nullptr);
    bool PaintLumaEdit(HWND hwnd, HDC hdc, IDWriteTextFormat* format,
                       const D2D1_COLOR_F& foreground, const D2D1_COLOR_F& background);
    bool DrawLumaEditOnSurface(HWND hwnd, IDWriteTextFormat* format,
        const D2D1_COLOR_F& foreground, const D2D1_COLOR_F& background, const D2D1_RECT_F& bounds);
    bool PresentLumaEdit(HWND hwnd, IDWriteTextFormat* format,
                         const D2D1_COLOR_F& foreground, const D2D1_COLOR_F& background,
                         bool painted_plain_child = false);
    LRESULT CallLumaEditMouse(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                               IDWriteTextFormat* format);
    void SynchronizeEditSelection(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    bool LumaTextAvailable() const noexcept;
    bool LumaTextEnabled() const noexcept; // Selected UI backend, including accessibility policy.
    bool CustomEditEnabled() const noexcept; // DirectWrite input surfaces in all text modes.
    const LumaTextStats* GetLumaTextStats() const noexcept;

    int Width() const { return width_; }
    int Height() const { return height_; }
    bool UsesTransparentComposition() const { return transparentComposition_; }

    // Menu acrylic samples what the window last showed. When enabled (process
    // wide), Present() first copies the finished frame into a GPU bitmap on the
    // same device; FrameCopy() is null until a frame has been presented.
    static void SetFrameCopyEnabled(bool enabled) noexcept;
    static bool FrameCopyEnabled() noexcept;
    // Per-window opt-out when the window uses native WUC menus/dialogs (e.g.
    // Win11 Liquid Glass) and no popup/dialog reads FrameCopy(); frees the
    // full-window frameCopy_ GPU bitmap immediately.
    void SetFrameCopySuppressed(bool suppressed) noexcept;
    // The address flyout reads the owner only while tracking, including when ordinary
    // menu acrylic is disabled. Its first frame must be complete on a flip swap chain.
    void TrackFlyoutFrames(bool active) {
        if (active) {
            if (++flyout_frames_ == 1) ForceFullFrame();
        } else if (flyout_frames_) --flyout_frames_;
        if (!WantsFrameCopy()) frameCopy_.reset();
    }
    bool TrackingFlyoutFrames() const { return flyout_frames_; }
    bool WantsFrameCopy() const { return flyout_frames_ || (FrameCopyEnabled() && !frame_copy_suppressed_); }
    bool FrameCopySuppressed() const noexcept { return frame_copy_suppressed_; }
    ID2D1Bitmap1* FrameCopy() const { return frameCopy_.get(); }
    // Counts the copies, so a reader can tell the frame has changed.
    unsigned long long FrameCopySerial() const { return frameCopySerial_; }

    // Dialog acrylic (window_helpers BeginSurface): the Pulse window right
    // under a dialog, blurred like menu acrylic. window_material registers
    // the builder; targets built without it keep the plain dialog surface.
    using AcrylicPlateBuilder = bool (*)(ID2D1DeviceContext* dc, ID2D1Bitmap1* frame, POINT frame_origin,
                                         const RECT& card, float scale, bool dark, ComPtr<ID2D1Bitmap1>& plate);
    static void SetAcrylicPlateBuilder(AcrylicPlateBuilder builder) noexcept;
    static AcrylicPlateBuilder GetAcrylicPlateBuilder() noexcept;
    // The window of this thread whose frame copy shows right under `dialog`
    // (screen rect `area`); null when another program's window is in between
    // or nothing of ours is there.
    // A cascade can ignore only its own root and sibling/ancestor popup windows.
    static Compositor* FrameSourceUnder(HWND dialog, const RECT& area, HWND menu_root = nullptr);

    // Theme reveal: the next Present() also keeps that frame in HeldFrame()
    // until ReleaseHeldFrame() (or a resize / device loss drops it).
    void CaptureNextFrame() { captureNext_ = true; }
    void CancelCaptureNextFrame() { captureNext_ = false; }
    ID2D1Bitmap1* HeldFrame() const { return held_.get(); }
    void ReleaseHeldFrame() { held_.reset(); }
    // Keep the already presented target without a new Render()/Present(). The
    // operation card is painted before the click; the hide path only needs a
    // GPU bitmap of that frame, not another full Lumatext/D2D pass.
    bool HoldCurrentFrame();

    // Whole-window zoom on the DirectComposition root visual (runs on the
    // compositor thread, so no frames are pumped). origin is in client pixels.
    // HideContent() makes the visual transparent until PlayZoom starts, so a
    // re-shown window never flashes its previous frame. Return false when
    // composition is unavailable; callers then show/hide without motion.
    bool HideContent();
    bool PlayZoom(float origin_x, float origin_y, bool opening, double duration_s);
    // Same compositor-thread zoom, with explicit scale/opacity endpoints and
    // an easing callback (linear time -> progress). Used by the operation card
    // flight so the card can shrink toward the status pill without per-frame
    // UI-thread resampling.
    using ZoomEase = float (*)(float);
    bool PlayZoomEased(float origin_x, float origin_y, float from_scale, float to_scale,
                       float from_opacity, float to_opacity, double duration_s,
                       ZoomEase scale_ease, ZoomEase opacity_ease);
    void ClearZoom();
    // DirectComposition's own presented-frame counter for this target. The
    // animation is composed by DWM, so app-side Present() counts are not
    // animation frames.
    bool FrameStatistics(DCOMPOSITION_FRAME_STATISTICS* stats) const;

private:
    bool CheckGraphics(HRESULT hr, const wchar_t* stage);
    std::wstring initialization_error_;
    bool InitD3D();
    bool CreateSwapChain();
    void CopyFrame(const RECT* dirty);
    bool HoldTargetFrame();
    void ResizeSwapChain();
    bool ResizeSwapChainTo(int width, int height);
    void ApplyVisualClip() noexcept;
    void ApplyBackdropClip() noexcept;
    HRESULT CommitCompositionHr() noexcept;
    void CloseLatencyWaitable() noexcept;
    static bool IsDeviceLost(HRESULT hr);

    HWND hwnd_ = nullptr;
    bool composition_above_children_ = false;
    UINT sync_interval_ = 1;
    bool grow_only_height_ = false;
    int height_headroom_ = 384;
    int width_ = 0;
    int height_ = 0;
    int backing_width_ = 0;
    int backing_height_ = 0;
    int backdrop_clip_w_ = 0;
    int backdrop_clip_h_ = 0;

    ComPtr<ID3D11Device> d3dDevice_;
    ComPtr<IDXGIDevice1> dxgiDevice_;
    ComPtr<IDXGISwapChain1> swapChain_;
    ComPtr<IDCompositionDevice> compositionDevice_;
    ComPtr<IDCompositionTarget> compositionTarget_;
    ComPtr<IDCompositionVisual> rootVisual_;
    ComPtr<IDCompositionVisual> backdropVisual_;
    ComPtr<IDCompositionVisual> compositionVisual_;
    ComPtr<ID2D1Factory1> d2dFactory_;
    ComPtr<ID2D1Device> d2dDevice_;
    ComPtr<ID2D1DeviceContext> dc_;
    ComPtr<ID2D1Bitmap1> targetBitmap_;
    unsigned flyout_frames_ = 0;
    ComPtr<ID2D1Bitmap1> frameCopy_;
    unsigned long long frameCopySerial_ = 0;
    ComPtr<ID2D1Bitmap1> held_;
    bool captureNext_ = false;
    bool framePresented_ = false;
    ComPtr<IDWriteFactory2> dwriteFactory_;
    ComPtr<IDWriteRenderingParams2> textRenderingParams_;
    ComPtr<IDWriteTextFormat> textFormat_;
    ComPtr<IDWriteTextFormat> fileNameFormat_;
    ComPtr<IDWriteTextFormat> smallFormat_;
    ComPtr<IDWriteTextFormat> headerFormat_;
    ComPtr<IDWriteTextFormat> tabFormat_;
    ComPtr<IDWriteTextFormat> tabActiveFormat_;
    ComPtr<IDWriteTextFormat> addressFormat_;
    ComPtr<IDWriteTextFormat> iconFormat_;
    std::unique_ptr<LumaTextRenderer> lumaText_;
    HMONITOR text_params_monitor_ = nullptr;
    int text_params_mode_ = 0;
    bool transparentComposition_ = false;
    bool device_lost_ = false;
    bool partial_swap_ = false;   // FLIP_SEQUENTIAL: buffers keep their pixels
    HRESULT last_present_ = E_PENDING;
    bool full_next_ = true;       // new buffers, a skipped or occluded present
    bool hibernated_ = false;
    bool frame_copy_suppressed_ = false;
    UINT swapchain_flags_ = 0;
    HANDLE frame_latency_waitable_ = nullptr;
    bool latency_token_held_ = false;
    bool dcomp_dirty_ = false;
    uint64_t dcomp_commit_count_ = 0;
};

} // namespace pulse::ui
