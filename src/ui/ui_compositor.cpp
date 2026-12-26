#include "picker_proof_trace.h"
// ui_compositor.cpp
#include "ui_compositor.h"
#include "../common/windows_compat.h"
#include "../common/localization.h"
#include "lumatext_renderer.h"
#include "typography.h"
#include "FluentTokens.h"
#include "text_contrast_scope.h"
#ifdef PULSE_STARTUP_TRACE_DIAGNOSTICS
#include "../app/startup_trace.h"
#endif
#include <commctrl.h>
#include <dxgi1_3.h>
#include <prsht.h>
#include <shellscalingapi.h>
#include <shlobj.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace pulse::ui {
namespace {
void TraceGraphics(const char* label) noexcept {
#ifdef PULSE_STARTUP_TRACE_DIAGNOSTICS
    app::startup_trace::Mark(label);
#else
    (void)label;
#endif
}
}

namespace {

// One D3D11 + D2D device per UI thread, shared by every Compositor on it.
// Each hardware device costs the process driver worker threads (9 per device
// on current NVIDIA drivers) and ~15 MB of driver heaps, and Pulse keeps
// several composited windows alive at once: the main window plus the hidden,
// reusable quick preview and file operation windows, and any open dialog.
// Every window still owns its device context, swap chain and
// DirectComposition device. The D2D factory is single-threaded, hence the
// per-thread scope. A plain pointer (not a thread_local object) stays valid
// for compositors that are destroyed during static teardown.
struct SharedGraphics {
    ComPtr<ID3D11Device> d3d;
    ComPtr<IDXGIDevice1> dxgi;
    ComPtr<ID2D1Factory1> factory;
    ComPtr<ID2D1Device> d2d;
    ComPtr<IDCompositionDevice> dcomp;
    unsigned users = 0;
    bool allow_lumatext = false;
};
thread_local SharedGraphics* t_shared_graphics = nullptr;

HRESULT CreateD3DDevice(ComPtr<ID3D11Device>& device) {
    // Pulse submits little work per frame, all from its UI threads. The
    // driver's own threading buys nothing for that and costs ~24 threads and
    // 10 MB of heaps on NVIDIA drivers, so it stays off.
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT |
                 D3D11_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS;
#ifdef _DEBUG
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
        levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &device, nullptr, nullptr);
    if (FAILED(hr)) {
        device.reset();
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &device, nullptr, nullptr);
    }
    return hr;
}

// PrefetchSharedDevice's hand-off. Never freed: a worker still inside the
// driver at process exit must not find it destroyed.
struct DevicePrefetch {
    std::mutex mutex;
    std::condition_variable ready;
    bool started = false;
    bool done = false;
    ComPtr<ID3D11Device> device;  // null once taken or when creation failed
};
DevicePrefetch& Prefetch() {
    static DevicePrefetch* prefetch = new DevicePrefetch;
    return *prefetch;
}

// The prefetched device, once; null when none was started, it failed, or
// it was taken already. Waits for a creation still in flight.
ComPtr<ID3D11Device> TakePrefetchedDevice() {
    DevicePrefetch& prefetch = Prefetch();
    std::unique_lock<std::mutex> lock(prefetch.mutex);
    if (!prefetch.started) return {};
    prefetch.ready.wait(lock, [&] { return prefetch.done; });
    return std::move(prefetch.device);
}

template <typename T>
void AssignRef(ComPtr<T>& target, T* value) {
    target.reset();
    if (value) value->AddRef();
    target.p = value;
}

} // namespace

Compositor::Compositor() = default;
Compositor::~Compositor() { Shutdown(); }

bool Compositor::CheckGraphics(HRESULT hr, const wchar_t* stage) {
    if (SUCCEEDED(hr)) return true;
    wchar_t message[256]{};
    swprintf_s(message, L"%s failed (HRESULT 0x%08X)", stage, static_cast<unsigned>(hr));
    initialization_error_ = message;
    PWSTR local = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
        const std::wstring directory = std::wstring(local) + L"\\Pulse";
        CoTaskMemFree(local);
        CreateDirectoryW(directory.c_str(), nullptr);
        FILE* log = nullptr;
        if (_wfopen_s(&log, (directory + L"\\pulse_graphics.log").c_str(), L"a, ccs=UTF-8") == 0) {
            fwprintf(log, L"%s\n", message);
            fclose(log);
        }
    }
    return false;
}

bool Compositor::IsDeviceLost(HRESULT hr) {
    return hr == D2DERR_RECREATE_TARGET || hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

namespace {
// Compositors of this thread (one shared device), for FrameSourceUnder.
thread_local std::vector<Compositor*> t_compositors;
std::atomic<Compositor::AcrylicPlateBuilder> g_acrylic_plate_builder{nullptr};
}

bool Compositor::Init(HWND hwnd) {
    initialization_error_.clear();
    hwnd_ = hwnd;
    if (std::find(t_compositors.begin(), t_compositors.end(), this) == t_compositors.end())
        t_compositors.push_back(this);
    device_lost_ = false;
    if (!InitD3D()) return false;
    TraceGraphics("graphics_device_ready");
    RECT rc;
    GetClientRect(hwnd_, &rc);
    width_ = std::max(1L, rc.right - rc.left);
    height_ = std::max(1L, rc.bottom - rc.top);
    if (!CreateSwapChain()) return false;
    TraceGraphics("graphics_swapchain_ready");
    ResizeSwapChain();
    TraceGraphics("graphics_target_ready");
    return targetBitmap_.get() != nullptr;
}

void Compositor::Shutdown() {
    t_compositors.erase(std::remove(t_compositors.begin(), t_compositors.end(), this), t_compositors.end());
    if (!dc_.get() && !d3dDevice_.get()) return; // already shut down
    ReleaseSharedThreadDevices(d3dDevice_.get());
    if (lumaText_) lumaText_->Shutdown();
    frameCopy_.reset();
    held_.reset();
    targetBitmap_.reset();
    if (dc_.get()) dc_->SetTarget(nullptr);
    if (backdropVisual_.get()) {
        if (rootVisual_.get()) rootVisual_->RemoveVisual(backdropVisual_.get());
        backdropVisual_->SetContent(nullptr);
    }
    if (viewportAttached_ && viewportVisual_.get() && rootVisual_.get())
        rootVisual_->RemoveVisual(viewportVisual_.get());
    viewportAttached_ = false;
    viewportVisual_.reset();
    viewportSurface_.reset();
    if (viewportHandle_) {
        CloseHandle(viewportHandle_);
        viewportHandle_ = nullptr;
    }
    viewportBounds_ = {};
    viewportVisible_ = false;
    if (compositionVisual_.get()) {
        if (rootVisual_.get()) rootVisual_->RemoveVisual(compositionVisual_.get());
        compositionVisual_->SetContent(nullptr);
    }
    if (compositionTarget_.get()) compositionTarget_->SetRoot(nullptr);
    if (compositionDevice_.get()) compositionDevice_->Commit();
    dcomp_dirty_ = false;
    backdropVisual_.reset();
    compositionVisual_.reset();
    rootVisual_.reset();
    compositionTarget_.reset();
    compositionDevice_.reset();
    backdrop_clip_w_ = 0;
    backdrop_clip_h_ = 0;
    CloseLatencyWaitable();
    swapChain_.reset();
    dc_.reset();
    d2dDevice_.reset();
    d2dFactory_.reset();
    dxgiDevice_.reset();
    d3dDevice_.reset();
    dwriteFactory_.reset();
    textRenderingParams_.reset();
    text_params_monitor_ = nullptr;
    typography::InvalidateCaches();
    textFormat_.reset();
    fileNameFormat_.reset();
    smallFormat_.reset();
    headerFormat_.reset();
    tabFormat_.reset();
    tabActiveFormat_.reset();
    addressFormat_.reset();
    iconFormat_.reset();
    transparentComposition_ = false;
    hwnd_ = nullptr;
    device_lost_ = false;
    hibernated_ = false;
    backing_width_ = 0;
    backing_height_ = 0;
}

void Compositor::PrefetchSharedDevice() {
    DevicePrefetch& prefetch = Prefetch();
    {
        std::lock_guard<std::mutex> lock(prefetch.mutex);
        if (prefetch.started) return;
        prefetch.started = true;
    }
    TraceGraphics("graphics_prefetch_scheduled");
    try {
        std::thread([] {
            TraceGraphics("graphics_prefetch_worker_begin");
            ComPtr<ID3D11Device> device;
            const bool ok = SUCCEEDED(CreateD3DDevice(device));
            TraceGraphics("graphics_prefetch_worker_created");
            DevicePrefetch& state = Prefetch();
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                if (ok) state.device = std::move(device);
                state.done = true;
            }
            state.ready.notify_all();
        }).detach();
    } catch (...) {
        std::lock_guard<std::mutex> lock(prefetch.mutex);
        prefetch.done = true;  // InitD3D creates the device itself
    }
}

