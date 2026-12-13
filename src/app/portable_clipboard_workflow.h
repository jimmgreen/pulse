#pragma once
#include "tree_transfer_destination.h"
#include <atomic>
#include <memory>
#include <thread>

namespace pulse::app {

// Both confirmation dialogs and OLE providers can pump messages. Never resume
// against a newer selection, another directory, or a replaced clipboard.
struct PortableCutIntent {
    DWORD sequence;
    std::wstring folder;
    std::vector<std::wstring> ids;

    bool Matches(DWORD current, const std::wstring& source,
                 const std::vector<std::wstring>& selected) const {
        return sequence == current && folder == source && !ids.empty() && ids == selected;
    }
};

enum class ShellPasteRoute { Changed, Identified, InvalidTarget, CopyOnly };
struct ShellPasteIntent {
    DWORD sequence;
    std::wstring folder;
    TreeTransferDestinations targets;

    ShellPasteRoute Resolve(DWORD current, const std::wstring& location,
                            const TreeTransferDestinations& now, bool identified) const {
        if (!sequence || current != sequence || location != folder ||
            now.invalid != targets.invalid || now.folders != targets.folders)
            return ShellPasteRoute::Changed;
        if (identified) return ShellPasteRoute::Identified; // Normal tree validation and confirmation.
        if (targets.invalid || targets.folders.size() != 1 || targets.folders.front().empty())
            return ShellPasteRoute::InvalidTarget;
        return ShellPasteRoute::CopyOnly;
    }
};

// A foreign provider can block inside IDropTarget::Drop. Its STA has no UI
// references and holds the single process slot until it returns, even if
// the initiating window vanishes. Never retry a possibly partial transfer.
struct OpaqueClipboardCopy {
    using Paste = HRESULT (*)(const std::wstring&, uint32_t, const std::atomic_bool*);
    const std::wstring destination;
    const DWORD sequence;
    std::atomic_bool cancel{false};
    std::atomic_bool finished{false};
    HRESULT result = E_PENDING; // read on UI only after finished.load(acquire)

    OpaqueClipboardCopy(std::wstring dir, DWORD generation)
        : destination(std::move(dir)), sequence(generation) {}

    static HRESULT Start(const std::shared_ptr<OpaqueClipboardCopy>& job, Paste paste) {
        if (!job || !paste || job->destination.empty() || !job->sequence) return E_INVALIDARG;
        if (busy_.exchange(true)) return HRESULT_FROM_WIN32(ERROR_BUSY);
        try {
            std::thread([job, paste] {
                try { job->result = paste(job->destination, job->sequence, &job->cancel); }
                catch (...) { job->result = E_FAIL; }
                job->finished.store(true, std::memory_order_release);
                busy_.store(false);
            }).detach();
        } catch (...) {
            busy_.store(false);
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }
private:
    inline static std::atomic_bool busy_{false};
};
} // namespace pulse::app
