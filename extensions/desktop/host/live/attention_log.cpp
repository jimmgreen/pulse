// attention_log.cpp - see attention_log.h.
#include "host/live/attention_log.h"

#include <algorithm>
#include <cwctype>

namespace pulse::desktop::live {

std::wstring AttentionLog::KeyOf(const std::wstring& exe_path) {
    std::wstring k = exe_path;
    for (auto& c : k) c = static_cast<wchar_t>(std::towlower(c));
    return k;
}

void AttentionLog::Order() {
    std::stable_sort(items_.begin(), items_.end(), [](const DockNotice& a, const DockNotice& b) {
        if (a.unread != b.unread) return a.unread;
        return a.last_unix_ms > b.last_unix_ms;
    });
    if (items_.size() > kMaxItems) items_.resize(kMaxItems);
}

bool AttentionLog::Sync(const std::vector<AttentionRequest>& asking, int64_t now_unix_ms) {
    bool changed = false;
    std::vector<HWND> now;
    for (const auto& r : asking) {
        if (!r.hwnd) continue;
        now.push_back(r.hwnd);
        if (std::find(asking_.begin(), asking_.end(), r.hwnd) != asking_.end()) continue;
        const std::wstring key = KeyOf(r.exe_path.empty() ? r.app : r.exe_path);
        if (key.empty() || std::find(covered_.begin(), covered_.end(), key) != covered_.end()) continue;
        auto it = std::find_if(items_.begin(), items_.end(), [&](const DockNotice& n) { return n.key == key; });
        if (it == items_.end()) {
            items_.push_back({});
            it = items_.end() - 1;
            it->key = key;
            it->count = 0;
        }
        if (!it->unread) it->count = 0;   // a new round after the user looked
        // The toast of this very message came first: the request adds the window, not another count.
        const bool same_message = it->unread && it->toast_unix_ms > it->flash_unix_ms &&
                                  now_unix_ms - it->toast_unix_ms < kSameMessageMs;
        it->unread = true;
        if (!same_message) ++it->count;
        it->app = r.app.empty() ? it->app : r.app;
        it->exe_path = r.exe_path;
        it->hwnd = r.hwnd;
        it->last_unix_ms = now_unix_ms;
        it->flash_unix_ms = now_unix_ms;
        const bool says_more = !r.title.empty() && r.title != it->app;
        if (!same_message) it->detail = says_more ? r.title : std::wstring{};   // else the toast's text stays
        changed = true;
    }
    asking_ = std::move(now);
    if (changed) Order();
    return changed;
}

bool AttentionLog::AddToast(const ToastRequest& toast, int64_t now_unix_ms) {
    const std::wstring key = KeyOf(!toast.exe_path.empty() ? toast.exe_path
                                                           : L"aumid:" + (toast.app_id.empty() ? toast.app : toast.app_id));
    if (key == L"aumid:" || toast.detail.empty()) return false;
    auto it = std::find_if(items_.begin(), items_.end(), [&](const DockNotice& n) { return n.key == key; });
    if (it == items_.end()) {
        items_.push_back({});
        it = items_.end() - 1;
        it->key = key;
        it->count = 0;
    }
    if (!it->unread) it->count = 0;
    // The window of this very message asked first: the toast only brings its text.
    const bool same_message = it->unread && it->flash_unix_ms > it->toast_unix_ms &&
                              now_unix_ms - it->flash_unix_ms < kSameMessageMs;
    it->unread = true;
    if (!same_message) ++it->count;
    if (!toast.app.empty()) it->app = toast.app;
    if (!toast.exe_path.empty()) it->exe_path = toast.exe_path;
    if (!toast.app_id.empty()) it->app_id = toast.app_id;
    it->detail = toast.detail;
    it->last_unix_ms = now_unix_ms;
    it->toast_unix_ms = now_unix_ms;
    Order();
    return true;
}

std::wstring AttentionLog::ChatKey(const std::wstring& source, const std::wstring& chat) {
    return L"chat:" + KeyOf(source) + L":" + chat;   // the chat's name as the app shows it (case kept)
}

bool AttentionLog::SyncChats(const std::wstring& source, const std::wstring& app, const std::wstring& exe_path,
                             const std::vector<ChatUnread>& chats, int64_t now_unix_ms) {
    bool changed = false, moved = false;
    for (const auto& c : chats) {
        if (c.chat.empty()) continue;
        const std::wstring key = ChatKey(source, c.chat);
        auto it = std::find_if(items_.begin(), items_.end(), [&](const DockNotice& n) { return n.key == key; });
        const auto gone = std::find_if(dismissed_.begin(), dismissed_.end(), [&](const Dismissed& d) { return d.key == key; });
        if (!c.alerting || c.unread <= 0) {
            if (gone != dismissed_.end()) dismissed_.erase(gone);   // read: the next message is news again
            if (it != items_.end() && it->unread) {   // read in the app (or on the phone), or muted since
                it->unread = false;
                it->count = 0;
                changed = moved = true;
            }
            continue;
        }
        // Removed by the user: gone until a newer message.
        if (gone != dismissed_.end()) {
            if (c.unread <= gone->count && (c.summary.empty() || c.summary == gone->detail)) continue;
            dismissed_.erase(gone);
        }
        // No newest message yet (WeChat still loading its list after it started or signed in): "N条新消息" alone is
        // no notification. An unread row only follows its count; a row is made once the message shows.
        if (c.summary.empty()) {
            if (it != items_.end() && it->unread && it->count != c.unread && it->messages) {
                it->count = c.unread;
                changed = true;
            }
            continue;
        }
        if (it == items_.end()) {
            items_.push_back({});
            it = items_.end() - 1;
            it->key = key;
            it->unread = false;
        }
        const bool news = !it->unread || c.unread > it->count || (c.summary != it->detail && !c.summary.empty());
        if (!news && c.unread == it->count) continue;
        it->app = app.empty() ? c.chat : app + L" · " + c.chat;
        it->exe_path = exe_path;
        it->messages = true;
        it->count = c.unread;
        if (!c.summary.empty()) it->detail = c.summary;
        if (news) {
            it->unread = true;
            it->last_unix_ms = now_unix_ms;
            moved = true;
        }
        changed = true;
    }
    if (moved) Order();
    return changed;
}

bool AttentionLog::SetChatsCover(const std::wstring& exe_path, bool covered) {
    const std::wstring key = KeyOf(exe_path);
    if (key.empty()) return false;
    const auto at = std::find(covered_.begin(), covered_.end(), key);
    if (!covered) {
        if (at != covered_.end()) covered_.erase(at);
        return false;
    }
    if (at == covered_.end()) covered_.push_back(key);
    const size_t before = items_.size();
    std::erase_if(items_, [&](const DockNotice& n) { return n.key == key; });   // its plain "asked N times" row
    return items_.size() != before;
}

bool AttentionLog::MarkRead(const std::wstring& exe_path) {
    const std::wstring key = KeyOf(exe_path);
    bool changed = false;
    for (auto& n : items_) {
        if (n.key == key && n.unread) {
            n.unread = false;
            changed = true;
        }
    }
    if (changed) Order();
    return changed;
}

void AttentionLog::Dismiss(const DockNotice& n) {
    if (!n.messages || !n.unread || n.count <= 0) return;   // only a chat's unread messages come back by themselves
    std::erase_if(dismissed_, [&](const Dismissed& d) { return d.key == n.key; });
    if (dismissed_.size() >= 64) dismissed_.erase(dismissed_.begin());
    dismissed_.push_back({n.key, n.count, n.detail});
}

bool AttentionLog::Remove(size_t index) {
    if (index >= items_.size()) return false;
    Dismiss(items_[index]);
    items_.erase(items_.begin() + static_cast<std::ptrdiff_t>(index));
    return true;
}

void AttentionLog::Clear() {
    for (const auto& n : items_) Dismiss(n);
    items_.clear();
}

int AttentionLog::Unread() const noexcept {
    return static_cast<int>(std::count_if(items_.begin(), items_.end(), [](const DockNotice& n) { return n.unread; }));
}

bool AttentionLog::Prune(int64_t now_unix_ms) {
    const size_t before = items_.size();
    items_.erase(std::remove_if(items_.begin(), items_.end(),
                                [&](const DockNotice& n) { return !n.unread && now_unix_ms - n.last_unix_ms > kKeepReadMs; }),
                 items_.end());
    return items_.size() != before;
}

} // namespace pulse::desktop::live
