// extension_store_shot_test.cpp - verification hook for the store's 发现 page:
// PULSE_TEST_STORE_SHOT=<folder> (with --test-instance and PULSE_TEST_DATA_DIR)
// loads the real catalog, writes the page at several scroll offsets in both
// looks, and times every frame of a top-to-bottom scroll (view model + render).
#include "app_internal.h"
#include "app_runtime.h"
#include "app_commands.h"
#include "extension_store_ui.h"
#include "extension_store_featured.h"
#include "extension_store_actions.h"
#include "extensions/native/settings_pages_host.h"
#include "../common/json_value.h"
#include "../ui/ui_renderer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <numeric>
#include <thread>
#include <vector>
#include <dwmapi.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <mutex>
#include <d3d11.h>
#include <dxgi.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

namespace {
void PumpStoreShot() {
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        if (message.message == WM_QUIT) { PostQuitMessage(static_cast<int>(message.wParam)); break; }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

// One composed frame of the window (BGRX) at half size, as Windows.Graphics.Capture delivers it:
// every composition DWM makes of this window alone, child windows included, never the screen.
struct ScreenFrame { std::vector<uint8_t> px; int w = 0, h = 0; double ms = 0.0; };
bool SaveFramePng(const std::filesystem::path& path, const ScreenFrame& frame) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICBitmap> source;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> encode;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGR;
    return !frame.px.empty() &&
        SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->CreateBitmapFromMemory(static_cast<UINT>(frame.w), static_cast<UINT>(frame.h), GUID_WICPixelFormat32bppBGR,
            static_cast<UINT>(frame.w) * 4, static_cast<UINT>(frame.px.size()), const_cast<BYTE*>(frame.px.data()), &source)) &&
        SUCCEEDED(factory->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
        SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
        SUCCEEDED(encoder->CreateNewFrame(&encode, nullptr)) && SUCCEEDED(encode->Initialize(nullptr)) &&
        SUCCEEDED(encode->SetSize(static_cast<UINT>(frame.w), static_cast<UINT>(frame.h))) && SUCCEEDED(encode->SetPixelFormat(&format)) &&
        SUCCEEDED(encode->WriteSource(source.Get(), nullptr)) && SUCCEEDED(encode->Commit()) && SUCCEEDED(encoder->Commit());
}
// The share of pixels that differ by more than 24 in a channel.
double ChangedShare(const ScreenFrame& a, const ScreenFrame& b) {
    if (a.px.size() != b.px.size() || a.px.empty()) return 1.0;
    size_t changed = 0;
    const size_t total = a.px.size() / 4;
    for (size_t i = 0; i < a.px.size(); i += 4) {
        const int d = (std::max)({std::abs(a.px[i] - b.px[i]), std::abs(a.px[i + 1] - b.px[i + 1]), std::abs(a.px[i + 2] - b.px[i + 2])});
        changed += d > 24;
    }
    return total ? static_cast<double>(changed) / static_cast<double>(total) : 0.0;
}

// The page body (right of the sidebar, under the header) has nothing on it: one flat colour, or
// black. A page always has text or cards there, so such a composition is a blank flash.
bool BodyBlank(const ScreenFrame& f) {
    if (f.px.empty()) return false;
    const int x0 = f.w * 30 / 100, x1 = f.w * 96 / 100, y0 = f.h * 48 / 100, y1 = f.h * 92 / 100;
    double sum[3]{};
    size_t n = 0;
    for (int y = y0; y < y1; y += 2)
        for (int x = x0; x < x1; x += 2) {
            const size_t i = (static_cast<size_t>(y) * f.w + x) * 4;
            for (int c = 0; c < 3; ++c) sum[c] += f.px[i + c];
            ++n;
        }
    if (!n) return false;
    const double mean[3]{sum[0] / n, sum[1] / n, sum[2] / n};
    size_t off = 0;
    for (int y = y0; y < y1; y += 2)
        for (int x = x0; x < x1; x += 2) {
            const size_t i = (static_cast<size_t>(y) * f.w + x) * 4;
            double d = 0;
            for (int c = 0; c < 3; ++c) d = (std::max)(d, std::abs(f.px[i + c] - mean[c]));
            off += d > 16;
        }
    const bool flat = static_cast<double>(off) / static_cast<double>(n) < 0.015;
    const bool black = (mean[0] + mean[1] + mean[2]) / 3 < 24;
    return flat || black;
}

class CompositionRecorder {
public:
    // step: keep every step-th pixel in both directions (1: full size).
    explicit CompositionRecorder(int step = 2) : step_(step < 1 ? 1 : step) {}
    ~CompositionRecorder() { Stop(); }
    bool Start(HWND hwnd) {
        namespace wgc = winrt::Windows::Graphics::Capture;
        namespace wdx = winrt::Windows::Graphics::DirectX;
        try {
            if (!wgc::GraphicsCaptureSession::IsSupported()) { error_ = 1; return false; }
            D3D_FEATURE_LEVEL level{};
            if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                         nullptr, 0, D3D11_SDK_VERSION, &device_, &level, &context_))) { error_ = 2; return false; }
            Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
            if (FAILED(device_.As(&dxgi))) return false;
            winrt::com_ptr<::IInspectable> inspectable;
            winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), inspectable.put()));
            const auto d3d = inspectable.as<wdx::Direct3D11::IDirect3DDevice>();
            const auto factory = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
            wgc::GraphicsCaptureItem item{nullptr};
            winrt::check_hresult(factory->CreateForWindow(hwnd, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(item)));
            pool_ = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(d3d, wdx::DirectXPixelFormat::B8G8R8A8UIntNormalized, 3, item.Size());
            session_ = pool_.CreateCaptureSession(item);
            try { session_.IsBorderRequired(false); } catch (...) {}
            try { session_.IsCursorCaptureEnabled(false); } catch (...) {}
            token_ = pool_.FrameArrived([this, alive = alive_](wgc::Direct3D11CaptureFramePool const& pool, auto const&) {
                std::lock_guard guard(alive->lock);
                if (!alive->on) return;
                while (auto frame = pool.TryGetNextFrame()) Take(frame);
            });
            session_.StartCapture();
            return true;
        } catch (winrt::hresult_error const& e) {
            error_ = static_cast<long>(e.code());
            return false;
        } catch (...) {
            error_ = -1;
            return false;
        }
    }
    long Error() const { return error_; }
    void Stop() {
        {
            // No callback runs past this point (it takes the same lock and finds the recorder gone).
            std::lock_guard guard(alive_->lock);
            alive_->on = false;
        }
        try { if (pool_ && token_.value) pool_.FrameArrived(token_); } catch (...) {}
        try { if (session_) session_.Close(); } catch (...) {}
        try { if (pool_) pool_.Close(); } catch (...) {}
        session_ = nullptr;
        pool_ = nullptr;
    }
    // Frames from now on; the latest one so far is the page before.
    ScreenFrame Begin(std::chrono::steady_clock::time_point t0) {
        std::lock_guard guard(lock_);
        t0_ = t0;
        frames_.clear();
        recording_ = true;
        return latest_;
    }
    std::vector<ScreenFrame> End() {
        std::lock_guard guard(lock_);
        recording_ = false;
        return std::move(frames_);
    }
    ScreenFrame Latest() {
        std::lock_guard guard(lock_);
        return latest_;
    }
    int Delivered() const { return delivered_.load(); }

