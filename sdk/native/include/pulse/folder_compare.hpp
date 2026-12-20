#pragma once
#include "workspace.hpp"
#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#define PULSE_FOLDER_COMPARE_UNDEF_NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#define PULSE_FOLDER_COMPARE_UNDEF_LEAN
#endif
#include <windows.h>
#ifdef PULSE_FOLDER_COMPARE_UNDEF_LEAN
#undef WIN32_LEAN_AND_MEAN
#undef PULSE_FOLDER_COMPARE_UNDEF_LEAN
#endif
#ifdef PULSE_FOLDER_COMPARE_UNDEF_NOMINMAX
#undef NOMINMAX
#undef PULSE_FOLDER_COMPARE_UNDEF_NOMINMAX
#endif

namespace pulse::sdk {

enum class FolderDifference { FocusedOnly, OtherOnly, FocusedNewer, OtherNewer, Different, Same };

struct FolderCompareItem {
    uint32_t row;
    ActionViewItem item;
};

struct FolderCompareRow {
    FolderDifference difference;
    std::optional<FolderCompareItem> focused, other;
};

// Owner UI thread, within one plugin attachment. Requires context.read,
// files.readCurrentDirectory and files.readDirectory. Compares the rows after
// filtering/group collapse, without opening files, following links or recursing.
// Begin takes both revision cursors. Other view/pane scans can invalidate them.
class FolderCompare {
public:
    static constexpr uint32_t MaxRowsPerPane = 16384;

    // Capture both views before yielding. A new Begin discards any previous run.
    PulseStatus Begin(const Host& host) noexcept {
        Cancel();
        try {
            auto scan = std::make_unique<Scan>();
            const auto status = scan->Start(host);
            if (status != PULSE_OK) return status;
            // Avoid moving all prior rows on the UI thread in a later Step.
            scan->rows.reserve(scan->focused.total + scan->other.total);
            scan->selection.reserve((std::min<uint32_t>)(scan->focused.total, PULSE_ACTION_SELECTION_LIMIT));
            scan_ = std::move(scan);
            return PULSE_OK;
        } catch (...) { return PULSE_ERROR_STATE; }
    }

    // Call once per dispatch turn until Ready(). Each step processes at most
    // one page, and probes the other cursor. Failure discards partial results.
    PulseStatus Step(uint32_t limit = PULSE_ACTION_PAGE_LIMIT) noexcept {
        if (!scan_) return PULSE_ERROR_STATE;
        PulseStatus status = PULSE_ERROR_STATE;
        try {
            status = !limit || limit > PULSE_ACTION_PAGE_LIMIT ? PULSE_ERROR_ARGUMENT : scan_->Advance(limit);
        } catch (...) {}
        if (status != PULSE_OK) Cancel();
        return status;
    }

    void Cancel() noexcept { scan_.reset(); }
    bool Ready() const noexcept { return scan_ && scan_->Complete(); }
    uint32_t Scanned() const noexcept { return scan_ ? scan_->focused.next + scan_->other.next : 0; }
    uint32_t Total() const noexcept { return scan_ ? scan_->focused.total + scan_->other.total : 0; }

    // Rows and their owned strings live until cancellation, failure, selection
    // or another Begin. A row has at least one side. Same means metadata only.
    std::span<const FolderCompareRow> Rows() const noexcept {
        if (!Ready()) return {};
        return scan_->rows;
    }
    uint32_t SelectionCount() const noexcept { return Ready() ? scan_->differences : 0; }

    // One-shot REPLACE of the focused rows with differences. An empty batch
    // preserves the existing selection. An oversized batch is never split.
    PulseStatus SelectDifferences() noexcept {
        if (!Ready()) return PULSE_ERROR_STATE;
        auto scan = std::move(scan_);
        if (scan->differences > PULSE_ACTION_SELECTION_LIMIT) return PULSE_ERROR_UNAVAILABLE;
        const auto status = scan->CheckTab();
        if (status != PULSE_OK) return status;
        ActionViewPage probe;
        const auto peer = scan->Read(scan->other, probe, 1);
        if (peer != PULSE_OK) return peer;
        const auto current = scan->Read(scan->focused, probe, 1);
        if (current != PULSE_OK || scan->selection.empty()) return current;
        return scan->actions.SelectionApply(scan->focused.revision, scan->selection);
    }

private:
    // Windows ordinal, case-insensitive. A collision within either view
    // (including case-sensitive directories) makes the pairing ambiguous.
    struct Less {
        bool operator()(const std::wstring& a, const std::wstring& b) const {
            const int order = CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE);
            if (!order) throw PULSE_ERROR_STATE;
            return order == CSTR_LESS_THAN;
        }
    };

    static FolderDifference Classify(const ActionViewItem& a, const ActionViewItem& b) noexcept {
        if (a.Directory() != b.Directory() || a.Reparse() != b.Reparse()) return FolderDifference::Different;
        const auto x = a.modified_filetime, y = b.modified_filetime;
        if (x != y) {
            if (!x || !y) return FolderDifference::Different; // zero is an unknown time
            return x > y ? FolderDifference::FocusedNewer : FolderDifference::OtherNewer;
        }
        return a.size_bytes == b.size_bytes ? FolderDifference::Same : FolderDifference::Different;
    }

    struct Cursor {
        std::string directory, filter;
        uint64_t revision = 0;
        uint32_t next = 0, total = 0;
        uint32_t mode = 0, sort = 0;
        bool descending = false;
    };

