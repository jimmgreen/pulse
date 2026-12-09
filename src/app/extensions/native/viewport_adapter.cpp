#include "viewport_adapter.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>
#include <map>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace pulse::extensions::native {
namespace {
std::atomic<uint64_t> next_viewport_provider_id{0};

std::wstring Wide(PulseStringView text, size_t limit) {
    if (text.length > limit || (text.length && !text.data)) throw std::invalid_argument("text");
    if (!text.length) return {};
    if (std::memchr(text.data, 0, text.length)) throw std::invalid_argument("nul");
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
        text.data, static_cast<int>(text.length), nullptr, 0);
    if (!count) throw std::invalid_argument("utf8");
    std::wstring result(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
        text.data, static_cast<int>(text.length), result.data(), count);
    return result;
}

bool AbsoluteFilePath(std::wstring_view path) {
    if (path.empty() || path.size() > 32768 || path.find(L'\0') != std::wstring_view::npos) return false;
    std::wstring normalized(path);
    std::replace(normalized.begin(), normalized.end(), L'/', L'\\');
    path = normalized;
    if (path.starts_with(L"\\\\?\\UNC\\")) { normalized = L"\\\\" + normalized.substr(8); path = normalized; }
    else if (path.starts_with(L"\\\\?\\")) path.remove_prefix(4);
    if (path.size() >= 3 &&
        ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) &&
        path[1] == L':' && path[2] == L'\\')
        return path.find(L':', 2) == std::wstring_view::npos;
    if (!path.starts_with(L"\\\\") || path.find(L':') != std::wstring_view::npos) return false;
    path.remove_prefix(2);
    const auto server = path.find(L'\\');
    if (server == std::wstring_view::npos || !server || path.substr(0, server) == L"." || path.substr(0, server) == L"?")
        return false;
    path.remove_prefix(server + 1);
    const auto share = path.find(L'\\');
    return share != std::wstring_view::npos && share > 0 && share + 1 < path.size() &&
        path.substr(0, share) != L"." && path.substr(0, share) != L"..";
}

std::string Utf8(const std::wstring& text) {
    if (text.empty() || text.size() > 32768 || text.find(L'\0') != std::wstring::npos)
        throw std::invalid_argument("path");
    const int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (!count) throw std::invalid_argument("path");
    std::string result(static_cast<size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        text.data(), static_cast<int>(text.size()), result.data(), count, nullptr, nullptr);
    return result;
}

std::wstring LowerExtension(const std::wstring& path) {
    if (!AbsoluteFilePath(path)) return {};
    const auto dot = path.find_last_of(L'.');
    const auto sep = path.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (sep != std::wstring::npos && dot < sep)) return {};
    std::wstring ext = path.substr(dot);
    for (auto& c : ext) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + (L'a' - L'A'));
    }
    return ext;
}

struct ProviderRecord {
    uint64_t id = 0;
    std::wstring extension;
    PulsePreviewViewportProvider vtable{};
    bool retiring = false;
};
} // namespace

struct ViewportAdapter::State : std::enable_shared_from_this<State> {
    static inline thread_local std::vector<std::weak_ptr<State>> registry;
    HWND owner = nullptr;
    DWORD thread = GetCurrentThreadId();
    std::function<bool()> live;
    bool closed = false;
    uint32_t callback_depth = 0;
    std::map<uint64_t, ProviderRecord> providers;
    std::vector<std::weak_ptr<ViewportSession::Impl>> sessions;

    State(HWND window, std::function<bool()> check) : owner(window), live(std::move(check)) {}

    bool Ready() const noexcept {
        return owner && !closed && GetCurrentThreadId() == thread && live && live();
    }

    struct CallbackGuard {
        std::shared_ptr<State> state;
        explicit CallbackGuard(std::shared_ptr<State> value) : state(std::move(value)) {
            if (state) ++state->callback_depth;
        }
        ~CallbackGuard() {
            if (state && state->callback_depth > 0) --state->callback_depth;
        }
    };

