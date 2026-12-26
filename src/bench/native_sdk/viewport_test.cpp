#include "../../app/extensions/native/viewport_adapter.h"
#include "../../ui/ui_compositor.h"
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_3.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace pulse::extensions::native;
using pulse::ui::ComPtr;
using pulse::ui::Compositor;

namespace {
int failures = 0;
int passes = 0;

void Check(bool value, const char* label) {
    std::printf("[%s] %s\n", value ? "PASS" : "FAIL", label);
    value ? ++passes : ++failures;
}

PulseStringView View(const char* text) {
    return {text, static_cast<uint32_t>(std::strlen(text))};
}

struct MockSession {
    PulseViewportHostV1 host{};
    uint64_t host_pid = 0;
    uint32_t width = 0, height = 0;
    float dpi = 1.0f;
    uint32_t dark = 0, embedded = 0;
    std::string last_path;
    uint64_t last_generation = 0;
    uint64_t cancelled_generation = 0;
    int load_calls = 0;
    int resize_calls = 0;
    int theme_calls = 0;
    int visible_calls = 0;
    uint32_t last_visible = 1;
    int pointer_calls = 0;
    uint32_t last_pointer_kind = 0;
    uint32_t last_pointer_button = 0;
    float last_x = 0.0f, last_y = 0.0f;
    int32_t last_wheel = 0;
    int key_calls = 0;
    uint32_t last_vk = 0;
    bool consume_keys = false;
    bool consume_pointer = true;
    bool reenter_unregister = false;
    PulsePreviewViewportV1* api_for_reenter = nullptr;
    PulseViewportProviderId id_for_reenter = 0;
    PulseStatus reenter_status = PULSE_OK;
};

struct MockProvider {
    int created = 0;
    int destroyed = 0;
    bool fail_create = false;
    bool publish_failed_session = false;
    bool attach_on_create = false;
    uint64_t handle_on_create = 0;
    MockSession* latest = nullptr;

    static PulseStatus PULSE_CALL CreateSession(void* user, const PulseViewportSessionInit* init, void** out) {
        auto& self = *static_cast<MockProvider*>(user);
        if (!init || !out || init->size < sizeof(*init)) return PULSE_ERROR_ARGUMENT;
        if (self.fail_create) {
            if (self.attach_on_create && self.handle_on_create)
                init->host.attach_surface(init->host.context, self.handle_on_create, 64, 64);
            if (self.publish_failed_session) {
                auto* session = new MockSession();
                session->host = init->host;
                self.latest = session;
                *out = session;
                ++self.created;
            }
            return PULSE_ERROR_INITIALIZATION;
        }
        auto* session = new MockSession();
        session->host = init->host;
        session->host_pid = init->host_process_id;
        session->width = init->width;
        session->height = init->height;
        session->dpi = init->dpi_scale;
        session->dark = init->dark_theme;
        session->embedded = init->embedded;
        if (self.attach_on_create && self.handle_on_create) {
            const auto s = session->host.attach_surface(session->host.context, self.handle_on_create, init->width, init->height);
            if (s != PULSE_OK) {
                delete session;
                return s;
            }
        }
        ++self.created;
        self.latest = session;
        *out = session;
        return PULSE_OK;
    }

    static PulseStatus PULSE_CALL LoadFile(void* ptr, const PulseViewportFile* file) {
        auto& s = *static_cast<MockSession*>(ptr);
        if (!file || file->size < sizeof(*file)) return PULSE_ERROR_ARGUMENT;
        s.last_path.assign(file->path.data, file->path.length);
        s.last_generation = file->generation;
        ++s.load_calls;
        if (s.reenter_unregister && s.api_for_reenter) {
            s.reenter_status = s.api_for_reenter->unregister_provider(s.api_for_reenter->context, s.id_for_reenter);
        }
        return PULSE_OK;
    }

    static void PULSE_CALL CancelLoad(void* ptr, uint64_t generation) {
        auto& s = *static_cast<MockSession*>(ptr);
        s.cancelled_generation = generation;
    }

    static void PULSE_CALL Resize(void* ptr, uint32_t w, uint32_t h, float dpi) {
        auto& s = *static_cast<MockSession*>(ptr);
        s.width = w; s.height = h; s.dpi = dpi;
        ++s.resize_calls;
    }

