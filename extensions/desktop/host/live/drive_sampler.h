#pragma once

#include "host/desktop_mount.h"
#include "host/live/widget_data.h"

#include <atomic>
#include <utility>
#include <vector>

namespace pulse::desktop::live {

// A single outstanding sample per desktop, including the time waiting for its UI message.
// The message carries no pointer, so a destroyed surface cannot leak a result.
class DriveSampler {
public:
    using Drives = std::vector<mount::DriveSpaceStats>;

    DriveSampler() = default;
    DriveSampler(const DriveSampler&) = delete;
    DriveSampler& operator=(const DriveSampler&) = delete;
    ~DriveSampler() {
        if (work_) {
            WaitForThreadpoolWorkCallbacks(work_, TRUE);
            CloseThreadpoolWork(work_);
        }
    }

    bool Request(HWND target, UINT message, bool all_fixed) {
        if (!target || state_.load() != State::Idle) return false;
        if (!work_) work_ = CreateThreadpoolWork(Run, this, nullptr);
        if (!work_) return false;
        target_ = target;
        message_ = message;
        all_fixed_ = all_fixed;
        state_.store(State::Running);
        SubmitThreadpoolWork(work_);
        return true;
    }

    Drives Take() {
        if (state_.load() != State::Ready) return {};
        auto drives = std::move(drives_);
        state_.store(State::Idle);
        return drives;
    }

    static const std::wstring& SystemRoot() {
        static const std::wstring root = QuerySystemDriveRoot();
        return root;
    }

private:
    static Drives Read(bool all_fixed) {
        const auto& system = SystemRoot();
        if (!all_fixed) return {mount::QueryDriveSpaceStats(system)};
        const DWORD mask = GetLogicalDrives();
        Drives result;
        for (int i = 0; i < 26; ++i) {
            if (!(mask & (1u << i))) continue;
            const wchar_t root[]{static_cast<wchar_t>(L'A' + i), L':', L'\\', 0};
            if (system == root || GetDriveTypeW(root) == DRIVE_FIXED)
                result.push_back(mount::QueryDriveSpaceStats(root));
        }
        return result;
    }

    static void CALLBACK Run(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) {
        auto& self = *static_cast<DriveSampler*>(context);
        const HWND target = self.target_;
        const UINT message = self.message_;
        try {
            self.drives_ = Read(self.all_fixed_);
            self.state_.store(State::Ready);
            if (PostMessageW(target, message, 0, 0)) return;
        } catch (...) {
            // Leave the previous readings visible and retry on the next heartbeat.
        }
        self.state_.store(State::Idle);
    }

    enum class State { Idle, Running, Ready };
    std::atomic<State> state_{State::Idle};
    PTP_WORK work_ = nullptr;
    HWND target_ = nullptr;
    UINT message_ = 0;
    bool all_fixed_ = false;
    Drives drives_;
};

} // namespace pulse::desktop::live
