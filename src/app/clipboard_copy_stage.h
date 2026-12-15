#pragma once
#include "drop_staging.h"
#include "../common/vmware_transfer_path.h"
#include "../ops/clipboard.h"
#include "../ops/virtual_file_drop.h"
#include "../ui/drag_drop.h"
#include <ole2.h>
#include <wrl/client.h>
#include <memory>
#include <thread>
#include <functional>
#include <unordered_map>

namespace pulse::app {

// A request can be released by the UI after navigation, a clipboard change or
// a cancelled conflict prompt. Never recursively remove a stage on that thread.
struct ClipboardStageDirectory {
    std::wstring root;
    std::wstring directory;
};
struct DiscardClipboardStage {
    void operator()(ClipboardStageDirectory* stage) const noexcept {
        if (!stage) return;
        if (!stage->directory.empty() && TrySubmitThreadpoolCallback([](PTP_CALLBACK_INSTANCE, void* ptr) {
            std::unique_ptr<ClipboardStageDirectory> owned(static_cast<ClipboardStageDirectory*>(ptr));
            try { DiscardDropStageDirectory(owned->root, owned->directory); } catch (...) {}
        }, stage, nullptr)) return;
        // A failed cleanup submission is still covered by the normal stage sweep.
        delete stage;
    }
};
struct ClipboardCopyStage {
    std::unique_ptr<ClipboardStageDirectory, DiscardClipboardStage> owned;
    std::vector<std::wstring> paths;
    std::wstring failed_source;
    DWORD error = ERROR_SUCCESS;
    void Submitted() { if (owned) owned->directory.clear(); }
};

// OleGetClipboard and provider calls belong to one STA. A thread-pool worker
// may already be in the MTA; in that case only the OLE path needs a fresh STA.
template<class Action>
inline void OnClipboardSta(Action&& action) {
    auto run = [&] {
        const HRESULT hr = OleInitialize(nullptr);
        if (SUCCEEDED(hr)) {
            struct Uninit { ~Uninit() { OleUninitialize(); } } uninit;
            action();
        }
        return hr;
    };
    if (run() == RPC_E_CHANGED_MODE) {
        std::exception_ptr error;
        std::thread([&] { try { run(); } catch (...) { error = std::current_exception(); } }).join();
        if (error) std::rethrow_exception(error);
    }
}

// Called only by the captured-generation HDROP reader, off the UI thread.
// Keep physical names whenever possible. Only a complete alternate
// representation of this very copy can replace an already-vanished batch.
inline void PrepareClipboardCopy(const ops::ClipboardData& files, IDataObject* pinned,
                                 const std::function<bool()>& current, ClipboardCopyStage& out) {
    if (files.cut) return;
    std::vector<std::wstring> temporary;
    std::vector<size_t> indexes;
    for (size_t i = 0; i < files.paths.size(); ++i) if (common::IsVmwareTransferPath(files.paths[i])) {
        temporary.push_back(files.paths[i]);
        indexes.push_back(i);
    }
    if (temporary.empty()) return;
    if (!current()) { out.error = ERROR_CANCELLED; return; }
    out.owned.reset(new ClipboardStageDirectory{DropStageRoot(), {}});
    auto& stage = *out.owned;
    std::vector<std::wstring> staged;
    const auto physical = StageDropSources(temporary, TempDirectory(), stage.root, staged, stage.directory);
    if (physical.any && !physical.error) {
        out.paths = files.paths;
        for (size_t i = 0; i < indexes.size(); ++i) out.paths[indexes[i]] = std::move(staged[i]);
        if (!current()) out.error = ERROR_CANCELLED;
        return;
    }
    out.error = physical.error ? physical.error : ERROR_FILE_NOT_FOUND;
    out.failed_source = physical.source.empty() ? temporary.front() : physical.source;
    if ((out.error != ERROR_FILE_NOT_FOUND && out.error != ERROR_PATH_NOT_FOUND) ||
        temporary.size() != files.paths.size() || !current()) return;
    auto recover = [&](IDataObject* object) {
        std::vector<VirtualDropItem> items;
        if (!current() || !ui::ReadVirtualFileDrop(object, items) ||
            !ui::VirtualDropMatchesPaths(files.paths, items) || !current()) return;
        out.error = CreateDropStageDirectory(stage.root, stage.directory);
        if (out.error) return;
        std::vector<std::wstring> tops;
        if (!ops::ExtractVirtualFileDropSync(object, std::move(items), stage.directory, &tops) ||
            tops.size() != files.paths.size()) { out.error = ERROR_READ_FAULT; return; }
        if (!current()) { out.error = ERROR_CANCELLED; return; }
        // This fresh directory had no collisions; keep the HDROP source order.
        const auto leaf_key = [](const std::wstring& path) {
            return FoldVirtualPathKey(path.substr(path.find_last_of(L"\\\\/") + 1));
        };
        std::unordered_map<std::wstring, std::wstring> by_leaf;
        for (auto& top : tops) {
            auto key = leaf_key(top);
            by_leaf.emplace(std::move(key), std::move(top));
        }
        out.paths.reserve(files.paths.size());
        for (const auto& source : files.paths) {
            const auto it = by_leaf.find(leaf_key(source));
            if (it == by_leaf.end()) { out.error = ERROR_INVALID_DATA; return; }
            out.paths.push_back(std::move(it->second));
        }
        out.error = ERROR_SUCCESS;
    };
    if (pinned) {
        recover(pinned);
    } else if (IsClipboardFormatAvailable(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW)) ||
               IsClipboardFormatAvailable(RegisterClipboardFormatW(L"FileGroupDescriptor"))) {
        OnClipboardSta([&] {
            Microsoft::WRL::ComPtr<IDataObject> object;
            if (current() && SUCCEEDED(OleGetClipboard(&object)) && object) recover(object.Get());
        });
    }
}

