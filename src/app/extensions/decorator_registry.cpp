#include "decorator_registry.h"
#include "vfs_path.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cwctype>
#include <deque>
#include <optional>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace pulse::extensions::decorators {

bool Utf8ToWide(std::string_view utf8, std::wstring& out) {
    out.clear();
    if (utf8.empty()) return true;
    if (utf8.size() > 0x7FFFFFFF) return false;
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                      static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return false;
    out.resize(static_cast<size_t>(n));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                               static_cast<int>(utf8.size()), out.data(), n) == n;
}

std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty() || wide.size() > 0x7FFFFFFF) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring ProviderInfo::Key() const {
    std::wstring pkg, local;
    Utf8ToWide(package_id, pkg);
    Utf8ToWide(id, local);
    return pkg + L"/" + local;
}

namespace {

bool IsAsciiAlpha(wchar_t ch) noexcept {
    return (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z');
}

bool StartsWithAsciiInsensitive(std::wstring_view text, std::wstring_view prefix) noexcept {
    if (text.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        const wchar_t a = text[i] >= L'A' && text[i] <= L'Z' ? static_cast<wchar_t>(text[i] + 32) : text[i];
        const wchar_t b = prefix[i] >= L'A' && prefix[i] <= L'Z' ? static_cast<wchar_t>(prefix[i] + 32) : prefix[i];
        if (a != b) return false;
    }
    return true;
}

std::wstring Lower(std::wstring_view text) {
    std::wstring out(text);
    for (auto& ch : out) ch = static_cast<wchar_t>(std::towlower(ch));
    return out;
}

std::wstring_view NameOf(std::wstring_view path) {
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) path.remove_suffix(1);
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring_view::npos ? path : path.substr(slash + 1);
}

int64_t TicksToUnixMs(uint64_t ticks) noexcept {
    constexpr uint64_t kEpoch = 116444736000000000ull;
    if (ticks <= kEpoch) return 0;
    return static_cast<int64_t>((ticks - kEpoch) / 10000ull);
}

std::string_view View(PulseStringView view) noexcept {
    return view.data && view.length ? std::string_view(view.data, view.length) : std::string_view{};
}

bool ValidUtf8Text(PulseStringView view, size_t max_bytes, bool required, std::wstring& out) {
    out.clear();
    if (view.length == 0) return !required;
    if (!view.data || view.length > max_bytes) return false;
    const std::string_view utf8(view.data, view.length);
    for (const unsigned char ch : utf8) {
        if (ch < 0x20u || ch == 0x7Fu) return false;
    }
    return Utf8ToWide(utf8, out) && (!required || !out.empty());
}

bool ValidToneAndRgb(uint32_t tone, uint32_t rgb) noexcept {
    if (tone > PULSE_DECORATOR_TONE_RGB) return false;
    if (tone == PULSE_DECORATOR_TONE_RGB) return (rgb & 0xFF000000u) == 0u;
    return rgb == 0u;
}

bool ValidIconToken(PulseStringView view, std::string& out) {
    out.clear();
    if (!view.data || view.length == 0 || view.length > kMaxIconNameBytes) return false;
    const std::string_view token(view.data, view.length);
    for (const unsigned char ch : token) {
        if (ch <= 0x20u || ch >= 0x7Fu) return false;
    }
    out.assign(token);
    return true;
}

struct RawBadge {
    std::string icon;
    uint32_t tone = PULSE_DECORATOR_TONE_DEFAULT;
    uint32_t corner_hint = PULSE_DECORATOR_CORNER_AUTO;
};

struct RawItemDecoration {
    ItemDecorationValue value;
    std::vector<RawBadge> raw_badges;
};

struct ItemBatchState {
    std::function<bool()> cancelled;
    std::vector<std::optional<RawItemDecoration>> results;
};

struct DetailsRequestState {
    std::function<bool()> cancelled;
    bool section_set = false;
    DetailsSectionValue section;
};

uint32_t PULSE_CALL ItemBatchCancelled(void* context) noexcept {
    auto* state = static_cast<ItemBatchState*>(context);
    try {
        return state && state->cancelled && state->cancelled() ? 1u : 0u;
    } catch (...) {
        return 1u;
    }
}

PulseStatus PULSE_CALL ItemBatchSetDecoration(void* context,
                                              uint32_t index,
                                              const PulseItemDecoration* value) noexcept {
    auto* state = static_cast<ItemBatchState*>(context);
    if (!state || !value || value->size < sizeof(PulseItemDecoration)) return PULSE_ERROR_ARGUMENT;
    if (index >= state->results.size() || state->results[index]) return PULSE_ERROR_ARGUMENT;
    if ((value->flags & ~static_cast<uint32_t>(PULSE_DECORATOR_FLAGS_ALL)) != 0u) return PULSE_ERROR_ARGUMENT;
    if (value->reserved != 0u) return PULSE_ERROR_ARGUMENT;
    if (!ValidToneAndRgb(value->row_tone, value->row_rgb)) return PULSE_ERROR_ARGUMENT;
    if (!ValidToneAndRgb(value->name_tone, value->name_rgb)) return PULSE_ERROR_ARGUMENT;
    if (!std::isfinite(value->row_alpha) || value->row_alpha < 0.0f) return PULSE_ERROR_ARGUMENT;
    if (value->pill_count > PULSE_DECORATOR_MAX_PILLS) return PULSE_ERROR_ARGUMENT;
    if (value->pill_count > 0u && !value->pills) return PULSE_ERROR_ARGUMENT;
    if (value->badge_count > PULSE_DECORATOR_MAX_BADGES) return PULSE_ERROR_ARGUMENT;
    if (value->badge_count > 0u && !value->badges) return PULSE_ERROR_ARGUMENT;

    try {
        RawItemDecoration parsed;
        parsed.value.has_row_tint = (value->flags & PULSE_DECORATOR_ROW_TINT) != 0u;
        parsed.value.has_row_left_bar = (value->flags & PULSE_DECORATOR_ROW_LEFT_BAR) != 0u;
        if (parsed.value.has_row_tint || parsed.value.has_row_left_bar) {
            parsed.value.row_tone = value->row_tone;
            parsed.value.row_rgb = value->row_rgb;
            parsed.value.row_alpha = ui::ClampDecoratorRowAlpha(value->row_alpha);
        }
        parsed.value.has_name_color = (value->flags & PULSE_DECORATOR_NAME_COLOR) != 0u;
        if (parsed.value.has_name_color) {
            parsed.value.name_tone = value->name_tone;
            parsed.value.name_rgb = value->name_rgb;
        }

        parsed.value.pills.reserve(value->pill_count);
        for (uint32_t i = 0; i < value->pill_count; ++i) {
            const PulseDecoratorPill& p = value->pills[i];
            if (p.size < sizeof(PulseDecoratorPill) || p.reserved != 0u) return PULSE_ERROR_ARGUMENT;
            if (!ValidToneAndRgb(p.tone, p.rgb)) return PULSE_ERROR_ARGUMENT;
            PillValue pv;
            if (!ValidUtf8Text(p.text, kMaxPillTextBytes, true, pv.text)) return PULSE_ERROR_ARGUMENT;
            pv.tone = p.tone;
            pv.rgb = p.rgb;
            parsed.value.pills.push_back(std::move(pv));
        }

        parsed.raw_badges.reserve(value->badge_count);
        for (uint32_t i = 0; i < value->badge_count; ++i) {
            const PulseDecoratorBadge& b = value->badges[i];
            if (b.size < sizeof(PulseDecoratorBadge) || b.reserved != 0u) return PULSE_ERROR_ARGUMENT;
            if (b.tone > PULSE_DECORATOR_TONE_DANGER) return PULSE_ERROR_ARGUMENT;
            if (b.corner_hint > PULSE_DECORATOR_CORNER_BOTTOM_LEFT) return PULSE_ERROR_ARGUMENT;
            RawBadge rb;
            if (!ValidIconToken(b.icon, rb.icon)) return PULSE_ERROR_ARGUMENT;
            rb.tone = b.tone;
            rb.corner_hint = b.corner_hint;
            parsed.raw_badges.push_back(std::move(rb));
        }

        state->results[index] = std::move(parsed);
        return PULSE_OK;
    } catch (...) {
        return PULSE_ERROR_STATE;
    }
}

uint32_t PULSE_CALL DetailsRequestCancelled(void* context) noexcept {
    auto* state = static_cast<DetailsRequestState*>(context);
    try {
        return state && state->cancelled && state->cancelled() ? 1u : 0u;
    } catch (...) {
        return 1u;
    }
}

PulseStatus PULSE_CALL DetailsRequestSetSection(void* context,
                                                const PulseDetailsSection* section) noexcept {
    auto* state = static_cast<DetailsRequestState*>(context);
    if (!state || !section || section->size < sizeof(PulseDetailsSection)) return PULSE_ERROR_ARGUMENT;
    if (state->section_set) return PULSE_ERROR_ARGUMENT;
    if (section->row_count == 0u || section->row_count > PULSE_DECORATOR_MAX_DETAILS_ROWS || !section->rows) {
        return PULSE_ERROR_ARGUMENT;
    }

    try {
        DetailsSectionValue out;
        if (!ValidUtf8Text(section->title, kMaxTitleBytes, true, out.title)) return PULSE_ERROR_ARGUMENT;
        out.rows.reserve(section->row_count);
        for (uint32_t i = 0; i < section->row_count; ++i) {
            const PulseDetailsRow& r = section->rows[i];
            if (r.size < sizeof(PulseDetailsRow) || r.reserved != 0u) return PULSE_ERROR_ARGUMENT;
            if (r.tone > PULSE_DECORATOR_TONE_DANGER) return PULSE_ERROR_ARGUMENT;
            DetailsRowValue rv;
            if (!ValidUtf8Text(r.label, kMaxDetailsLabelBytes, true, rv.label)) return PULSE_ERROR_ARGUMENT;
            if (!ValidUtf8Text(r.value, kMaxDetailsValueBytes, false, rv.value)) return PULSE_ERROR_ARGUMENT;
            rv.tone = r.tone;
            rv.monospace = r.monospace != 0u;
            out.rows.push_back(std::move(rv));
        }
        out.present = true;
        state->section = std::move(out);
        state->section_set = true;
        return PULSE_OK;
    } catch (...) {
        return PULSE_ERROR_STATE;
    }
}

} // namespace