    static PulseStatus PULSE_CALL Register(void* context, const PulsePreviewViewportProvider* source,
                                           PulseViewportProviderId* out) {
        if (out) *out = 0;
        try {
            auto* self = static_cast<State*>(context);
            if (!self || !source || source->size < sizeof(*source) || !out ||
                !source->create_session || !source->load_file || !source->destroy_session)
                return PULSE_ERROR_ARGUMENT;
            if (!self->Ready()) return PULSE_ERROR_STATE;
            if (self->providers.size() >= 16) return PULSE_ERROR_UNAVAILABLE;
            auto extension = Wide(source->extension, 32);
            if (extension.size() < 2 || extension[0] != L'.' ||
                !std::all_of(extension.begin() + 1, extension.end(), [](wchar_t c) {
                    return (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9');
                }))
                return PULSE_ERROR_ARGUMENT;
            for (const auto& weak : registry) {
                if (auto state = weak.lock(); state && state->owner == self->owner && state->Ready()) {
                    for (const auto& [id, provider] : state->providers) {
                        (void)id;
                        if (provider.extension == extension) return PULSE_ERROR_STATE;
                    }
                }
            }
            auto id = next_viewport_provider_id.load();
            do {
                if (id == (std::numeric_limits<uint64_t>::max)()) return PULSE_ERROR_UNAVAILABLE;
            } while (!next_viewport_provider_id.compare_exchange_weak(id, id + 1));
            ProviderRecord record{};
            record.id = id + 1;
            record.extension = std::move(extension);
            record.vtable = *source;
            record.vtable.extension = {nullptr, 0};
            self->providers.emplace(record.id, std::move(record));
            *out = id + 1;
            return PULSE_OK;
        } catch (...) {
            return PULSE_ERROR_ARGUMENT;
        }
    }

    static PulseStatus PULSE_CALL Unregister(void* context, PulseViewportProviderId id);
    void Close();
};

struct ViewportSession::Impl : std::enable_shared_from_this<Impl> {
    std::weak_ptr<ViewportAdapter::State> adapter;
    uint64_t provider_id = 0;
    PulsePreviewViewportProvider vtable{};
    void* plugin_session = nullptr;
    ViewportHostCallbacks callbacks;
    DWORD thread = GetCurrentThreadId();
    bool host_ready = false;
    bool alive = false;
    bool surface_attached = false;

    bool CheckHostContext() const noexcept {
        if (!host_ready || GetCurrentThreadId() != thread) return false;
        auto state = adapter.lock();
        return state && !state->closed;
    }

    static PulseStatus PULSE_CALL HostAttachSurface(void* context, uint64_t surface_handle,
                                                    uint32_t width, uint32_t height) {
        auto* self = static_cast<Impl*>(context);
        if (!self || !self->CheckHostContext()) return PULSE_ERROR_STATE;
        if (!surface_handle || width == 0 || height == 0 || width > 16384 || height > 16384)
            return PULSE_ERROR_ARGUMENT;
        try {
            if (!self->callbacks.on_attach_surface) return PULSE_ERROR_UNAVAILABLE;
            const auto handle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(surface_handle));
            if (handle == INVALID_HANDLE_VALUE) return PULSE_ERROR_ARGUMENT;
            if (!self->callbacks.on_attach_surface(handle, width, height)) return PULSE_ERROR_UNAVAILABLE;
            self->surface_attached = true;
            return PULSE_OK;
        } catch (...) {
            return PULSE_ERROR_STATE;
        }
    }

    static PulseStatus PULSE_CALL HostDetachSurface(void* context) {
        auto* self = static_cast<Impl*>(context);
        if (!self || !self->CheckHostContext()) return PULSE_ERROR_STATE;
        try {
            self->surface_attached = false;
            if (self->callbacks.on_detach_surface) self->callbacks.on_detach_surface();
            return PULSE_OK;
        } catch (...) {
            return PULSE_ERROR_STATE;
        }
    }

    static PulseStatus PULSE_CALL HostSetStatus(void* context, uint32_t state, PulseStringView message) {
        auto* self = static_cast<Impl*>(context);
        if (!self || !self->CheckHostContext()) return PULSE_ERROR_STATE;
        if (state != PULSE_VIEWPORT_LOADING && state != PULSE_VIEWPORT_READY && state != PULSE_VIEWPORT_FAILED)
            return PULSE_ERROR_ARGUMENT;
        try {
            auto wide = Wide(message, 512);
            if (self->callbacks.on_status) self->callbacks.on_status(state, std::move(wide));
            return PULSE_OK;
        } catch (...) {
            return PULSE_ERROR_ARGUMENT;
        }
    }