bool Compositor::AcquireSharedThreadDevices(SharedThreadDevices& out) {
    out = {};
    SharedGraphics* shared = t_shared_graphics;
    if (shared && shared->d3d->GetDeviceRemovedReason() != S_OK) {
        t_shared_graphics = nullptr;
        delete shared;
        shared = nullptr;
    }
    if (!shared) {
        auto created = std::make_unique<SharedGraphics>();
        created->d3d = TakePrefetchedDevice();
        if (created->d3d.get() && created->d3d->GetDeviceRemovedReason() != S_OK) created->d3d.reset();
        if (!created->d3d.get() && FAILED(CreateD3DDevice(created->d3d))) return false;
        if (FAILED(created->d3d->QueryInterface(&created->dxgi))) return false;
        // Latency 2 allows a secondary tool/progress swap chain on the same UI
        // thread to submit without forcing mid-scene D3D11 stalls on the main window.
        created->dxgi->SetMaximumFrameLatency(2);

        D2D1_FACTORY_OPTIONS opts{};
#ifdef _DEBUG
        opts.debugLevel = D2D1_DEBUG_LEVEL_INFORMATION;
#endif
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1),
                &opts, reinterpret_cast<void**>(&created->factory)))) {
            return false;
        }
        if (FAILED(created->factory->CreateDevice(created->dxgi.get(), &created->d2d))) return false;
        shared = created.release();
        t_shared_graphics = shared;
    }
    if (!shared->dcomp.get()) {
        DCompositionCreateDevice(shared->dxgi.get(), __uuidof(IDCompositionDevice),
            reinterpret_cast<void**>(&shared->dcomp));
    }
    ++shared->users;
    out.d3d = shared->d3d.get();
    out.dxgi = shared->dxgi.get();
    out.d2d_factory = shared->factory.get();
    out.d2d = shared->d2d.get();
    out.dcomp = shared->dcomp.get();
    return true;
}

HRESULT Compositor::CreateCompositionOnlyDevice(IDCompositionDevice** out) noexcept {
    if (!out) return E_POINTER;
    *out = nullptr;
    using CreateDevice2Fn = HRESULT(WINAPI*)(IUnknown*, REFIID, void**);
    static const auto create2 = []() noexcept -> CreateDevice2Fn {
        HMODULE mod = GetModuleHandleW(L"dcomp.dll");
        if (!mod) mod = LoadLibraryExW(L"dcomp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return mod ? reinterpret_cast<CreateDevice2Fn>(
            reinterpret_cast<void*>(GetProcAddress(mod, "DCompositionCreateDevice2"))) : nullptr;
    }();
    if (create2) {
        const HRESULT hr2 = create2(nullptr, __uuidof(IDCompositionDevice), reinterpret_cast<void**>(out));
        if (SUCCEEDED(hr2) && *out) return hr2;
    }
    return DCompositionCreateDevice(nullptr, __uuidof(IDCompositionDevice), reinterpret_cast<void**>(out));
}

void Compositor::ReleaseSharedThreadDevices(ID3D11Device* d3d) noexcept {
    SharedGraphics* shared = t_shared_graphics;
    if (shared && d3d && d3d == shared->d3d.get() && --shared->users == 0) {
        t_shared_graphics = nullptr;
        delete shared;
    }
}

bool Compositor::InitD3D() {
    SharedGraphics* shared = t_shared_graphics;
    if (shared && shared->d3d->GetDeviceRemovedReason() != S_OK) {
        // A removed device is never handed out again. Windows still using it
        // hold their own references until they recover onto the new device.
        t_shared_graphics = nullptr;
        delete shared;
        shared = nullptr;
    }
    HRESULT hr = S_OK;
    if (!shared) {
        auto created = std::make_unique<SharedGraphics>();
        // D3D11 devices are free-threaded, so one created on the prefetch
        // worker serves this thread like its own.
        created->d3d = TakePrefetchedDevice();
        TraceGraphics("graphics_prefetch_taken");
        if (created->d3d.get() && created->d3d->GetDeviceRemovedReason() != S_OK) created->d3d.reset();
        if (!created->d3d.get()) {
            hr = CreateD3DDevice(created->d3d);
            if (!CheckGraphics(hr, L"D3D11CreateDevice (hardware/WARP)")) return false;
        }
        TraceGraphics("graphics_d3d_ready");

        hr = created->d3d->QueryInterface(&created->dxgi);
        if (!CheckGraphics(hr, L"IDXGIDevice1")) return false;

        // The bundled LumaText SDK does not yet pad A8 glyph-mask uploads.
        // Use the existing DirectWrite route on the actual AMD render adapter
        // (and when the adapter can't be identified), without disabling D2D.
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC desc{};
        created->allow_lumatext = SUCCEEDED(created->dxgi->GetAdapter(&adapter)) && adapter.get() &&
            SUCCEEDED(adapter->GetDesc(&desc)) && desc.VendorId != 0x1002u && desc.VendorId != 0;
        if (!created->allow_lumatext) TraceGraphics("graphics_lumatext_adapter_fallback");

        D2D1_FACTORY_OPTIONS opts{};
#ifdef _DEBUG
        opts.debugLevel = D2D1_DEBUG_LEVEL_INFORMATION;
#endif
        hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1),
            &opts, reinterpret_cast<void**>(&created->factory));
        if (!CheckGraphics(hr, L"D2D1CreateFactory")) return false;
        TraceGraphics("graphics_d2d_factory_ready");

        hr = created->factory->CreateDevice(created->dxgi.get(), &created->d2d);
        if (!CheckGraphics(hr, L"D2D CreateDevice")) return false;
        shared = created.release();
        t_shared_graphics = shared;
    }
    if (!shared->dcomp.get()) {
        DCompositionCreateDevice(shared->dxgi.get(), __uuidof(IDCompositionDevice),
            reinterpret_cast<void**>(&shared->dcomp));
    }
    // Init without Shutdown keeps its existing share of the device.
    if (d3dDevice_.get() != shared->d3d.get()) ++shared->users;
    AssignRef(d3dDevice_, shared->d3d.get());
    AssignRef(dxgiDevice_, shared->dxgi.get());
    AssignRef(d2dFactory_, shared->factory.get());
    AssignRef(d2dDevice_, shared->d2d.get());

    hr = d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc_);
    if (!CheckGraphics(hr, L"D2D CreateDeviceContext")) return false;
    TraceGraphics("graphics_d2d_context_ready");

    dc_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    dc_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory2),
        reinterpret_cast<IUnknown**>(&dwriteFactory_));
    if (!CheckGraphics(hr, L"DWriteCreateFactory")) return false;
    TraceGraphics("graphics_dwrite_ready");

    UpdateTextRenderingParams(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST));
    if (shared->allow_lumatext) {
        if (!lumaText_) lumaText_ = std::make_unique<LumaTextRenderer>();
        lumaText_->Init(dwriteFactory_.get(), dc_.get());
    } else if (lumaText_) {
        lumaText_->Shutdown(); // Also cover device recovery onto a different adapter.
    }
    TraceGraphics("graphics_lumatext_ready");

    return true;
}

bool Compositor::DrawLumaText(std::wstring_view text, IDWriteTextFormat* format,
                              const D2D1_RECT_F& bounds,
                              const D2D1_COLOR_F& foreground,
                              const D2D1_COLOR_F& background,
                              DWRITE_TEXT_ALIGNMENT alignment) {
    if (!lumaText_ || !lumaText_->Enabled() || !typography::UseLumaTextForUi()) return false;
    if (lumaText_->Draw(text, format, bounds, foreground, background, alignment)) {
        return true;
    }
    lumaText_->RecordFallback(0);
    return false;
}

void Compositor::DrawTextLayout(D2D1_POINT_2F origin, IDWriteTextLayout* layout,
                                ID2D1SolidColorBrush* brush, D2D1_DRAW_TEXT_OPTIONS options) {
    if (!dc_.get() || !layout || !brush) return;
    // Colour fonts (emoji) keep DirectWrite's colour glyph path.
    if (!(options & D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT) && LumaTextEnabled()) {
        D2D1_COLOR_F color = brush->GetColor();
        color.a *= brush->GetOpacity();
        if (lumaText_->DrawLayout(origin, layout, color,
                                  (options & D2D1_DRAW_TEXT_OPTIONS_CLIP) != 0)) {
            return;
        }
        lumaText_->RecordFallback(1);
    }
    dc_->DrawTextLayout(origin, layout, brush, options);
}