bool IsEligiblePath(std::wstring_view path) noexcept {
    if (path.empty()) return false;
    if (vfs::IsVfsPath(path)) return vfs::ParseVfsPath(path).has_value();
    if (StartsWithAsciiInsensitive(path, L"pulse:") || StartsWithAsciiInsensitive(path, L"shell:")) {
        return false;
    }
    if (path.starts_with(L"\\\\?\\")) {
        if (StartsWithAsciiInsensitive(path, L"\\\\?\\UNC\\")) return false;
        return path.size() >= 6 && IsAsciiAlpha(path[4]) && path[5] == L':' &&
               (path.size() == 6 || path[6] == L'\\');
    }
    if (path.starts_with(L"\\\\") || path.starts_with(L"//")) {
        return false;
    }
    return path.size() >= 3 && IsAsciiAlpha(path[0]) && path[1] == L':' &&
           (path[2] == L'\\' || path[2] == L'/');
}

bool ParseExtensions(std::wstring_view text, std::vector<std::wstring>& out) {
    out.clear();
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find(L';', start);
        if (end == std::wstring_view::npos) end = text.size();
        std::wstring_view part = text.substr(start, end - start);
        while (!part.empty() && part.front() == L' ') part.remove_prefix(1);
        while (!part.empty() && part.back() == L' ') part.remove_suffix(1);
        if (!part.empty()) {
            std::wstring ext = Lower(part);
            if (ext.front() != L'.') ext.insert(ext.begin(), L'.');
            if (ext.size() < 2 || ext.size() > 32) return false;
            for (size_t i = 1; i < ext.size(); ++i) {
                const wchar_t c = ext[i];
                if (c < 0x20 || c == L'.' || c == L'\\' || c == L'/' || c == L':' || c == L'*' ||
                    c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|') {
                    return false;
                }
            }
            if (std::find(out.begin(), out.end(), ext) == out.end()) out.push_back(std::move(ext));
            if (out.size() > 64) return false;
        }
        if (end == text.size()) break;
        start = end + 1;
    }
    return true;
}