private:
    void Take(winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame const& frame) {
        using ::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;
        try {
            const auto size = frame.ContentSize();
            auto access = frame.Surface().as<IDirect3DDxgiInterfaceAccess>();
            Microsoft::WRL::ComPtr<ID3D11Texture2D> input;
            if (FAILED(access->GetInterface(IID_PPV_ARGS(&input))) || !input) return;
            D3D11_TEXTURE2D_DESC desc{};
            input->GetDesc(&desc);
            const int w = (std::min)(static_cast<int>(desc.Width), size.Width), h = (std::min)(static_cast<int>(desc.Height), size.Height);
            if (w <= 1 || h <= 1) return;
            std::lock_guard guard(lock_);
            if (!staging_ || staging_w_ != static_cast<int>(desc.Width) || staging_h_ != static_cast<int>(desc.Height)) {
                D3D11_TEXTURE2D_DESC sd = desc;
                sd.Usage = D3D11_USAGE_STAGING;
                sd.BindFlags = 0;
                sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                sd.MiscFlags = 0;
                staging_.Reset();
                if (FAILED(device_->CreateTexture2D(&sd, nullptr, &staging_))) return;
                staging_w_ = static_cast<int>(desc.Width);
                staging_h_ = static_cast<int>(desc.Height);
            }
            context_->CopyResource(staging_.Get(), input.Get());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return;
            ScreenFrame out;
            out.w = w / step_; out.h = h / step_;
            out.px.resize(static_cast<size_t>(out.w) * out.h * 4);
            auto* dst = reinterpret_cast<uint32_t*>(out.px.data());
            for (int y = 0; y < out.h; ++y) {
                const auto* row = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mapped.pData) +
                                                                    static_cast<size_t>(y) * step_ * mapped.RowPitch);
                for (int x = 0; x < out.w; ++x) dst[static_cast<size_t>(y) * out.w + x] = row[x * step_];
            }
            context_->Unmap(staging_.Get(), 0);
            out.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0_).count();
            ++delivered_;
            if (recording_) frames_.push_back(out);
            latest_ = std::move(out);
        } catch (...) {}
    }
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_;
    int staging_w_ = 0, staging_h_ = 0;
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool pool_{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession session_{nullptr};
    std::mutex lock_;
    std::chrono::steady_clock::time_point t0_ = std::chrono::steady_clock::now();
    bool recording_ = false;
    std::vector<ScreenFrame> frames_;
    ScreenFrame latest_;
    std::atomic<int> delivered_{0};
    long error_ = 0;
    int step_ = 2;
    struct Alive { std::mutex lock; bool on = true; };
    std::shared_ptr<Alive> alive_ = std::make_shared<Alive>();
    winrt::event_token token_{};
};