bool Compositor::DrawLumaTextSplit(std::wstring_view text, IDWriteTextFormat* format,
                                   const D2D1_RECT_F& bounds,
                                   const D2D1_COLOR_F& foreground, std::uint32_t split,
                                   const D2D1_COLOR_F& split_foreground,
                                   const D2D1_COLOR_F& background) {
    if (!lumaText_ || !lumaText_->Enabled() || !typography::UseLumaTextForUi()) return false;
    if (lumaText_->DrawSplit(text, format, bounds, foreground, split, split_foreground,
                             background)) {
        return true;
    }
    lumaText_->RecordFallback(2);
    return false;
}

bool Compositor::MeasureLumaText(std::wstring_view text, IDWriteTextFormat* format,
                                 float& width, float* height) {
    if (!lumaText_ || !lumaText_->Enabled() || !typography::UseLumaTextForUi()) return false;
    return lumaText_->Measure(text, format, width, height);
}

bool Compositor::PaintLumaEdit(HWND hwnd, HDC hdc, IDWriteTextFormat* format,
                               const D2D1_COLOR_F& foreground,
                               const D2D1_COLOR_F& background) {
    if (!CustomEditEnabled()) return false;
    return lumaText_->PaintEdit(hwnd, hdc, format, foreground, background);
}

bool Compositor::DrawLumaEditOnSurface(HWND hwnd, IDWriteTextFormat* format,
    const D2D1_COLOR_F& foreground, const D2D1_COLOR_F& background, const D2D1_RECT_F& bounds) {
    return CustomEditEnabled() && lumaText_->DrawEditOnSurface(hwnd, format, foreground, background, bounds);
}

bool Compositor::PresentLumaEdit(HWND hwnd, IDWriteTextFormat* format,
                                 const D2D1_COLOR_F& foreground,
                                 const D2D1_COLOR_F& background, bool painted_plain_child) {
    if (!hwnd) return false;
#if defined(PULSE_TEST_LUMATEXT_PRESENT_FAILURE) || defined(PULSE_WITH_SELFTEST)
    if (GetEnvironmentVariableW(L"PULSE_TEST_LUMATEXT_PRESENT_FAILURE", nullptr, 0)) return false;
#endif
    // LWA_ALPHA children use Windows' redirected surface. Mixing that mode
    // with UpdateLayeredWindow fails; paint our bitmap into their DC instead.
    DWORD layered_flags = 0;
    const bool redirected = GetLayeredWindowAttributes(hwnd, nullptr, nullptr, &layered_flags) &&
        (layered_flags & LWA_ALPHA);
    // Both modes receive the same PaintEdit bitmap; a plain child uses its
    // normal redirected DC solely as the destination, never native text output.
    const bool use_dc = redirected || painted_plain_child;
    HDC hdc = use_dc ? GetDC(hwnd) : nullptr;
    const bool ok = (!use_dc || hdc) && PaintLumaEdit(hwnd, hdc, format, foreground, background);
    if (hdc) ReleaseDC(hwnd, hdc);
    ValidateRect(hwnd, nullptr);
    return ok;
}