bool Applies(const ProviderInfo& info, const Item& item) {
    const uint32_t applies = info.applies_to ? info.applies_to : PULSE_DECORATOR_APPLIES_ALL;
    if (item.is_dir) return (applies & PULSE_DECORATOR_APPLIES_FOLDERS) != 0u;
    if ((applies & PULSE_DECORATOR_APPLIES_FILES) == 0u) return false;
    if (info.extensions.empty()) return true;
    const std::wstring_view name = NameOf(item.path);
    const size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring_view::npos || dot == 0) return false;
    const std::wstring ext = Lower(name.substr(dot));
    return std::find(info.extensions.begin(), info.extensions.end(), ext) != info.extensions.end();
}

struct Registry::Provider {
    ProviderInfo info;
    PulseItemDecoratorQueryFn item_query = nullptr;
    PulseDetailsQueryFn details_query = nullptr;
    void* user = nullptr;
    std::function<uint32_t(std::string_view)> resolve_icon;
    std::shared_ptr<std::atomic<uint32_t>> session_active_calls;
    std::function<void()> on_call_finished;
    std::shared_ptr<std::atomic<uint64_t>> revision;

    struct Cached {
        uint64_t size = 0;
        uint64_t mtime = 0;
        ItemDecorationValue item_deco;
        DetailsSectionValue details;
    };

