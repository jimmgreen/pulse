#include "companion_bar.h"
#include "companion_appearance.h"
#include "dialog_classifier.h"
#include "../common/dialog_bridge_state.h"

#include <windows.h>
#include <mutex>
#include <thread>
#include <shlobj.h>
#include <string>
#include <vector>

namespace {

namespace overlay = pulse::dialog_overlay;
namespace state_ns = pulse::dialog_bridge_state;

overlay::CompanionBar g_bar;
state_ns::StateReader g_state_reader;
state_ns::ActiveDialogLedger g_ledger;
HWINEVENTHOOK g_show_hook = nullptr;
HWINEVENTHOOK g_move_hook = nullptr;

std::wstring KnownFolderPath(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &raw)) || !raw) return {};
    std::wstring out(raw);
    CoTaskMemFree(raw);
    return out;
}

constexpr UINT kAppearanceChanged = WM_APP + 104;
class AppearanceWatch {
    HANDLE stop_ = nullptr;
    std::thread worker_;
    std::mutex lock_;
    overlay::CompanionAppearance prefs_;
public:
    void Start(DWORD ui_thread) {
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stop_) return;
        worker_ = std::thread([this,ui_thread] {
            try {
                const auto local = KnownFolderPath(FOLDERID_LocalAppData);
                if (local.empty()) return;
                const auto dir = local + L"\\Pulse", file = dir + L"\\app.json";
                FILETIME last{};
                DWORD last_size = 0;
                bool loaded = false;
                while (WaitForSingleObject(stop_, 0) == WAIT_TIMEOUT) {
                    HANDLE change = FindFirstChangeNotificationW(dir.c_str(), FALSE,
                        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE);
                    bool retry = false;
                    do {
                        overlay::CompanionAppearance prefs;
                        WIN32_FILE_ATTRIBUTE_DATA stamp{};
                        const bool exists = GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &stamp) != FALSE;
                        const DWORD err = exists ? ERROR_SUCCESS : GetLastError();
                        const bool removed = loaded && (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND);
                        // Pulse logs share the directory. Never reparse app.json just because a log changed.
                        const bool changed = exists && (!loaded || CompareFileTime(&stamp.ftLastWriteTime, &last) ||
                            stamp.nFileSizeLow != last_size);
                        if (removed || (changed && overlay::ReadCompanionAppearance(file, prefs))) {
                            loaded = exists;
                            last = stamp.ftLastWriteTime;
                            last_size = stamp.nFileSizeLow;
                            std::lock_guard guard(lock_);
                            if (prefs != prefs_) {
                                prefs_ = prefs;
                                PostThreadMessageW(ui_thread, kAppearanceChanged, 0, 0);
                            }
                        }
                        if (change == INVALID_HANDLE_VALUE) {
                            WaitForSingleObject(stop_, 3000);
                            break;
                        }
                        const HANDLE handles[]{stop_, change};
                        if (WaitForMultipleObjects(2, handles, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) break;
                        retry = FindNextChangeNotification(change) != FALSE && WaitForSingleObject(stop_, 180) == WAIT_TIMEOUT;
                    } while (retry);
                    if (change != INVALID_HANDLE_VALUE) FindCloseChangeNotification(change);
                }
            } catch (...) { /* Keep the native bar if reading preferences failed. */ }
        });
    }
    overlay::CompanionAppearance Current() { std::lock_guard guard(lock_); return prefs_; }
    ~AppearanceWatch() {
        if (stop_) SetEvent(stop_);
        if (worker_.joinable()) worker_.join();
        if (stop_) CloseHandle(stop_);
    }
};

std::vector<overlay::QuickJumpEntry> DefaultQuickJumps() {
    std::vector<overlay::QuickJumpEntry> list;
    auto add = [&](const wchar_t* label, REFKNOWNFOLDERID id) {
        auto p = KnownFolderPath(id);
        if (!p.empty()) list.push_back({label, std::move(p)});
    };
    add(L"Desktop", FOLDERID_Desktop);
    add(L"Downloads", FOLDERID_Downloads);
    add(L"Documents", FOLDERID_Documents);
    return list;
}

bool OverlayEnabledInState(bool& mode_b_out) noexcept {
    mode_b_out = false;
    state_ns::StateSnapshot snap;
    if (!g_state_reader.IsOpen()) {
        g_state_reader.Open();
    }
    if (!g_state_reader.Read(snap)) {
        // When Broker state page is absent (e.g., standalone run), default to Mode A enabled.
        return true;
    }
    mode_b_out = (snap.flags & state_ns::kFlagOverlayModeB) != 0;
    return (snap.flags & state_ns::kFlagOverlayEnabled) != 0;
}

void CALLBACK OnWinEvent(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG id_object, LONG id_child,
                         DWORD, DWORD) {
    if (id_object != OBJID_WINDOW || id_child != CHILDID_SELF || !hwnd) return;

    if (event == EVENT_OBJECT_HIDE || event == EVENT_OBJECT_DESTROY) {
        if (hwnd == g_bar.TargetHwnd()) {
            g_bar.Detach();
        }
        return;
    }
    if (event == EVENT_OBJECT_LOCATIONCHANGE) {
        if (hwnd == g_bar.TargetHwnd()) {
            g_bar.UpdatePosition();
        }
        return;
    }
    if (event != EVENT_OBJECT_SHOW) return;

    bool mode_b_enabled = false;
    if (!OverlayEnabledInState(mode_b_enabled)) return;

    const auto info = overlay::ClassifyNativeDialog(hwnd, &g_ledger);
    if (info.kind == overlay::NativeDialogKind::NotAFileDialog ||
        info.kind == overlay::NativeDialogKind::AlreadyTakenOverByPulse) {
        return;
    }

    // Default Mode A: non-focus companion jump bar docked above the native dialog.
    g_bar.AttachTo(info, DefaultQuickJumps());
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, LPWSTR, int) {
    // Prevent duplicate overlay instances per user session.
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\PulseDialogOverlaySingleton");
    if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mutex) CloseHandle(mutex);
        return 0;
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    g_state_reader.Open();
    g_ledger.OpenOrCreate();

    if (!g_bar.Create(instance)) {
        CoUninitialize();
        CloseHandle(mutex);
        return 1;
    }

    MSG msg{};
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);
    AppearanceWatch appearance;
    appearance.Start(GetCurrentThreadId());
    g_show_hook = SetWinEventHook(
        EVENT_OBJECT_DESTROY, EVENT_OBJECT_HIDE, nullptr, &OnWinEvent,
        0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    g_move_hook = SetWinEventHook(
        EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, nullptr, &OnWinEvent,
        0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!msg.hwnd && msg.message == kAppearanceChanged) {
            g_bar.SetAppearance(appearance.Current());
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_move_hook) UnhookWinEvent(g_move_hook);
    if (g_show_hook) UnhookWinEvent(g_show_hook);
    g_bar.Destroy();
    g_ledger.Close();
    g_state_reader.Close();
    CoUninitialize();
    CloseHandle(mutex);
    return 0;
}
