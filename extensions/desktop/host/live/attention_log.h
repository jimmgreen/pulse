// attention_log.h - the Dock's 通知: who asked for the user's attention and when. Windows reports an app's
// request (FlashWindowEx: QQ, 微信 and most IM clients on a new message) to shell-hook windows; the tracker
// (shell_attention.h) only knows who is asking right now. This log keeps one row per app: the last request's
// window title, how often it asked, and whether the user has looked since. The toasts' own text is another
// source: UserNotificationListener can be read by an unpackaged process once the user allows notification
// access (only its change event needs package identity), which this log does not use yet.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace pulse::desktop::live {

struct AttentionRequest {
    HWND hwnd = nullptr;
    std::wstring exe_path;
    std::wstring app;     // the app's name (its Dock title or file description)
    std::wstring title;   // the window's title now
};

struct DockNotice {
    std::wstring key;        // lowercase exe path
    std::wstring app;
    std::wstring detail;     // the last request's window title, when it says more than the app's name
    std::wstring exe_path;
    HWND hwnd = nullptr;     // the last window that asked
    int64_t last_unix_ms = 0;
    int count = 0;           // requests since the user last looked
    bool unread = true;
};

class AttentionLog {
public:
    static constexpr size_t kMaxItems = 20;
    static constexpr int64_t kKeepReadMs = 24ll * 3600 * 1000;

    // Everyone asking right now. A window that was not asking at the last call is a new request: its app's
    // row moves to the top, unread, one more in its count. Returns true when the rows changed.
    bool Sync(const std::vector<AttentionRequest>& asking, int64_t now_unix_ms);
    // The user is looking at that app (its window came to the front, or it was opened from the Dock).
    bool MarkRead(const std::wstring& exe_path);
    bool Remove(size_t index);
    void Clear();
    // Unread first, then the most recent; read rows older than a day are dropped.
    const std::vector<DockNotice>& Items() const noexcept { return items_; }
    int Unread() const noexcept;
    bool Prune(int64_t now_unix_ms);

    static std::wstring KeyOf(const std::wstring& exe_path);

private:
    void Order();
    std::vector<HWND> asking_;
    std::vector<DockNotice> items_;
};

} // namespace pulse::desktop::live