    mutable std::mutex mutex;
    std::condition_variable cv;
    mutable std::condition_variable idle_cv;
    std::deque<Item> queue;                    // newest at the back, queried first (LIFO)
    std::unordered_set<std::wstring> waiting;  // queued or running paths
    std::unordered_map<std::wstring, Cached> cache;
    size_t running = 0;
    uint64_t epoch = 0;
    bool removed = false;
    bool worker = false;
};

Registry& Registry::Instance() {
    static Registry* registry = new Registry(); // Workers may outlive static destruction.
    return *registry;
}

Registry::~Registry() {
    std::map<uint64_t, std::shared_ptr<Provider>> providers;
    {
        std::lock_guard lock(mutex_);
        providers.swap(providers_);
    }
    for (auto& [handle, provider] : providers) {
        std::lock_guard lock(provider->mutex);
        provider->removed = true;
        provider->queue.clear();
        provider->waiting.clear();
        provider->cv.notify_all();
        provider->idle_cv.notify_all();
    }
}

std::shared_ptr<Registry::Provider> Registry::Find(uint64_t handle) const {
    std::lock_guard lock(mutex_);
    const auto it = providers_.find(handle);
    return it == providers_.end() ? nullptr : it->second;
}

PulseStatus Registry::Register(Registration reg, uint64_t& out_handle) {
    out_handle = 0;
    if (reg.package_id.empty() || reg.id.empty()) return PULSE_ERROR_ARGUMENT;
    if (reg.kind == Kind::ItemDecorator && !reg.item_query) return PULSE_ERROR_ARGUMENT;
    if (reg.kind == Kind::DetailsProvider && !reg.details_query) return PULSE_ERROR_ARGUMENT;

    auto provider = std::make_shared<Provider>();
    provider->info.kind = reg.kind;
    provider->info.package_id = std::move(reg.package_id);
    provider->info.id = std::move(reg.id);
    provider->info.title = std::move(reg.title);
    provider->info.applies_to =
        reg.applies_to ? (reg.applies_to & PULSE_DECORATOR_APPLIES_ALL) : PULSE_DECORATOR_APPLIES_ALL;
    provider->info.extensions = std::move(reg.extensions);
    provider->item_query = reg.item_query;
    provider->details_query = reg.details_query;
    provider->user = reg.user;
    provider->resolve_icon = std::move(reg.resolve_icon);
    provider->session_active_calls = std::move(reg.session_active_calls);
    provider->on_call_finished = std::move(reg.on_call_finished);
    {
        std::lock_guard lock(mutex_);
        size_t same_kind = 0;
        for (const auto& [handle, existing] : providers_) {
            if (existing->info.package_id != provider->info.package_id) continue;
            if (existing->info.id == provider->info.id) return PULSE_ERROR_STATE;
            if (existing->info.kind == provider->info.kind) ++same_kind;
        }
        const size_t limit = provider->info.kind == Kind::ItemDecorator
            ? kMaxItemDecoratorsPerPackage
            : kMaxDetailsProvidersPerPackage;
        if (same_kind >= limit) return PULSE_ERROR_STATE;
        provider->revision = revision_;
        out_handle = next_handle_++;
        provider->info.handle = out_handle;
        providers_.emplace(out_handle, provider);
    }
    Bump();
    return PULSE_OK;
}