void PumpFor(pulse::AppState& s, int ms) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < until) {
        PumpStoreShot();
        TickExtensionStoreUi(s);
        MsgWaitForMultipleObjectsEx(0, nullptr, 2, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
}

// DWM composes only a shown window. For a recording the hidden test window is shown beyond the
// right edge of every monitor, unactivated, and owned by a hidden window so it has no taskbar
// button (capture refuses tool windows): nothing appears on the desktop. Its static glass keeps
// the wallpaper of the spot it left (PULSE_TEST_GLASS_ORIGIN); all is put back afterwards.
class OffscreenCapture {
public:
    explicit OffscreenCapture(pulse::AppState& s) : s_(s), was_visible_(IsWindowVisible(s.hwnd) != FALSE) {
        if (was_visible_) return;
        GetWindowRect(s.hwnd, &rect_);
        POINT origin{};
        ClientToScreen(s.hwnd, &origin);
        wchar_t spot[32]{};
        swprintf_s(spot, L"%ld,%ld", origin.x, origin.y);
        SetEnvironmentVariableW(L"PULSE_TEST_GLASS_ORIGIN", spot);
        owner_ = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (owner_) SetWindowLongPtrW(s.hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(owner_));
        const int x = GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) + 400;
        SetWindowPos(s.hwnd, HWND_BOTTOM, x, GetSystemMetrics(SM_YVIRTUALSCREEN), 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    ~OffscreenCapture() {
        if (was_visible_) return;
        ShowWindow(s_.hwnd, SW_HIDE);
        SetWindowLongPtrW(s_.hwnd, GWLP_HWNDPARENT, 0);
        SetWindowPos(s_.hwnd, nullptr, rect_.left, rect_.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        if (owner_) DestroyWindow(owner_);
        SetEnvironmentVariableW(L"PULSE_TEST_GLASS_ORIGIN", nullptr);
    }
    OffscreenCapture(const OffscreenCapture&) = delete;
    OffscreenCapture& operator=(const OffscreenCapture&) = delete;
    bool WasVisible() const { return was_visible_; }

private:
    pulse::AppState& s_;
    bool was_visible_;
    HWND owner_ = nullptr;
    RECT rect_{};
};

// The catalog first: until it lands the header shows the installed manifest's summary, and its
// arrival mid-recording would read as a change of its own.
void WaitStoreCatalog(pulse::AppState& s) {
    for (const auto started_wait = GetTickCount64(); GetTickCount64() - started_wait < 30000;) {
        pulse::ui::WindowViewModel vm;
        FillExtensionStoreView(s, vm);
        const auto state = vm.settings_store_view.state;
        if (state == pulse::ui::ExtensionStoreView::State::Online || state == pulse::ui::ExtensionStoreView::State::Offline) break;
        PumpFor(s, 50);
    }
}

// The middle of the first tab span (hit tested as the mouse would) whose action is one of actions.
bool FindStoreTab(pulse::AppState& s, const std::array<int, 2>& actions, POINT& at) {
    using namespace pulse;
    const auto vm = BuildVm(s, false);
    const auto bounds = D2D1::RectF(0, 0, static_cast<float>(s.compositor.Width()), static_cast<float>(s.compositor.Height()));
    for (float y = 0; y < bounds.bottom * 0.6f; y += 3.0f) {
        float x0 = -1, x1 = -1;
        for (float x = 0; x < bounds.right; x += 3.0f) {
            const auto hit = s.renderer.HitTest(vm, bounds, x, y);
            if (hit.region != ui::HitTestResult::SettingsPackAction) continue;
            if (std::find(actions.begin(), actions.end(), hit.index) == actions.end()) continue;
            if (x0 < 0) x0 = x;
            x1 = x;
        }
        if (x0 >= 0) { at = {static_cast<LONG>((x0 + x1) / 2), static_cast<LONG>(y + 6)}; return true; }
    }
    return false;
}

// PULSE_SHOT_STORE_STILLS=<folder>: the plugin page's tabs one by one, each as DWM composes the
// window (child windows over the main window's glass), full size.
void RecordStoreTabStills(pulse::AppState& s, const std::filesystem::path& dir) {
    using namespace pulse;
    using A = ui::PackAction;
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    std::ofstream log(dir / L"stills.log");
    OffscreenCapture offscreen(s);
    WaitStoreCatalog(s);
    CompositionRecorder recorder(1);
    const bool started = recorder.Start(s.hwnd);
    PumpFor(s, 900);
    log << "capture=" << started << " error=0x" << std::hex << recorder.Error() << std::dec << std::endl;
    if (!started) return;
    const auto save = [&](const char* name) {
        const auto frame = recorder.Latest();
        const bool ok = SaveFramePng(dir / (std::wstring(json::Wide(name)) + L".png"), frame);
        log << name << " page=" << s.settings.page() << " saved=" << ok << " " << frame.w << "x" << frame.h << std::endl;
    };
    save("settings");
    struct Step { const char* name; std::array<int, 2> actions; };
    const int native = static_cast<int>(A::NativeTabBase), custom = static_cast<int>(A::NativeCustomTabBase);
    const int detail = static_cast<int>(A::StoreDetailTabBase), plugin = static_cast<int>(A::StoreDetailPluginTabBase);
    const Step steps[] = {
        {"menu", {native + 1, static_cast<int>(A::StoreDetailOpenMenu)}},
        {"formats", {custom + 0, plugin + 0}},
        {"overview", {native + 2, detail + 0}},
        {"about", {native + 3, detail + 1}},
    };
    for (const auto& step : steps) {
        POINT at{};
        if (!FindStoreTab(s, step.actions, at)) { log << step.name << ": tab not on this page" << std::endl; continue; }
        const LPARAM lp = MAKELPARAM(at.x, at.y);
        SendMessageW(s.hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
        SendMessageW(s.hwnd, WM_LBUTTONUP, 0, lp);
        // Off the tabs again, so no hover stays on the frame.
        SendMessageW(s.hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(at.x, s.compositor.Height() - 4));
        PumpFor(s, 1200);
        save(step.name);
    }
    recorder.Stop();
}

void RecordStoreTabSwitchFrames(pulse::AppState& s, const std::filesystem::path& dir) {
    using namespace pulse;
    using A = ui::PackAction;
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    std::ofstream log(dir / L"flash.log");
    OffscreenCapture offscreen(s);
    WaitStoreCatalog(s);
    CompositionRecorder recorder;
    const bool started = recorder.Start(s.hwnd);
    PumpFor(s, 600);
    log << "was_visible=" << offscreen.WasVisible() << " capture=" << started << " error=0x" << std::hex << recorder.Error() << std::dec
        << " frames_while_idle=" << recorder.Delivered() << std::endl;
    if (!started) return;
    const auto tab_at = [&](const std::array<int, 2>& actions, POINT& at) { return FindStoreTab(s, actions, at); };
    struct Step { const char* name; std::array<int, 2> actions; };
    const int native = static_cast<int>(A::NativeTabBase), custom = static_cast<int>(A::NativeCustomTabBase);
    const int detail = static_cast<int>(A::StoreDetailTabBase), plugin = static_cast<int>(A::StoreDetailPluginTabBase);
    const Step steps[] = {
        {"overview", {native + 2, detail + 0}},
        {"settings", {native + 0, static_cast<int>(A::StoreDetailOpenSettings)}},
        {"formats", {custom + 0, plugin + 0}},
        {"menu", {native + 1, static_cast<int>(A::StoreDetailOpenMenu)}},
        {"about", {native + 3, detail + 1}},
        {"settings2", {native + 0, static_cast<int>(A::StoreDetailOpenSettings)}},
        {"menu2", {native + 1, static_cast<int>(A::StoreDetailOpenMenu)}},
        {"overview2", {native + 2, detail + 0}},
        {"formats2", {custom + 0, plugin + 0}},
        {"settings3", {native + 0, static_cast<int>(A::StoreDetailOpenSettings)}},
    };
    int total_odd = 0, total_blank = 0;
    for (const auto& step : steps) {
        POINT at{};
        if (!tab_at(step.actions, at)) { log << step.name << ": tab not on this page (page=" << s.settings.page() << ")" << std::endl; continue; }
        const LPARAM lp = MAKELPARAM(at.x, at.y);
        SendMessageW(s.hwnd, WM_MOUSEMOVE, 0, lp);
        PumpFor(s, 300);  // hover settled: the frame before the click is the page as it stands
        const auto t0 = std::chrono::steady_clock::now();
        const ScreenFrame before = recorder.Begin(t0);
        SendMessageW(s.hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
        SendMessageW(s.hwnd, WM_LBUTTONUP, 0, lp);
        PumpFor(s, 900);
        auto frames = recorder.End();
        log << step.name << " page=" << s.settings.page() << " at=" << at.x << "," << at.y << " compositions=" << frames.size() << std::endl;
        if (frames.empty() || before.px.empty()) continue;
        // The settled page is the last composition. One unlike both the page before and the page
        // after is a flash (a hover or caret change moves well under 2% of the pixels).
        const auto& last = frames.back();
        int odd = 0, blank = 0;
        const bool ends_blank = BodyBlank(before) || BodyBlank(last);
        double settled_ms = -1;
        for (size_t k = 0; k < frames.size(); ++k) {
            const auto& f = frames[k];
            const double from_old = ChangedShare(f, before), from_new = ChangedShare(f, last);
            const bool between = from_old > 0.02 && from_new > 0.02;
            const bool empty = !ends_blank && BodyBlank(f);
            if (settled_ms < 0 && from_new <= 0.02) settled_ms = f.ms;
            odd += between;
            blank += empty;
            char line[160];
            std::snprintf(line, sizeof(line), "  c%02zu %7.1fms old=%.4f new=%.4f%s%s", k, f.ms, from_old, from_new,
                          between ? "  <-- neither" : "", empty ? " BLANK" : "");
            log << line << std::endl;
            if (between || empty) SaveFramePng(dir / (std::wstring(json::Wide(step.name)) + L"-c" + std::to_wstring(k) + L".png"), f);
        }
        log << "  neither_compositions=" << odd << " blank_compositions=" << blank << " settled_ms=" << settled_ms << std::endl;
        total_odd += odd;
        total_blank += blank;
        SaveFramePng(dir / (std::wstring(json::Wide(step.name)) + L"-before.png"), before);
        SaveFramePng(dir / (std::wstring(json::Wide(step.name)) + L"-after.png"), last);
    }
    log << "total_neither_compositions=" << total_odd << " total_blank_compositions=" << total_blank << std::endl;
    recorder.Stop();
}
}  // namespace

// Test-only capture of a single verified HWND; no desktop capture or cursor.
bool SaveOwnWindowCompositionProbe(HWND hwnd, const std::filesystem::path& path) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(hwnd)) return false;
    CompositionRecorder recorder(1);
    if (!recorder.Start(hwnd)) return false;
    const auto started = GetTickCount64();
    while (!recorder.Delivered() && GetTickCount64() - started < 4000) {
        PumpStoreShot();
        Sleep(15);
    }
    return recorder.Delivered() && SaveFramePng(path, recorder.Latest());
}

int RunExtensionStoreShotTest(pulse::AppState& s, const wchar_t* output_dir) {
    using namespace pulse;
    using A = ui::PackAction;
    if (!s.isolatedTest || !GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", nullptr, 0) || !output_dir || !*output_dir) return 2;
    const std::filesystem::path output(output_dir);
    std::error_code error;
    std::filesystem::create_directories(output, error);
    if (error) return 2;
    std::ofstream log(output / L"store-shot.log");
    if (!log) return 2;
    const auto read = [&] {
        ui::WindowViewModel vm;
        FillExtensionStoreView(s, vm);
        return vm.settings_store_view;
    };
    OpenSettingsTab(s, 8);
    ExtensionStoreAction(s, static_cast<int>(A::StoreBrowse));
    const auto started = GetTickCount64();
    bool ready = false;
    while (GetTickCount64() - started < 30000) {
        PumpStoreShot();
        TickExtensionStoreUi(s);
        const auto view = read();
        if ((view.state == ui::ExtensionStoreView::State::Online || view.state == ui::ExtensionStoreView::State::Offline) &&
            !view.items.empty()) { ready = true; break; }
        MsgWaitForMultipleObjectsEx(0, nullptr, 10, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
    log << "catalog_ready=" << ready << " ms=" << GetTickCount64() - started << std::endl;
    if (!ready) return 1;
    {
        const auto view = read();
        log << "items=" << view.items.size() << std::endl;
        for (const auto& item : view.items)
            log << "  " << item.id << " official=" << item.official << " category=" << json::Utf8(item.category)
                << " name=" << json::Utf8(item.name) << std::endl;
    }
    // Settle animations started by the first frames (chips, skeleton fade).
    for (int i = 0; i < 30; ++i) { PumpStoreShot(); TickExtensionStoreUi(s); Sleep(10); }

    const float w = static_cast<float>(s.compositor.Width()), h = static_cast<float>(s.compositor.Height());
    const auto rect = D2D1::RectF(0, 0, w, h);
    const auto frame = [&](float scroll, float width = 0.0f) {
        auto vm = BuildVm(s, false);
        vm.settings_open = true;
        vm.settings_page = 8;
        vm.settings_scroll = scroll;
        auto* dc = s.compositor.Dc();
        dc->BeginDraw();
        const auto theme = ui::MakeTheme(s.darkMode, s.accentColor);
        dc->Clear(theme.bg);
        s.renderer.Render(vm, width > 0.0f ? D2D1::RectF(0, 0, width, h) : rect, theme);
        return SUCCEEDED(dc->EndDraw());
    };
    int failures = 0;
    for (const bool dark : {false, true}) {
        s.darkMode = dark;
        ApplyAccentFromPrefs(s, true);
        auto vm = BuildVm(s, false);
        vm.settings_open = true;
        vm.settings_page = 8;
        const float max_scroll = s.renderer.SettingsMaxScroll(vm, w, h);
        log << (dark ? "dark" : "light") << " window=" << w << "x" << h << " max_scroll=" << max_scroll << std::endl;
        const std::wstring look = dark ? L"dark" : L"light";
        const float stops[] = {0.0f, max_scroll * 0.5f, max_scroll};
        const wchar_t* names[] = {L"top", L"middle", L"bottom"};
        for (int i = 0; i < 3; ++i) {
            const bool ok = frame(stops[i]) &&
                            s.compositor.SaveSnapshot((output / (L"store-" + look + L"-" + names[i] + L".png")).c_str());
            if (!ok) ++failures;
        }
        // 精选: a move half way (both slides, each faded and shifted) and settled on the next.
        if (s.store_featured_ids.size() > 1) {
            const std::string before = s.store_featured_id;
            StepStoreFeatured(s, 1);
            Sleep(static_cast<DWORD>(kStoreFeaturedMoveMs / 2));
            if (!(frame(0.0f) && s.compositor.SaveSnapshot((output / (L"store-" + look + L"-featured-moving.png")).c_str()))) ++failures;
            Sleep(static_cast<DWORD>(kStoreFeaturedMoveMs));
            TickStoreFeatured(s);
            if (!(frame(0.0f) && s.compositor.SaveSnapshot((output / (L"store-" + look + L"-featured-next.png")).c_str()))) ++failures;
            log << "  featured " << before << " -> " << s.store_featured_id << " slides=" << s.store_featured_ids.size() << std::endl;
        }
        // A narrow window: the banner's actions move under its text.
        if (!(frame(0.0f, 980.0f) && s.compositor.SaveSnapshot((output / (L"store-" + look + L"-narrow.png")).c_str()))) ++failures;
        // A wheel scroll as the app animates it: 60 frames per 120 DIP notch ≈ 8 DIP a frame.
        std::vector<double> ms;
        const float step = 8.0f * s.scale;
        for (float y = 0.0f; y <= max_scroll + step; y += step) {
            const auto t0 = std::chrono::steady_clock::now();
            if (!frame((std::min)(y, max_scroll))) ++failures;
            ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        }
        if (!ms.empty()) {
            std::vector<double> sorted = ms;
            std::sort(sorted.begin(), sorted.end());
            const double avg = std::accumulate(ms.begin(), ms.end(), 0.0) / static_cast<double>(ms.size());
            const auto pct = [&](double p) { return sorted[(std::min)(sorted.size() - 1, static_cast<size_t>(p * sorted.size()))]; };
            log << "  scroll_frames=" << ms.size() << " avg_ms=" << avg << " p50=" << pct(0.5) << " p95=" << pct(0.95)
                << " max=" << sorted.back() << " over16ms=" << std::count_if(ms.begin(), ms.end(), [](double v) { return v > 16.7; })
                << " over8ms=" << std::count_if(ms.begin(), ms.end(), [](double v) { return v > 8.3; }) << std::endl;
        }
    }
    log << "failures=" << failures << std::endl;
    return failures ? 1 : 0;
}

// PULSE_SHOT_STORE_DETAIL=<extension id>[#tab] (with --test-instance --shot): opens 设置 › 扩展商店,
// waits for the catalog and opens that extension's page on `tab` (0..3), so the ordinary --shot
// frame shows it through the window's real material (liquid glass included).
bool StageExtensionStoreDetailShot(pulse::AppState& s) {
    using namespace pulse;
    using A = ui::PackAction;
    wchar_t spec[256]{};
    if (!s.isolatedTest || !GetEnvironmentVariableW(L"PULSE_SHOT_STORE_DETAIL", spec, ARRAYSIZE(spec))) return false;
    std::wstring id = spec;
    int tab = 0;
    if (const size_t hash = id.find(L'#'); hash != std::wstring::npos) {
        tab = _wtoi(id.c_str() + hash + 1);
        id.resize(hash);
    }
    OpenSettingsTab(s, 8);
    ExtensionStoreAction(s, static_cast<int>(A::StoreBrowse));
    const auto started = GetTickCount64();
    int index = -1;
    while (index < 0 && GetTickCount64() - started < 30000) {
        PumpStoreShot();
        TickExtensionStoreUi(s);
        ui::WindowViewModel vm;
        FillExtensionStoreView(s, vm);
        for (size_t i = 0; i < vm.settings_store_view.items.size(); ++i)
            if (json::Wide(vm.settings_store_view.items[i].id) == id) index = static_cast<int>(i);
        if (index < 0) MsgWaitForMultipleObjectsEx(0, nullptr, 10, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
    if (index < 0) return false;
    ExtensionStoreAction(s, static_cast<int>(A::StoreItemDetailBase) + index);
    // An installed plugin opens on its own settings page; its tab bar: 0 设置, 1 右键菜单, 2 概览, 3 关于.
    if (tab > 0) ExtensionStoreAction(s, static_cast<int>(A::NativeTabBase) + tab);
    for (int i = 0; i < 40; ++i) { PumpStoreShot(); TickExtensionStoreUi(s); Sleep(10); }

    // PULSE_SHOT_STORE_CLICK=<log path>: find the detail tabs by hit testing, then click 关于 and
    // 常用设置 the way the mouse does (WM_LBUTTONDOWN/UP), logging what each click changed.
    wchar_t click_log[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"PULSE_SHOT_STORE_CLICK", click_log, ARRAYSIZE(click_log))) {
        std::ofstream out(click_log);
        const float w = static_cast<float>(s.compositor.Width()), h = static_cast<float>(s.compositor.Height());
        const auto bounds = D2D1::RectF(0, 0, w, h);
        struct Span { int action; float x0, x1, y; };
        const auto scan = [&] {
            std::vector<Span> spans;
            const auto vm = BuildVm(s, false);
            for (float y = 0; y < h * 0.6f; y += 3.0f) {
                for (float x = 0; x < w; x += 3.0f) {
                    const auto hit = s.renderer.HitTest(vm, bounds, x, y);
                    if (hit.region != ui::HitTestResult::SettingsPackAction) continue;
                    const int a = hit.index;
                    const bool tab_action = (a >= static_cast<int>(A::StoreDetailTabBase) && a < static_cast<int>(A::StoreDetailTabBase) + 4) ||
                        a == static_cast<int>(A::StoreDetailOpenSettings) || a == static_cast<int>(A::StoreDetailOpenMenu) ||
                        (a >= static_cast<int>(A::StoreDetailPluginTabBase) && a < static_cast<int>(A::StoreDetailPluginTabBase) + 6) ||
                        (a >= static_cast<int>(A::NativeTabBase) && a < static_cast<int>(A::NativeTabBase) + 4) ||
                        (a >= static_cast<int>(A::NativeCustomTabBase) && a < static_cast<int>(A::NativeCustomTabBase) + 6);
                    if (!tab_action) continue;
                    auto it = std::find_if(spans.begin(), spans.end(), [&](const Span& sp) { return sp.action == a; });
                    if (it == spans.end()) spans.push_back({a, x, x, y});
                    else { it->x0 = (std::min)(it->x0, x); it->x1 = (std::max)(it->x1, x); }
                }
            }
            return spans;
        };
        const auto state_line = [&] {
            const auto focused = extensions::native::FocusedSettings(s.hwnd);
            return "page=" + std::to_string(s.settings.page()) + " detail=" + std::to_string(s.store_detail) +
                   " detail_tab=" + std::to_string(s.store_detail_tab) + " focused=" + focused.package_id;
        };
        out << state_line() << "\n";
        for (const auto& sp : scan()) out << "tab action=" << sp.action << " x=" << sp.x0 << ".." << sp.x1 << " y=" << sp.y << "\n";
        const auto click = [&](int action, const wchar_t* name) {
            const auto spans = scan();
            auto it = std::find_if(spans.begin(), spans.end(), [&](const Span& sp) { return sp.action == action; });
            if (it == spans.end()) { out << "click " << json::Utf8(name) << " (action " << action << "): tab not on this page\n"; return; }
            const LPARAM at = MAKELPARAM(static_cast<int>((it->x0 + it->x1) / 2), static_cast<int>(it->y));
            SendMessageW(s.hwnd, WM_MOUSEMOVE, 0, at);
            SendMessageW(s.hwnd, WM_LBUTTONDOWN, MK_LBUTTON, at);
            SendMessageW(s.hwnd, WM_LBUTTONUP, 0, at);
            for (int i = 0; i < 20; ++i) { PumpStoreShot(); TickExtensionStoreUi(s); Sleep(10); }
            out << "click " << json::Utf8(name) << " (action " << action << "): " << state_line() << "\n";
            for (const auto& sp : scan()) out << "  now tab action=" << sp.action << " x=" << sp.x0 << ".." << sp.x1 << " y=" << sp.y << "\n";
        };
        click(static_cast<int>(A::NativeTabBase) + 3, L"关于");
        click(static_cast<int>(A::StoreDetailTabBase) + 1, L"关于 (detail page)");
        click(static_cast<int>(A::NativeTabBase) + 2, L"概览");
        click(static_cast<int>(A::StoreDetailOpenSettings), L"常用设置 (detail page)");
        click(static_cast<int>(A::NativeTabBase), L"常用设置");
    }
    // PULSE_SHOT_STORE_FLASH=<folder>: click through the tabs the way the mouse does and take the
    // window once per DWM frame after each click (the plugin's page is a child window, which the
    // swap chain snapshot leaves out), so a frame that is neither page shows.
    wchar_t flash_dir[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"PULSE_SHOT_STORE_FLASH", flash_dir, ARRAYSIZE(flash_dir)))
        RecordStoreTabSwitchFrames(s, flash_dir);
    wchar_t stills_dir[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"PULSE_SHOT_STORE_STILLS", stills_dir, ARRAYSIZE(stills_dir)))
        RecordStoreTabStills(s, stills_dir);
    return true;
}