    struct Scan {
        WorkspaceClient workspace;
        ActionsClient actions;
        uint32_t tab = 0, focus = 0;
        Cursor focused, other;
        std::map<std::wstring, size_t, Less> index;
        std::vector<FolderCompareRow> rows;
        std::vector<uint32_t> selection;
        uint32_t differences = 0;

        bool Complete() const noexcept { return focused.next == focused.total && other.next == other.total; }

        PulseStatus CheckTab() noexcept {
            WorkspaceTab info;
            const auto status = workspace.ReadTab(tab, info);
            if (status != PULSE_OK) return status;
            if (!info.active) return PULSE_ERROR_STATE;
            if (info.panes.size() != 2) return PULSE_ERROR_UNAVAILABLE;
            if (info.panes[0].focused == info.panes[1].focused) return PULSE_ERROR_STATE;
            for (const auto& pane : info.panes) {
                if (pane.loading) return PULSE_ERROR_STATE;
                if (!pane.loaded_directory) return PULSE_ERROR_UNAVAILABLE;
                if (pane.directory.empty()) return PULSE_ERROR_STATE;
            }
            const uint32_t current = info.panes[0].focused ? 0u : 1u;
            if (!focused.revision) {
                focus = current;
                focused.directory = std::move(info.panes[focus].directory);
                other.directory = std::move(info.panes[1 - focus].directory);
            } else if (focus != current || info.panes[focus].directory != focused.directory ||
                       info.panes[1 - focus].directory != other.directory) return PULSE_ERROR_STATE;
            return PULSE_OK;
        }

        PulseStatus Start(const Host& host) noexcept {
            const auto panes = WorkspaceClient::TryQuery(host);
            if (!panes) return PULSE_ERROR_UNAVAILABLE;
            workspace = *panes;
            auto status = actions.Attach(host);
            if (status != PULSE_OK) return status;
            const auto& api = actions.Table();
            if (api.size < sizeof(api) || api.version != PULSE_ACTIONS_VERSION_1) return PULSE_ERROR_ABI;
            PulseTabState tabs{};
            status = actions.TabQueryState(tabs);
            if (status != PULSE_OK) return status;
            if (tabs.size < sizeof(tabs) || tabs.active_index >= tabs.count) return PULSE_ERROR_STATE;
            tab = tabs.active_index;
            status = CheckTab();
            if (status != PULSE_OK) return status;
            ActionViewPage probe;
            status = Read(other, probe, 1);
            return status == PULSE_OK ? Read(focused, probe, 1) : status;
        }

        // Offset == total is a valid empty page, including for an empty view.
        PulseStatus Read(Cursor& cursor, ActionViewPage& page, uint32_t limit) noexcept {
            const auto status = &cursor == &focused
                ? actions.ViewRead(page, cursor.revision, cursor.next, limit)
                : workspace.ReadPane(tab, 1 - focus, page, cursor.revision, cursor.next, limit);
            if (status != PULSE_OK) return status;
            if (page.directory != cursor.directory) return PULSE_ERROR_STATE;
            if (cursor.revision) {
                if (page.total != cursor.total || page.filter != cursor.filter || page.view_mode != cursor.mode ||
                    page.sort_column != cursor.sort || page.descending != cursor.descending) return PULSE_ERROR_STATE;
            } else {
                if (page.total > MaxRowsPerPane) return PULSE_ERROR_UNAVAILABLE;
                cursor.total = page.total;
                cursor.mode = page.view_mode;
                cursor.sort = page.sort_column;
                cursor.descending = page.descending;
                cursor.revision = page.revision;
                cursor.filter = std::move(page.filter);
            }
            return PULSE_OK;
        }

        PulseStatus Advance(uint32_t limit) {
            auto status = CheckTab();
            if (status != PULSE_OK) return status;
            const bool current = other.next == other.total;
            auto& cursor = current ? focused : other;
            ActionViewPage page;
            status = Read(current ? other : focused, page, 1);
            if (status != PULSE_OK) return status;
            status = Read(cursor, page, limit);
            if (status != PULSE_OK) return status;
            for (auto& item : page.items) {
                status = Insert(current, cursor.next, std::move(item));
                if (status != PULSE_OK) return status;
                ++cursor.next;
            }
            return PULSE_OK;
        }

        // Index the other pane first so focused rows can be classified and
        // collected in display order as they arrive, with no final full scan.
        PulseStatus Insert(bool current, uint32_t row, ActionViewItem&& item) {
            const auto& name = item.name;
            if (name.empty() || name.size() > 4 * 255 || name == "." || name == ".." ||
                name.find_first_of("/\\\0", 0, 3) != std::string::npos) return PULSE_ERROR_STATE;
            wchar_t buffer[255];
            const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(),
                                                   static_cast<int>(name.size()), buffer, 255);
            if (!length) return PULSE_ERROR_STATE;
            const auto [it, inserted] = index.try_emplace(std::wstring(buffer, length), rows.size());
            if (inserted) rows.push_back({current ? FolderDifference::FocusedOnly : FolderDifference::OtherOnly,
                                          std::nullopt, std::nullopt});
            auto& pair = rows[it->second];
            if (!current) {
                if (!inserted) return PULSE_ERROR_STATE;
                pair.other = FolderCompareItem{row, std::move(item)};
            } else {
                if (pair.focused) return PULSE_ERROR_STATE;
                if (pair.other) pair.difference = Classify(item, pair.other->item);
                pair.focused = FolderCompareItem{row, std::move(item)};
                if (pair.difference != FolderDifference::Same) {
                    if (++differences <= PULSE_ACTION_SELECTION_LIMIT) selection.push_back(row);
                }
            }
            return PULSE_OK;
        }
    };

    std::unique_ptr<Scan> scan_;
};

} // namespace pulse::sdk