LRESULT Compositor::CallLumaEditMouse(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                      IDWriteTextFormat* format) {
    if (CustomEditEnabled())
        return lumaText_->CallEditDefaultMouse(hwnd, msg, wParam, lParam, format);
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

bool Compositor::LumaTextAvailable() const noexcept {
    return lumaText_ && lumaText_->Enabled();
}

void Compositor::SynchronizeEditSelection(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (lumaText_) lumaText_->SynchronizeEditSelection(hwnd, msg, wParam, lParam);
}

bool Compositor::LumaTextEnabled() const noexcept {
    return LumaTextAvailable() && typography::UseLumaTextForUi() && !TextHighContrast();
}

bool Compositor::CustomEditEnabled() const noexcept {
    return LumaTextAvailable() && !TextHighContrast();
}

const LumaTextStats* Compositor::GetLumaTextStats() const noexcept {
    return lumaText_ ? &lumaText_->Stats() : nullptr;
}

void Compositor::CloseLatencyWaitable() noexcept {
    if (frame_latency_waitable_) {
        CloseHandle(frame_latency_waitable_);
        frame_latency_waitable_ = nullptr;
    }
    latency_token_held_ = false;
    swapchain_flags_ = 0;
}

bool Compositor::TryAcquireFrameSlot(DWORD timeout_ms) noexcept {
    if (!frame_latency_waitable_) return true;
    if (latency_token_held_) return true;
    const DWORD wr = WaitForSingleObject(frame_latency_waitable_, timeout_ms);
    if (wr == WAIT_OBJECT_0) {
        latency_token_held_ = true;
        return true;
    }
    return false;
}

HRESULT Compositor::CommitCompositionHr() noexcept {
    if (!compositionDevice_.get()) return S_OK;
    const HRESULT hr = compositionDevice_->Commit();
    if (SUCCEEDED(hr)) {
        dcomp_dirty_ = false;
        ++dcomp_commit_count_;
    } else {
        dcomp_dirty_ = true;
    }
    return hr;
}

bool Compositor::CreateSwapChain() {
    CloseLatencyWaitable();
    dcomp_dirty_ = false;
    ComPtr<IDXGIAdapter> adapter;
    if (!CheckGraphics(dxgiDevice_->GetAdapter(&adapter), L"DXGI GetAdapter")) return false;
    ComPtr<IDXGIFactory2> factory;
    if (!CheckGraphics(adapter->GetParent(IID_PPV_ARGS(&factory)), L"IDXGIFactory2")) return false;

    const int init_h = grow_only_height_ ? (height_ + height_headroom_) : height_;
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = static_cast<UINT>(std::max(1, width_));
    desc.Height = static_cast<UINT>(std::max(1, init_h));
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    // Triple-buffered waitable flip chain prevents 2-buffer MaxLatency(1) stalls
    // (~80-95 ms) during rapid hover, scroll, and DWM move/composition transactions
    // while keeping FLIP_SEQUENTIAL when partial redraw is enabled.
    desc.BufferCount = compat::ModernWindows() ? 3u : 2u;
    // Partial redraw needs buffers that keep their pixels between presents.
    desc.SwapEffect = compat::ModernWindows() && !PartialRedrawEnabled()
        ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    desc.Flags = compat::ModernWindows() ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0u;

    HRESULT hr = DCompositionCreateDevice(dxgiDevice_.get(), __uuidof(IDCompositionDevice),
        reinterpret_cast<void**>(&compositionDevice_));
    if (FAILED(hr)) {
        // A shared thread IDXGIDevice may already be bound to another IDCompositionDevice
        // (e.g. DesktopRenderer's virtual surface); a composition-only device accepts
        // CreateSwapChainForComposition swap chains without owning a rendering device.
        hr = CreateCompositionOnlyDevice(&compositionDevice_);
    }
    if (FAILED(hr) && t_shared_graphics && t_shared_graphics->dcomp.get()) {
        AssignRef(compositionDevice_, t_shared_graphics->dcomp.get());
        hr = S_OK;
    }
    if (SUCCEEDED(hr)) {
        hr = factory->CreateSwapChainForComposition(
            d3dDevice_.get(), &desc, nullptr, &swapChain_);
        if (FAILED(hr) && desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD) {
            swapChain_.reset();
            desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            hr = factory->CreateSwapChainForComposition(d3dDevice_.get(), &desc, nullptr, &swapChain_);
        }
        if (FAILED(hr) && desc.Flags != 0u) {
            swapChain_.reset();
            desc.Flags = 0u;
            desc.BufferCount = 2u;
            hr = factory->CreateSwapChainForComposition(d3dDevice_.get(), &desc, nullptr, &swapChain_);
        }
    }
    if (SUCCEEDED(hr)) hr = compositionDevice_->CreateTargetForHwnd(hwnd_, composition_above_children_ ? TRUE : FALSE, &compositionTarget_);
    if (SUCCEEDED(hr)) hr = compositionDevice_->CreateVisual(&rootVisual_);
    if (SUCCEEDED(hr)) hr = compositionDevice_->CreateVisual(&compositionVisual_);
    if (SUCCEEDED(hr)) hr = compositionVisual_->SetContent(swapChain_.get());
    if (SUCCEEDED(hr)) hr = rootVisual_->AddVisual(compositionVisual_.get(), FALSE, nullptr);
    if (SUCCEEDED(hr)) hr = compositionTarget_->SetRoot(rootVisual_.get());
    if (SUCCEEDED(hr)) {
        backing_width_ = static_cast<int>(desc.Width);
        backing_height_ = static_cast<int>(desc.Height);
        swapchain_flags_ = desc.Flags;
        ApplyVisualClip();
        hr = CommitCompositionHr();
    }

    if (SUCCEEDED(hr)) {
        transparentComposition_ = true;
    } else {
        backdropVisual_.reset();
        compositionVisual_.reset();
        rootVisual_.reset();
        compositionTarget_.reset();
        compositionDevice_.reset();
        CloseLatencyWaitable();
        swapChain_.reset();
        dcomp_dirty_ = false;
        desc.Height = static_cast<UINT>(std::max(1, height_));
        desc.BufferCount = 2u;
        desc.Flags = 0u;
        desc.Scaling = DXGI_SCALING_NONE;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        hr = factory->CreateSwapChainForHwnd(d3dDevice_.get(), hwnd_, &desc,
            nullptr, nullptr, &swapChain_);
        if (FAILED(hr)) {
            desc.Scaling = DXGI_SCALING_STRETCH;
            hr = factory->CreateSwapChainForHwnd(d3dDevice_.get(), hwnd_, &desc,
                nullptr, nullptr, &swapChain_);
        }
        if (!CheckGraphics(hr, L"CreateSwapChainForHwnd")) return false;
        backing_width_ = static_cast<int>(desc.Width);
        backing_height_ = static_cast<int>(desc.Height);
        swapchain_flags_ = 0u;
    }

    if (swapchain_flags_ & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {
        ComPtr<IDXGISwapChain2> sc2;
        if (SUCCEEDED(swapChain_->QueryInterface(IID_PPV_ARGS(&sc2))) && sc2.get()) {
            sc2->SetMaximumFrameLatency(3);
            frame_latency_waitable_ = sc2->GetFrameLatencyWaitableObject();
            latency_token_held_ = false;
        }
    }
    dxgiDevice_->SetMaximumFrameLatency(3);
    partial_swap_ = PartialRedrawEnabled() && desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    full_next_ = true;
    return true;
}

bool Compositor::PartialRedrawEnabled() {
    static const bool enabled = [] {
        wchar_t value[8]{};
        const DWORD n = GetEnvironmentVariableW(L"PULSE_PARTIAL_REDRAW", value, ARRAYSIZE(value));
        return !(n == 1 && value[0] == L'0');
    }();
    return enabled;
}

void Compositor::SetGrowOnlyHeight(bool enabled, int headroom_px) {
    grow_only_height_ = enabled;
    height_headroom_ = (std::max)(0, (std::min)(headroom_px, 1024));
    if (!enabled && swapChain_.get() && width_ > 0 && height_ > 0 &&
        (backing_width_ != width_ || backing_height_ != height_)) {
        ResizeSwapChainTo(width_, height_);
    }
    ApplyVisualClip();
}

void Compositor::ApplyVisualClip() noexcept {
    if (!compositionVisual_.get()) return;
    if (width_ > 0 && height_ > 0 && (backing_width_ != width_ || backing_height_ != height_)) {
        compositionVisual_->SetClip(D2D1::RectF(
            0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_)));
    } else {
        compositionVisual_->SetClip(static_cast<IDCompositionClip*>(nullptr));
    }
    dcomp_dirty_ = true;
}

void Compositor::ApplyBackdropClip() noexcept {
    if (!backdropVisual_.get()) return;
    const int cw = backdrop_clip_w_ > 0 ? backdrop_clip_w_ : width_;
    const int ch = backdrop_clip_h_ > 0 ? backdrop_clip_h_ : height_;
    if (cw > 0 && ch > 0) {
        backdropVisual_->SetClip(D2D1::RectF(
            0.0f, 0.0f, static_cast<float>(cw), static_cast<float>(ch)));
    } else {
        backdropVisual_->SetClip(static_cast<IDCompositionClip*>(nullptr));
    }
    dcomp_dirty_ = true;
}

bool Compositor::SetBackdropSwapChain(IDXGISwapChain1* sc, bool defer_commit) {
    if (!transparentComposition_ || !compositionDevice_.get() ||
        !rootVisual_.get() || !compositionVisual_.get()) {
        return false;
    }
    if (!sc) {
        if (backdropVisual_.get()) {
            rootVisual_->RemoveVisual(backdropVisual_.get());
            backdropVisual_->SetContent(nullptr);
            backdropVisual_.reset();
            backdrop_clip_w_ = 0;
            backdrop_clip_h_ = 0;
            dcomp_dirty_ = true;
            if (!defer_commit) CommitCompositionHr();
        }
        return true;
    }
    if (!backdropVisual_.get()) {
        if (FAILED(compositionDevice_->CreateVisual(&backdropVisual_)) || !backdropVisual_.get()) {
            return false;
        }
        // Viewport sits between the UI swap chain and the backdrop. Insert the
        // backdrop below an attached viewport so a later glass layer cannot cover it.
        IDCompositionVisual* below = (viewportAttached_ && viewportVisual_.get())
            ? viewportVisual_.get() : compositionVisual_.get();
        if (FAILED(rootVisual_->AddVisual(backdropVisual_.get(), FALSE, below))) {
            backdropVisual_.reset();
            return false;
        }
    }
    if (FAILED(backdropVisual_->SetContent(sc))) return false;
    ApplyBackdropClip();
    return defer_commit ? true : SUCCEEDED(CommitCompositionHr());
}

void Compositor::SetBackdropClip(int w, int h, bool defer_commit) {
    backdrop_clip_w_ = (std::max)(0, w);
    backdrop_clip_h_ = (std::max)(0, h);
    if (backdropVisual_.get() && compositionDevice_.get()) {
        ApplyBackdropClip();
        if (!defer_commit) CommitCompositionHr();
    }
}

void Compositor::ResizeSwapChain() {
    if (grow_only_height_ && transparentComposition_ && compositionVisual_.get() &&
        width_ > 0 && height_ > 0) {
        ResizeSwapChainTo(width_, height_ + height_headroom_);
        return;
    }
    ResizeSwapChainTo(width_, height_);
}

bool Compositor::ResizeSwapChainTo(int width, int height) {
    if (!swapChain_.get() || width <= 0 || height <= 0) return false;
    full_next_ = true;
    frameCopy_.reset();
    held_.reset();
    targetBitmap_.reset();
    dc_->SetTarget(nullptr);
    // D3D11 destroys released views lazily: the ones D2D made on the back
    // buffer can still hold it, and ResizeBuffers then fails with
    // DXGI_ERROR_INVALID_CALL. Flushing first is what Microsoft's
    // DeviceResources template does for the same reason.
    {
        ComPtr<ID3D11DeviceContext> context;
        if (d3dDevice_.get()) d3dDevice_->GetImmediateContext(&context);
        if (context.get()) context->Flush();
    }
    // A failure below, lost device or not, rebuilds the swap chain: the new
    // size is already recorded, so nothing would ask for it again and every
    // frame would draw into no target (a white window after the monitor it
    // was on went away).
    HRESULT hr = swapChain_->ResizeBuffers(0, static_cast<UINT>(width), static_cast<UINT>(height),
        DXGI_FORMAT_UNKNOWN, swapchain_flags_);
    if (FAILED(hr)) {
        CheckGraphics(hr, L"ResizeBuffers");
        NotifyDeviceLost(hr);
        return false;
    }

    ComPtr<IDXGISurface> surface;
    hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&surface));
    if (FAILED(hr)) {
        CheckGraphics(hr, L"SwapChain GetBuffer");
        NotifyDeviceLost(hr);
        return false;
    }
    // Layout, hit-testing, and text formats already apply the window scale.
    // Keep the D2D target at 96 DPI so per-monitor scaling happens exactly once.
    // Using the monitor DPI here as well produced scale^2 sizing and clipped
    // off-screen flyout text on 125/150/200% displays.
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
            transparentComposition_ ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE),
        96.0f, 96.0f);
    hr = dc_->CreateBitmapFromDxgiSurface(surface.get(), &props, &targetBitmap_);
    if (FAILED(hr)) {
        CheckGraphics(hr, L"CreateBitmapFromDxgiSurface");
        NotifyDeviceLost(hr);
        return false;
    }
    dc_->SetTarget(targetBitmap_.get());
    backing_width_ = width;
    backing_height_ = height;
    ApplyVisualClip();
    return true;
}

void Compositor::Resize(int width, int height) {
    const int prev_w = width_;
    const int prev_h = height_;
    width_ = width;
    height_ = height;
    if (width <= 0 || height <= 0) return;
    const bool was_hibernated = hibernated_;
    hibernated_ = false;
    if (backdropVisual_.get() && (width != prev_w || height != prev_h)) {
        backdrop_clip_w_ = width;
        backdrop_clip_h_ = height;
        ApplyBackdropClip();
    }
    if (!swapChain_.get()) return;
    if (grow_only_height_ && transparentComposition_ && compositionVisual_.get() && !was_hibernated) {
        const int max_slack = (std::max)(512, height_headroom_ + 256);
        if (backing_width_ == width && height <= backing_height_ &&
            backing_height_ - height <= max_slack && targetBitmap_.get()) {
            if (width != prev_w || height != prev_h) {
                full_next_ = true;
                ApplyVisualClip();
            }
            return;
        }
    }
    ResizeSwapChain();
}

