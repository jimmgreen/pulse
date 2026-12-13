#include "../../app/extensions/native/panel_drop.h"
#include "../../../sdk/native/include/pulse/panel.hpp"
#include <shlobj.h>
#include <cstdio>
#include <cstring>
#include <thread>

namespace {
using namespace pulse::extensions::native;
using pulse::sdk::PanelClient;
static_assert(offsetof(PulseUiMountV3, get_bounds) == sizeof(PulseUiMountV2));
static_assert(offsetof(PulseUiMountV3, supported_placements) == sizeof(PulseUiMountV1));

int failures = 0;
void Check(bool ok, const char* name) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++failures;
}

// In-memory OLE source. No clipboard, files or simulated mouse input.
struct Offer final : IDataObject {
    std::vector<std::wstring> paths{L"D:\\测试\\图纸.txt", L"\\\\server\\share\\" + std::wstring(320, L'x')};
    int probes = 0, reads = 0;
    bool available = true, malformed = false;
    std::function<void()> on_read;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** ptr) override {
        if (!ptr) return E_POINTER;
        *ptr = nullptr;
        if (id != __uuidof(IDataObject) && id != __uuidof(IUnknown)) return E_NOINTERFACE;
        *ptr = static_cast<IDataObject*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* format) override {
        ++probes;
        return available && format->cfFormat == CF_HDROP && format->tymed == TYMED_HGLOBAL ? S_OK : DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* format, STGMEDIUM* medium) override {
        ++reads;
        if (!available || format->cfFormat != CF_HDROP) return DV_E_FORMATETC;
        if (on_read) on_read();
        size_t bytes = sizeof(DROPFILES) + sizeof(wchar_t);
        for (const auto& path : paths) bytes += (path.size() + 1) * sizeof(wchar_t);
        auto block = GlobalAlloc(GHND, bytes);
        if (!block) return E_OUTOFMEMORY;
        auto* header = static_cast<DROPFILES*>(GlobalLock(block));
        if (!header) {
            GlobalFree(block);
            return E_OUTOFMEMORY;
        }
        header->pFiles = malformed ? 1 : sizeof(DROPFILES);
        header->fWide = TRUE;
        auto* output = reinterpret_cast<wchar_t*>(header + 1);
        for (const auto& path : paths) {
            std::memcpy(output, path.c_str(), path.size() * sizeof(wchar_t));
            output += path.size() + 1;
        }
        GlobalUnlock(block);
        medium->tymed = TYMED_HGLOBAL;
        medium->hGlobal = block;
        medium->pUnkForRelease = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD, IEnumFORMATETC**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return E_NOTIMPL; }
};

void Bounds(HWND window) {
    const auto scale = [] { return 1.5f; };
    const PulseUiPanelBounds large{sizeof(large), -50000, -50000, 8192, 8192};
    RECT rect{};
    MONITORINFO monitor{sizeof(monitor)};
    Check(SetPanelWindowBounds(window, scale, &large) == PULSE_OK && GetWindowRect(window, &rect) &&
          GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor) &&
          rect.left >= monitor.rcWork.left && rect.top >= monitor.rcWork.top &&
          rect.right <= monitor.rcWork.right && rect.bottom <= monitor.rcWork.bottom && !IsWindowVisible(window),
          "floating bounds clamp to the work area without showing the window");
    PulseUiPanelBounds requested{sizeof(requested), rect.left + 5, rect.top + 8, 240, 144};
    PulseUiPanelBounds actual{sizeof(actual)};
    Check(SetPanelWindowBounds(window, scale, &requested) == PULSE_OK &&
          GetPanelBounds(window, scale(), &actual) == PULSE_OK && actual.x_px == requested.x_px &&
          actual.y_px == requested.y_px && actual.width_dip == 240 && actual.height_dip == 144,
          "screen origin and size in DIPs round trip at 150 percent");
    requested.width_dip = 0;
    actual.size = 0;
    Check(SetPanelWindowBounds(window, scale, &requested) == PULSE_ERROR_ARGUMENT &&
          GetPanelBounds(window, scale(), &actual) == PULSE_ERROR_ARGUMENT,
          "invalid dimensions and structure sizes rejected");
    HWND child = CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 0, 0, 100, 100, window, nullptr, nullptr, nullptr);
    Check(child && SetPanelWindowBounds(child, scale, &large) == PULSE_ERROR_STATE,
          "workspace child cannot be resized as an independent window");
    if (child) DestroyWindow(child);
}