    static PulseStatus PULSE_CALL HostSetCursor(void* context, uint32_t cursor) {
        auto* self = static_cast<Impl*>(context);
        if (!self || !self->CheckHostContext()) return PULSE_ERROR_STATE;
        if (cursor > PULSE_VIEWPORT_CURSOR_WAIT) return PULSE_ERROR_ARGUMENT;
        try {
            if (self->callbacks.on_cursor) self->callbacks.on_cursor(cursor);
            return PULSE_OK;
        } catch (...) {
            return PULSE_ERROR_STATE;
        }
    }

    static PulseStatus PULSE_CALL HostSetFooterHint(void* context, PulseStringView status_text,
                                                    PulseStringView hint_text) {
        auto* self = static_cast<Impl*>(context);
        if (!self || !self->CheckHostContext()) return PULSE_ERROR_STATE;
        try {
            auto status = Wide(status_text, 512);
            auto hint = Wide(hint_text, 512);
            if (self->callbacks.on_footer) self->callbacks.on_footer(std::move(status), std::move(hint));
            return PULSE_OK;
        } catch (...) {
            return PULSE_ERROR_ARGUMENT;
        }
    }

    void Destroy(bool notify_owner) noexcept {
        if (GetCurrentThreadId() != thread) return;
        auto self_keep = shared_from_this();
        const bool was_alive = alive;
        const bool had_surface = surface_attached;
        void* session = plugin_session;
        auto local_callbacks = std::move(callbacks);
        callbacks = {};
        alive = false;
        host_ready = false;
        plugin_session = nullptr;
        surface_attached = false;
        if (had_surface && local_callbacks.on_detach_surface) {
            try { local_callbacks.on_detach_surface(); } catch (...) {}
        }
        if (was_alive && session && vtable.destroy_session) {
            auto state = adapter.lock();
            ViewportAdapter::State::CallbackGuard guard(state);
            try { vtable.destroy_session(session); } catch (...) {}
        }
        if (notify_owner && was_alive && local_callbacks.on_closed) {
            try { local_callbacks.on_closed(); } catch (...) {}
        }
    }
};

PulseStatus PULSE_CALL ViewportAdapter::State::Unregister(void* context, PulseViewportProviderId id) {
    auto* self = static_cast<State*>(context);
    if (!self || !id) return PULSE_ERROR_ARGUMENT;
    if (GetCurrentThreadId() != self->thread || self->closed) return PULSE_ERROR_STATE;
    if (self->callback_depth > 0) return PULSE_ERROR_STATE;
    const auto it = self->providers.find(id);
    if (it == self->providers.end()) return PULSE_ERROR_STATE;
    it->second.retiring = true;
    auto keep_alive = self->shared_from_this();
    std::vector<std::shared_ptr<ViewportSession::Impl>> active;
    for (const auto& weak : self->sessions) {
        if (auto session = weak.lock(); session && session->provider_id == id)
            active.push_back(std::move(session));
    }
    for (auto& session : active) session->Destroy(true);
    std::erase_if(self->sessions, [id](const auto& weak) {
        auto s = weak.lock();
        return !s || s->provider_id == id || !s->alive;
    });
    self->providers.erase(id);
    return PULSE_OK;
}

void ViewportAdapter::State::Close() {
    if (closed) return;
    closed = true;
    auto keep_alive = shared_from_this();
    std::vector<std::shared_ptr<ViewportSession::Impl>> active;
    for (const auto& weak : sessions) {
        if (auto session = weak.lock()) active.push_back(std::move(session));
    }
    sessions.clear();
    for (auto& session : active) session->Destroy(true);
    providers.clear();
}

