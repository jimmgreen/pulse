#pragma once
#include "../../../../sdk/native/include/pulse/palette.h"
#include <windows.h>
#include <atomic>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::extensions::native {
// Match the corresponding selection-based service when a command
// operates on files. The host confirmation is still required separately.
struct PaletteFileAccess {
    bool read_current = false, rename = false, transfer = false, recycle = false, open = false;
    constexpr std::string_view Missing(std::string_view id) const noexcept {
        if (id == "file.rename" || id == "file.batch_rename") {
            if (!read_current) return "files.readCurrentDirectory";
            if (!rename) return "files.renameCurrentDirectory";
        }
        if (id == "file.recycle" && !recycle) return "files.deleteCurrentSelection";
        if ((id == "file.copy" || id == "file.cut" || id == "file.copy_to" ||
             id == "file.move_to" || id == "file.group_into_folder" ||
             id == "file.dissolve" || id == "file.organize") && !transfer)
            return "files.transferCurrentSelection";
        if ((id == "nav.open" || id == "toolbar.open_with") && !open) return "files.open";
        return {};
    }
};
// Keep one owned, immutable snapshot until the next list or invoke.
// Nothing in a returned token is a menu id, action index or memory address.
class PaletteAdapter {
public:
    struct Row {
        int index = -1;
        uint32_t flags = 0, variant = 0;
        int option = -1;
        int command = 0;
        bool denied = false;
        std::string id, key, choice_key, title, group, shortcut, value, choice, reason;
        bool operator==(const Row&) const = default;
    };
    struct Snapshot {
        uintptr_t pane = 0;
        uint64_t generation = 0, view_generation = 0, selection = 0;
        int focus = -1;
        uint64_t pending = 0;
        bool loading = false;
        std::wstring directory;
        std::vector<Row> rows;
    };
    struct Backend {
        std::function<PulseStatus(bool)> check;
        std::function<Snapshot()> read;
        std::function<bool(const Row&)> confirm;
        std::function<bool(const Row&)> run;
    };
    explicit PaletteAdapter(Backend backend) : backend_(std::move(backend)) {}
    bool CallbackActive() const noexcept { return busy_; }
    PulseStatus Query(uint32_t version, void* out, uint32_t size) noexcept {
        if (thread_ != GetCurrentThreadId()) return PULSE_ERROR_STATE;
        if (!out) return PULSE_ERROR_ARGUMENT;
        if (version != PULSE_PALETTE_VERSION_1 || size < sizeof(PulsePaletteV1)) return PULSE_ERROR_ABI;
        PulsePaletteV1 api{sizeof(PulsePaletteV1), PULSE_PALETTE_VERSION_1, this, List, Invoke};
        std::memcpy(out, &api, sizeof(api));
        return PULSE_OK;
    }
private:
    Backend backend_;
    const DWORD thread_ = GetCurrentThreadId();
    bool busy_ = false;
    Snapshot snapshot_;
    uint64_t first_ = 0;
    inline static std::atomic<uint64_t> next_{1};
    struct Guard { bool& busy; explicit Guard(bool& flag) : busy(flag) { busy = true; } ~Guard() { busy = false; } };
    static PulseStringView View(const std::string& s) noexcept { return {s.data(), static_cast<uint32_t>(s.size())}; }
    static PulseStatus PULSE_CALL List(void* self, PulsePaletteVisitor visitor, void* user) noexcept {
        if (!self || !visitor) return PULSE_ERROR_ARGUMENT;
        auto& adapter = *static_cast<PaletteAdapter*>(self);
        if (adapter.thread_ != GetCurrentThreadId() || adapter.busy_) return PULSE_ERROR_STATE;
        try {
            Guard guard(adapter.busy_);
            auto& host = adapter.backend_;
            auto status = host.check(false);
            if (status != PULSE_OK) return status;
            auto snapshot = host.read();
            const uint64_t first = next_.fetch_add(snapshot.rows.size() + 1, std::memory_order_relaxed);
            uint64_t token = first;
            for (const auto& row : snapshot.rows) {
                PulsePaletteItem item{sizeof(PulsePaletteItem), row.flags, token++, row.variant, row.option,
                    View(row.id), View(row.key), View(row.choice_key), View(row.title), View(row.group),
                    View(row.shortcut), View(row.value), View(row.choice), View(row.reason)};
                visitor(user, &item);
                if ((status = host.check(false)) != PULSE_OK) return status;
            }
            adapter.snapshot_ = std::move(snapshot);
            adapter.first_ = first;
            return PULSE_OK;
        } catch (...) { return PULSE_ERROR_STATE; }
    }
    static PulseStatus PULSE_CALL Invoke(void* self, uint64_t token) noexcept {
        if (!self || !token) return PULSE_ERROR_ARGUMENT;
        auto& adapter = *static_cast<PaletteAdapter*>(self);
        if (adapter.thread_ != GetCurrentThreadId() || adapter.busy_) return PULSE_ERROR_STATE;
        try {
            Guard guard(adapter.busy_);
            auto& host = adapter.backend_;
            auto status = host.check(true);
            if (status != PULSE_OK) return status;
            if (!adapter.first_ || token < adapter.first_ ||
                token - adapter.first_ >= adapter.snapshot_.rows.size()) return PULSE_ERROR_STATE;
            const size_t at = static_cast<size_t>(token - adapter.first_);
            adapter.first_ = 0;
            const auto old = std::move(adapter.snapshot_);
            const Row& row = old.rows[at];
            if (row.denied || (row.flags & PULSE_PALETTE_USER_ONLY)) return PULSE_ERROR_PERMISSION;
            if (!(row.flags & PULSE_PALETTE_ENABLED)) return PULSE_ERROR_UNAVAILABLE;
            const auto current = [&] {
                if (host.check(true) != PULSE_OK) return false;
                const auto now = host.read();
                return now.pane == old.pane && now.generation == old.generation && now.selection == old.selection &&
                    now.view_generation == old.view_generation && now.focus == old.focus &&
                    now.pending == old.pending && now.loading == old.loading &&
                    now.directory == old.directory && at < now.rows.size() && now.rows[at] == row;
            };
            if (!current()) return PULSE_ERROR_STATE;
            if (row.flags & PULSE_PALETTE_CONFIRM) {
                if (!host.confirm(row)) return PULSE_ERROR_PERMISSION;
                if (!current()) return PULSE_ERROR_STATE;
            }
            return host.run(row) ? PULSE_OK : PULSE_ERROR_UNAVAILABLE;
        } catch (...) { return PULSE_ERROR_STATE; }
    }
};
} // namespace pulse::extensions::native