void Drops(HWND window) {
    PanelDropTarget::Ptr target;
    const auto scale = [] { return 1.5f; };
    std::vector<std::pair<uint64_t, uint32_t>> phases;
    std::vector<std::string> paths;
    bool payload_ok = true, accept = true;
    const auto receive = [&](const PulseUiDropEvent& event) {
        phases.emplace_back(event.token, event.phase);
        payload_ok &= event.size == sizeof(event) && event.y_dip == 10;
        if (event.phase == PULSE_UI_DROP_PHASE_DROP) {
            payload_ok &= event.keys == PULSE_UI_DROP_KEY_CONTROL && event.x_dip == 12;
            for (uint32_t i = 0; i < event.path_count; ++i)
                paths.emplace_back(event.paths[i].data, event.paths[i].length);
        } else {
            payload_ok &= !event.path_count && !event.paths;
        }
        return accept ? PULSE_UI_DROP_COPY : PULSE_UI_DROP_NONE;
    };
    PulseUiDropRegion region{sizeof(region), 0, 0, 0, 40};
    Check(PanelDropTarget::Register(target, window, scale, 1, &region, receive) == PULSE_ERROR_ARGUMENT && !target,
          "empty region leaves the HWND unregistered");
    region.right_dip = 60;
    Check(PanelDropTarget::Register(target, window, scale, 1, &region, receive) == PULSE_OK &&
          PanelDropTarget::Register(target, window, scale, 2, nullptr, receive) == PULSE_OK &&
          PanelDropTarget::Register(target, window, scale, 3, &region, receive) == PULSE_OK &&
          RegisterDragDrop(window, target.get()) == DRAGDROP_E_ALREADYREGISTERED,
          "one real OLE registration for overlapping targets and the whole panel");
    if (!target) return;
    POINT origin{};
    ClientToScreen(window, &origin);
    const POINTL spot{origin.x + 18, origin.y + 15}, edge{origin.x + 90, origin.y + 15};
    Offer source;
    DWORD effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
    Check(target->DragEnter(&source, MK_LBUTTON, spot, &effect) == S_OK && effect == DROPEFFECT_COPY &&
          target->DragOver(MK_LBUTTON, spot, &effect) == S_OK && target->DragOver(0, edge, &effect) == S_OK &&
          source.probes == 1 && source.reads == 0 && target->DragLeave() == S_OK &&
          phases == decltype(phases){{3, PULSE_UI_DROP_PHASE_ENTER}, {3, PULSE_UI_DROP_PHASE_OVER},
                                     {3, PULSE_UI_DROP_PHASE_LEAVE}, {2, PULSE_UI_DROP_PHASE_ENTER},
                                     {2, PULSE_UI_DROP_PHASE_LEAVE}},
          "newest explicit region wins and crossing the exclusive edge cancels before entering fallback");
    phases.clear();
    Check(PanelDropTarget::Unregister(target, 3) == PULSE_OK &&
          target->DragEnter(&source, 0, spot, &effect) == S_OK && effect == DROPEFFECT_COPY &&
          target->Drop(&source, MK_CONTROL, spot, &effect) == S_OK && effect == DROPEFFECT_COPY &&
          source.reads == 1 && payload_ok &&
          phases == decltype(phases){{1, PULSE_UI_DROP_PHASE_ENTER}, {1, PULSE_UI_DROP_PHASE_DROP}} &&
          paths == std::vector<std::string>{"D:\\测试\\图纸.txt", "\\\\server\\share\\" + std::string(320, 'x')},
          "only Drop reads CF_HDROP and preserves UTF-8 plus long UNC paths");
    phases.clear();
    effect = DROPEFFECT_MOVE;
    target->DragEnter(&source, 0, spot, &effect);
    const bool move_denied = effect == DROPEFFECT_NONE;
    source.available = false;
    effect = DROPEFFECT_COPY;
    target->DragEnter(&source, 0, spot, &effect);
    Check(move_denied && !effect && phases.empty() && source.reads == 1,
          "move-only and unsupported sources never enter a target");
    source.available = true;
    accept = false;
    effect = DROPEFFECT_COPY;
    target->DragEnter(&source, 0, spot, &effect);
    const bool rejected = !effect;
    effect = DROPEFFECT_COPY;
    target->Drop(&source, 0, spot, &effect);
    Check(rejected && !effect && source.reads == 1 &&
          phases == decltype(phases){{1, PULSE_UI_DROP_PHASE_ENTER}, {1, PULSE_UI_DROP_PHASE_LEAVE}},
          "rejected hover cancels without rendering source data");
    accept = true;
    const auto invalid = [&](Offer& offer) {
        phases.clear();
        effect = DROPEFFECT_COPY;
        target->DragEnter(&offer, 0, spot, &effect);
        target->Drop(&offer, 0, spot, &effect);
        return !effect && phases == decltype(phases){{1, PULSE_UI_DROP_PHASE_ENTER}, {1, PULSE_UI_DROP_PHASE_LEAVE}};
    };
    Offer malformed, partial, excess;
    malformed.malformed = true;
    partial.paths.emplace_back(L"..\\relative.txt");
    excess.paths.assign(257, L"C:\\entry");
    Check(invalid(malformed) && invalid(partial) && invalid(excess), "malformed, partial and oversized drops fail atomically");
    bool wrong_thread = false;
    std::thread([&] {
        DWORD allowed = DROPEFFECT_COPY;
        wrong_thread = target->DragOver(0, spot, &allowed) == RPC_E_WRONG_THREAD && !allowed &&
                       PanelDropTarget::Unregister(target, 1) == PULSE_ERROR_STATE;
    }).join();
    Check(wrong_thread, "wrong-thread dispatch and unregister rejected");
    bool bounded = true;
    for (uint64_t i = 4; i <= 17; ++i)
        bounded &= PanelDropTarget::Register(target, window, scale, i, nullptr, receive) == PULSE_OK;
    Check(bounded && PanelDropTarget::Register(target, window, scale, 18, nullptr, receive) == PULSE_ERROR_STATE,
          "sixteen targets per panel");
    phases.clear();
    auto* retained = target.get();
    retained->AddRef();
    source.on_read = [&] { target.reset(); };
    effect = DROPEFFECT_COPY;
    retained->DragEnter(&source, 0, spot, &effect);
    retained->Drop(&source, 0, spot, &effect);
    const bool closed = !target && !effect;
    effect = DROPEFFECT_COPY;
    retained->DragEnter(&source, 0, spot, &effect);
    Check(closed && !effect && phases.size() == 1, "close during GetData cancels pending Drop and all stale COM references");
    retained->Release();
    const auto revoke = [&](const PulseUiDropEvent& event) {
        PanelDropTarget::Unregister(target, event.token);
        return PULSE_UI_DROP_COPY;
    };
    effect = DROPEFFECT_COPY;
    Check(PanelDropTarget::Register(target, window, scale, 19, nullptr, revoke) == PULSE_OK &&
          target->DragEnter(&source, 0, spot, &effect) == S_OK && !effect && !target,
          "last target can revoke itself during Enter and OLE registration is released");
}