ViewportSession::ViewportSession(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
ViewportSession::~ViewportSession() { Close(); }
ViewportSession::ViewportSession(ViewportSession&& other) noexcept = default;
ViewportSession& ViewportSession::operator=(ViewportSession&& other) noexcept {
    if (this != &other) {
        Close();
        impl_ = std::move(other.impl_);
    }
    return *this;
}

bool ViewportSession::Valid() const noexcept {
    if (!impl_ || !impl_->alive) return false;
    auto state = impl_->adapter.lock();
    return state && state->Ready();
}

bool ViewportSession::MatchesProvider(HWND owner, const std::wstring& path) const noexcept {
    if (!Valid()) return false;
    const auto ext = LowerExtension(path);
    if (ext.empty()) return false;
    auto current_state = impl_->adapter.lock();
    if (!current_state || current_state->owner != owner || !current_state->Ready()) return false;
    for (const auto& [id, provider] : current_state->providers) {
        if (provider.retiring || provider.extension != ext) continue;
        if (id == impl_->provider_id) return true;
        if (provider.vtable.user == impl_->vtable.user &&
            provider.vtable.create_session == impl_->vtable.create_session)
            return true;
    }
    return false;
}

PulseStatus ViewportSession::LoadFile(const std::wstring& path, uint64_t modified,
                                      uint64_t size_bytes, uint64_t generation) noexcept {
    if (!Valid() || !impl_->vtable.load_file) return PULSE_ERROR_STATE;
    if (!AbsoluteFilePath(path)) return PULSE_ERROR_ARGUMENT;
    try {
        const auto utf8 = Utf8(path);
        auto state = impl_->adapter.lock();
        if (!state || !state->Ready()) return PULSE_ERROR_STATE;
        PulseViewportFile file{};
        file.size = sizeof(file);
        file.path = {utf8.data(), static_cast<uint32_t>(utf8.size())};
        file.modified = modified;
        file.size_bytes = size_bytes;
        file.generation = generation;
        ViewportAdapter::State::CallbackGuard guard(state);
        return impl_->vtable.load_file(impl_->plugin_session, &file);
    } catch (...) {
        return PULSE_ERROR_ARGUMENT;
    }
}

void ViewportSession::CancelLoad(uint64_t generation) noexcept {
    if (!Valid() || !impl_->vtable.cancel_load) return;
    auto state = impl_->adapter.lock();
    if (!state || !state->Ready()) return;
    ViewportAdapter::State::CallbackGuard guard(state);
    try { impl_->vtable.cancel_load(impl_->plugin_session, generation); } catch (...) {}
}

void ViewportSession::Resize(uint32_t width, uint32_t height, float dpi_scale) noexcept {
    if (!Valid() || !impl_->vtable.resize) return;
    auto state = impl_->adapter.lock();
    if (!state || !state->Ready()) return;
    ViewportAdapter::State::CallbackGuard guard(state);
    try { impl_->vtable.resize(impl_->plugin_session, width, height, dpi_scale); } catch (...) {}
}

void ViewportSession::SetTheme(bool dark_theme) noexcept {
    if (!Valid() || !impl_->vtable.set_theme) return;
    auto state = impl_->adapter.lock();
    if (!state || !state->Ready()) return;
    ViewportAdapter::State::CallbackGuard guard(state);
    try { impl_->vtable.set_theme(impl_->plugin_session, dark_theme ? 1u : 0u); } catch (...) {}
}

void ViewportSession::SetVisible(bool visible) noexcept {
    if (!Valid() || !impl_->vtable.set_visible) return;
    auto state = impl_->adapter.lock();
    if (!state || !state->Ready()) return;
    ViewportAdapter::State::CallbackGuard guard(state);
    try { impl_->vtable.set_visible(impl_->plugin_session, visible ? 1u : 0u); } catch (...) {}
}

uint32_t ViewportSession::DispatchPointer(const PulseViewportPointerEvent& event) noexcept {
    if (!Valid() || !impl_->vtable.on_pointer) return 0u;
    auto state = impl_->adapter.lock();
    if (!state || !state->Ready()) return 0u;
    ViewportAdapter::State::CallbackGuard guard(state);
    try { return impl_->vtable.on_pointer(impl_->plugin_session, &event); } catch (...) { return 0u; }
}

uint32_t ViewportSession::DispatchKey(const PulseViewportKeyEvent& event) noexcept {
    if (!Valid() || !impl_->vtable.on_key) return 0u;
    auto state = impl_->adapter.lock();
    if (!state || !state->Ready()) return 0u;
    ViewportAdapter::State::CallbackGuard guard(state);
    try { return impl_->vtable.on_key(impl_->plugin_session, &event); } catch (...) { return 0u; }
}

void ViewportSession::Close() noexcept {
    if (!impl_) return;
    auto impl = std::move(impl_);
    impl->Destroy(false);
}

ViewportAdapter::ViewportAdapter(HWND owner, std::function<bool()> live)
    : state_(std::make_shared<State>(owner, std::move(live))) {
    std::erase_if(State::registry, [](const auto& weak) { return weak.expired(); });
    State::registry.push_back(state_);
}

ViewportAdapter::~ViewportAdapter() { Close(); }
void ViewportAdapter::Close() noexcept { state_->Close(); }
bool ViewportAdapter::InCallback() const noexcept { return state_->callback_depth != 0; }

PulseStatus ViewportAdapter::Query(uint32_t version, void* out, uint32_t size) const noexcept {
    if (version != PULSE_PREVIEW_VIEWPORT_VERSION_1) return PULSE_ERROR_ABI;
    if (!out || size < sizeof(PulsePreviewViewportV1)) return PULSE_ERROR_ARGUMENT;
    PulsePreviewViewportV1 table{
        sizeof(table), PULSE_PREVIEW_VIEWPORT_VERSION_1, state_.get(),
        State::Register, State::Unregister
    };
    std::memcpy(out, &table, sizeof(table));
    return PULSE_OK;
}

bool ViewportAdapter::Available(HWND owner, const std::wstring& path) {
    const auto ext = LowerExtension(path);
    if (ext.empty()) return false;
    for (const auto& weak : State::registry) {
        if (auto state = weak.lock(); state && state->owner == owner && state->Ready()) {
            for (const auto& [id, provider] : state->providers) {
                (void)id;
                if (!provider.retiring && provider.extension == ext) return true;
            }
        }
    }
    return false;
}

ViewportSession ViewportAdapter::OpenSession(HWND owner, const std::wstring& path,
                                             ViewportHostCallbacks callbacks,
                                             uint32_t width, uint32_t height,
                                             float dpi_scale, bool dark_theme, bool embedded) {
    const auto ext = LowerExtension(path);
    if (ext.empty()) return {};
    std::shared_ptr<State> target_state;
    ProviderRecord chosen{};
    for (const auto& weak : State::registry) {
        if (auto state = weak.lock(); state && state->owner == owner && state->Ready()) {
            for (const auto& [id, provider] : state->providers) {
                (void)id;
                if (!provider.retiring && provider.extension == ext) {
                    target_state = state;
                    chosen = provider;
                    break;
                }
            }
            if (target_state) break;
        }
    }
    if (!target_state || !chosen.id) return {};

    auto impl = std::make_shared<ViewportSession::Impl>();
    impl->adapter = target_state;
    impl->provider_id = chosen.id;
    impl->vtable = chosen.vtable;
    impl->callbacks = std::move(callbacks);
    impl->host_ready = true;

    PulseViewportSessionInit init{};
    init.size = sizeof(init);
    init.host.size = sizeof(init.host);
    init.host.version = PULSE_PREVIEW_VIEWPORT_VERSION_1;
    init.host.context = impl.get();
    init.host.attach_surface = ViewportSession::Impl::HostAttachSurface;
    init.host.detach_surface = ViewportSession::Impl::HostDetachSurface;
    init.host.set_status = ViewportSession::Impl::HostSetStatus;
    init.host.set_cursor = ViewportSession::Impl::HostSetCursor;
    init.host.set_footer_hint = ViewportSession::Impl::HostSetFooterHint;
    init.host_process_id = static_cast<uint64_t>(GetCurrentProcessId());
    init.width = width;
    init.height = height;
    init.dpi_scale = dpi_scale;
    init.dark_theme = dark_theme ? 1u : 0u;
    init.embedded = embedded ? 1u : 0u;

    void* plugin_session = nullptr;
    PulseStatus status = PULSE_ERROR_STATE;
    {
        State::CallbackGuard guard(target_state);
        try {
            status = chosen.vtable.create_session(chosen.vtable.user, &init, &plugin_session);
        } catch (...) {
            status = PULSE_ERROR_STATE;
        }
    }
    if (status != PULSE_OK || !plugin_session || target_state->closed) {
        impl->host_ready = false;
        if (impl->surface_attached) {
            impl->surface_attached = false;
            try { if (impl->callbacks.on_detach_surface) impl->callbacks.on_detach_surface(); } catch (...) {}
        }
        if (plugin_session && chosen.vtable.destroy_session) {
            State::CallbackGuard guard(target_state);
            try { chosen.vtable.destroy_session(plugin_session); } catch (...) {}
        }
        return {};
    }

    impl->plugin_session = plugin_session;
    impl->alive = true;
    std::erase_if(target_state->sessions, [](const auto& weak) { return weak.expired(); });
    target_state->sessions.push_back(impl);
    return ViewportSession(std::move(impl));
}

} // namespace pulse::extensions::native
