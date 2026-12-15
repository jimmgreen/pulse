// chat_sources.h - what WeChat and Feishu say, for the Dock's 通知 rows, read through UI Automation only.
//
// Neither posts Windows notifications. WeChat's main window lists its chats (mmui::ChatSessionCell): each row's
// name is "chat \n [N条] summary \n time \n 消息免打扰"; Feishu shows its own small popup (an untitled Chromium
// window at the work area's right corner) whose first text is the chat or sender and the next the message.
// ChatReader reads them on a worker thread: nothing in either app is clicked, changed or switched on. It reads
// only when something happened, never on a timer: WeChat flashed (a new message in a chat that is not muted),
// raised accessibility events of its own (its Qt objects' name/value changes, while it is not in front; UI
// Automation property events are subscribed too, though WeChat 4.x was not seen raising them), the user left or
// came back to WeChat, or a Feishu popup appeared (EVENT_OBJECT_SHOW). A burst is read once (300 ms settle, at
// most one read a second).
//
// After Atrium Desktop's native/core/shell/wechat_source.cpp and feishu_source.cpp (MIT, wynter-yaxley and
// contributors).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <cwctype>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::desktop::live {

// One WeChat chat as its list row shows it.
struct ChatRow {
    std::wstring chat;
    std::wstring summary;   // the newest message as the row shows it ("张三: 在吗")
    int unread = 0;         // "[N条]"; 0 when none
    bool muted = false;     // 消息免打扰
    bool official = false;  // 公众号 / 订阅号: WeChat itself does not alert for them
};

// What the reader found: WeChat's rows (when its list could be read) and Feishu popups since the last batch.
struct ChatPopup {
    std::wstring sender;   // the chat or sender
    std::wstring message;
};

struct ChatBatch {
    bool wechat_read = false;           // the rows below are WeChat's list now
    std::wstring wechat_exe;            // its program (the row's icon, and what opens it)
    std::vector<ChatRow> wechat_rows;
    std::wstring feishu_exe;
    std::vector<ChatPopup> feishu_popups;
};

namespace chat_detail {

inline std::wstring Trim(std::wstring_view s) {
    size_t a = 0, b = s.size();
    while (a < b && (std::iswspace(s[a]) || s[a] == 0x200B || s[a] == 0xFEFF)) ++a;
    while (b > a && (std::iswspace(s[b - 1]) || s[b - 1] == 0x200B || s[b - 1] == 0xFEFF)) --b;
    return std::wstring(s.substr(a, b - a));
}

inline bool IsDigits(std::wstring_view s) {
    if (s.empty()) return false;
    for (wchar_t c : s)
        if (c < L'0' || c > L'9') return false;
    return true;
}

// "[3条]", "[99+条]", "[3 unread]" -> 3 (99 for "99+"); anything else -> 0.
inline int UnreadTag(std::wstring_view tag) {
    std::wstring t = Trim(tag);
    for (const wchar_t* suffix : {L"条", L" unread", L" messages", L" message"}) {
        const std::wstring_view sv(suffix);
        if (t.size() > sv.size() && std::wstring_view(t).substr(t.size() - sv.size()) == sv) {
            t = Trim(std::wstring_view(t).substr(0, t.size() - sv.size()));
            if (!t.empty() && t.back() == L'+') t.pop_back();
            return IsDigits(t) && t.size() <= 6 ? std::stoi(t) : 0;
        }
    }
    return 0;
}

// A line opening with "[N条]" (perhaps after marks like "[有人@我]"): its count, the rest of the line in `rest`.
inline int UnreadPrefix(std::wstring_view line, std::wstring& rest) {
    std::wstring_view v = line;
    for (int guard = 0; guard < 4 && v.size() >= 3 && v.front() == L'['; ++guard) {
        const size_t close = v.find(L']');
        if (close == std::wstring_view::npos) return 0;
        if (const int n = UnreadTag(v.substr(1, close - 1)); n > 0) {
            rest = Trim(v.substr(close + 1));
            return n;
        }
        const std::wstring_view tail = v.substr(close + 1);
        const size_t lead = tail.find_first_not_of(L' ');
        if (lead == std::wstring_view::npos || tail[lead] != L'[') return 0;
        v = tail.substr(lead);
    }
    return 0;
}

inline bool IsMutedLine(std::wstring_view line) {
    const std::wstring t = Trim(line);
    return t == L"消息免打扰" || t == L"免打扰" || t == L"訊息免打擾" || t == L"免打擾" || t == L"Mute Notifications" ||
           t == L"Notifications Muted" || t == L"Muted";
}

// The row's time: "22:29", "上午 9:05", "昨天", "星期一", "12/7", "2026/12/7", "12月7日", "9:05 PM".
inline bool IsTimeLine(std::wstring_view line) {
    const std::wstring t = Trim(line);
    if (t.empty() || t.size() > 16) return false;
    if (t == L"昨天" || t == L"前天" || t == L"Yesterday") return true;
    if (t.size() == 3 && (t.rfind(L"星期", 0) == 0 || t.rfind(L"周", 0) == 0)) return true;
    if (t.size() == 2 && t[0] == L'周') return true;
    bool digit = false;
    for (wchar_t c : t) {
        if (c >= L'0' && c <= L'9') digit = true;
        else if (!(c == L':' || c == L'/' || c == L'-' || c == L' ' || c == L'年' || c == L'月' || c == L'日' || c == L'上' ||
                   c == L'下' || c == L'午' || c == L'晚' || c == L'早' || c == L'凌' || c == L'晨' || c == L'中' ||
                   c == L'A' || c == L'P' || c == L'M'))
            return false;
    }
    return digit;
}

inline bool IsPinLine(std::wstring_view line) {
    const std::wstring t = Trim(line);
    return t == L"已置顶" || t == L"置顶" || t == L"Pinned";
}

} // namespace chat_detail