void Compositor::TrimIdleTextCaches() noexcept {
    if (lumaText_) lumaText_->TrimCaches();
}

void Compositor::HibernateHiddenSurface() noexcept {
    TrimIdleTextCaches();
    frameCopy_.reset();
    held_.reset();
    if (!hwnd_ || IsWindowVisible(hwnd_) || !swapChain_.get() || !dc_.get()) return;
    if (!hibernated_ && (backing_width_ > 1 || backing_height_ > 1 || width_ > 1 || height_ > 1)) {
        if (ResizeSwapChainTo(1, 1)) {
            hibernated_ = true;
        }
    }
    full_next_ = true;
}

void Compositor::EnsureAwake() noexcept {
    if (!hibernated_) return;
    hibernated_ = false;
    if (swapChain_.get() && width_ > 0 && height_ > 0) {
        ResizeSwapChain();
    }
    full_next_ = true;
}

void Compositor::TrimThreadGraphicsForBackground() noexcept {
    for (Compositor* comp : t_compositors) {
        if (comp && (!comp->hwnd_ || !IsWindowVisible(comp->hwnd_) || IsIconic(comp->hwnd_)))
            comp->HibernateHiddenSurface();
    }
    if (t_shared_graphics) {
        if (t_shared_graphics->d2d.get()) {
            t_shared_graphics->d2d->ClearResources(0);
        }
        ComPtr<IDXGIDevice3> dxgi3;
        if (t_shared_graphics->dxgi.get() &&
            SUCCEEDED(t_shared_graphics->dxgi->QueryInterface(IID_PPV_ARGS(&dxgi3))) &&
            dxgi3.get()) {
            dxgi3->Trim();
        }
    }
}

bool Compositor::UpdateTextRenderingParams(HMONITOR monitor) {
    if (!dwriteFactory_.get() || !dc_.get()) return false;
    if (!monitor && hwnd_) monitor = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    const int mode = static_cast<int>(typography::CurrentTextRenderMode());
    if (textRenderingParams_.get() && monitor == text_params_monitor_ && mode == text_params_mode_) return true;

    ComPtr<IDWriteRenderingParams2> next;
    if (FAILED(typography::CreateRenderingParams(dwriteFactory_.get(), monitor, &next)) ||
        !next.get()) {
        return false;
    }
    const bool monitor_changed = text_params_monitor_ && text_params_monitor_ != monitor;
    textRenderingParams_ = std::move(next);
    text_params_monitor_ = monitor;
    text_params_mode_ = mode;
    dc_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    dc_->SetTextRenderingParams(textRenderingParams_.get());
    if (monitor_changed && hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    return true;
}

namespace {
// Cubic segments: opening eases out (1-(1-u)^3), closing eases in (u^3).
bool BuildZoomCurve(IDCompositionDevice* device, float from, float to, double duration,
                    bool ease_out, ComPtr<IDCompositionAnimation>& out) {
    if (FAILED(device->CreateAnimation(&out)) || !out.get()) return false;
    const double d = static_cast<double>(to) - static_cast<double>(from);
    const double t = duration;
    HRESULT hr = ease_out
        ? out->AddCubic(0.0, from, static_cast<float>(3.0 * d / t),
                        static_cast<float>(-3.0 * d / (t * t)), static_cast<float>(d / (t * t * t)))
        : out->AddCubic(0.0, from, 0.0f, 0.0f, static_cast<float>(d / (t * t * t)));
    if (SUCCEEDED(hr)) hr = out->End(duration, to);
    return SUCCEEDED(hr);
}
} // namespace

bool Compositor::HideContent() {
    IDCompositionVisual* target = rootVisual_.get() ? rootVisual_.get() : compositionVisual_.get();
    if (!compositionDevice_.get() || !target) return false;
    ComPtr<IDCompositionEffectGroup> effect;
    if (FAILED(compositionDevice_->CreateEffectGroup(&effect)) || !effect.get()) return false;
    effect->SetOpacity(0.0f);
    target->SetTransform(static_cast<IDCompositionTransform*>(nullptr));
    target->SetEffect(effect.get());
    dcomp_dirty_ = true;
    return SUCCEEDED(CommitCompositionHr());
}

bool Compositor::PlayZoom(float origin_x, float origin_y, bool opening, double duration_s) {
    IDCompositionVisual* target = rootVisual_.get() ? rootVisual_.get() : compositionVisual_.get();
    if (!compositionDevice_.get() || !target || duration_s <= 0.0) return false;
    constexpr float kSmall = 0.6f;
    const float ox = std::clamp(origin_x, 0.0f, static_cast<float>(std::max(1, width_)));
    const float oy = std::clamp(origin_y, 0.0f, static_cast<float>(std::max(1, height_)));
    ComPtr<IDCompositionScaleTransform> scale;
    ComPtr<IDCompositionEffectGroup> effect;
    ComPtr<IDCompositionAnimation> scale_curve;
    ComPtr<IDCompositionAnimation> opacity_curve;
    if (FAILED(compositionDevice_->CreateScaleTransform(&scale)) || !scale.get() ||
        FAILED(compositionDevice_->CreateEffectGroup(&effect)) || !effect.get() ||
        !BuildZoomCurve(compositionDevice_.get(), opening ? kSmall : 1.0f, opening ? 1.0f : kSmall,
                        duration_s, opening, scale_curve) ||
        // Opacity settles a little earlier than scale when opening.
        !BuildZoomCurve(compositionDevice_.get(), opening ? 0.0f : 1.0f, opening ? 1.0f : 0.0f,
                        opening ? duration_s * 0.7 : duration_s, opening, opacity_curve)) {
        ClearZoom();
        return false;
    }
    scale->SetCenterX(ox);
    scale->SetCenterY(oy);
    scale->SetScaleX(scale_curve.get());
    scale->SetScaleY(scale_curve.get());
    effect->SetOpacity(opacity_curve.get());
    target->SetTransform(scale.get());
    target->SetEffect(effect.get());
    dcomp_dirty_ = true;
    return SUCCEEDED(CommitCompositionHr());
}

void Compositor::ClearZoom() {
    IDCompositionVisual* target = rootVisual_.get() ? rootVisual_.get() : compositionVisual_.get();
    if (!compositionDevice_.get() || !target) return;
    target->SetTransform(static_cast<IDCompositionTransform*>(nullptr));
    target->SetEffect(nullptr);
    dcomp_dirty_ = true;
    CommitCompositionHr();
}

void Compositor::SyncViewportVisual() {
    if (!compositionDevice_.get() || !rootVisual_.get() || !compositionVisual_.get() ||
        !viewportVisual_.get()) return;
    const float left = std::floor(viewportBounds_.left);
    const float top = std::floor(viewportBounds_.top);
    const float w = (std::max)(0.0f, std::ceil(viewportBounds_.right) - left);
    const float h = (std::max)(0.0f, std::ceil(viewportBounds_.bottom) - top);
    const bool show = viewportVisible_ && w > 0.0f && h > 0.0f;
    if (show) {
        viewportVisual_->SetOffsetX(left);
        viewportVisual_->SetOffsetY(top);
        viewportVisual_->SetClip(D2D1::RectF(0.0f, 0.0f, w, h));
        if (!viewportAttached_) {
            // Immediately below the premultiplied UI layer, above the backdrop.
            if (SUCCEEDED(rootVisual_->AddVisual(viewportVisual_.get(), FALSE, compositionVisual_.get())))
                viewportAttached_ = true;
        }
    } else if (viewportAttached_) {
        rootVisual_->RemoveVisual(viewportVisual_.get());
        viewportAttached_ = false;
    }
    CommitCompositionHr();
}

bool Compositor::AttachViewportSurface(HANDLE surface_handle, const D2D1_RECT_F& bounds) {
    if (!transparentComposition_ || !compositionDevice_.get() || !rootVisual_.get() ||
        !compositionVisual_.get() || !surface_handle || surface_handle == INVALID_HANDLE_VALUE)
        return false;
    HANDLE duplicated = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), surface_handle, GetCurrentProcess(),
                         &duplicated, 0, FALSE, DUPLICATE_SAME_ACCESS) || !duplicated)
        return false;
    ComPtr<IUnknown> surface;
    if (FAILED(compositionDevice_->CreateSurfaceFromHandle(duplicated, &surface)) || !surface.get()) {
        CloseHandle(duplicated);
        return false;
    }
    ComPtr<IDCompositionVisual> visual;
    if (FAILED(compositionDevice_->CreateVisual(&visual)) || !visual.get() ||
        FAILED(visual->SetContent(surface.get()))) {
        CloseHandle(duplicated);
        return false;
    }
    if (viewportAttached_ && viewportVisual_.get() && rootVisual_.get()) {
        rootVisual_->RemoveVisual(viewportVisual_.get());
        viewportAttached_ = false;
    }
    if (viewportHandle_) CloseHandle(viewportHandle_);
    viewportHandle_ = duplicated;
    viewportSurface_ = std::move(surface);
    viewportVisual_ = std::move(visual);
    viewportBounds_ = bounds;
    viewportVisible_ = true;
    SyncViewportVisual();
    return true;
}

