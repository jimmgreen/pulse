#pragma once
#include "sdk.hpp"
#include "palette.h"
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pulse::sdk {
struct PaletteItem {
    uint64_t token = 0;
    uint32_t flags = 0, variant = 0;
    int32_t option = -1;
    std::string id, key, choiceKey, title, group, shortcut, value, choice, disabledReason;

    bool Enabled() const noexcept { return (flags & PULSE_PALETTE_ENABLED) != 0; }
    bool Checked() const noexcept { return (flags & PULSE_PALETTE_CHECKED) != 0; }
    bool Confirmation() const noexcept { return (flags & PULSE_PALETTE_CONFIRM) != 0; }
    bool UserOnly() const noexcept { return (flags & PULSE_PALETTE_USER_ONLY) != 0; }
};

class PaletteClient {
    PulsePaletteV1 api_{};
public:
    explicit PaletteClient(PulsePaletteV1 api) noexcept : api_(api) {}
    static std::optional<PaletteClient> TryQuery(const Host& host) noexcept {
        PulsePaletteV1 api{};
        if (host.Query(PULSE_PALETTE_INTERFACE, PULSE_PALETTE_VERSION_1, api) != PULSE_OK ||
            !api.list || !api.invoke) return std::nullopt;
        return PaletteClient(api);
    }
    PulseStatus List(std::vector<PaletteItem>& out) const noexcept {
        struct Buffer { std::vector<PaletteItem> rows; bool failed = false; } buffer;
        out.clear();
        if (!api_.list) return PULSE_ERROR_UNAVAILABLE;
        const auto status = api_.list(api_.context, [](void* raw, const PulsePaletteItem* row) noexcept {
            auto& copy = *static_cast<Buffer*>(raw);
            if (copy.failed) return;
            if (!row || row->size < sizeof(PulsePaletteItem)) { copy.failed = true; return; }
            try {
                auto str = [](PulseStringView v) -> std::string {
                    if (v.length && !v.data) throw PULSE_ERROR_ABI;
                    return v.length ? std::string(v.data, v.length) : std::string{};
                };
                copy.rows.push_back({row->token, row->flags, row->variant, row->option, str(row->id),
                    str(row->key), str(row->choice_key), str(row->title), str(row->group), str(row->shortcut),
                    str(row->value), str(row->choice), str(row->disabled_reason)});
            } catch (...) { copy.failed = true; }
        }, &buffer);
        if (status != PULSE_OK) return status;
        if (buffer.failed) return PULSE_ERROR_STATE;
        out = std::move(buffer.rows);
        return PULSE_OK;
    }
    PulseStatus Invoke(const PaletteItem& item) const noexcept {
        if (!api_.invoke) return PULSE_ERROR_UNAVAILABLE;
        return api_.invoke(api_.context, item.token);
    }
    // Resolve afresh, requiring a unique semantic match. Never silently
    // choose between similarly named actions or translated options.
    PulseStatus Run(std::string_view id, std::string_view key = {}, std::string_view choiceKey = {}) const noexcept {
        std::vector<PaletteItem> items;
        const auto status = List(items);
        if (status != PULSE_OK) return status;
        const PaletteItem* match = nullptr;
        for (const auto& item : items) {
            if (item.id != id || item.key != key || item.choiceKey != choiceKey) continue;
            if (match) return PULSE_ERROR_ARGUMENT;
            match = &item;
        }
        return match ? Invoke(*match) : PULSE_ERROR_UNAVAILABLE;
    }
};
} // namespace pulse::sdk
