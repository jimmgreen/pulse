#pragma once

#include "browser_sidebar_tags.h"
#include "folder_picker_model.h"
#include "folder_picker_view.h"
#include "../app/entry_group.h"
#include "../app/app_model.h"
#include <shlobj.h>
#include <atomic>
#include <chrono>
#include <future>
#include <thread>

namespace pulse::ui {

// Keep the picker's current directory real. A tag opens a searchable set of
// destinations in the existing jump panel; normal navigation still validates
// the folder and a file still goes through the caller's selection pipeline.
class PickerTagBrowser {
public:
    static constexpr int kSection = static_cast<int>(app::SidebarSectionId::Tags);
    ~PickerTagBrowser() { Close(); }

    void Load(std::shared_ptr<const app::TagCatalogSnapshot> fallback) {
        if (started_) return;
        started_ = true;
        try {
            pending_ = Run([fallback = std::move(fallback)] {
#if defined(PULSE_WITH_SELFTEST) || defined(PULSE_WITH_TEST_HOOKS)
                std::wstring fixture(32768, L'\0');
                const auto n = GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", fixture.data(),
                                                       static_cast<DWORD>(fixture.size()));
                if (n && n < fixture.size()) {
                    fixture.resize(n);
                    return app::PlacesCatalog::ReadOnlyTags(fixture, fallback.get());
                }
#endif
                wchar_t local[MAX_PATH]{};
                const bool found = SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA,
                    nullptr, SHGFP_TYPE_CURRENT, local));
                return app::PlacesCatalog::ReadOnlyTags(found ? std::wstring(local) + L"\\Pulse" : L"",
                                                        fallback.get());
            });
        } catch (...) { }
    }

    void Reload() {
        started_ = false;
        Load({});
    }
    bool Poll() {
        if (Ready(pending_)) {
            try {
                if (auto fresh = pending_.get()) places_ = std::move(fresh);
            } catch (...) { }
            Rebuild();
            return true;
        }
        if (!Ready(matches_)) return false;
        try { rows_ = matches_.get(); } catch (...) { rows_.clear(); }
        return true;
    }

    const app::PlacesCatalog* Catalog() const { return places_.get(); }
    auto Snapshot() const { return places_; }
    bool Pending() const { return pending_.valid() || matches_.valid(); }
    bool Active() const { return !prefix_.empty(); }
    const std::wstring& Prefix() const { return prefix_; }

    void Append(WindowViewModel& vm, bool collapsed, bool editable) const {
        if (section_.items.empty() && (!editable || section_.id != kSection)) return;
        vm.sidebar.push_back(section_);
        auto& section = vm.sidebar.back();
        section.collapsed = collapsed;
        if (editable) {
            section.add_action = SidebarAddAction::CreateTag;
            SidebarItem manage;
            manage.path = app::MakeTagManagerPath();
            manage.label = l10n::Get(l10n::StringId::TagAllTags);
            manage.icon_glyph = L"\xE8FD";
            section.items.push_back(std::move(manage));
        }
    }

    bool GroupCollapsed(const app::TagGroup& group) const {
        return group.collapsed != toggled_.contains(group.id);
    }
    void ToggleGroup(const std::wstring& path) {
        const auto id = app::TagGroupIdFromPath(path);
        if (id.empty()) return;
        if (!toggled_.erase(id)) toggled_.insert(id);
        Rebuild();
    }

    bool Begin(const std::wstring& id, PickerMode mode, const PickerOptions& options,
               auto native_path, auto leaf_name) {
        Close();
        const auto* tag = places_ ? places_->FindTag(id) : nullptr;
        if (!tag) return false;
        prefix_ = L"#" + tag->name + L" ";
        // Do not capture host callbacks, archive sessions or any dialog state.
        PickerOptions filters;
        filters.show_hidden = options.show_hidden;
        filters.show_protected_os_files = options.show_protected_os_files;
        filters.filters = options.filters;
        filters.filter_index = options.filter_index;
        filters.save_same_format_only = options.save_same_format_only;
        filters.no_dereference_links = options.no_dereference_links;
        filters.advisory_file_filters = options.advisory_file_filters;
        try {
            stop_ = std::make_shared<std::atomic_bool>(false);
            matches_ = Run([keep = places_, tag, mode, filters = std::move(filters),
                            stop = stop_, native_path, leaf_name] {
                SetThreadErrorMode(SEM_FAILCRITICALERRORS, nullptr);
                std::vector<PickerJumpRow> rows;
                for (const auto& path : tag->paths) {
                    if (stop->load()) break;
                    if (!IsPickerDiskPath(path)) continue;
                    const DWORD attrs = GetFileAttributesW(native_path(path).c_str());
                    if (attrs == INVALID_FILE_ATTRIBUTES) continue;
                    const bool file = !(attrs & FILE_ATTRIBUTE_DIRECTORY);
                    if (file && mode == PickerMode::Folder) continue;
                    const auto name = leaf_name(path);
                    if (!PickerShowsEntry(attrs, name, mode, filters)) continue;
                    PickerJumpRow row;
                    row.group = kJumpTag;
                    row.name = name;
                    row.path = path;
                    row.file = file;
                    rows.push_back(std::move(row));
                }
                return rows;
            });
        } catch (...) { Close(); return false; }
        return true;
    }

    void Close() {
        if (stop_) stop_->store(true);
        stop_.reset();
        matches_ = {};
        rows_.clear();
        prefix_.clear();
    }

    bool Fill(PickerJumpPanel& panel, const std::wstring& text, auto match) {
        if (!Active()) return false;
        if (!text.starts_with(prefix_)) { Close(); return false; }
        panel.query = text.substr(prefix_.size());
        panel.titles[kJumpTag] = prefix_.substr(0, prefix_.size() - 1);
        for (const auto& row : rows_)
            if (panel.query.empty() || match(row, panel.query)) panel.rows.push_back(row);
        if (matches_.valid()) panel.empty_text = l10n::Get(l10n::StringId::DialogJumpSearching);
        panel.group_details[kJumpTag] = std::to_wstring(panel.rows.size());
        panel.selected = panel.rows.empty() ? -1 : 0;
        return true;
    }

private:
    // No references to HWND or the owner thread. Replacing a request drops its
    // future without waiting on an unavailable volume. Only the latest can win.
    template<class F>
    static std::future<std::invoke_result_t<F>> Run(F fn) {
        std::packaged_task<std::invoke_result_t<F>()> task(std::move(fn));
        auto future = task.get_future();
        std::thread(std::move(task)).detach();
        return future;
    }
    static bool Ready(const auto& f) {
        return f.valid() && f.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
    }
    void Rebuild() {
        section_ = {};
        section_.id = kSection;
        section_.header = l10n::Get(l10n::StringId::SidebarTags);
        section_.rail_header = l10n::Get(l10n::StringId::SidebarRailTags);
        if (places_) AppendBrowserTags(section_, *places_, &toggled_);
    }

    bool started_ = false;
    SidebarGroup section_;
    std::unordered_set<std::wstring> toggled_;
    std::shared_ptr<const app::PlacesCatalog> places_;
    std::future<std::shared_ptr<const app::PlacesCatalog>> pending_;
    std::shared_ptr<std::atomic_bool> stop_;
    std::future<std::vector<PickerJumpRow>> matches_;
    std::vector<PickerJumpRow> rows_;
    std::wstring prefix_;
};

} // namespace pulse::ui