void ClientFallback() {
    uint32_t supported = 2;
    const auto query = [](void* context, PulseStringView, uint32_t version, void* out, uint32_t size) -> PulseStatus {
        if (version != *static_cast<uint32_t*>(context)) return PULSE_ERROR_ABI;
        const auto set = [](void*, uint64_t, uint32_t) -> PulseStatus { return PULSE_OK; };
        if (version == 1 && size == sizeof(PulseUiMountV1)) {
            *static_cast<PulseUiMountV1*>(out) = {size, version, context, set};
            return PULSE_OK;
        }
        if (version == 2 && size == sizeof(PulseUiMountV2)) {
            *static_cast<PulseUiMountV2*>(out) = {size, version, context, set, nullptr, nullptr, nullptr,
                [](void*, uint32_t*) -> PulseStatus { return PULSE_OK; }};
            return PULSE_OK;
        }
        return PULSE_ERROR_ABI;
    };
    const pulse::sdk::Host host({sizeof(PulseHostV1), PULSE_ABI_VERSION_1, &supported, query});
    auto client = PanelClient::TryQuery(host);
    PulseUiPanelBounds bounds{};
    Check(client && client->SupportsV2() && !client->SupportsV3() && client->Set(1, PULSE_UI_MOUNT_BOTTOM) == PULSE_OK &&
          client->GetBounds(1, bounds) == PULSE_ERROR_UNAVAILABLE, "C++ client negotiates a V2-only host");
    supported = 1;
    Check(client && client->Attach(host) == PULSE_OK && !client->SupportsV2() &&
          client->Set(1, PULSE_UI_MOUNT_WORKSPACE) == PULSE_OK && client->Activate(1) == PULSE_ERROR_UNAVAILABLE,
          "C++ client negotiates V1 and clears previously available operations");
}

