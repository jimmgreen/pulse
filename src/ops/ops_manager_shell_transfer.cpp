#include "ops_manager.h"
#include "elevated_transfer.h"
#include "elevated_transfer_client.h"
#include "confirmed_move_roots.h"
#include "../common/localization.h"
#include "../common/path_utils.h"
#include "../common/rename_filename.h"
#include "../common/runtime_log.h"
#include <algorithm>
#include <filesystem>

namespace pulse::ops {
namespace {

std::wstring ExplorerLeafName(const std::wstring& path) {
    std::wstring_view view = path;
    while (view.size() > 1 && (view.back() == L'\\' || view.back() == L'/')) view.remove_suffix(1);
    const size_t slash = view.find_last_of(L"\\/");
    return slash == std::wstring_view::npos ? std::wstring(view) : std::wstring(view.substr(slash + 1));
}

std::wstring NormalizeFolderForCompare(std::wstring path) {
    path = pulse::path::StripExtendedPathPrefix(std::move(path));
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
    if (path.size() == 2 && path[1] == L':') path += L'\\';
    return path;
}

std::wstring ParentFolderForCompare(const std::wstring& path) {
    std::wstring plain = pulse::path::StripExtendedPathPrefix(path);
    while (plain.size() > 3 && (plain.back() == L'\\' || plain.back() == L'/')) plain.pop_back();
    const size_t slash = plain.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    plain.resize(slash);
    if (plain.size() == 2 && plain[1] == L':') plain += L'\\';
    return plain;
}

bool PathContainsOrEquals(const std::wstring& path, const std::wstring& prefix) {
    const std::wstring plain = pulse::path::StripExtendedPathPrefix(path);
    std::wstring root = pulse::path::StripExtendedPathPrefix(prefix);
    while (root.size() > 3 && (root.back() == L'\\' || root.back() == L'/')) root.pop_back();
    if (root.empty() || plain.size() < root.size()) return false;
    if (_wcsnicmp(plain.c_str(), root.c_str(), root.size()) != 0) return false;
    return plain.size() == root.size() || root.back() == L'\\' || root.back() == L'/' ||
           plain[root.size()] == L'\\' || plain[root.size()] == L'/';
}

std::wstring FormatHresultMessage(HRESULT hr) {
    wchar_t* message = nullptr;
    std::wstring text;
    if (FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, static_cast<DWORD>(hr), 0,
            reinterpret_cast<LPWSTR>(&message), 0, nullptr) && message) {
        text = message;
        LocalFree(message);
        while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n')) text.pop_back();
    }
    if (text.empty()) text = l10n::Get(l10n::StringId::FileOperationFailed).c_str();
    return text;
}

} // namespace

