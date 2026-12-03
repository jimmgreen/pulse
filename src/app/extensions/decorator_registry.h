#pragma once
// Extension list decorators and details metadata cards (pulse.decorators):
// the providers plugins registered, their cached values, and the background
// workers that query them. Windowless, zero GUI DLL dependencies, thread-safe:
// UI lookups never block on plugins (misses queue onto a per-provider worker),
// and Revision() advances whenever results arrive or providers change.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "../../../sdk/native/include/pulse/decorators.h"
#include "../../ui/extension_decorator_types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::extensions::decorators {

enum class Kind : uint8_t { ItemDecorator, DetailsProvider };

inline constexpr size_t kMaxItemDecoratorsPerPackage = 2;
inline constexpr size_t kMaxDetailsProvidersPerPackage = 2;
inline constexpr uint32_t kMaxBatch = PULSE_DECORATOR_MAX_BATCH;
inline constexpr size_t kMaxQueued = 512;
inline constexpr size_t kMaxCachedPerProvider = 20000;
inline constexpr size_t kMaxTitleBytes = 64;
inline constexpr size_t kMaxPillTextBytes = 48;
inline constexpr size_t kMaxIconNameBytes = 96;
inline constexpr size_t kMaxDetailsLabelBytes = 64;
inline constexpr size_t kMaxDetailsValueBytes = 512;
inline constexpr size_t kMaxDetailsRows = PULSE_DECORATOR_MAX_DETAILS_ROWS;

struct ProviderInfo {
    uint64_t handle = 0;
    Kind kind = Kind::ItemDecorator;
    std::string package_id;
    std::string id;
    std::wstring title;
    uint32_t applies_to = PULSE_DECORATOR_APPLIES_ALL;
    std::vector<std::wstring> extensions; // lower case, with leading dot
    // Stable key "<package_id>/<id>" used for details collapse state & prefs.
    std::wstring Key() const;
};

struct Registration {
    Kind kind = Kind::ItemDecorator;
    std::string package_id;
    std::string id;
    std::wstring title;
    uint32_t applies_to = PULSE_DECORATOR_APPLIES_ALL;
    std::vector<std::wstring> extensions;
    PulseItemDecoratorQueryFn item_query = nullptr;
    PulseDetailsQueryFn details_query = nullptr;
    void* user = nullptr;
    // Item decorators: icon name -> PulseIconId (0 = unknown); called on worker.
    std::function<uint32_t(std::string_view icon)> resolve_icon;
    std::shared_ptr<std::atomic<uint32_t>> session_active_calls;
    std::function<void()> on_call_finished;
};

struct Item {
    std::wstring path;      // Full local path or mounted VFS URI
    bool is_dir = false;
    uint64_t size = 0;
    uint64_t mtime = 0;     // FILETIME ticks (UTC), 0 = unknown
};

struct PillValue {
    std::wstring text;
    uint32_t tone = PULSE_DECORATOR_TONE_DEFAULT;
    uint32_t rgb = 0;
};

struct BadgeValue {
    uint32_t icon = 0; // PulseIconId; valid only when shown == true
    bool shown = false;
    uint32_t tone = PULSE_DECORATOR_TONE_DEFAULT;
    uint32_t corner_hint = PULSE_DECORATOR_CORNER_AUTO;
};

struct ItemDecorationValue {
    bool has_row_tint = false;
    bool has_row_left_bar = false;
    uint32_t row_tone = PULSE_DECORATOR_TONE_DEFAULT;
    uint32_t row_rgb = 0;
    float row_alpha = ui::kDecoratorRowAlphaDefault;

    bool has_name_color = false;
    uint32_t name_tone = PULSE_DECORATOR_TONE_DEFAULT;
    uint32_t name_rgb = 0;

    std::vector<PillValue> pills;   // 0..2
    std::vector<BadgeValue> badges; // 0..3 (resolved shown icons)
};

struct DetailsRowValue {
    std::wstring label;
    std::wstring value;
    uint32_t tone = PULSE_DECORATOR_TONE_DEFAULT;
    bool monospace = false;
};

struct DetailsSectionValue {
    bool present = false;
    std::wstring title;
    std::vector<DetailsRowValue> rows; // 1..12 when present
};

enum class Lookup : uint8_t { Ready, Pending, NotApplicable };

// Allows local absolute drive paths (including \\?\C:\...) and valid mounted
// VFS paths (pulse:vfs:<pkg>/<mount>/...); excludes UNC (\\server\...,
// \\?\UNC\...), non-VFS pulse:* virtual views, shell:* URIs, and relative paths.
bool IsEligiblePath(std::wstring_view path) noexcept;

// Whether item matches provider's applies_to / extensions filters.
bool Applies(const ProviderInfo& info, const Item& item);

// ".jpg;.PNG; tif" -> {".jpg", ".png", ".tif"}; false on malformed input.
bool ParseExtensions(std::wstring_view text, std::vector<std::wstring>& out);

class Registry {
public:
    static Registry& Instance();

    Registry() = default;
    ~Registry();
    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;

    // PULSE_ERROR_STATE: same package already registered this id (any kind)
    // or reached its per-kind limit (2 item decorators / 2 details providers).
    PulseStatus Register(Registration reg, uint64_t& out_handle);

    // wait=true blocks until any running query callback for this provider exits.
    bool Unregister(uint64_t handle, bool wait = false);

    // Empty path: drop every cached entry of the provider; otherwise drop that path.
    bool Invalidate(uint64_t handle, std::wstring_view path);
    bool Owns(uint64_t handle, std::string_view package_id) const;

    // Registration order.
    std::vector<ProviderInfo> List(Kind kind) const;

    // Non-blocking cached lookup; queues miss on background worker.
    // Returns NotApplicable for ineligible paths (UNC/virtual) or filtered items.
    Lookup LookupItem(uint64_t handle, const Item& item, ItemDecorationValue& out);
    Lookup LookupDetails(uint64_t handle, const Item& item, DetailsSectionValue& out);

    // Non-blocking cached-only reads (never queues misses or starts workers).
    bool TryGetCachedItem(uint64_t handle, const Item& item, ItemDecorationValue& out) const;
    bool TryGetCachedDetails(uint64_t handle, const Item& item, DetailsSectionValue& out) const;

    uint64_t Revision() const noexcept { return revision_->load(std::memory_order_acquire); }
    size_t Pending(uint64_t handle) const;
    bool WaitUntilIdle(uint64_t handle, uint32_t timeout_ms = 5000) const;

private:
    struct Provider;
    std::shared_ptr<Provider> Find(uint64_t handle) const;
    template <class Out>
    Lookup LookupValue(uint64_t handle, Kind kind, const Item& item, Out& out);
    static void Run(std::shared_ptr<Provider> provider);
    void Bump() noexcept { revision_->fetch_add(1, std::memory_order_acq_rel); }

    mutable std::mutex mutex_;
    uint64_t next_handle_ = 1;
    std::map<uint64_t, std::shared_ptr<Provider>> providers_;
    // Shared with worker threads, which may outlive a registration or test registry.
    std::shared_ptr<std::atomic<uint64_t>> revision_ = std::make_shared<std::atomic<uint64_t>>(1);
};

// UTF-8 <-> UTF-16 helpers (kernel32 only, zero GUI dependencies).
bool Utf8ToWide(std::string_view utf8, std::wstring& out);
std::string WideToUtf8(std::wstring_view wide);

} // namespace pulse::extensions::decorators
