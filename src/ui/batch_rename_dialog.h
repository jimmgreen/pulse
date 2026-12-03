// batch_rename_dialog.h — Modal 批量重命名 dialog (steps + live preview).
#pragma once
#include "../app/batch_rename.h"
#include "../app/batch_rename_plan.h"
#include "../app/batch_rename_presets.h"
#include <windows.h>
#include <d2d1.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pulse::ui {

struct BatchRenameDialogResult {
    bool accepted = false;
    app::BatchRenameRule rule;                 // legacy; unused by the step dialog
    std::vector<app::BatchRenameItem> items;   // Ok items in a chain-safe order
    bool executed = false;                     // options.execute ran them (task below)
    uint64_t task = 0;
};

// What options.poll reports about a running rename task.
struct BatchRenameProgress {
    bool finished = false;
    size_t done = 0;   // items handled so far
};

struct BatchRenameDialogOptions {
    // Host-prepared names are reviewed using the normal preview and confirmation.
    // Sources/plan are prepared off the UI thread; this mode never edits rules or presets.
    std::optional<std::vector<std::wstring>> proposed_names;
    std::vector<app::rename::Source> proposed_sources;
    std::optional<app::rename::Plan> proposed_plan;
    std::function<bool()> review_valid;
    // Internal isolated-host probe only; delivered after two actual preview frames.
    std::function<void(HWND, std::function<bool(const std::wstring&)>)> on_review_ready;

    // When set, Enter runs the renames while the dialog shows them going
    // through (progress line, a check per row) and closes when they are done.
    // Returns the task id (0: nothing started). Unset: the caller runs items.
    std::function<uint64_t(const std::vector<app::BatchRenameItem>&)> execute;
    std::function<BatchRenameProgress(uint64_t)> poll;
    // Opens with these steps instead of the usual first preset. Template
    // tokens may be the English ones.
    std::optional<app::rename::Preset> preset;
};

BatchRenameDialogResult ShowBatchRenameDialog(HWND owner,
                                              const std::vector<std::wstring>& paths,
                                              bool dark,
                                              D2D1_COLOR_F accent,
                                              const BatchRenameDialogOptions& options = {});

} // namespace pulse::ui