    static void PULSE_CALL SetTheme(void* ptr, uint32_t dark) {
        auto& s = *static_cast<MockSession*>(ptr);
        s.dark = dark;
        ++s.theme_calls;
    }

    static void PULSE_CALL SetVisible(void* ptr, uint32_t visible) {
        auto& s = *static_cast<MockSession*>(ptr);
        s.last_visible = visible;
        ++s.visible_calls;
    }

    static uint32_t PULSE_CALL OnPointer(void* ptr, const PulseViewportPointerEvent* ev) {
        auto& s = *static_cast<MockSession*>(ptr);
        ++s.pointer_calls;
        s.last_pointer_kind = ev->kind;
        s.last_pointer_button = ev->button;
        s.last_x = ev->x;
        s.last_y = ev->y;
        s.last_wheel = ev->wheel_delta;
        if (!s.consume_pointer) return 0u;
        if (ev->kind == PULSE_VIEWPORT_POINTER_DOWN) return PULSE_VIEWPORT_EVENT_HANDLED | PULSE_VIEWPORT_EVENT_CAPTURE;
        if (ev->kind == PULSE_VIEWPORT_POINTER_UP) return PULSE_VIEWPORT_EVENT_HANDLED | PULSE_VIEWPORT_EVENT_RELEASE_CAPTURE;
        return PULSE_VIEWPORT_EVENT_HANDLED;
    }

    static uint32_t PULSE_CALL OnKey(void* ptr, const PulseViewportKeyEvent* ev) {
        auto& s = *static_cast<MockSession*>(ptr);
        ++s.key_calls;
        s.last_vk = ev->vk;
        return s.consume_keys ? 1u : 0u;
    }

    static void PULSE_CALL DestroySession(void* ptr) {
        delete static_cast<MockSession*>(ptr);
    }
};

// Separate trampoline that tracks destroy count cleanly.
MockProvider* g_active_provider = nullptr;
void PULSE_CALL TrackedDestroySession(void* ptr) {
    if (g_active_provider) {
        ++g_active_provider->destroyed;
        if (g_active_provider->latest == ptr) g_active_provider->latest = nullptr;
    }
    delete static_cast<MockSession*>(ptr);
}

PulsePreviewViewportProvider MakeDescriptor(const char* ext, MockProvider* user) {
    PulsePreviewViewportProvider d{};
    d.size = sizeof(d);
    d.extension = View(ext);
    d.user = user;
    d.create_session = MockProvider::CreateSession;
    d.load_file = MockProvider::LoadFile;
    d.cancel_load = MockProvider::CancelLoad;
    d.resize = MockProvider::Resize;
    d.set_theme = MockProvider::SetTheme;
    d.set_visible = MockProvider::SetVisible;
    d.on_pointer = MockProvider::OnPointer;
    d.on_key = MockProvider::OnKey;
    d.destroy_session = TrackedDestroySession;
    return d;
}

bool CreateProducerSurface(ComPtr<ID3D11Device>& out_device,
                           ComPtr<IDXGISwapChain1>& out_swapchain,
                           HANDLE& out_surface_handle) {
    out_surface_handle = nullptr;
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
    ComPtr<ID3D11DeviceContext> ctx;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
        levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &out_device, nullptr, &ctx);
    if (FAILED(hr)) {
        out_device.reset();
        ctx.reset();
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &out_device, nullptr, &ctx);
    }
    if (FAILED(hr) || !out_device.get()) return false;

    ComPtr<IDXGIDevice> dxgi_device;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactoryMedia> media_factory;
    if (FAILED(out_device->QueryInterface(IID_PPV_ARGS(&dxgi_device))) ||
        FAILED(dxgi_device->GetAdapter(&adapter)) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(&media_factory))))
        return false;

    hr = DCompositionCreateSurfaceHandle(COMPOSITIONOBJECT_ALL_ACCESS, nullptr, &out_surface_handle);
    if (FAILED(hr) || !out_surface_handle) return false;

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = 256;
    desc.Height = 256;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

    hr = media_factory->CreateSwapChainForCompositionSurfaceHandle(
        out_device.get(), out_surface_handle, &desc, nullptr, &out_swapchain);
    if (FAILED(hr) || !out_swapchain.get()) {
        CloseHandle(out_surface_handle);
        out_surface_handle = nullptr;
        return false;
    }

    // Clear one solid colored frame and present it into the DComp surface.
    ComPtr<ID3D11Texture2D> backbuffer;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (SUCCEEDED(out_swapchain->GetBuffer(0, IID_PPV_ARGS(&backbuffer))) &&
        SUCCEEDED(out_device->CreateRenderTargetView(backbuffer.get(), nullptr, &rtv))) {
        const float color[4] = {0.15f, 0.45f, 0.85f, 1.0f};
        ctx->ClearRenderTargetView(rtv.get(), color);
        out_swapchain->Present(0, 0);
    }
    return true;
}