void Compositor::UpdateViewportBounds(const D2D1_RECT_F& bounds, bool visible) {
    if (!viewportVisual_.get()) {
        viewportBounds_ = bounds;
        viewportVisible_ = visible;
        return;
    }
    if (viewportVisible_ == visible &&
        viewportBounds_.left == bounds.left && viewportBounds_.top == bounds.top &&
        viewportBounds_.right == bounds.right && viewportBounds_.bottom == bounds.bottom)
        return;
    viewportBounds_ = bounds;
    viewportVisible_ = visible;
    SyncViewportVisual();
}

void Compositor::DetachViewportSurface() {
    const bool had_any = viewportAttached_ || viewportVisual_.get() || viewportSurface_.get() || viewportHandle_;
    if (viewportAttached_ && rootVisual_.get() && viewportVisual_.get())
        rootVisual_->RemoveVisual(viewportVisual_.get());
    viewportAttached_ = false;
    viewportVisual_.reset();
    viewportSurface_.reset();
    if (viewportHandle_) {
        CloseHandle(viewportHandle_);
        viewportHandle_ = nullptr;
    }
    viewportVisible_ = false;
    viewportBounds_ = {};
    if (had_any && compositionDevice_.get()) CommitCompositionHr();
}

namespace {
std::atomic<bool> g_frame_copy_enabled{false};
}

void Compositor::SetFrameCopyEnabled(bool enabled) noexcept {
    g_frame_copy_enabled.store(enabled, std::memory_order_relaxed);
}

bool Compositor::FrameCopyEnabled() noexcept {
    return g_frame_copy_enabled.load(std::memory_order_relaxed);
}

void Compositor::SetFrameCopySuppressed(bool suppressed) noexcept {
    if (frame_copy_suppressed_ == suppressed) return;
    frame_copy_suppressed_ = suppressed;
    if (!WantsFrameCopy()) frameCopy_.reset();
}

void Compositor::CopyFrame(const RECT* dirty) {
    if (!WantsFrameCopy() || !dc_.get() || !targetBitmap_.get()) {
        frameCopy_.reset();
        return;
    }
    const D2D1_SIZE_U size = targetBitmap_->GetPixelSize();
    if (frameCopy_.get()) {
        const D2D1_SIZE_U have = frameCopy_->GetPixelSize();
        if (have.width != size.width || have.height != size.height) frameCopy_.reset();
    }
    if (!frameCopy_.get()) {
        const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
            targetBitmap_->GetPixelFormat(), 96.0f, 96.0f);
        if (FAILED(dc_->CreateBitmap(size, nullptr, 0, &props, &frameCopy_))) return;
        dirty = nullptr;
    }
    // Present1 repairs pixels outside the dirty region during presentation.
    // A pre-Present whole-buffer copy can therefore contain stale pixels.
    // Preserve our coherent snapshot outside the region actually redrawn.
    D2D1_RECT_U source{};
    D2D1_POINT_2U destination{};
    if (dirty) {
        source = D2D1::RectU(static_cast<UINT32>(std::max<LONG>(0, dirty->left)),
            static_cast<UINT32>(std::max<LONG>(0, dirty->top)),
            std::min<UINT32>(size.width, static_cast<UINT32>(std::max<LONG>(0, dirty->right))),
            std::min<UINT32>(size.height, static_cast<UINT32>(std::max<LONG>(0, dirty->bottom))));
        destination = D2D1::Point2U(source.left, source.top);
    }
    if (FAILED(frameCopy_->CopyFromBitmap(dirty ? &destination : nullptr, targetBitmap_.get(), dirty ? &source : nullptr)))
        frameCopy_.reset();
    else
        ++frameCopySerial_;
}

void Compositor::SetAcrylicPlateBuilder(AcrylicPlateBuilder builder) noexcept {
    g_acrylic_plate_builder.store(builder, std::memory_order_relaxed);
}

Compositor::AcrylicPlateBuilder Compositor::GetAcrylicPlateBuilder() noexcept {
    return g_acrylic_plate_builder.load(std::memory_order_relaxed);
}

Compositor* Compositor::FrameSourceUnder(HWND dialog, const RECT& area, HWND menu_root) {
    if (!dialog || t_compositors.empty()) return nullptr;
    // Down the z-order from the dialog: the first window that overlaps it
    // decides. Ours lends its frame; anything else means no acrylic.
    int guard = 0;
    for (HWND w = GetWindow(dialog, GW_HWNDNEXT); w && guard < 1024; w = GetWindow(w, GW_HWNDNEXT), ++guard) {
        // Layered popup bounds include a shadow and may overlap their child.
        // They are not a foreign window: sample the frame behind this cascade.
        if (menu_root && (w == menu_root || GetWindow(w, GW_OWNER) == menu_root)) continue;
        if (!IsWindowVisible(w) || IsIconic(w)) continue;
        const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
        if ((ex & WS_EX_LAYERED) && (ex & WS_EX_TRANSPARENT)) continue;  // click-through, e.g. dialog shadows
        BOOL cloaked = FALSE;
        if (SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) continue;
        RECT bounds{};
        RECT overlap{};
        if (!GetWindowRect(w, &bounds) || !IntersectRect(&overlap, &bounds, &area)) continue;
        Compositor* best = nullptr;
        long long best_area = 0;
        for (Compositor* compositor : t_compositors) {
            if (!compositor->frameCopy_.get() || !compositor->hwnd_ ||
                GetAncestor(compositor->hwnd_, GA_ROOT) != w)
                continue;
            RECT client{};
            GetClientRect(compositor->hwnd_, &client);
            MapWindowPoints(compositor->hwnd_, nullptr, reinterpret_cast<POINT*>(&client), 2);
            RECT part{};
            if (!IntersectRect(&part, &client, &area)) continue;
            const long long size = static_cast<long long>(part.right - part.left) * (part.bottom - part.top);
            if (size > best_area) {
                best_area = size;
                best = compositor;
            }
        }
        return best;
    }
    return nullptr;
}

namespace {
std::mutex& FrameDumpLock() { static std::mutex lock; return lock; }
std::wstring& FrameDumpTagStore() { static std::wstring tag; return tag; }
const std::wstring& FrameDumpDir() {
    static const std::wstring dir = [] {
        wchar_t buffer[MAX_PATH]{};
        const DWORD n = GetEnvironmentVariableW(L"PULSE_TEST_FRAME_DUMP", buffer, MAX_PATH);
        return n > 0 && n < MAX_PATH ? std::wstring(buffer, n) : std::wstring();
    }();
    return dir;
}
}  // namespace

void Compositor::SetFrameDumpTag(const std::wstring& tag) {
    std::lock_guard<std::mutex> guard(FrameDumpLock());
    FrameDumpTagStore() = tag;
}

IDXGISwapChain1* Compositor::DetachForeground() {
    if (!transparentComposition_ || !compositionDevice_.get() || !rootVisual_.get() ||
        !compositionVisual_.get() || !compositionTarget_.get() || !swapChain_.get()) return nullptr;
    if (backdropVisual_.get()) {
        rootVisual_->RemoveVisual(backdropVisual_.get());
        backdropVisual_->SetContent(nullptr);
        backdropVisual_.reset();
    }
    if (FAILED(compositionTarget_->SetRoot(nullptr))) return nullptr;
    compositionTarget_.reset();
    compositionVisual_->SetContent(nullptr);
    dcomp_dirty_ = true;
    if (FAILED(CommitCompositionHr()) || FAILED(compositionDevice_->WaitForCommitCompletion())) {
        RestoreForeground();
        return nullptr;
    }
    full_next_ = true;
    return swapChain_.get();
}

bool Compositor::RestoreForeground() {
    if (!compositionDevice_.get() || !rootVisual_.get() || !compositionVisual_.get() || !swapChain_.get()) return false;
    if (!compositionTarget_.get() && FAILED(compositionDevice_->CreateTargetForHwnd(hwnd_,
        composition_above_children_ ? TRUE : FALSE, &compositionTarget_))) return false;
    full_next_ = true;
    ApplyVisualClip();
    dcomp_dirty_ = true;
    return SUCCEEDED(compositionVisual_->SetContent(swapChain_.get())) &&
           SUCCEEDED(compositionTarget_->SetRoot(rootVisual_.get())) &&
           SUCCEEDED(CommitCompositionHr());
}