// WeChat's rows that are no person: the official accounts' folders (公众号 / 订阅号 / 服务号) and its own service
// notices. WeChat itself does not alert for the folders, and none of them is someone writing to the user.
inline bool IsOfficialWeChatChat(std::wstring_view chat) {
    static constexpr std::wstring_view kNotPeople[] = {
        L"公众号", L"订阅号", L"订阅号消息", L"服务号", L"服务号消息", L"服务通知", L"微信支付", L"微信团队", L"微信运动",
        L"腾讯新闻", L"Official Accounts", L"Subscriptions", L"Service Accounts", L"Service Notifications",
        L"WeChat Pay", L"WeChat Team", L"WeRun"};
    for (const auto& n : kNotPeople)
        if (chat == n) return true;
    return false;
}

// A row's UI Automation name -> the chat (an empty chat when the name is not a chat row).
inline ChatRow ParseWeChatCell(std::wstring_view name) {
    using namespace chat_detail;
    std::vector<std::wstring> lines;
    for (size_t from = 0; from <= name.size();) {
        const size_t end = std::min(name.find(L'\n', from), name.size());
        std::wstring line = Trim(name.substr(from, end - from));
        if (!line.empty()) lines.push_back(std::move(line));
        from = end + 1;
    }
    ChatRow row;
    if (lines.empty()) return row;
    row.chat = lines[0];
    row.official = IsOfficialWeChatChat(row.chat);
    bool have_summary = false;
    for (size_t i = 1; i < lines.size(); ++i) {
        const std::wstring& line = lines[i];
        std::wstring rest;
        if (row.unread == 0) {
            if (const int n = UnreadPrefix(line, rest); n > 0) {
                row.unread = n;
                if (!rest.empty() && !have_summary) {
                    row.summary = rest;
                    have_summary = true;
                }
                continue;
            }
        }
        if (IsMutedLine(line)) {
            row.muted = true;
            continue;
        }
        if (IsPinLine(line)) continue;
        // The time comes after the summary; a summary that looks like a time ("12:30") is taken while none is. After
        // an unread prefix with nothing on its line, a time is the time: the message has not shown yet.
        if ((have_summary || row.unread > 0) && IsTimeLine(line)) continue;
        if (!have_summary) {
            row.summary = line;
            have_summary = true;
        }
    }
    // Only the chat and its time (no message yet): the time is no message.
    if (have_summary && IsTimeLine(row.summary) && lines.size() == 2 && row.unread == 0) row.summary.clear();
    return row;
}

