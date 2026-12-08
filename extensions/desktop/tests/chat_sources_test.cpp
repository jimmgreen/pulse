// chat_sources_test.cpp - WeChat's chat rows and Feishu's popups as the Dock's 通知 rows: reading a row's UI
// Automation name (taken from WeChat 4.x on a real machine), which popups are Feishu's messages, and how the chats
// become rows (one per chat with its unread messages; muted chats and official accounts never alert).
#include "host/live/attention_log.h"
#include "host/live/chat_sources.h"

#include <cstdio>

using namespace pulse::desktop::live;

namespace {
int g_total = 0, g_failed = 0;
void Check(bool ok, const char* name) {
    ++g_total;
    if (!ok) ++g_failed;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
}
ChatUnread U(const ChatRow& r) { return {r.chat, r.summary, r.unread, !r.muted && !r.official}; }
} // namespace

int main() {
    // Names as WeChat 4.x gives them (lines joined by '\n').
    {
        const ChatRow r = ParseWeChatCell(L"FluentUI讨论群2\n[6条] codex接码: 可以\n22:29\n消息免打扰\n");
        Check(r.chat == L"FluentUI讨论群2" && r.unread == 6 && r.summary == L"codex接码: 可以" && r.muted,
              "a muted group with its count, newest message and time");
    }
    {
        const ChatRow r = ParseWeChatCell(L"服务号\n[1条] \n武汉公安: 净网专项行动｜公安部网安局公布典型案例\n22:28\n");
        Check(r.chat == L"服务号" && r.unread == 1 && r.summary == L"武汉公安: 净网专项行动｜公安部网安局公布典型案例" && !r.muted &&
                  !r.official,
              "a count on a line of its own takes the next line as the message");
    }
    {
        const ChatRow r = ParseWeChatCell(L"公众号\n[3条] 上海发布: 上海市委主要负责同志职务调整\n20:34\n");
        Check(r.official && r.unread == 3, "the official accounts' row is known as such");
    }
    {
        const ChatRow r = ParseWeChatCell(L"韩飞翔\n[图片] \n19:16\n");
        Check(r.chat == L"韩飞翔" && r.unread == 0 && r.summary == L"[图片]" && !r.muted, "a read chat whose last message was a picture");
    }
    {
        const ChatRow r = ParseWeChatCell(L"CYing\n[OK]\n02:27\n");
        Check(r.unread == 0 && r.summary == L"[OK]", "an emoji in brackets is a message, not a count");
    }
    {
        const ChatRow r = ParseWeChatCell(L"项目群\n[有人@我] [12条] 李四: @我 明早开会\n昨天\n已置顶\n");
        Check(r.unread == 12 && r.summary == L"李四: @我 明早开会" && !r.muted, "an @ mark before the count; a pinned chat");
    }
    {
        const ChatRow r = ParseWeChatCell(L"大群\n[99+条] 王五: 收到\n星期一\n消息免打扰\n");
        Check(r.unread == 99 && r.muted, "99+ reads as 99");
    }
    {
        const ChatRow r = ParseWeChatCell(L"张三\n12:30\n12:31\n");
        Check(r.summary == L"12:30", "a message that looks like a time is still the message");
    }
    {
        const ChatRow r = ParseWeChatCell(L"泛泰结构\n闫肃: 好的 免打扰 了\n01:53\n");
        Check(!r.muted && r.summary == L"闫肃: 好的 免打扰 了", "免打扰 inside a message does not mute the chat");
    }
    Check(ParseWeChatCell(L"新朋友\n22:29\n").summary.empty(), "a chat with only its time has no message");
    Check(ParseWeChatCell(L"").chat.empty() && ParseWeChatCell(L"\n \n").chat.empty(), "an empty name is no chat");
    Check(AlertingUnread({ParseWeChatCell(L"a\n[6条] x\n22:29\n消息免打扰"), ParseWeChatCell(L"b\n[2条] y\n22:28"),
                          ParseWeChatCell(L"公众号\n[3条] z\n20:34"), ParseWeChatCell(L"c\n[1条] \nw\n22:28")}) == 3,
          "the Dock badge counts chats that are neither muted nor official accounts");

    // Feishu popups.
    {
        const ChatPopup p = ParseFeishuPopup({L"飞书", L"产品讨论群", L"张三：", L"今天下午发版", L"回复"});
        Check(p.sender == L"产品讨论群" && p.message == L"张三： 今天下午发版", "a popup's chat and message (buttons left out)");
    }
    Check(ParseFeishuPopup({L"飞书", L"×"}).sender.empty() && ParseFeishuPopup({}).sender.empty(), "a popup without text is none");
    {
        const RECT work{0, 0, 3840, 2088};
        Check(IsFeishuPopupRect(RECT{3040, 1560, 3800, 2068}, work, 2.0f, true, false), "a 380x254 DIP popup at the bottom right corner");
        Check(IsFeishuPopupRect(RECT{3040, 20, 3800, 400}, work, 2.0f, true, false), "a popup at the top right corner");
        Check(!IsFeishuPopupRect(RECT{1000, 1560, 1760, 2068}, work, 2.0f, true, false), "not in a corner: a toolbar or a dialog");
        Check(!IsFeishuPopupRect(RECT{3040, 1560, 3800, 2068}, work, 2.0f, true, true), "a titled window is not a popup");
        Check(!IsFeishuPopupRect(RECT{1840, 1000, 3800, 2068}, work, 2.0f, true, false), "the main window is too large");
        Check(!IsFeishuPopupRect(RECT{3040, 1560, 3800, 2068}, work, 2.0f, false, false), "only Chromium windows");
    }

    // Chats as rows.
    AttentionLog log;
    const std::wstring wx = L"C:\\Program Files\\Tencent\\Weixin\\Weixin.exe";
    std::vector<ChatUnread> chats = {U(ParseWeChatCell(L"FluentUI讨论群2\n[6条] codex接码: 可以\n22:29\n消息免打扰")),
                                     U(ParseWeChatCell(L"张三\n[2条] 晚上一起吃饭吗？\n22:30")),
                                     U(ParseWeChatCell(L"公众号\n[3条] 上海发布: 新闻\n20:34")),
                                     U(ParseWeChatCell(L"韩飞翔\n[图片] \n19:16"))};
    Check(log.SyncChats(L"wechat", L"微信", wx, chats, 1000) && log.Items().size() == 1 && log.Items()[0].app == L"微信 · 张三" &&
              log.Items()[0].count == 2 && log.Items()[0].messages && log.Items()[0].detail == L"晚上一起吃饭吗？" &&
              log.Items()[0].unread && log.Items()[0].exe_path == wx,
          "an unread chat is a row with its count and newest message; muted chats and official accounts are not");
    Check(!log.SyncChats(L"wechat", L"微信", wx, chats, 2000), "the same list changes nothing");
    chats[1] = U(ParseWeChatCell(L"张三\n[3条] 到了吗\n22:31"));
    Check(log.SyncChats(L"wechat", L"微信", wx, chats, 3000) && log.Items()[0].count == 3 && log.Items()[0].detail == L"到了吗" &&
              log.Items()[0].last_unix_ms == 3000,
          "another message raises the count and brings the row up");
    chats.push_back(U(ParseWeChatCell(L"李四\n[1条] 文件收到了\n22:32")));
    log.SyncChats(L"wechat", L"微信", wx, chats, 4000);
    Check(log.Items().size() == 2 && log.Items()[0].app == L"微信 · 李四", "each chat has its own row, the newest on top");
    chats[1] = U(ParseWeChatCell(L"张三\n到了吗\n22:31"));
    Check(log.SyncChats(L"wechat", L"微信", wx, chats, 5000) && !log.Items()[1].unread && log.Items()[1].app == L"微信 · 张三",
          "a chat read in WeChat (or on the phone) is read here");
    chats.erase(chats.begin() + 1);
    Check(!log.SyncChats(L"wechat", L"微信", wx, chats, 6000), "a chat scrolled out of WeChat's list is left as it is");

    // WeChat's own window requests make no plain row while its chats are rows.
    AttentionLog log2;
    log2.Sync({{reinterpret_cast<HWND>(9), wx, L"微信", L"微信"}}, 100);
    Check(log2.Items().size() == 1, "before its chats read, WeChat's request is a plain row");
    Check(log2.SetChatsCover(wx, true) && log2.Items().empty(), "once they read, the plain row goes");
    log2.Sync({}, 200);
    Check(!log2.Sync({{reinterpret_cast<HWND>(9), wx, L"微信", L"微信"}}, 300) && log2.Items().empty(),
          "and a new request makes none");
    log2.SetChatsCover(wx, false);
    log2.Sync({}, 400);
    Check(log2.Sync({{reinterpret_cast<HWND>(9), wx, L"微信", L"微信"}}, 500) && log2.Items().size() == 1,
          "when WeChat's list cannot be read, its requests are rows again");

    std::printf("\n%d/%d passed\n", g_total - g_failed, g_total);
    return g_failed == 0 ? 0 : 1;
}