HRESULT Compositor::Present(const RECT* dirty, bool skip_frame_copy) {
    return PresentDirtyRects(dirty, dirty ? 1u : 0u, skip_frame_copy);
}

HRESULT Compositor::PresentDirtyRects(const RECT* dirty_rects, UINT count, bool skip_frame_copy) {
#if defined(PULSE_PICKER_INPROCESS_PROOF)
    // Controlled proof only: the caller arms this after its second FileOk callback.
    const DWORD previous_error = GetLastError();
    wchar_t fail_present[2]{};
    const bool inject_failure = GetEnvironmentVariableW(L"PULSE_PICKER_UI_PROOF_FAIL_PRESENT", fail_present, 2) == 1 &&
        fail_present[0] == L'1';
    SetLastError(previous_error);
    if (inject_failure) return E_FAIL;
#endif
    if (device_lost_) return last_present_ = DXGI_ERROR_DEVICE_REMOVED;
    EnsureAwake();
    constexpr UINT kMaxStackDirty = 16;
    RECT clamped_buf[kMaxStackDirty]{};
    UINT valid_count = 0;
    if (dirty_rects && count > 0 && CanPresentPartial() && width_ > 0 && height_ > 0) {
        const RECT full{0, 0, width_, height_};
        const UINT capped = (std::min)(count, kMaxStackDirty);
        for (UINT i = 0; i < capped; ++i) {
            RECT r{};
            if (IntersectRect(&r, &dirty_rects[i], &full) && !IsRectEmpty(&r)) {
                clamped_buf[valid_count++] = r;
            }
        }
    }
    const bool partial = valid_count > 0 && count <= kMaxStackDirty;
    if (hwnd_) UpdateTextRenderingParams(
        MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST));
    PULSE_PICKER_TRACE_POINT("copy-frame-before");
    const bool keep_existing_copy = skip_frame_copy && FrameCopyEnabled() && !frame_copy_suppressed_ &&
        frameCopy_.get() && targetBitmap_.get() &&
        frameCopy_->GetPixelSize().width == targetBitmap_->GetPixelSize().width &&
        frameCopy_->GetPixelSize().height == targetBitmap_->GetPixelSize().height;
    if (!keep_existing_copy) {
        if (partial) {
            for (UINT i = 0; i < valid_count; ++i) CopyFrame(&clamped_buf[i]);
        } else {
            CopyFrame(nullptr);
        }
    }
    PULSE_PICKER_TRACE_POINT("copy-frame-after");
    if (captureNext_) {
        captureNext_ = false;
        held_.reset();
        if (dc_.get() && targetBitmap_.get()) {
            const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                targetBitmap_->GetPixelFormat(), 96.0f, 96.0f);
            if (SUCCEEDED(dc_->CreateBitmap(targetBitmap_->GetPixelSize(), nullptr, 0, &props, &held_)) &&
                FAILED(held_->CopyFromBitmap(nullptr, targetBitmap_.get(), nullptr)))
                held_.reset();
        }
    }
    if (!FrameDumpDir().empty() && hwnd_) {
        std::wstring tag;
        {
            std::lock_guard<std::mutex> guard(FrameDumpLock());
            tag = FrameDumpTagStore();
        }
        if (!tag.empty()) {
            wchar_t window_class[64]{};
            GetClassNameW(hwnd_, window_class, ARRAYSIZE(window_class));
            SaveSnapshot((FrameDumpDir() + L"\\" + tag + L"-" + window_class + L".png").c_str());
        }
    }
    HRESULT hr = E_UNEXPECTED;
    if (swapChain_.get()) {
        // Keep waitable semaphore synchronized with presented frames even for callers
        // that did not pre-call TryAcquireFrameSlot() before BeginDraw().
        if (frame_latency_waitable_ && !latency_token_held_ &&
            WaitForSingleObject(frame_latency_waitable_, 0) == WAIT_OBJECT_0) {
            latency_token_held_ = true;
        }
        // When sync_interval_ == 0 (active drag/resize), use DXGI_PRESENT_DO_NOT_WAIT on flip
        // composition chains so a temporarily full DWM queue never blocks the UI thread ~95 ms.
        const UINT present_flags = (sync_interval_ == 0u && transparentComposition_)
            ? DXGI_PRESENT_DO_NOT_WAIT : 0u;
        if (partial) {
            DXGI_PRESENT_PARAMETERS params{};
            params.DirtyRectsCount = valid_count;
            params.pDirtyRects = clamped_buf;
            PULSE_PICKER_TRACE_POINT("swapchain-present-partial-before");
            hr = swapChain_->Present1(sync_interval_, present_flags, &params);
            PULSE_PICKER_TRACE_POINT("swapchain-present-partial-after");
        } else {
            PULSE_PICKER_TRACE_POINT("swapchain-present-before");
            hr = swapChain_->Present(sync_interval_, present_flags);
            PULSE_PICKER_TRACE_POINT("swapchain-present-after");
        }
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
            full_next_ = true;
            last_present_ = hr;
            return DXGI_STATUS_OCCLUDED;
        }
        // Only S_OK submits a flip that DWM will retire and re-signal on frame_latency_waitable_;
        // DXGI_STATUS_OCCLUDED does not queue a flip, so retain latency_token_held_ to avoid
        // permanently draining the kernel semaphore across lock-screen / virtual-desktop occlusion.
        if (hr == S_OK) {
            latency_token_held_ = false;
        }
    }
    // Only a frame that reached the screen whole lets the next one be partial.
    full_next_ = FAILED(hr) || hr == DXGI_STATUS_OCCLUDED;
    last_present_ = hr;
    if (FAILED(hr)) {
        if (IsDeviceLost(hr)) NotifyDeviceLost(hr);
        return hr;
    }
    const HRESULT present_status = hr;
    if (compositionDevice_.get() && dcomp_dirty_) {
        PULSE_PICKER_TRACE_POINT("composition-commit-before");
        hr = CommitCompositionHr();
        PULSE_PICKER_TRACE_POINT("composition-commit-after");
        if (hr != S_OK) {
            last_present_ = hr;
            if (IsDeviceLost(hr)) NotifyDeviceLost(hr);
            return hr;
        }
    }
    return present_status;
}

