#pragma once
#include "../../app/extensions/native/actions_adapter.h"
#include <pulse/context.h>
#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <optional>
#include <set>

namespace pulse::bench {

struct SelectionItem {
    std::string path;
    std::string name;
    uint32_t flags = 0;
};

// The harness has no window or renderer. Provide one fixed, name-ordered
// listing, only on a V2 read with an explicit --directory. Never enumerate
// the working directory or the inferred parent of a --selection argument.
class HarnessActionView {
    struct Row {
        SelectionItem entry;
        PulseActionViewItem data{};
        bool selected = false;
    };
    std::vector<Row> rows_;
    bool loaded_ = false;
    bool valid_ = false;
    uint32_t reads_ = 0, edits_ = 0;
    std::optional<uint32_t> revealed_;

    static uint64_t Ticks(FILETIME t) noexcept {
        return (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
    }

    bool Load(const std::filesystem::path& directory, const std::vector<SelectionItem>& selected) {
        if (directory.empty()) return false;
        std::set<std::string> selected_paths;
        for (const auto& item : selected) selected_paths.insert(item.path);
        std::vector<Row> rows;
        for (const auto& entry : std::filesystem::directory_iterator(directory)) {
            WIN32_FILE_ATTRIBUTE_DATA attrs{};
            if (!GetFileAttributesExW(entry.path().c_str(), GetFileExInfoStandard, &attrs)) return false;
            if (attrs.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) continue;
            if (rows.size() == 8192) return false;
            auto& row = rows.emplace_back();
            row.entry.path = json::Utf8(entry.path().wstring());
            row.entry.name = json::Utf8(entry.path().filename().wstring());
            if (row.entry.path.empty() || row.entry.name.empty()) return false;
            row.selected = selected_paths.erase(row.entry.path) != 0;
            row.data.attributes = attrs.dwFileAttributes;
            if (attrs.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                row.entry.flags = PULSE_CONTEXT_ENTRY_DIRECTORY;
                row.data.flags |= PULSE_ACTION_ITEM_DIRECTORY;
            }
            if (attrs.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
                row.data.flags |= PULSE_ACTION_ITEM_REPARSE;
            row.data.size_bytes = (static_cast<uint64_t>(attrs.nFileSizeHigh) << 32) | attrs.nFileSizeLow;
            row.data.modified_filetime = Ticks(attrs.ftLastWriteTime);
            row.data.created_filetime = Ticks(attrs.ftCreationTime);
            row.data.accessed_filetime = Ticks(attrs.ftLastAccessTime);
        }
        if (!selected_paths.empty()) return false;
        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.entry.name < b.entry.name; });
        rows_ = std::move(rows);
        loaded_ = true;
        return true;
    }

public:
    bool Loaded() const noexcept { return loaded_; }
    uint32_t Count() const noexcept { return static_cast<uint32_t>(rows_.size()); }

    PulseStatus Read(const std::filesystem::path& directory, const std::vector<SelectionItem>& selected,
                     bool begin, uint32_t offset, uint32_t limit, uint32_t mode,
                     extensions::native::ActionViewResult& result) {
        if (!begin && !valid_) return PULSE_ERROR_STATE;
        if (!loaded_ && !Load(directory, selected)) return PULSE_ERROR_UNAVAILABLE;
        if (offset > rows_.size()) return PULSE_ERROR_ARGUMENT;
        result.directory = json::Utf8(directory.wstring());
        result.page.view_mode = mode;
        result.page.sort_column = PULSE_ACTION_SORT_NAME;
        result.page.total = static_cast<uint32_t>(rows_.size());
        const auto end = (std::min)(result.page.total, offset + limit);
        for (uint32_t i = offset; i < end; ++i) {
            result.names.push_back(rows_[i].entry.name);
            auto& item = result.items.emplace_back(rows_[i].data);
            if (rows_[i].selected) item.flags |= PULSE_ACTION_ITEM_SELECTED;
            if (!selected.empty() && selected.front().path == rows_[i].entry.path)
                item.flags |= PULSE_ACTION_ITEM_FOCUSED;
        }
        ++reads_;
        valid_ = true;
        return PULSE_OK;
    }

    PulseStatus Reveal(uint32_t row) {
        if (!valid_) return PULSE_ERROR_STATE;
        if (row >= rows_.size()) return PULSE_ERROR_ARGUMENT;
        revealed_ = row;
        return PULSE_OK;
    }

    PulseStatus Apply(uint32_t mode, std::span<const uint32_t> batch, std::vector<SelectionItem>& selected,
                      bool legacy = false) {
        if (!legacy && !valid_) return PULSE_ERROR_STATE;
        std::vector<bool> marks(rows_.size());
        if (mode != PULSE_ACTION_SELECT_REPLACE)
            for (size_t i = 0; i < rows_.size(); ++i) marks[i] = rows_[i].selected;
        for (const auto index : batch) {
            if (index >= rows_.size()) return PULSE_ERROR_ARGUMENT;
            marks[index] = mode == PULSE_ACTION_SELECT_TOGGLE ? !marks[index] : mode != PULSE_ACTION_SELECT_REMOVE;
        }
        std::vector<SelectionItem> next;
        for (size_t i = 0; i < rows_.size(); ++i)
            if (marks[i]) next.push_back(rows_[i].entry);
        for (size_t i = 0; i < rows_.size(); ++i) rows_[i].selected = marks[i];
        selected = std::move(next);
        valid_ = false;
        ++edits_;
        return PULSE_OK;
    }

    void Report(json::Value& report) const {
        if (!reads_) return;
        auto view = json::Value::Object(), selected = json::Value::Array();
        for (size_t i = 0; i < rows_.size(); ++i)
            if (rows_[i].selected) selected.push(static_cast<uint64_t>(i));
        view.set("total", static_cast<uint64_t>(rows_.size()));
        view.set("pagesRead", static_cast<uint64_t>(reads_));
        view.set("selectionUpdates", static_cast<uint64_t>(edits_));
        view.set("selectedRows", std::move(selected));
        if (revealed_) view.set("lastRevealedRow", static_cast<uint64_t>(*revealed_));
        report.set("actionView", std::move(view));
    }
};
} // namespace pulse::bench