bool Registry::Unregister(uint64_t handle, bool wait) {
    std::shared_ptr<Provider> provider;
    {
        std::lock_guard lock(mutex_);
        const auto it = providers_.find(handle);
        if (it == providers_.end()) return false;
        provider = std::move(it->second);
        providers_.erase(it);
    }
    {
        std::lock_guard lock(provider->mutex);
        provider->removed = true;
        provider->queue.clear();
        provider->waiting.clear();
        provider->cache.clear();
        provider->cv.notify_all();
        provider->idle_cv.notify_all();
    }
    if (wait) {
        std::unique_lock lock(provider->mutex);
        provider->idle_cv.wait(lock, [&] { return provider->running == 0; });
    }
    Bump();
    return true;
}

bool Registry::Invalidate(uint64_t handle, std::wstring_view path) {
    const auto provider = Find(handle);
    if (!provider) return false;
    {
        std::lock_guard lock(provider->mutex);
        if (path.empty()) {
            provider->cache.clear();
        } else if (vfs::IsVfsPath(path)) {
            provider->cache.erase(std::wstring(path));
        } else {
            const std::wstring wanted = Lower(path);
            for (auto it = provider->cache.begin(); it != provider->cache.end();) {
                if (Lower(it->first) == wanted) it = provider->cache.erase(it);
                else ++it;
            }
        }
        ++provider->epoch;
    }
    Bump();
    return true;
}

bool Registry::Owns(uint64_t handle, std::string_view package_id) const {
    std::lock_guard lock(mutex_);
    const auto it = providers_.find(handle);
    return it != providers_.end() && it->second->info.package_id == package_id;
}

std::vector<ProviderInfo> Registry::List(Kind kind) const {
    std::vector<ProviderInfo> out;
    std::lock_guard lock(mutex_);
    for (const auto& [handle, provider] : providers_) {
        if (provider->info.kind == kind) out.push_back(provider->info);
    }
    return out;
}

template <class Out>
Lookup Registry::LookupValue(uint64_t handle, Kind kind, const Item& item, Out& out) {
    const auto provider = Find(handle);
    if (!provider || provider->info.kind != kind || !IsEligiblePath(item.path)) {
        return Lookup::NotApplicable;
    }
    if (!Applies(provider->info, item)) return Lookup::NotApplicable;

    bool start = false;
    {
        std::lock_guard lock(provider->mutex);
        if (provider->removed) return Lookup::NotApplicable;
        if (const auto it = provider->cache.find(item.path); it != provider->cache.end()) {
            if (it->second.size == item.size && it->second.mtime == item.mtime) {
                if constexpr (std::is_same_v<Out, ItemDecorationValue>) out = it->second.item_deco;
                else out = it->second.details;
                return Lookup::Ready;
            }
        }
        if (provider->waiting.contains(item.path)) return Lookup::Pending;
        provider->queue.push_back(item);
        provider->waiting.insert(item.path);
        while (provider->queue.size() > kMaxQueued) {
            provider->waiting.erase(provider->queue.front().path);
            provider->queue.pop_front();
        }
        if (!provider->worker) {
            provider->worker = true;
            start = true;
        }
        provider->cv.notify_one();
    }
    if (start) {
        try {
            std::thread(&Registry::Run, provider).detach();
        } catch (...) {
            std::lock_guard lock(provider->mutex);
            provider->worker = false;
        }
    }
    return Lookup::Pending;
}

