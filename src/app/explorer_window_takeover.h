// explorer_window_takeover.h — Experimental (B站 #1 phase 2b): File Explorer
// windows that programs open directly (explorer.exe /select,<file>, which
// bypasses the folder verbs and IShellWindows lookups) are opened in Pulse.
// A source is closed only after navigation/selection acknowledgement, another
// source identity check, and proof that the source holds no other tab.
//
// The source remains visible and usable until the acknowledged handoff is
// committed. Failed, cancelled or changed requests leave it untouched.
//
// Only windows that appear while this runs are touched; windows already open
// are left alone, as are virtual locations Pulse cannot show and any window
// opened with Shift held. Every call into Explorer runs on this object's own
// STA thread.
#pragma once
#include <windows.h>
#include <memory>
#include <string>
#include <vector>
#include "explorer_handoff.h"

namespace pulse::app {

// One atomic snapshot is shared between the UI and the Shell observer.
struct ExplorerTakeoverTargets {
    unsigned folders : 1 = false;
    unsigned this_pc : 1 = false;
    unsigned recycle_bin : 1 = false;

    bool Any() const { return folders || this_pc || recycle_bin; }
    bool Allows(const std::wstring& folder) const {
        return folder.empty() ? this_pc : folder == L"pulse:recycle" ? recycle_bin : folders;
    }
};

struct ExplorerSourceScope;
class ExplorerSubmissionPort;

struct ExplorerTakeoverRequest {
    std::wstring folder;               // file system path, empty for This PC, or pulse:recycle
    std::vector<std::wstring> names;   // items selected in the Explorer window
    std::shared_ptr<ExplorerHandoff> handoff;
    bool selection_read = false;
};

class ExplorerWindowTakeover {
public:
    // The port owns queued immutable requests; messages only wake its consumer.
    ExplorerWindowTakeover(std::shared_ptr<ExplorerSubmissionPort> port,
                           std::shared_ptr<const ExplorerSourceScope> scope,
                           ExplorerTakeoverTargets targets);
    ~ExplorerWindowTakeover();
    ExplorerWindowTakeover(const ExplorerWindowTakeover&) = delete;
    ExplorerWindowTakeover& operator=(const ExplorerWindowTakeover&) = delete;

    // Ends the thread, waiting at most `timeout_ms`.
    void Stop(DWORD timeout_ms = 2000);
    void SetTargets(ExplorerTakeoverTargets targets);

    struct Shared;

private:
    std::shared_ptr<Shared> shared_;
    HANDLE thread_ = nullptr;
};

} // namespace pulse::app
