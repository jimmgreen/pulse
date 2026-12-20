#pragma once
#include "palette_adapter.h"
#include "../runtime.h"
#include "../audit_log.h"
#include "../../actions/action_inventory.h"
#include "../../actions/action_registry.h"
#include "../../actions/action_settings.h"
#include "../../app_runtime.h"
#include "../../app_state.h"
#include "../../../common/localization.h"
#include "../../../ui/confirm_dialog.h"
#include "../../../ui/confirm_dialog_view.h"
#include <algorithm>
#include <map>
#include <memory>

namespace pulse::extensions::native {
namespace palette_detail {
inline std::string Utf8(std::wstring_view value) {
    if (value.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    std::string result(n, '\0');
    if (n) WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), n, nullptr, nullptr);
    return result;
}
inline std::wstring Wide(std::string_view value) {
    if (value.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    std::wstring result(n, L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), n);
    return result;
}
inline PaletteAdapter::Snapshot SnapshotFor(AppState& state, const PaletteFileAccess& access) {
    using namespace app::actions;
    PaletteAdapter::Snapshot snapshot;
    if (const auto* tab = ActiveTab(state)) {
        snapshot.pane = reinterpret_cast<uintptr_t>(tab);
        snapshot.directory = tab->current_path;
        snapshot.generation = tab->applied_generation;
        snapshot.view_generation = tab->view_generation;
        snapshot.selection = tab->selection_revision;
        snapshot.focus = tab->FocusIndex();
        snapshot.loading = tab->loading;
        snapshot.pending = tab->pending_generation;
    }
    std::map<std::pair<std::string_view, std::string_view>, uint32_t> variants;
    for (const auto& view : ListActions(state)) {
        if (!view.palette || view.index < 0 || view.index >= kExtActionBase) continue;
        const auto* entry = FindAction(view.id);
        if (!entry) continue;
        const auto* setting = view.id == "settings.set" ? FindSetting(view.key) : nullptr;
        PaletteAdapter::Row base;
        base.index = view.index;
        base.id = view.id;
        base.key = view.key;
        base.variant = variants[{view.id, view.key}]++;
        base.title = Utf8(view.title);
        base.group = Utf8(view.domain);
        base.shortcut = Utf8(view.shortcut);
        base.value = Utf8(view.value);
        base.reason = Utf8(view.why);
        if (view.enabled) base.flags |= PULSE_PALETTE_ENABLED;
        // Never turn a palette entry into a generic system or deletion API.
        // Preserve explicit file operation consent and the host's own prompts.
        if (entry->risk == ActionRisk::UserOnly || entry->risk == ActionRisk::PermanentDelete ||
            view.id == "window.close" || (setting && ((setting->flags & kSetSys) || view.key == "confirm_delete"))) {
            base.flags |= PULSE_PALETTE_USER_ONLY;
            base.flags &= ~PULSE_PALETTE_ENABLED;
        } else if (entry->by_target || entry->risk > ActionRisk::View || view.id == "file.terminal" ||
                   view.id == "file.context_menu" || view.id == "window.merge" || view.id == "tab.close_others" ||
                   view.id == "tab.close" || view.id == "tab.to_window" || view.id == "pane.to_window" ||
                   view.id == "net.connect_server" || view.id == "net.system_settings" || view.id == "net.rescan" ||
                   view.id == "window.new" || view.id == "window.arrange" || view.id == "file.batch_rename") {
            base.flags |= PULSE_PALETTE_CONFIRM;
        }
        if (const auto missing = access.Missing(view.id); !missing.empty()) {
            base.denied = true;
            base.flags &= ~PULSE_PALETTE_ENABLED;
            base.reason = Utf8(l10n::Get(l10n::StringId::Permissions)) + " · " + std::string(missing);
        }
        if (setting && IsSwitch(*setting)) {
            base.flags |= PULSE_PALETTE_SWITCH;
            if (setting->get(state)) base.flags |= PULSE_PALETTE_CHECKED;
        }
        if (view.choices.empty()) {
            snapshot.rows.push_back(std::move(base));
            continue;
        }
        for (size_t i = 0; i < view.choices.size(); ++i) {
            const auto& choice = view.choices[i];
            if (choice.text.empty()) continue;
            auto row = base;
            row.option = static_cast<int>(i);
            row.command = choice.command;
            row.flags |= PULSE_PALETTE_CHOICE;
            if (!choice.enabled || !choice.children.empty()) row.flags &= ~PULSE_PALETTE_ENABLED;
            if (choice.checked || choice.radio) row.flags |= PULSE_PALETTE_CHECKED;
            row.choice = Utf8(choice.text);
            if (setting && i < setting->choices.size() && setting->choices[i].key)
                row.choice_key = setting->choices[i].key;
            if (view.id == "folder.look") {
                const int code = row.command - app::CmdFolderLookBase;
                static constexpr const char* keys[] = {"default", "silver", "champagne", "violet",
                    "crimson", "jade", "mist", "plum", nullptr, nullptr, nullptr,
                    "orange", "green", "blue", "purple", "pink", "gray"};
                if (code >= 0 && static_cast<size_t>(code) < std::size(keys) && keys[code])
                    row.choice_key = keys[code];
            }
            snapshot.rows.push_back(std::move(row));
        }
    }
    return snapshot;
}
} // namespace palette_detail