HWND CreateTestHostWindow() {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = DefWindowProcW;
    wc.lpszClassName = L"Pulse.ViewportTestHost";
    RegisterClassExW(&wc);
    return CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, wc.lpszClassName, L"ViewportTest",
        WS_POPUP, 0, 0, 400, 320, nullptr, nullptr, wc.hInstance, nullptr);
}
} // namespace

int main() {
    HWND owner = reinterpret_cast<HWND>(101);
    MockProvider provider;
    g_active_provider = &provider;

    // 1. ABI query and provider registration validation.
    {
        ViewportAdapter adapter(owner, [] { return true; });
        PulsePreviewViewportV1 api{};
        Check(adapter.Query(PULSE_PREVIEW_VIEWPORT_VERSION_1, &api, sizeof(api)) == PULSE_OK &&
              adapter.Query(2, &api, sizeof(api)) == PULSE_ERROR_ABI &&
              adapter.Query(1, &api, sizeof(api) - 1) == PULSE_ERROR_ARGUMENT,
              "query validates version and buffer size");

        const auto stp = MakeDescriptor(".stp", &provider);
        const auto stl = MakeDescriptor(".stl", &provider);
        PulseViewportProviderId stp_id = 0, stl_id = 0, dup_id = 0;
        Check(api.register_provider(api.context, &stp, &stp_id) == PULSE_OK && stp_id != 0,
              "valid .stp viewport provider registers");
        Check(api.register_provider(api.context, &stl, &stl_id) == PULSE_OK && stl_id != 0,
              "valid .stl viewport provider registers");
        Check(api.register_provider(api.context, &stp, &dup_id) == PULSE_ERROR_STATE && dup_id == 0,
              "duplicate extension on same owner rejected");

        auto bad = stp; bad.extension = View("STP");
        Check(api.register_provider(api.context, &bad, &dup_id) == PULSE_ERROR_ARGUMENT,
              "uppercase extension without dot rejected");
        bad = stp; bad.load_file = nullptr;
        Check(api.register_provider(api.context, &bad, &dup_id) == PULSE_ERROR_ARGUMENT,
              "missing required callback rejected");

        Check(ViewportAdapter::Available(owner, L"C:\\cad\\part.STP") &&
              ViewportAdapter::Available(owner, L"C:\\cad\\mesh.stl") &&
              !ViewportAdapter::Available(owner, L"C:\\cad\\readme.txt") &&
              !ViewportAdapter::Available(reinterpret_cast<HWND>(202), L"C:\\cad\\part.stp"),
              "availability respects owner, case and extension");

        // Cross-thread protection.
        PulseStatus wrong_thread_status = PULSE_OK;
        bool wrong_thread_avail = true;
        std::thread other([&] {
            wrong_thread_status = api.unregister_provider(api.context, stp_id);
            wrong_thread_avail = ViewportAdapter::Available(owner, L"C:\\cad\\part.stp");
        });
        other.join();
        Check(wrong_thread_status == PULSE_ERROR_STATE && !wrong_thread_avail,
              "wrong thread cannot unregister or reach owner registry");

        // 2. Session lifecycle, reuse across extensions of same plugin, host callbacks, reentrancy guard.
        int attach_count = 0, detach_count = 0, closed_count = 0;
        uint32_t last_status = 0, last_cursor = 0;
        std::wstring last_msg, last_footer_status, last_footer_hint;
        ViewportHostCallbacks cb;
        cb.on_attach_surface = [&](HANDLE, uint32_t, uint32_t) { ++attach_count; return true; };
        cb.on_detach_surface = [&]() { ++detach_count; };
        cb.on_status = [&](uint32_t st, std::wstring msg) { last_status = st; last_msg = std::move(msg); };
        cb.on_cursor = [&](uint32_t c) { last_cursor = c; };
        cb.on_footer = [&](std::wstring fs, std::wstring fh) { last_footer_status = std::move(fs); last_footer_hint = std::move(fh); };
        cb.on_closed = [&]() { ++closed_count; };

        ViewportSession session = ViewportAdapter::OpenSession(
            owner, L"C:\\cad\\gear.stp", std::move(cb), 800, 600, 1.5f, true, false);
        Check(session.Valid() && provider.created == 1 && provider.latest != nullptr &&
              provider.latest->host_pid == GetCurrentProcessId() &&
              provider.latest->width == 800 && provider.latest->height == 600 &&
              provider.latest->dark == 1 && provider.latest->embedded == 0,
              "session opens with accurate init metadata and host process id");

        Check(session.MatchesProvider(owner, L"C:\\cad\\other.stp") &&
              session.MatchesProvider(owner, L"C:\\cad\\other.stl") &&
              !session.MatchesProvider(owner, L"C:\\cad\\doc.pdf"),
              "session reuse matches same plugin across registered extensions");

        Check(session.LoadFile(L"C:\\cad\\gear.stp", 111, 222, 1) == PULSE_OK &&
              provider.latest->last_path == "C:\\cad\\gear.stp" && provider.latest->last_generation == 1,
              "load_file delivers UTF-8 path and generation");

        session.CancelLoad(1);
        Check(provider.latest->cancelled_generation == 1, "cancel_load forwards generation");

        session.Resize(1024, 768, 2.0f);
        session.SetTheme(false);
        session.SetVisible(false);
        Check(provider.latest->resize_calls == 1 && provider.latest->width == 1024 && provider.latest->height == 768 &&
              provider.latest->theme_calls == 1 && provider.latest->dark == 0 &&
              provider.latest->visible_calls == 1 && provider.latest->last_visible == 0,
              "resize, theme and visibility propagate to session");

        // Host callbacks validation.
        auto* s = provider.latest;
        Check(s->host.set_status(s->host.context, PULSE_VIEWPORT_READY, View("Ready")) == PULSE_OK &&
              last_status == PULSE_VIEWPORT_READY && last_msg == L"Ready" &&
              s->host.set_status(s->host.context, 99u, View("Bad")) == PULSE_ERROR_ARGUMENT,
              "set_status validates state and forwards UTF-8 message");
        Check(s->host.set_cursor(s->host.context, PULSE_VIEWPORT_CURSOR_SIZEALL) == PULSE_OK &&
              last_cursor == PULSE_VIEWPORT_CURSOR_SIZEALL &&
              s->host.set_cursor(s->host.context, 99u) == PULSE_ERROR_ARGUMENT,
              "set_cursor validates cursor enum");
        Check(s->host.set_footer_hint(s->host.context, View("12,480 tris"), View("Drag to orbit")) == PULSE_OK &&
              last_footer_status == L"12,480 tris" && last_footer_hint == L"Drag to orbit",
              "set_footer_hint forwards status and hint strings");

        // Pointer and key dispatch.
        PulseViewportPointerEvent pe{};
        pe.size = sizeof(pe);
        pe.kind = PULSE_VIEWPORT_POINTER_DOWN;
        pe.button = PULSE_VIEWPORT_BUTTON_LEFT;
        pe.x = 123.5f; pe.y = 45.25f;
        const uint32_t ptr_res = session.DispatchPointer(pe);
        Check(ptr_res == (PULSE_VIEWPORT_EVENT_HANDLED | PULSE_VIEWPORT_EVENT_CAPTURE) &&
              s->pointer_calls == 1 && s->last_x == 123.5f && s->last_y == 45.25f,
              "pointer dispatch forwards coordinates and returns capture mask");

        PulseViewportKeyEvent ke{};
        ke.size = sizeof(ke);
        ke.kind = PULSE_VIEWPORT_KEY_DOWN;
        ke.vk = 'T';
        s->consume_keys = true;
        Check(session.DispatchKey(ke) == 1u && s->last_vk == 'T', "key dispatch returns handled when consumed");
        s->consume_keys = false;
        Check(session.DispatchKey(ke) == 0u, "key dispatch returns 0 when unhandled");

        // Reentrant unregister inside load_file must be rejected with STATE.
        s->reenter_unregister = true;
        s->api_for_reenter = &api;
        s->id_for_reenter = stp_id;
        Check(session.LoadFile(L"C:\\cad\\gear2.stp", 112, 223, 2) == PULSE_OK &&
              s->reenter_status == PULSE_ERROR_STATE &&
              ViewportAdapter::Available(owner, L"C:\\cad\\gear.stp") &&
              session.MatchesProvider(owner, L"C:\\cad\\gear.stp"),
              "reentrant unregister_provider returns STATE and keeps provider active");
        s->reenter_unregister = false;

        // Now unregister outside callback retires provider and destroys its active session.
        Check(api.unregister_provider(api.context, stp_id) == PULSE_OK &&
              !session.Valid() && provider.destroyed == 1 && closed_count == 1 &&
              !ViewportAdapter::Available(owner, L"C:\\cad\\gear.stp"),
              "unregister_provider destroys active session and notifies host");

        // Adapter Close cleans up remaining providers and sessions.
        ViewportSession session2 = ViewportAdapter::OpenSession(
            owner, L"C:\\cad\\mesh.stl", {}, 320, 240, 1.0f, false, true);
        Check(session2.Valid(), "second session opens on remaining .stl provider");
        adapter.Close();
        Check(!session2.Valid() && provider.destroyed == 2, "adapter Close destroys active sessions");
    }

    // Reentrant Close/adapter destruction inside on_closed during unregister must stay memory-safe.
    {
        HWND reenter_owner = reinterpret_cast<HWND>(404);
        MockProvider reenter_provider;
        g_active_provider = &reenter_provider;
        auto reenter_adapter = std::make_unique<ViewportAdapter>(reenter_owner, [] { return true; });
        PulsePreviewViewportV1 api{};
        reenter_adapter->Query(PULSE_PREVIEW_VIEWPORT_VERSION_1, &api, sizeof(api));
        auto desc = MakeDescriptor(".stp", &reenter_provider);
        PulseViewportProviderId id = 0;
        Check(api.register_provider(api.context, &desc, &id) == PULSE_OK, "reentrant-destroy provider registers");

        int closed_calls = 0;
        ViewportSession reenter_session;
        ViewportHostCallbacks cb;
        cb.on_closed = [&]() {
            ++closed_calls;
            reenter_session.Close();
            reenter_adapter.reset();
        };
        reenter_session = ViewportAdapter::OpenSession(
            reenter_owner, L"C:\\cad\\reenter.stp", std::move(cb), 128, 128, 1.0f, false, false);
        Check(reenter_session.Valid(), "reentrant-destroy session opens");
        Check(api.unregister_provider(api.context, id) == PULSE_OK &&
              closed_calls == 1 && reenter_provider.destroyed == 1 && !reenter_session.Valid(),
              "unregister_provider stays safe when on_closed closes session and destroys adapter");
        g_active_provider = &provider;
    }

    // create_session may assign *out and then return an error. The host still owns that pointer.
    {
        HWND failing_owner = reinterpret_cast<HWND>(303);
        MockProvider failing;
        g_active_provider = &failing;
        failing.fail_create = true;
        failing.publish_failed_session = true;
        ViewportAdapter adapter(failing_owner, [] { return true; });
        PulsePreviewViewportV1 api{};
        adapter.Query(PULSE_PREVIEW_VIEWPORT_VERSION_1, &api, sizeof(api));
        auto desc = MakeDescriptor(".stp", &failing);
        PulseViewportProviderId id = 0;
        Check(api.register_provider(api.context, &desc, &id) == PULSE_OK, "failing provider registers");
        ViewportSession leaked = ViewportAdapter::OpenSession(
            failing_owner, L"C:\\cad\\bad.stp", {}, 64, 64, 1.0f, false, false);
        Check(!leaked.Valid() && failing.created == 1 && failing.destroyed == 1,
              "create_session error after publishing a session still destroys it");
        failing.publish_failed_session = false;
        failing.created = 0;
        failing.destroyed = 0;
        failing.latest = nullptr;
        ViewportSession silent = ViewportAdapter::OpenSession(
            failing_owner, L"C:\\cad\\bad.stp", {}, 64, 64, 1.0f, false, false);
        Check(!silent.Valid() && failing.created == 0 && failing.destroyed == 0,
              "create_session error without a session pointer does not destroy");
        g_active_provider = &provider;
    }

    // 3. Real DirectComposition cross-surface composition & device-lost Recover test.
    {
        HWND host_hwnd = CreateTestHostWindow();
        Check(host_hwnd != nullptr, "test host window created");
        Compositor compositor;
        const bool comp_ok = host_hwnd && compositor.Init(host_hwnd);
        Check(comp_ok, "Compositor initializes on test host window");

        if (comp_ok && compositor.UsesTransparentComposition()) {
            ComPtr<ID3D11Device> producer_d3d;
            ComPtr<IDXGISwapChain1> producer_swap;
            HANDLE producer_handle = nullptr;
            const bool surface_ok = CreateProducerSurface(producer_d3d, producer_swap, producer_handle);
            Check(surface_ok && producer_handle != nullptr,
                  "producer D3D11 swapchain bound to DCompositionCreateSurfaceHandle");

            if (surface_ok) {
                ViewportAdapter adapter(host_hwnd, [] { return true; });
                PulsePreviewViewportV1 api{};
                adapter.Query(1, &api, sizeof(api));
                auto desc = MakeDescriptor(".stp", &provider);
                PulseViewportProviderId id = 0;
                api.register_provider(api.context, &desc, &id);

                const D2D1_RECT_F bounds = D2D1::RectF(12.0f, 48.0f, 268.0f, 304.0f);
                ViewportHostCallbacks cb;
                cb.on_attach_surface = [&](HANDLE h, uint32_t, uint32_t) {
                    return compositor.AttachViewportSurface(h, bounds);
                };
                cb.on_detach_surface = [&]() {
                    compositor.DetachViewportSurface();
                };

                ViewportSession session = ViewportAdapter::OpenSession(
                    host_hwnd, L"C:\\cad\\assembly.stp", std::move(cb), 256, 256, 1.0f, true, false);
                Check(session.Valid() && provider.latest != nullptr, "real DComp viewport session opened");

                const auto attach_status = provider.latest->host.attach_surface(
                    provider.latest->host.context,
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(producer_handle)), 256, 256);
                Check(attach_status == PULSE_OK && compositor.HasAttachedViewport(),
                      "attach_surface binds real DComp surface beneath host UI visual");

                // Plugin closes its own handle immediately; host must retain its own duplicated handle.
                CloseHandle(producer_handle);
                producer_handle = nullptr;

                // Draw host UI layer with transparent cutout and Present().
                auto* dc = compositor.Dc();
                dc->BeginDraw();
                dc->Clear(D2D1::ColorF(0x1E1E1E, 1.0f));
                dc->PushAxisAlignedClip(bounds, D2D1_ANTIALIAS_MODE_ALIASED);
                dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
                dc->PopAxisAlignedClip();
                const HRESULT draw_hr = dc->EndDraw();
                const HRESULT present_hr = compositor.Present();
                Check(SUCCEEDED(draw_hr) && SUCCEEDED(present_hr),
                      "host UI layer punches transparent hole and presents with attached DComp viewport");

                // Update bounds & toggle visibility.
                compositor.UpdateViewportBounds(D2D1::RectF(16.0f, 52.0f, 300.0f, 290.0f), false);
                compositor.UpdateViewportBounds(D2D1::RectF(16.0f, 52.0f, 300.0f, 290.0f), true);
                Check(compositor.HasAttachedViewport(), "viewport survives hide/show and bounds updates");

                // Simulate device loss and verify duplicated surface handle rebinds cleanly.
                compositor.NotifyDeviceLost(DXGI_ERROR_DEVICE_REMOVED);
                Check(compositor.Recover() && compositor.HasAttachedViewport(),
                      "Compositor::Recover automatically rebinds duplicated viewport surface handle");

                const auto detach_status = provider.latest->host.detach_surface(provider.latest->host.context);
                Check(detach_status == PULSE_OK && !compositor.HasAttachedViewport(),
                      "detach_surface removes viewport visual and closes host handle");

                session.Close();
            }
        } else {
            std::printf("[INFO] Transparent DirectComposition unavailable in this display environment; skipping DComp visual assertions.\n");
        }
        compositor.Shutdown();
        if (host_hwnd) DestroyWindow(host_hwnd);
    }

    std::printf("Summary: %d passed, %d failed\n", passes, failures);
    return failures == 0 ? 0 : 1;
}