void ClientRegistration(HWND window) {
    // Bridge only the two registration calls to the same real OLE target.
    struct Bridge {
        HWND window;
        PanelDropTarget::Ptr target;
        uint64_t next = 0;
        static PulseStatus PULSE_CALL Add(void* ctx, uint64_t panel, const PulseUiDropRegion* region,
                                          PulseUiDropFn callback, void* user, uint64_t* token) {
            auto& self = *static_cast<Bridge*>(ctx);
            const auto id = ++self.next;
            const auto result = PanelDropTarget::Register(self.target, self.window, [] { return 1.0f; }, id, region,
                [=](const PulseUiDropEvent& e) { return callback(user, panel, &e); });
            if (result == PULSE_OK) *token = id;
            return result;
        }
        static PulseStatus PULSE_CALL Remove(void* ctx, uint64_t token) {
            return PanelDropTarget::Unregister(static_cast<Bridge*>(ctx)->target, token);
        }
    } bridge{window};
    const auto query = [](void* context, PulseStringView, uint32_t version, void* out, uint32_t size) -> PulseStatus {
        if (version != PULSE_UI_MOUNT_VERSION_3 || size != sizeof(PulseUiMountV3)) return PULSE_ERROR_ABI;
        *static_cast<PulseUiMountV3*>(out) = {size, version, context,
            [](void*, uint64_t, uint32_t) -> PulseStatus { return PULSE_ERROR_UNAVAILABLE; },
            [](void*, uint64_t, PulseUiMountInfo*) -> PulseStatus { return PULSE_ERROR_UNAVAILABLE; },
            [](void*, uint64_t, PulseUiMountChangedFn, void*, uint64_t*) -> PulseStatus { return PULSE_ERROR_UNAVAILABLE; },
            [](void*, uint64_t) -> PulseStatus { return PULSE_ERROR_UNAVAILABLE; },
            [](void*, uint32_t*) -> PulseStatus { return PULSE_ERROR_UNAVAILABLE; },
            [](void*, uint64_t, PulseUiPanelBounds*) -> PulseStatus { return PULSE_ERROR_UNAVAILABLE; },
            [](void*, uint64_t, const PulseUiPanelBounds*) -> PulseStatus { return PULSE_ERROR_UNAVAILABLE; },
            [](void*, uint64_t) -> PulseStatus { return PULSE_ERROR_UNAVAILABLE; }, Bridge::Add, Bridge::Remove};
        return PULSE_OK;
    };
    const pulse::sdk::Host host({sizeof(PulseHostV1), PULSE_ABI_VERSION_1, &bridge, query});
    const auto client = PanelClient::TryQuery(host);
    PanelClient::DropTarget registration;
    PanelClient::DropTarget moved;
    bool received = false;
    const auto handler = [&](uint64_t panel, const PulseUiDropEvent& event) {
        received = panel == 42 && event.token == moved.Id() && event.phase == PULSE_UI_DROP_PHASE_ENTER;
        moved.Reset();
        return PULSE_UI_DROP_COPY;
    };
    Check(client && client->SupportsV3() && client->SupportsV2() &&
          client->RegisterDropTarget(42, handler, registration, PulseUiDropRegion{0, 0, 0, 20, 20}) == PULSE_OK &&
          registration.Id() && bridge.target, "C++ V3 client registers a region and initializes its size");
    if (!client || !bridge.target) return;
    moved = std::move(registration);
    Offer offer;
    POINT origin{};
    ClientToScreen(window, &origin);
    DWORD effect = DROPEFFECT_COPY;
    bridge.target->DragEnter(&offer, 0, {origin.x + 10, origin.y + 10}, &effect);
    Check(received && !moved.Id() && !registration.Id() && !bridge.target && !effect,
          "C++ move preserves callback identity and Reset during callback is safe");
    {
        PanelClient::DropTarget automatic;
        Check(client->RegisterDropTarget(42, handler, automatic) == PULSE_OK && bridge.target,
              "C++ whole-panel registration succeeds after self-removal");
    }
    Check(!bridge.target, "C++ target destructor unregisters from the window");
}
} // namespace

int main() {
    if (FAILED(OleInitialize(nullptr))) return 2;
    const HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP,
                                        0, 0, 360, 240, nullptr, nullptr, nullptr, nullptr);
    Check(window != nullptr, "create hidden panel window");
    if (window) {
        Bounds(window);
        Drops(window);
        ClientRegistration(window);
        DestroyWindow(window);
    }
    ClientFallback();
    OleUninitialize();
    return failures ? 1 : 0;
}