// What the Dock shows for a Feishu popup's texts (the first is the chat or sender, then the message).
inline ChatPopup ParseFeishuPopup(const std::vector<std::wstring>& texts) {
    ChatPopup p;
    std::vector<std::wstring> kept;
    for (const auto& t : texts) {
        std::wstring s = chat_detail::Trim(t);
        if (s.empty() || s == L"飞书" || s == L"Feishu" || s == L"Lark" || s == L"×" || s == L"回复" || s == L"Reply" ||
            s == L"稍后处理" || s == L"标为已读" || s == L"Mark as read")
            continue;
        if (!kept.empty() && kept.back() == s) continue;
        kept.push_back(std::move(s));
    }
    if (kept.empty()) return p;
    p.sender = kept[0];
    for (size_t i = 1; i < kept.size() && i < 4; ++i) p.message += (p.message.empty() ? L"" : L" ") + kept[i];
    return p;
}

// Feishu's message popups among its windows: untitled Chromium windows of 160..520 x 40..260 DIP whose right
// edge is within 48 DIP of the work area's and whose top or bottom is within 48 DIP of the work area's.
inline bool IsFeishuPopupRect(const RECT& r, const RECT& work, float scale, bool chromium, bool titled) {
    if (!chromium || titled) return false;
    if (scale <= 0.0f) scale = 1.0f;
    const float w = static_cast<float>(r.right - r.left) / scale, h = static_cast<float>(r.bottom - r.top) / scale;
    if (w < 160.0f || w > 520.0f || h < 40.0f || h > 260.0f) return false;
    const bool right = static_cast<float>(work.right - r.right) / scale <= 48.0f && r.right <= work.right + 8;
    const bool edge = static_cast<float>(work.bottom - r.bottom) / scale <= 48.0f || static_cast<float>(r.top - work.top) / scale <= 48.0f;
    return right && edge;
}

// WeChat's own lines in a chat (someone joined, a message was taken back, a friend added…): nobody wrote them.
inline bool IsWeChatSystemTip(std::wstring_view s) {
    static constexpr std::wstring_view kTips[] = {
        L"加入了群聊", L"移出了群聊", L"退出了群聊", L"撤回了一条消息", L"修改群名为", L"成为新群主", L"你已添加了",
        L"以上是打招呼的内容", L"开启了朋友验证", L"现在可以开始聊天了", L"joined the group chat", L"recalled a message",
        L"removed from the group chat", L"You have added", L"can now chat"};
    for (const auto& t : kTips)
        if (s.find(t) != std::wstring_view::npos) return true;
    return false;
}

// Whether a chat's unread messages alert: from a person, not muted (免打扰), not an official account, and its newest
// message not one of WeChat's own lines.
inline bool ChatAlerts(const ChatRow& r) {
    return !r.muted && !r.official && !IsWeChatSystemTip(r.summary);
}

// The Dock badge: unread messages of the chats that alert and whose newest message shows (a count WeChat is still
// loading the list for is not counted yet).
inline int AlertingUnread(const std::vector<ChatRow>& rows) {
    int total = 0;
    for (const auto& r : rows)
        if (ChatAlerts(r) && r.unread > 0 && !r.summary.empty()) total += r.unread;
    return total;
}

class ChatReader {
public:
    ChatReader() = default;
    ~ChatReader() { Stop(); }
    ChatReader(const ChatReader&) = delete;
    ChatReader& operator=(const ChatReader&) = delete;

    // Posts `msg` to `notify` when a batch is ready (TakeBatch on the window's thread).
    void Start(HWND notify, UINT msg);
    void Stop() noexcept;
    // WeChat flashed (a new message): read its list now. The reader itself also watches WeChat's list (UI
    // Automation events), the foreground (leaving WeChat) and shown windows (Feishu's popups).
    void WakeWeChat() noexcept;
    ChatBatch TakeBatch();

    struct State;

private:
    std::shared_ptr<State> state_;
};

} // namespace pulse::desktop::live