inline std::unique_ptr<PaletteAdapter> MakePaletteAdapter(HWND window, const CallerBinding& caller,
        std::function<bool()> live) {
    PaletteAdapter::Backend host;
    const auto* manifest = PackageManifest(caller.Package().slot);
    const auto declared = [manifest](const char* name) {
        return manifest && std::find(manifest->resources.begin(), manifest->resources.end(), name) != manifest->resources.end();
    };
    const bool read = declared("context.read");
    const bool execute = declared("operations.own");
    host.check = [window, live = std::move(live), read, execute](bool invoke) -> PulseStatus {
        if (!live() || !IsWindow(window) || !GetAppState(window)) return PULSE_ERROR_STATE;
        if (!read || (invoke && !execute)) return PULSE_ERROR_PERMISSION;
        if (invoke && !IsWindowEnabled(window)) return PULSE_ERROR_STATE;
        return PULSE_OK;
    };
    const PaletteFileAccess access{declared("files.readCurrentDirectory"), declared("files.renameCurrentDirectory"),
        declared("files.transferCurrentSelection"), declared("files.deleteCurrentSelection"), declared("files.open")};
    host.read = [window, access] { return palette_detail::SnapshotFor(*GetAppState(window), access); };
    host.confirm = [window, caller](const PaletteAdapter::Row& row) {
        auto* state = GetAppState(window);
        if (!state) return false;
        using I = l10n::StringId;
        ui::ConfirmDialogSpec spec;
        spec.title = palette_detail::Wide(caller.Package().id);
        spec.message = palette_detail::Wide(row.group + " / " + row.title);
        spec.note = palette_detail::Wide(row.value);
        if (!row.choice.empty() && row.choice != row.value) {
            if (!spec.note.empty()) spec.note += L"  →  ";
            spec.note += palette_detail::Wide(row.choice);
        }
        if (const auto* tab = ActiveTab(*state); tab && row.id != "settings.set" && !tab->current_path.empty()) {
            if (!spec.note.empty()) spec.note += L"\n";
            spec.note += tab->current_path;
        }
        spec.confirm_text = l10n::Get(I::ConfirmContinue);
        spec.cancel_text = l10n::Get(I::Cancel);
        RecordExtensionCall(caller, "palette.invoke", "confirmation");
        return ui::ShowConfirmDialogEx(window, spec, state->darkMode, state->accentColor) == ui::ConfirmChoice::Confirm;
    };
    host.run = [window, caller](const PaletteAdapter::Row& row) {
        auto* state = GetAppState(window);
        if (!state || !ValidateCallerBinding(caller)) return false;
        RecordExtensionCall(caller, "palette.invoke", row.id);
        return app::actions::RunAction(*state, row.index, row.option);
    };
    return std::make_unique<PaletteAdapter>(std::move(host));
}
} // namespace pulse::extensions::native
