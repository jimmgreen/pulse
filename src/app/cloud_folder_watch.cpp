#include "cloud_folder_watch.h"
#include "../common/path_utils.h"

#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <atomic>
#include <utility>

#ifdef PULSE_STARTUP_TRACE_DIAGNOSTICS
#include "startup_trace.h"
#define PULSE_CLOUD_WATCH_MARK(label) startup_trace::Mark(label)
#else
#define PULSE_CLOUD_WATCH_MARK(label) ((void)0)
#endif

namespace pulse::app {
namespace {

constexpr wchar_t kWatchClass[] = L"PulseCloudFolderWatch";
constexpr UINT kWatchReady = WM_APP;
constexpr UINT kWatchChanged = WM_APP + 1;

struct FolderPidl {
    std::atomic<PIDLIST_ABSOLUTE> value{nullptr};
    ~FolderPidl() { CoTaskMemFree(value.load()); }
};

} // namespace

class CloudFolderWatchSet::Folder {
public:
    Folder(std::wstring path, const Enqueue& enqueue, const Changed& changed)
        : path_(std::move(path)), changed_(changed), pidl_(std::make_shared<FolderPidl>()) {
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        static const ATOM watch_class = [instance] {
            WNDCLASSW wc{};
            wc.hInstance = instance;
            wc.lpszClassName = kWatchClass;
            wc.lpfnWndProc = WindowProc;
            return RegisterClassW(&wc);
        }();
        if (!watch_class) return;
        hwnd_ = CreateWindowExW(0, kWatchClass, nullptr, 0, 0, 0, 0, 0,
                                HWND_MESSAGE, nullptr, instance, this);
        if (hwnd_) enqueue([hwnd = hwnd_, path = path_, pidl = pidl_] {
            const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            if (FAILED(co) && co != RPC_E_CHANGED_MODE) return;
            PIDLIST_ABSOLUTE folder = nullptr;
            // Pulse's filesystem paths use \\?\; the Shell parser expects a DOS or UNC name.
            const std::wstring shell_path = pulse::path::StripExtendedPathPrefix(path);
            if (SUCCEEDED(SHParseDisplayName(shell_path.c_str(), nullptr, &folder, 0, nullptr)) && folder) {
                pidl->value.store(folder);
                PostMessageW(hwnd, kWatchReady, 0, 0);
            }
            if (SUCCEEDED(co)) CoUninitialize();
        });
    }

    ~Folder() {
        if (registration_) SHChangeNotifyDeregister(registration_);
        if (hwnd_) DestroyWindow(hwnd_);
    }

private:
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto* self = reinterpret_cast<Folder*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self && message == kWatchReady && !self->registration_) {
            if (PIDLIST_ABSOLUTE pidl = self->pidl_->value.exchange(nullptr)) {
                SHChangeNotifyEntry entry{pidl, FALSE};
                constexpr LONG changes = SHCNE_UPDATEITEM | SHCNE_UPDATEDIR | SHCNE_ATTRIBUTES |
                    SHCNE_CREATE | SHCNE_DELETE | SHCNE_MKDIR | SHCNE_RMDIR | SHCNE_RENAMEITEM | SHCNE_RENAMEFOLDER;
                self->registration_ = SHChangeNotifyRegister(hwnd, SHCNRF_ShellLevel | SHCNRF_NewDelivery,
                                                             changes, kWatchChanged, 1, &entry);
                PULSE_CLOUD_WATCH_MARK(self->registration_ ? "cloud_shell_watch_registered" : "cloud_shell_watch_failed");
                CoTaskMemFree(pidl);
            }
            return 0;
        }
        if (self && message == kWatchChanged) {
            PIDLIST_ABSOLUTE* items = nullptr;
            LONG event = 0;
            if (HANDLE lock = SHChangeNotification_Lock(reinterpret_cast<HANDLE>(wparam),
                static_cast<DWORD>(lparam), &items, &event)) {
                SHChangeNotification_Unlock(lock);
                PULSE_CLOUD_WATCH_MARK("cloud_shell_watch_changed");
                self->changed_(self->path_);
            }
            return 0;
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }

    std::wstring path_;
    Changed changed_;
    std::shared_ptr<FolderPidl> pidl_;
    HWND hwnd_ = nullptr;
    ULONG registration_ = 0;
};

CloudFolderWatchSet::CloudFolderWatchSet() = default;
CloudFolderWatchSet::~CloudFolderWatchSet() = default;

void CloudFolderWatchSet::Sync(const std::vector<std::wstring>& folders, const Enqueue& enqueue,
                               const Changed& changed) {
    std::erase_if(folders_, [&](const auto& entry) {
        return std::find(folders.begin(), folders.end(), entry.first) == folders.end();
    });
    for (const auto& path : folders) {
        if (!folders_.contains(path)) folders_.emplace(path, std::make_unique<Folder>(path, enqueue, changed));
    }
}

} // namespace pulse::app