Lookup Registry::LookupItem(uint64_t handle, const Item& item, ItemDecorationValue& out) {
    return LookupValue(handle, Kind::ItemDecorator, item, out);
}

Lookup Registry::LookupDetails(uint64_t handle, const Item& item, DetailsSectionValue& out) {
    return LookupValue(handle, Kind::DetailsProvider, item, out);
}

bool Registry::TryGetCachedItem(uint64_t handle, const Item& item, ItemDecorationValue& out) const {
    const auto provider = Find(handle);
    if (!provider || provider->info.kind != Kind::ItemDecorator || !IsEligiblePath(item.path)) return false;
    if (!Applies(provider->info, item)) return false;
    std::lock_guard lock(provider->mutex);
    if (provider->removed) return false;
    const auto it = provider->cache.find(item.path);
    if (it == provider->cache.end() || it->second.size != item.size || it->second.mtime != item.mtime) {
        return false;
    }
    out = it->second.item_deco;
    return true;
}

bool Registry::TryGetCachedDetails(uint64_t handle, const Item& item, DetailsSectionValue& out) const {
    const auto provider = Find(handle);
    if (!provider || provider->info.kind != Kind::DetailsProvider || !IsEligiblePath(item.path)) return false;
    if (!Applies(provider->info, item)) return false;
    std::lock_guard lock(provider->mutex);
    if (provider->removed) return false;
    const auto it = provider->cache.find(item.path);
    if (it == provider->cache.end() || it->second.size != item.size || it->second.mtime != item.mtime) {
        return false;
    }
    out = it->second.details;
    return true;
}

size_t Registry::Pending(uint64_t handle) const {
    const auto provider = Find(handle);
    if (!provider) return 0;
    std::lock_guard lock(provider->mutex);
    return provider->queue.size() + provider->running;
}

bool Registry::WaitUntilIdle(uint64_t handle, uint32_t timeout_ms) const {
    const auto provider = Find(handle);
    if (!provider) return true;
    std::unique_lock lock(provider->mutex);
    return provider->idle_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
        return provider->removed || (provider->queue.empty() && provider->running == 0);
    });
}