void Compositor::NotifyDeviceLost(HRESULT) {
    if (device_lost_) return;
    device_lost_ = true;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

bool Compositor::Recover() {
    if (!device_lost_) return true;
    const HWND hwnd = hwnd_;
    if (!hwnd) return false;
    HANDLE saved_viewport = viewportHandle_;
    viewportHandle_ = nullptr;
    const D2D1_RECT_F saved_bounds = viewportBounds_;
    const bool saved_visible = viewportVisible_;
    Shutdown();
    if (!Init(hwnd)) {
        if (saved_viewport) CloseHandle(saved_viewport);
        device_lost_ = true;
        return false;
    }
    if (saved_viewport) {
        if (AttachViewportSurface(saved_viewport, saved_bounds) && !saved_visible)
            UpdateViewportBounds(saved_bounds, false);
        CloseHandle(saved_viewport);
    }
    return true;
}

bool Compositor::ReadPixels(RECT& region, std::vector<uint32_t>& out) {
    EnsureAwake();
    if (!dc_.get() || !targetBitmap_.get()) return false;
    const auto size = targetBitmap_->GetPixelSize();
    const LONG max_w = width_ > 0 ? (std::min)(static_cast<LONG>(size.width), static_cast<LONG>(width_))
                                  : static_cast<LONG>(size.width);
    const LONG max_h = height_ > 0 ? (std::min)(static_cast<LONG>(size.height), static_cast<LONG>(height_))
                                   : static_cast<LONG>(size.height);
    region.left = (std::max)(0L, region.left);
    region.top = (std::max)(0L, region.top);
    region.right = (std::min)(max_w, region.right);
    region.bottom = (std::min)(max_h, region.bottom);
    if (region.right <= region.left || region.bottom <= region.top) return false;
    const UINT w = static_cast<UINT>(region.right - region.left), h = static_cast<UINT>(region.bottom - region.top);
    ComPtr<ID2D1Bitmap1> readable;
    const auto properties = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                                    targetBitmap_->GetPixelFormat(), 96.0f, 96.0f);
    const D2D1_POINT_2U at{0, 0};
    const D2D1_RECT_U source{static_cast<UINT32>(region.left), static_cast<UINT32>(region.top),
                             static_cast<UINT32>(region.right), static_cast<UINT32>(region.bottom)};
    if (FAILED(dc_->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0, &properties, &readable)) ||
        FAILED(readable->CopyFromBitmap(&at, targetBitmap_.get(), &source))) return false;
    D2D1_MAPPED_RECT mapped{};
    if (FAILED(readable->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return false;
    out.resize(static_cast<size_t>(w) * h);
    for (UINT y = 0; y < h; ++y)
        std::memcpy(out.data() + static_cast<size_t>(y) * w, mapped.bits + static_cast<size_t>(y) * mapped.pitch, static_cast<size_t>(w) * 4);
    readable->Unmap();
    return true;
}

bool Compositor::CopyTargetRegionToBitmap(RECT& region,
                                          Microsoft::WRL::ComPtr<ID2D1Bitmap1>& in_out,
                                          bool flush_dc) {
    EnsureAwake();
    if (!dc_.get() || !targetBitmap_.get() || !d2dDevice_.get()) return false;
    const auto size = targetBitmap_->GetPixelSize();
    const LONG max_w = width_ > 0 ? (std::min)(static_cast<LONG>(size.width), static_cast<LONG>(width_))
                                  : static_cast<LONG>(size.width);
    const LONG max_h = height_ > 0 ? (std::min)(static_cast<LONG>(size.height), static_cast<LONG>(height_))
                                   : static_cast<LONG>(size.height);
    region.left = (std::max)(0L, region.left);
    region.top = (std::max)(0L, region.top);
    region.right = (std::min)(max_w, region.right);
    region.bottom = (std::min)(max_h, region.bottom);
    if (region.right <= region.left || region.bottom <= region.top) return false;
    const UINT32 w = static_cast<UINT32>(region.right - region.left);
    const UINT32 h = static_cast<UINT32>(region.bottom - region.top);
    const auto format = targetBitmap_->GetPixelFormat();
    if (flush_dc) {
        // Flush pending D2D commands into targetBitmap_ on the GPU (no CPU/GPU sync stall).
        if (FAILED(dc_->Flush())) return false;
    }
    bool reuse = false;
    if (in_out) {
        const auto have = in_out->GetPixelSize();
        const auto have_fmt = in_out->GetPixelFormat();
        reuse = (have.width == w && have.height == h &&
                 have_fmt.format == format.format && have_fmt.alphaMode == format.alphaMode);
    }
    if (!reuse) {
        in_out.Reset();
        const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, format, 96.0f, 96.0f);
        if (FAILED(dc_->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0, &props, in_out.GetAddressOf()))) {
            in_out.Reset();
            return false;
        }
    }
    const D2D1_POINT_2U dest{0u, 0u};
    const D2D1_RECT_U source{
        static_cast<UINT32>(region.left), static_cast<UINT32>(region.top),
        static_cast<UINT32>(region.right), static_cast<UINT32>(region.bottom)};
    if (FAILED(in_out->CopyFromBitmap(&dest, targetBitmap_.get(), &source))) {
        in_out.Reset();
        return false;
    }
    return true;
}

bool Compositor::SaveSnapshot(const wchar_t* path) {
    EnsureAwake();
    if (!dc_.get() || !targetBitmap_.get()) return false;
    // Present rotates flip-model buffers. A pre-Present frame copy identifies
    // the frame actually drawn, rather than the next writable back buffer.
    auto* source_bitmap = FrameCopyEnabled() && frameCopy_.get() ? frameCopy_.get() : targetBitmap_.get();
    const auto full_size = source_bitmap->GetPixelSize();
    const D2D1_SIZE_U size{
        width_ > 0 ? (std::min)(full_size.width, static_cast<UINT32>(width_)) : full_size.width,
        height_ > 0 ? (std::min)(full_size.height, static_cast<UINT32>(height_)) : full_size.height};
    const auto pixel_format = source_bitmap->GetPixelFormat();
    ComPtr<ID2D1Bitmap1> readable;
    const auto properties = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        pixel_format, 96.0f, 96.0f);
    const D2D1_POINT_2U origin{0u, 0u};
    const D2D1_RECT_U src{0u, 0u, size.width, size.height};
    if (FAILED(dc_->CreateBitmap(size, nullptr, 0, &properties, &readable)) ||
        FAILED(readable->CopyFromBitmap(&origin, source_bitmap, &src))) return false;
    D2D1_MAPPED_RECT mapped{};
    if (FAILED(readable->Map(D2D1_MAP_OPTIONS_READ, &mapped))) return false;
    struct Unmap {
        ID2D1Bitmap1* bitmap;
        ~Unmap() { bitmap->Unmap(); }
    } unmap{readable.get()};
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&wic)))) return false;
    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(path, GENERIC_WRITE))) return false;
    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache))) return false;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(size.width, size.height))) return false;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&format))) return false;
    // PNG stores straight alpha; DComp surfaces store premultiplied alpha.
    // Let WIC perform the conversion, just as the extension-panel exporter does.
    const auto input_format = pixel_format.alphaMode == D2D1_ALPHA_MODE_PREMULTIPLIED
        ? GUID_WICPixelFormat32bppPBGRA : pixel_format.alphaMode == D2D1_ALPHA_MODE_IGNORE
        ? GUID_WICPixelFormat32bppBGR : GUID_WICPixelFormat32bppBGRA;
    ComPtr<IWICBitmap> source;
    if (FAILED(wic->CreateBitmapFromMemory(size.width, size.height, input_format,
        mapped.pitch, mapped.pitch * size.height, mapped.bits, &source))) return false;
    if (FAILED(frame->WriteSource(source.get(), nullptr)) || FAILED(frame->Commit())) return false;
    return SUCCEEDED(encoder->Commit());
}

static void CreateFormat(IDWriteFactory2* factory, float size, DWRITE_FONT_WEIGHT weight,
                         typography::FontRole role, ComPtr<IDWriteTextFormat>& fmt) {
    if (!factory) return;
    typography::CreateTextFormat(factory, {role, size, weight}, &fmt);
    if (fmt.get()) {
        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DWRITE_TRIMMING trimming{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        fmt->SetTrimming(&trimming, nullptr);
    }
}

void Compositor::RecreateTextFormats(float scale) {
    UpdateTextRenderingParams(hwnd_
        ? MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST) : nullptr);
    // Replacing formats can reuse their addresses, so retire cached widths.
    // A new compositor owns no old formats: its first initialization must
    // not discard the other windows' already measured text.
    if (TextOptimizationBaselineForTest() || textFormat_.get() || fileNameFormat_.get() || smallFormat_.get() ||
        headerFormat_.get() || tabFormat_.get() || tabActiveFormat_.get() || addressFormat_.get() || iconFormat_.get())
        typography::InvalidateMeasurements();
    textFormat_.reset();
    fileNameFormat_.reset();
    smallFormat_.reset();
    headerFormat_.reset();
    tabFormat_.reset();
    tabActiveFormat_.reset();
    addressFormat_.reset();
    iconFormat_.reset();
    CreateFormat(dwriteFactory_.get(), 14.0f * scale, DWRITE_FONT_WEIGHT_NORMAL,
        typography::FontRole::Text, textFormat_);
    if (textFormat_.get()) textFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    CreateFormat(dwriteFactory_.get(), 13.0f * scale, DWRITE_FONT_WEIGHT_NORMAL,
        typography::FontRole::Text, fileNameFormat_);
    if (fileNameFormat_.get()) fileNameFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    CreateFormat(dwriteFactory_.get(), 12.0f * scale, DWRITE_FONT_WEIGHT_NORMAL,
        typography::FontRole::Text, smallFormat_);
    if (smallFormat_.get()) smallFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    CreateFormat(dwriteFactory_.get(), 14.0f * scale, DWRITE_FONT_WEIGHT_SEMI_BOLD,
        typography::FontRole::Display, headerFormat_);
    CreateFormat(dwriteFactory_.get(), 13.0f * scale, DWRITE_FONT_WEIGHT_NORMAL,
        typography::FontRole::Text, tabFormat_);
    if (tabFormat_.get()) {
        tabFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        tabFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    CreateFormat(dwriteFactory_.get(), 13.0f * scale, DWRITE_FONT_WEIGHT_SEMI_BOLD,
        typography::FontRole::Text, tabActiveFormat_);
    if (tabActiveFormat_.get()) {
        tabActiveFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        tabActiveFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    CreateFormat(dwriteFactory_.get(), 14.0f * scale, DWRITE_FONT_WEIGHT_NORMAL,
        typography::FontRole::Text, addressFormat_);

    // Icon font for Fluent glyphs.
    typography::CreateTextFormat(dwriteFactory_.get(),
        {typography::FontRole::Icon, 16.0f * scale}, &iconFormat_);
    if (iconFormat_.get()) {
        iconFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        iconFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
}

} // namespace pulse::ui
