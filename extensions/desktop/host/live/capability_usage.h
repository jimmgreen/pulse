// capability_usage.h - Which apps use the microphone or the camera right now, from the privacy usage
// records Windows keeps for its own "in use" indicator:
//   HKCU\Software\Microsoft\Windows\CurrentVersion\CapabilityAccessManager\ConsentStore\{microphone,webcam}
// Desktop apps sit under NonPackaged as their exe path with '#' for '\'; packaged apps under their
// package family name. A record is in use while LastUsedTimeStart is later than LastUsedTimeStop.
// Read-only: nothing here can mute or switch off a device.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <memory>
#include <string>
#include <vector>

namespace pulse::desktop::live {

struct CapabilityUse {
    std::wstring exe_path; // desktop app: full image path
    std::wstring package;  // packaged app: package family name
    bool microphone = false;
    bool camera = false;
    bool operator==(const CapabilityUse&) const noexcept = default;
};

// In-use records for one store: `start` and `stop` are the FILETIME values (0 when missing).
bool CapabilityRecordInUse(unsigned long long start, unsigned long long stop) noexcept;

// Reads the current records (microphone and webcam merged per app).
std::vector<CapabilityUse> QueryCapabilityUsage();

// Watches the records on a worker thread (registry change notifications, plus a slow re-read in
// case one is missed) and posts `notify_msg` to `notify_hwnd` when the set of apps in use changes.
class CapabilityUsageMonitor {
public:
    CapabilityUsageMonitor();
    ~CapabilityUsageMonitor();
    CapabilityUsageMonitor(const CapabilityUsageMonitor&) = delete;
    CapabilityUsageMonitor& operator=(const CapabilityUsageMonitor&) = delete;

    void Start(HWND notify_hwnd, UINT notify_msg);
    void Stop() noexcept;
    std::vector<CapabilityUse> Snapshot() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pulse::desktop::live