void Registry::Run(std::shared_ptr<Provider> p) {
    for (;;) {
        std::vector<Item> batch;
        uint64_t epoch = 0;
        const size_t max_take = p->info.kind == Kind::ItemDecorator ? static_cast<size_t>(kMaxBatch) : 1u;
        {
            std::unique_lock lock(p->mutex);
            const bool woke = p->cv.wait_for(lock, std::chrono::seconds(30),
                                             [&] { return p->removed || !p->queue.empty(); });
            if (p->removed || !woke) {
                p->worker = false;
                p->idle_cv.notify_all();
                return;
            }
            while (!p->queue.empty() && batch.size() < max_take) {
                batch.push_back(std::move(p->queue.back()));
                p->queue.pop_back();
            }
            p->running = batch.size();
            epoch = p->epoch;
            if (p->session_active_calls) p->session_active_calls->fetch_add(1, std::memory_order_acq_rel);
        }

        std::vector<std::string> paths(batch.size());
        std::vector<PulseDecoratorItem> items(batch.size());
        for (size_t i = 0; i < batch.size(); ++i) {
            paths[i] = WideToUtf8(batch[i].path);
            PulseDecoratorItem& item = items[i];
            item.size = sizeof(PulseDecoratorItem);
            item.flags = batch[i].is_dir ? PULSE_DECORATOR_ITEM_DIRECTORY : 0u;
            item.path = PulseStringView{paths[i].data(), static_cast<uint32_t>(paths[i].size())};
            item.size_bytes = batch[i].is_dir ? 0 : batch[i].size;
            item.modified_unix_ms = TicksToUnixMs(batch[i].mtime);
        }

        const auto cancelled = [p, epoch] {
            std::lock_guard lock(p->mutex);
            return p->removed || p->epoch != epoch;
        };

        std::vector<ItemDecorationValue> resolved_items;
        DetailsSectionValue resolved_details;
        PulseStatus status = PULSE_ERROR_STATE;

        if (p->info.kind == Kind::ItemDecorator) {
            ItemBatchState state;
            state.cancelled = cancelled;
            state.results.resize(batch.size());
            PulseItemDecorationBatch call{};
            call.size = sizeof(PulseItemDecorationBatch);
            call.count = static_cast<uint32_t>(batch.size());
            call.items = items.data();
            call.context = &state;
            call.is_cancelled = ItemBatchCancelled;
            call.set_decoration = ItemBatchSetDecoration;
            try {
                status = p->item_query(p->user, &call);
            } catch (...) {
                status = PULSE_ERROR_STATE;
            }
            if (p->session_active_calls) p->session_active_calls->fetch_sub(1, std::memory_order_acq_rel);

            // Resolve badge icons outside the provider lock to avoid lock nesting.
            resolved_items.resize(batch.size());
            if (status == PULSE_OK) {
                for (size_t i = 0; i < batch.size(); ++i) {
                    if (!state.results[i]) continue;
                    RawItemDecoration& raw = *state.results[i];
                    ItemDecorationValue val = std::move(raw.value);
                    val.badges.reserve(raw.raw_badges.size());
                    for (const RawBadge& rb : raw.raw_badges) {
                        uint32_t icon_id = 0;
                        try {
                            icon_id = p->resolve_icon ? p->resolve_icon(rb.icon) : 0u;
                        } catch (...) {
                            icon_id = 0u;
                        }
                        if (icon_id == 0u) continue;
                        BadgeValue bv;
                        bv.icon = icon_id;
                        bv.shown = true;
                        bv.tone = rb.tone;
                        bv.corner_hint = rb.corner_hint;
                        val.badges.push_back(bv);
                    }
                    resolved_items[i] = std::move(val);
                }
            }
        } else {
            DetailsRequestState state;
            state.cancelled = cancelled;
            PulseDetailsRequest req{};
            req.size = sizeof(PulseDetailsRequest);
            req.reserved = 0u;
            req.item = items.data();
            req.context = &state;
            req.is_cancelled = DetailsRequestCancelled;
            req.set_section = DetailsRequestSetSection;
            try {
                status = p->details_query(p->user, &req);
            } catch (...) {
                status = PULSE_ERROR_STATE;
            }
            if (p->session_active_calls) p->session_active_calls->fetch_sub(1, std::memory_order_acq_rel);
            if (status == PULSE_OK && state.section_set) {
                resolved_details = std::move(state.section);
            }
        }

        {
            std::lock_guard lock(p->mutex);
            const bool keep = !p->removed && p->epoch == epoch;
            if (keep && p->cache.size() + batch.size() > kMaxCachedPerProvider) p->cache.clear();
            for (size_t i = 0; i < batch.size(); ++i) {
                p->waiting.erase(batch[i].path);
                if (!keep) continue;
                Provider::Cached cached;
                cached.size = batch[i].size;
                cached.mtime = batch[i].mtime;
                if (p->info.kind == Kind::ItemDecorator) {
                    if (i < resolved_items.size()) cached.item_deco = std::move(resolved_items[i]);
                } else {
                    cached.details = std::move(resolved_details);
                }
                p->cache[batch[i].path] = std::move(cached);
            }
            p->running = 0;
            p->idle_cv.notify_all();
        }
        if (p->revision) p->revision->fetch_add(1, std::memory_order_acq_rel);
        if (p->on_call_finished) {
            try {
                p->on_call_finished();
            } catch (...) {}
        }
    }
}

} // namespace pulse::extensions::decorators
