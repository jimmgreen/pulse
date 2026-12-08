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
        if (key.empty()) continue;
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

bool AttentionLog::Remove(size_t index) {
    if (index >= items_.size()) return false;
    items_.erase(items_.begin() + static_cast<std::ptrdiff_t>(index));
    return true;
}

void AttentionLog::Clear() {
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
