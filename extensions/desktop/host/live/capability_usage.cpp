#include "host/live/capability_usage.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>

namespace pulse::desktop::live {

namespace {
constexpr wchar_t kConsentStore[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore";

unsigned long long ReadQword(HKEY key, const wchar_t* name) noexcept {
    unsigned long long v = 0;
    DWORD size = sizeof(v);
    if (RegGetValueW(key, nullptr, name, RRF_RT_REG_QWORD, nullptr, &v, &size) != ERROR_SUCCESS) return 0;
    return v;
}

bool KeyInUse(HKEY parent, const std::wstring& sub) noexcept {
    HKEY k = nullptr;
    if (RegOpenKeyExW(parent, sub.c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    const bool in_use = CapabilityRecordInUse(ReadQword(k, L"LastUsedTimeStart"), ReadQword(k, L"LastUsedTimeStop"));
    RegCloseKey(k);
    return in_use;
}

std::vector<std::wstring> SubkeyNames(HKEY key) {
    std::vector<std::wstring> names;
    wchar_t buf[512];
    for (DWORD i = 0;; ++i) {
        DWORD len = ARRAYSIZE(buf);
        const LSTATUS st = RegEnumKeyExW(key, i, buf, &len, nullptr, nullptr, nullptr, nullptr);
        if (st == ERROR_NO_MORE_ITEMS) break;
        if (st == ERROR_SUCCESS) names.emplace_back(buf, len);
        if (st != ERROR_SUCCESS && st != ERROR_MORE_DATA) break;
    }
    return names;
}

CapabilityUse& Entry(std::vector<CapabilityUse>& out, const std::wstring& exe, const std::wstring& pkg) {
    for (auto& u : out) {
        if (_wcsicmp(u.exe_path.c_str(), exe.c_str()) == 0 && _wcsicmp(u.package.c_str(), pkg.c_str()) == 0) return u;
    }
    out.push_back({exe, pkg, false, false});
    return out.back();
}

void ReadStore(std::vector<CapabilityUse>& out, const wchar_t* capability, bool mic) {
    HKEY store = nullptr;
    const std::wstring path = std::wstring(kConsentStore) + L"\\" + capability;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, KEY_READ, &store) != ERROR_SUCCESS) return;
    for (const auto& name : SubkeyNames(store)) {
        if (_wcsicmp(name.c_str(), L"NonPackaged") == 0) {
            HKEY np = nullptr;
            if (RegOpenKeyExW(store, name.c_str(), 0, KEY_READ, &np) != ERROR_SUCCESS) continue;
            for (const auto& app : SubkeyNames(np)) {
                if (!KeyInUse(np, app)) continue;
                std::wstring exe = app;
                std::replace(exe.begin(), exe.end(), L'#', L'\\');
                auto& e = Entry(out, exe, L"");
                (mic ? e.microphone : e.camera) = true;
            }
            RegCloseKey(np);
        } else if (KeyInUse(store, name)) {
            auto& e = Entry(out, L"", name);
            (mic ? e.microphone : e.camera) = true;
        }
    }
    RegCloseKey(store);
}
} // namespace

bool CapabilityRecordInUse(unsigned long long start, unsigned long long stop) noexcept {
    return start != 0 && stop < start;
}

std::vector<CapabilityUse> QueryCapabilityUsage() {
    std::vector<CapabilityUse> out;
    try {
        ReadStore(out, L"microphone", true);
        ReadStore(out, L"webcam", false);
    } catch (...) {
        out.clear();
    }
    return out;
}

struct CapabilityUsageMonitor::Impl {
    HWND hwnd = nullptr;
    UINT msg = 0;
    HANDLE stop_event = nullptr;
    std::thread worker;
    mutable std::mutex mtx;
    std::vector<CapabilityUse> latest;

    void Run() noexcept {
        HKEY store = nullptr;
        RegOpenKeyExW(HKEY_CURRENT_USER, kConsentStore, 0, KEY_READ | KEY_NOTIFY, &store);
        HANDLE changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        for (;;) {
            // Arm before reading so a change during the read is not lost.
            const bool armed = store && changed &&
                RegNotifyChangeKeyValue(store, TRUE, REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET, changed, TRUE) ==
                    ERROR_SUCCESS;
            std::vector<CapabilityUse> now = QueryCapabilityUsage();
            bool notify = false;
            {
                std::lock_guard<std::mutex> lk(mtx);
                if (now != latest) {
                    latest = std::move(now);
                    notify = true;
                }
            }
            if (notify && hwnd && IsWindow(hwnd)) PostMessageW(hwnd, msg, 0, 0);
            HANDLE waits[2] = {stop_event, changed};
            const DWORD r = WaitForMultipleObjects(armed ? 2 : 1, waits, FALSE, 10000);
            if (r == WAIT_OBJECT_0) break;
            if (r == WAIT_OBJECT_0 + 1) Sleep(150); // records change in bursts: read once they settle
        }
        if (changed) CloseHandle(changed);
        if (store) RegCloseKey(store);
    }
};

CapabilityUsageMonitor::CapabilityUsageMonitor() : impl_(std::make_unique<Impl>()) {}
CapabilityUsageMonitor::~CapabilityUsageMonitor() { Stop(); }

void CapabilityUsageMonitor::Start(HWND notify_hwnd, UINT notify_msg) {
    if (impl_->worker.joinable()) return;
    impl_->hwnd = notify_hwnd;
    impl_->msg = notify_msg;
    impl_->stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!impl_->stop_event) return;
    impl_->worker = std::thread([this] { impl_->Run(); });
}

void CapabilityUsageMonitor::Stop() noexcept {
    if (!impl_ || !impl_->worker.joinable()) return;
    SetEvent(impl_->stop_event);
    impl_->worker.join();
    CloseHandle(impl_->stop_event);
    impl_->stop_event = nullptr;
}

std::vector<CapabilityUse> CapabilityUsageMonitor::Snapshot() const {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    return impl_->latest;
}

} // namespace pulse::desktop::live
