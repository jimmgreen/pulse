// attention_log_test.cpp - the Dock 日历 panel's 通知 rows: how requests are counted, read and kept.
#include "host/live/attention_log.h"

#include <cstdio>

using namespace pulse::desktop::live;

namespace {
int g_total = 0, g_failed = 0;
void Check(bool ok, const char* name) {
    ++g_total;
    if (!ok) ++g_failed;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
}
HWND H(uintptr_t v) { return reinterpret_cast<HWND>(v); }
} // namespace

int main() {
    AttentionLog log;
    const AttentionRequest wx{H(1), L"C:\\Apps\\WeChat.exe", L"微信", L"文件传输助手"};
    const AttentionRequest qq{H(2), L"C:\\Apps\\QQ.exe", L"QQ", L"QQ"};
    Check(log.Sync({wx}, 1000) && log.Items().size() == 1 && log.Items()[0].count == 1 && log.Items()[0].unread &&
              log.Items()[0].detail == L"文件传输助手",
          "a window that starts asking is a new unread row with its title");
    Check(!log.Sync({wx}, 2000) && log.Items()[0].count == 1, "the same window still asking does not count again");
    log.Sync({}, 3000);
    Check(log.Sync({wx}, 4000) && log.Items()[0].count == 2 && log.Items()[0].last_unix_ms == 4000,
          "asking again after it stopped counts again");
    Check(log.Sync({wx, qq}, 5000) && log.Items()[0].app == L"QQ" && log.Items()[0].detail.empty(),
          "the newest request is first; a title equal to the app name adds nothing");
    Check(log.MarkRead(L"c:\\apps\\wechat.exe") && !log.Items()[1].unread && log.Unread() == 1 && log.Items()[0].app == L"QQ",
          "opening an app marks its row read (case-insensitive path); unread rows stay on top");
    log.Sync({qq}, 6000);
    log.Sync({wx, qq}, 7000);
    Check(log.Items()[0].app == L"微信" && log.Items()[0].count == 1 && log.Items()[0].unread,
          "a new request after the user looked starts a new round at one");
    Check(log.Prune(7000 + AttentionLog::kKeepReadMs + 1) == false, "unread rows are never pruned");
    log.MarkRead(L"C:\\Apps\\QQ.exe");
    Check(log.Prune(5000 + AttentionLog::kKeepReadMs + 1) && log.Items().size() == 1, "read rows older than a day go");
    AttentionLog many;
    std::vector<AttentionRequest> all;
    for (uintptr_t i = 1; i <= 30; ++i) all.push_back({H(100 + i), L"C:\\a\\app" + std::to_wstring(i) + L".exe", L"App", L""});
    many.Sync(all, 1);
    Check(many.Items().size() == AttentionLog::kMaxItems, "at most twenty rows");
    many.Clear();
    Check(many.Items().empty() && many.Unread() == 0, "clear empties the list");
    std::printf("Attention log: %d cases, %d failures\n", g_total, g_failed);
    return g_failed ? 1 : 0;
}