void OpsManager::RunExplorerTransfer(const OpRequest& req, uint64_t task_id) {
    {
        std::scoped_lock lock(mutex_, transfer_control_mutex_);
        const auto* item = active_item_ && active_item_->seq == task_id ? &*active_item_ : nullptr;
        transfer_cancel_.store(item && item->transfer_cancelled);
        transfer_pause_.store(false);
        pending_conflict_.reset();
        resolved_conflict_token_ = 0;
        transfer_active_.store(true);
    }

    std::wstring failure;
    if (req.sources.empty() || req.dest_dir.empty()) {
        failure = l10n::Get(l10n::StringId::TheCopyOrMoveRequestIsMissingASourceOrDestination).c_str();
    } else if (!req.new_name.empty() && (req.type != OpType::Move || req.sources.size() != 1 ||
               !pulse::IsRenameFilename(req.new_name))) {
        failure = l10n::Get(l10n::StringId::TheMoveDestinationNameIsInvalid).c_str();
    } else {
        for (const auto& source : req.sources) {
            if (PathContainsOrEquals(req.dest_dir, source)) {
                failure = l10n::Get(l10n::StringId::CannotCopyOrMoveAFolderIntoItself).c_str() + source;
                break;
            }
        }
    }

    const auto fail_before_shell = [&](std::wstring error) {
        SetStatus([&](OpStatus& status) {
            status.active = false;
            status.shell_ui = false;
            status.can_pause = false;
            status.pause_requested = false;
            status.authorization = AuthorizationState::None;
            status.can_skip_authorization = false;
            status.type = req.type;
            status.task_id = task_id;
            status.eta_detail = {};
            status.phase = OpPhase::Failed;
            status.percent = -1.0f;
            status.failures.clear();
            status.failed_items = 0;
            status.locked_path.clear();
            status.lock_owners.clear();
            status.source_label = req.sources.empty() ? std::wstring() : ExplorerLeafName(req.sources.front());
            status.destination_label = ExplorerLeafName(req.dest_dir);
            if (status.destination_label.empty()) status.destination_label = req.dest_dir;
            status.destination_dir = req.dest_dir;
            status.current_item.clear();
            status.total_bytes = status.transferred_bytes = 0;
            status.total_items = req.sources.size();
            status.completed_items = 0;
            status.bytes_per_second = status.peak_bytes_per_second = 0.0;
            status.items_per_second = status.peak_items_per_second = 0.0;
            status.speed_basis = OpSpeedBasis::None;
            status.eta_seconds = 0;
            status.last_error = std::move(error);
            status.summary = status.last_error;
            ++status.completed_ops;
        });
        transfer_active_.store(false);
    };

    if (transfer_cancel_.load() || stopping_.load()) {
        fail_before_shell(l10n::Get(l10n::StringId::Canceled).c_str());
        return;
    }
    if (!failure.empty()) {
        fail_before_shell(std::move(failure));
        return;
    }

    const std::wstring normalized_dest = NormalizeFolderForCompare(req.dest_dir);
    std::vector<std::wstring> regular_sources;
    std::vector<std::wstring> self_copies;
    regular_sources.reserve(req.sources.size());
    for (const auto& source : req.sources) {
        const bool same_folder = req.new_name.empty() &&
            path::EqualInsensitive(ParentFolderForCompare(source), normalized_dest);
        if (same_folder) {
            if (req.type == OpType::Move) continue;
            self_copies.push_back(source);
        } else {
            regular_sources.push_back(source);
        }
    }

    if (regular_sources.empty() && self_copies.empty()) {
        SetStatus([&](OpStatus& status) {
            status.active = false;
            status.shell_ui = false;
            status.can_pause = false;
            status.pause_requested = false;
            status.authorization = AuthorizationState::None;
            status.can_skip_authorization = false;
            status.type = req.type;
            status.task_id = task_id;
            status.eta_detail = {};
            status.phase = OpPhase::Completed;
            status.percent = 100.0f;
            status.failures.clear();
            status.failed_items = 0;
            status.locked_path.clear();
            status.lock_owners.clear();
            status.last_error.clear();
            status.summary.clear();
            status.current_item.clear();
            status.total_bytes = status.transferred_bytes = 0;
            status.total_items = status.completed_items = 0;
            status.bytes_per_second = status.peak_bytes_per_second = 0.0;
            status.items_per_second = status.peak_items_per_second = 0.0;
            status.speed_basis = OpSpeedBasis::None;
            status.eta_seconds = 0;
            ++status.completed_ops;
        });
        transfer_active_.store(false);
        return;
    }

    if (GetFileAttributesW(req.dest_dir.c_str()) == INVALID_FILE_ATTRIBUTES &&
        !TargetNeedsElevation(req.dest_dir)) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(req.dest_dir), ec);
    }

    SetStatus([&](OpStatus& status) {
        status.active = true;
        status.shell_ui = true;
        status.can_pause = false;
        status.pause_requested = false;
        status.authorization = AuthorizationState::None;
        status.can_skip_authorization = false;
        status.type = req.type;
        status.task_id = task_id;
        status.eta_detail = {};
        status.phase = OpPhase::Running;
        status.percent = -1.0f;
        status.failures.clear();
        status.failed_items = 0;
        status.last_error.clear();
        status.locked_path.clear();
        status.lock_owners.clear();
        status.native_handoff_directory.clear();
        status.source_label = ExplorerLeafName(req.sources.front());
        status.destination_label = ExplorerLeafName(req.dest_dir);
        if (status.destination_label.empty()) status.destination_label = req.dest_dir;
        status.destination_dir = req.dest_dir;
        status.current_item.clear();
        status.total_bytes = status.transferred_bytes = 0;
        status.total_items = regular_sources.size() + self_copies.size();
        status.completed_items = 0;
        status.bytes_per_second = status.peak_bytes_per_second = 0.0;
        status.items_per_second = status.peak_items_per_second = 0.0;
        status.speed_basis = OpSpeedBasis::None;
        status.eta_seconds = 0;
        status.summary = l10n::Get(req.type == OpType::Move
            ? l10n::StringId::TrayIntentMove : l10n::StringId::TrayIntentCopy).c_str();
    });

    const auto policy = req.collision_policy == CollisionPolicy::Replace ? ShellCollisionPolicy::Replace
        : req.collision_policy == CollisionPolicy::KeepBoth ? ShellCollisionPolicy::KeepBoth
        : ShellCollisionPolicy::System;
    const auto progress_cb = [&](const std::wstring& item, float percent) {
        const std::wstring leaf = item.empty() ? std::wstring() : ExplorerLeafName(item);
        SetProgressStatus([&](OpStatus& status) {
            if (!leaf.empty()) status.current_item = leaf;
            if (percent >= 0.0f) status.percent = (std::min)(100.0f, percent);
        });
    };

    const auto started = GetTickCount64();
    ShellTransferResult pass1;
    if (!regular_sources.empty()) {
        pass1 = TransferWithShell(regular_sources, req.dest_dir, req.type == OpType::Move,
            UiWindow(), transfer_cancel_, policy, progress_cb, true,
            req.sources.size() == 1 ? req.new_name : std::wstring{});
    }
    ShellTransferResult pass2;
    if (!self_copies.empty() && !pass1.cancelled && SUCCEEDED(pass1.hr) && !transfer_cancel_.load()) {
        pass2 = TransferWithShell(self_copies, req.dest_dir, false, UiWindow(), transfer_cancel_,
            ShellCollisionPolicy::KeepBoth, progress_cb, true);
    }

    ShellTransferResult combined;
    combined.sources.reserve(pass1.sources.size() + pass2.sources.size());
    combined.destinations.reserve(pass1.destinations.size() + pass2.destinations.size());
    combined.sources.insert(combined.sources.end(), pass1.sources.begin(), pass1.sources.end());
    combined.sources.insert(combined.sources.end(), pass2.sources.begin(), pass2.sources.end());
    combined.destinations.insert(combined.destinations.end(), pass1.destinations.begin(), pass1.destinations.end());
    combined.destinations.insert(combined.destinations.end(), pass2.destinations.begin(), pass2.destinations.end());
    combined.mutated = pass1.mutated || pass2.mutated;
    combined.undo_safe = (regular_sources.empty() || pass1.undo_safe) &&
                         (self_copies.empty() || pass2.undo_safe);
    combined.ui_shown = pass1.ui_shown || pass2.ui_shown;
    combined.cancelled = pass1.cancelled || pass2.cancelled || transfer_cancel_.load();
    if (FAILED(pass1.hr)) {
        combined.hr = pass1.hr;
        combined.error = pass1.error;
    } else if (FAILED(pass2.hr)) {
        combined.hr = pass2.hr;
        combined.error = pass2.error;
    }

    diagnostics::runtime::Event("file_transfer_explorer_result", {
        {"task", task_id}, {"hresult", static_cast<uint32_t>(combined.hr)},
        {"cancelled", combined.cancelled}, {"completed", combined.sources.size()},
        {"ui_shown", combined.ui_shown}, {"elapsed_ms", GetTickCount64() - started}});

    if (!combined.sources.empty()) {
        if (req.type == OpType::Move) {
            const auto roots = ConfirmReportedMoveRoots(req.sources, combined.sources, combined.destinations);
            moved_sources_.insert(moved_sources_.end(), roots.begin(), roots.end());
        }
        OpRequest completed = req;
        completed.sources = combined.sources;
        if (!combined.undo_safe) completed.is_undo = true;
        PushUndo(completed, task_id, &combined.destinations);
    }
    if ((combined.mutated && !combined.undo_safe &&
         (combined.sources.empty() || FAILED(combined.hr) || combined.cancelled)) ||
        (combined.sources.empty() && combined.ui_shown)) {
        CompletedOperation refresh;
        refresh.task_id = task_id;
        refresh.type = req.type;
        refresh.sources = req.sources;
        refresh.refresh_directories.push_back(req.dest_dir);
        refresh.refresh_only = true;
        std::lock_guard<std::mutex> lock(mutex_);
        completions_.push_back(std::move(refresh));
    }

    std::wstring error = combined.error;
    if (FAILED(combined.hr) && !combined.cancelled && error.empty())
        error = FormatHresultMessage(combined.hr);

    SetStatus([&](OpStatus& status) {
        status.active = false;
        status.shell_ui = combined.ui_shown;
        status.authorization = AuthorizationState::None;
        status.can_skip_authorization = false;
        ++status.completed_ops;
        status.completed_items = combined.sources.size();
        status.total_items = (std::max)(status.total_items, status.completed_items);
        status.bytes_per_second = 0.0;
        status.eta_seconds = 0;
        status.native_handoff_directory.clear();
        if (combined.cancelled) {
            status.phase = OpPhase::Failed;
            status.last_error = l10n::Get(l10n::StringId::Canceled).c_str();
            status.summary = status.last_error;
        } else if (FAILED(combined.hr)) {
            status.phase = OpPhase::Failed;
            status.last_error = error;
            status.summary = l10n::Get(l10n::StringId::FileOperationFailed).c_str();
        } else {
            status.phase = OpPhase::Completed;
            status.percent = 100.0f;
            status.last_error.clear();
            status.summary = l10n::Get(l10n::StringId::FileOperationCompleted).c_str();
        }
    });
    transfer_active_.store(false);
}