// GetData can lease a temporary filename only until ReleaseStgMedium. Keep
// that initial medium alive across the physical stage, not just enumeration.
inline ops::ClipboardFileRead ReadClipboardCopyObject(IDataObject* source, uint32_t sequence,
        const std::function<bool()>& current, ops::ClipboardData& files, ClipboardCopyStage& out) {
    if (!current()) return ops::ClipboardFileRead::Changed;
    struct Lease { STGMEDIUM value{}; ~Lease() { if (value.tymed) ReleaseStgMedium(&value); } } lease;
    files = {};
    if (!ui::ExtractHDropPaths(source, files.paths, lease.value)) return ops::ClipboardFileRead::Missing;
    files.cut = ops::PreferredEffectIsCut(ui::PreferredDropEffect(source));
    files.sequence = sequence;
    if (!current()) return ops::ClipboardFileRead::Changed;
    PrepareClipboardCopy(files, source, current, out);
    return current() ? ops::ClipboardFileRead::Ready : ops::ClipboardFileRead::Changed;
}

inline ops::ClipboardFileRead ReadAndPrepareClipboardCopy(uint32_t expected, const std::atomic_bool& cancelled,
        ops::ClipboardData& files, ClipboardCopyStage& out) {
    const auto current = [&](uint32_t seq) { return !cancelled.load() && GetClipboardSequenceNumber() == seq; };
    // OLE clipboard owners publish this standard registered format. Native
    // Win32 producers retain their lock/retry/delayed-rendering path unchanged.
    static const UINT object_format = RegisterClipboardFormatW(L"DataObject");
    if (IsClipboardFormatAvailable(object_format)) {
        ops::ClipboardFileRead status = ops::ClipboardFileRead::Missing;
        OnClipboardSta([&] {
            if (!current(expected)) { status = ops::ClipboardFileRead::Changed; return; }
            Microsoft::WRL::ComPtr<IDataObject> source;
            if (SUCCEEDED(OleGetClipboard(&source)) && source)
                status = ReadClipboardCopyObject(source.Get(), expected, [&] { return current(expected); }, files, out);
        });
        if (status != ops::ClipboardFileRead::Missing) return status;
    }
    auto status = ops::TryReadClipboardFiles(files, expected);
    if (status == ops::ClipboardFileRead::Ready)
        PrepareClipboardCopy(files, nullptr, [&] { return current(files.sequence); }, out);
    // This worker starts only after CF_HDROP was advertised. If its file
    // list failed to render, the secondary Shell formats cannot safely be
    // treated as a fresh native paste (the original request may be a cut).
    return status == ops::ClipboardFileRead::Missing ? ops::ClipboardFileRead::Unreadable : status;
}
} // namespace pulse::app
