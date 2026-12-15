// attention_log.h - the Dock's 通知: who asked for the user's attention and when. Windows reports an app's
// request (FlashWindowEx: QQ, 微信 and most IM clients on a new message) to shell-hook windows; the tracker
// (shell_attention.h) only knows who is asking right now. This log keeps one row per app: the last request's
// window title, how often it asked, and whether the user has looked since. The toasts' own text is the other
// source (toast_listener.h, once the user allows notification access): it fills the row's second line with
// what the app said; an app that both flashes and shows a toast for one message counts it once. WeChat's chat
// list (chat_sources.h) is the third: one row per chat with its unread messages, and while it reads WeChat's
// own window requests make no row of their own.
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
    std::wstring detail;     // the last toast's title and body, else the last request's window title
    std::wstring exe_path;   // empty for a toast whose sender has no known program
    HWND hwnd = nullptr;     // the last window that asked
    int64_t last_unix_ms = 0;
    int count = 0;           // requests since the user last looked
    bool unread = true;
    std::wstring app_id;     // the last toast's AppUserModelID (opens a sender without a program)
    int64_t flash_unix_ms = 0;  // the last window request
    int64_t toast_unix_ms = 0;  // the last toast
    bool messages = false;      // a chat's row: `count` is its unread messages, not requests
};

// One chat as its app lists it (SyncChats).
struct ChatUnread {
    std::wstring chat;
    std::wstring summary;
    int unread = 0;
    bool alerting = true;   // false: muted (免打扰) or an official account, never a row of its own
};

struct ToastRequest {
    std::wstring app;       // the Dock's name for the sender, else the toast's
    std::wstring exe_path;  // the sender's program when known
    std::wstring app_id;
    std::wstring detail;    // ToastDetail(): the title and body on one line
};

class AttentionLog {
public:
    static constexpr size_t kMaxItems = 20;
    static constexpr int64_t kKeepReadMs = 24ll * 3600 * 1000;

    // Everyone asking right now. A window that was not asking at the last call is a new request: its app's
    // row moves to the top, unread, one more in its count. Returns true when the rows changed.
    bool Sync(const std::vector<AttentionRequest>& asking, int64_t now_unix_ms);
    // A Windows notification: its app's row moves to the top, unread, with the toast's text. A window request of
    // that app within kSameMessageMs is the same message and is not counted again (either order).
    bool AddToast(const ToastRequest& toast, int64_t now_unix_ms);
    static constexpr int64_t kSameMessageMs = 8000;
    // An app's chat list now (`chats` as it shows them; chats it does not show now are left as they are): a chat
    // with more unread messages, or a new newest message while unread, is an unread row at the top named
    // "app · chat" with the count and summary; a chat with none left is read. Returns true when the rows changed.
    bool SyncChats(const std::wstring& source, const std::wstring& app, const std::wstring& exe_path,
                   const std::vector<ChatUnread>& chats, int64_t now_unix_ms);
    // While an app's chats are read one by one, its window requests make no row (and its plain row goes).
    bool SetChatsCover(const std::wstring& exe_path, bool covered);
    static std::wstring ChatKey(const std::wstring& source, const std::wstring& chat);
    // The user is looking at that app (its window came to the front, or it was opened from the Dock).
    bool MarkRead(const std::wstring& exe_path);   // also takes a row's key
    // The row's × (or 清除 for all): it goes. A chat's row stays gone while its app still lists the same unread
    // messages; a newer message (more unread, or another newest message) brings it back.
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
    std::vector<std::wstring> covered_;   // keys of apps whose chats are rows (SetChatsCover)
    std::vector<DockNotice> items_;
    struct Dismissed {
        std::wstring key;
        int count = 0;
        std::wstring detail;
    };
    std::vector<Dismissed> dismissed_;   // chats' rows the user removed (Remove / Clear)
    void Dismiss(const DockNotice& n);
};

} // namespace pulse::desktop::live