void OpsManager::RunAuthorizedTransfer(const OpRequest& req, uint64_t task_id) {
    SetStatus([&](OpStatus& status) {
        status.can_pause = true;
        status.phase = OpPhase::Running;
        status.total_items = req.sources.size();
        status.summary = l10n::Get(l10n::StringId::AuthorizingFileOperations).c_str();
    });
    const auto policy = req.collision_policy == CollisionPolicy::Replace ? ShellCollisionPolicy::Replace
        : req.collision_policy == CollisionPolicy::KeepBoth ? ShellCollisionPolicy::KeepBoth
        : ShellCollisionPolicy::System;
    const auto started = GetTickCount64();
    std::wstring detailed_error;
    bool received_progress = false;
    ElevatedTransferCallbacks callbacks;
    callbacks.verify_copies = verify_copies_.load();
    callbacks.paused = [&] { return transfer_pause_.load(); };
    callbacks.authorization = [&](bool awaiting) {
        SetStatus([&](OpStatus& status) {
            status.authorization = awaiting ? AuthorizationState::Requesting : AuthorizationState::None;
            status.can_pause = !awaiting;
            if (awaiting) {
                status.percent = -1;
                status.summary = l10n::Get(l10n::StringId::RequestingAdministratorPermission).c_str();
            }
        });
    };
    callbacks.progress = [&](const OpStatus& remote) {
        received_progress = true;
        if (!remote.last_error.empty()) detailed_error = remote.last_error;
        SetStatus([&](OpStatus& status) {
            const auto completed_ops = status.completed_ops;
            auto source_label = std::move(status.source_label);
            auto destination_label = std::move(status.destination_label);
            status = remote;
            status.type = req.type;
            status.source_label = std::move(source_label);
            status.destination_label = std::move(destination_label);
            status.task_id = task_id;
            status.completed_ops = completed_ops;
            // Publish completion only after receiving the actual affected paths.
            status.active = true;
        });
    };
    callbacks.conflict = [&](const ConflictItemInfo& remote) {
        ConflictItemInfo info = remote;
        info.task_id = task_id;
        {
            std::lock_guard<std::mutex> lock(transfer_control_mutex_);
            info.token = next_conflict_token_++;
            pending_conflict_ = info;
            resolved_conflict_token_ = 0;
        }
        SetStatus([&](OpStatus& status) {
            status.phase = OpPhase::WaitingForConflict;
            status.current_item = info.source;
            status.summary = l10n::Get(l10n::StringId::WaitingForFileConflictsToBeResolved).c_str();
            status.bytes_per_second = 0;
            status.eta_seconds = 0;
        });
        std::unique_lock<std::mutex> lock(transfer_control_mutex_);
        transfer_control_cv_.wait(lock, [&] {
            return transfer_cancel_.load() || resolved_conflict_token_ == info.token;
        });
        ElevatedConflictAnswer answer;
        if (!transfer_cancel_.load()) {
            answer.choice = resolved_conflict_choice_;
            answer.apply_to_all = resolved_conflict_apply_all_;
        }
        pending_conflict_.reset();
        if (answer.choice == ConflictChoice::Cancel) transfer_cancel_.store(true);
        return answer;
    };
    auto pending = req.sources;
    ShellTransferResult result;
    size_t skipped = 0;
    while (!pending.empty() && !transfer_cancel_.load()) {
        detailed_error.clear();
        received_progress = false;
        result = TransferWithElevatedHelper(pending, req.dest_dir,
            req.type == OpType::Move, UiWindow(), transfer_cancel_, policy, callbacks, req.new_name);
        if (result.helper_unavailable && !result.cancelled && !result.mutated &&
            !transfer_cancel_.load() && !verify_copies_.load() && req.new_name.empty() &&
            !req.is_undo && !req.generated_output && !transfer_pause_.load()) {
            SetStatus([](OpStatus& status) { status.can_pause = false; });
            result = TransferWithShell(pending, req.dest_dir, req.type == OpType::Move,
                UiWindow(), transfer_cancel_, policy);
            break; // No automatic repeat after Shell execution.
        }
        if (result.cancelled) break;
        if (SUCCEEDED(result.hr) || result.mutated || transfer_cancel_.load()) break;
        // A denied UAC dialog has changed no files. Keep the task in its own
        // window; only an explicit retry can launch another authorization.
        const std::wstring reason = result.error.empty()
            ? l10n::Get(l10n::StringId::AdministratorPermissionWasNotGrantedRetryOrSkipThisItem).c_str()
            : result.error;
        SetStatus([&](OpStatus& status) { status.native_handoff_directory = req.dest_dir; });
        bool retry = false;
        while (!pending.empty() && !transfer_cancel_.load()) {
            const auto choice = WaitForAuthorization(task_id, reason, pending.front());
            if (choice == AuthorizationChoice::Retry) { retry = true; break; }
            if (choice == AuthorizationChoice::Cancel) break;
            pending.erase(pending.begin());
            ++skipped;
        }
        if (pending.empty()) result = ShellTransferResult{};
        if (!retry) break;
    }
    result.cancelled = result.cancelled || transfer_cancel_.load();
    diagnostics::runtime::Event("file_transfer_authorized_result", {
        {"task", task_id}, {"hresult", static_cast<uint32_t>(result.hr)},
        {"cancelled", result.cancelled}, {"completed", result.sources.size()},
        {"elapsed_ms", GetTickCount64() - started}});
    if (result.mutated && !result.undo_safe &&
        (result.sources.empty() || FAILED(result.hr) || result.cancelled)) {
        CompletedOperation refresh;
        refresh.task_id = task_id;
        refresh.type = req.type;
        refresh.sources = req.sources;
        refresh.refresh_directories.push_back(req.dest_dir);
        refresh.refresh_only = true;
        std::lock_guard<std::mutex> lock(mutex_);
        completions_.push_back(std::move(refresh));
    }
    // Refresh-only covers unreported mutations; it must not suppress verified
    // CompletedItem mappings needed by tags, the staging tray and clipboard.
    if (!result.sources.empty()) {
        if (req.type == OpType::Move) {
            const auto roots = ConfirmReportedMoveRoots(req.sources, result.sources, result.destinations);
            moved_sources_.insert(moved_sources_.end(), roots.begin(), roots.end());
        }
        OpRequest completed = req;
        completed.sources = result.sources;
        // Publishing a completion refreshes both panes. Unsafe Shell merges and
        // replacements must not enter our undo stack as whole-directory deletes.
        if (!result.undo_safe) completed.is_undo = true;
        PushUndo(completed, task_id, &result.destinations);
    }
    std::wstring error = result.error.empty() ? detailed_error : result.error;
    if (FAILED(result.hr) && !result.cancelled) {
        wchar_t* message = nullptr;
        if (error.empty() && FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, static_cast<DWORD>(result.hr), 0,
                reinterpret_cast<LPWSTR>(&message), 0, nullptr) && message) {
            error = message;
            LocalFree(message);
        } else if (error.empty()) error = l10n::Get(l10n::StringId::FileOperationFailed).c_str();
    }
    SetStatus([&](OpStatus& status) {
        status.active = false;
        status.authorization = AuthorizationState::None;
        status.can_skip_authorization = false;
        ++status.completed_ops;
        if (!received_progress) status.completed_items = result.sources.size();
        status.total_items = (std::max)(status.total_items, status.completed_items);
        status.bytes_per_second = 0;
        status.eta_seconds = 0;
        status.native_handoff_directory.clear();
        if (result.cancelled) {
            status.phase = OpPhase::Failed;
            status.last_error = l10n::Get(l10n::StringId::Canceled).c_str();
            status.summary = status.last_error;
        } else if (FAILED(result.hr)) {
            status.phase = OpPhase::Failed;
            status.last_error = error;
            status.native_handoff_directory = req.dest_dir;
            status.summary = l10n::Get(l10n::StringId::FileOperationFailed).c_str();
        } else {
            status.phase = OpPhase::Completed;
            status.percent = 100;
            status.last_error.clear();
            status.summary = skipped == req.sources.size()
                ? l10n::Get(l10n::StringId::SelectedItemsSkipped).c_str()
                : l10n::Get(l10n::StringId::FileOperationCompleted).c_str();
        }
    });
    transfer_active_.store(false);
}
}
