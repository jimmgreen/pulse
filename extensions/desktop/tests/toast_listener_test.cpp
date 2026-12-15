// toast_listener_test.cpp - the Dock's 通知 with the Windows notifications' own text: which files mean the
// notification database changed, how a toast becomes a row's line, and how a toast and a window request of one
// message are counted once.
#include "host/live/attention_log.h"
#include "host/live/toast_listener.h"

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
    Check(IsWpnDatabaseFile(L"wpndatabase.db") && IsWpnDatabaseFile(L"WPNDATABASE.DB-WAL") &&
              IsWpnDatabaseFile(L"sub\\wpndatabase.db-journal") && !IsWpnDatabaseFile(L"wpndatabase.db-shm") &&
              !IsWpnDatabaseFile(L"appdb.dat"),
          "only the notification database and its log files count as a change");
    Check(WpnReadDelayMs(0) == 200 && WpnReadDelayMs(1) == 400 && WpnReadDelayMs(9) == 10000 && WpnReadDelayMs(-1) == 200,
          "reads that find nothing new back off to at most one every 10 s; a find brings it back to 200 ms");
    Check(CleanToastLine(L"  \x200B张三\u3000 发来  一条\n消息 \xFEFF") == L"张三 发来 一条 消息",
          "invisible marks go and white space folds to single spaces");
    Check(ToastDetail(L"QQ", L"张三", L"晚上一起吃饭吗？\n[图片]") == L"张三：晚上一起吃饭吗？ [图片]",
          "a row shows the title and the body on one line");
    Check(ToastDetail(L"QQ", L"QQ", L"你有 3 条新消息") == L"你有 3 条新消息", "a title that is the app's name is not repeated");
    Check(ToastDetail(L"Outlook", L"会议提醒", L"") == L"会议提醒", "a toast with only a title shows the title");

    AttentionLog log;
    const std::wstring qq = L"C:\\Program Files\\Tencent\\QQNT\\QQ.exe";
    Check(log.AddToast({L"QQ", qq, L"Tencent.QQ", L"张三：在吗"}, 1000) && log.Items().size() == 1 &&
              log.Items()[0].detail == L"张三：在吗" && log.Items()[0].count == 1 && log.Items()[0].unread,
          "a toast is an unread row with what the app said");
    Check(log.Sync({{H(7), qq, L"QQ", L"QQ"}}, 3000) && log.Items()[0].count == 1 && log.Items()[0].detail == L"张三：在吗" &&
              log.Items()[0].hwnd == H(7),
          "the window request of the same message adds the window, not a count, and keeps the toast's text");
    log.Sync({}, 4000);
    Check(log.Sync({{H(7), qq, L"QQ", L"QQ"}}, 20000) && log.Items()[0].count == 2 && log.Items()[0].detail.empty(),
          "a later request with nothing to say is a new alert");
    Check(log.AddToast({L"QQ", qq, L"Tencent.QQ", L"李四：收到"}, 21000) && log.Items()[0].count == 2 &&
              log.Items()[0].detail == L"李四：收到",
          "the toast right after its window's request only brings the text");
    Check(log.AddToast({L"QQ", qq, L"Tencent.QQ", L"王五：好的"}, 40000) && log.Items()[0].count == 3,
          "a toast on its own is another alert");
    Check(log.MarkRead(L"c:\\program files\\tencent\\qqnt\\qq.exe") && !log.Items()[0].unread, "opening the app reads its row");
    Check(log.AddToast({L"QQ", qq, L"Tencent.QQ", L"赵六：明天见"}, 50000) && log.Items()[0].count == 1 && log.Items()[0].unread,
          "after the user looked a toast starts a new round");

    Check(log.AddToast({L"日历", L"", L"Microsoft.WindowsCalendar", L"会议：10:00 周会"}, 60000) && log.Items().size() == 2 &&
              log.Items()[0].key == L"aumid:microsoft.windowscalendar" && log.Items()[0].app_id == L"Microsoft.WindowsCalendar",
          "a sender without a known program has its own row by its AppUserModelID");
    Check(log.MarkRead(log.Items()[0].key) && !log.Items()[1].unread, "such a row is read by its key");
    Check(!log.AddToast({L"", L"", L"", L"无名"}, 61000) && !log.AddToast({L"QQ", qq, L"", L""}, 61000),
          "a toast with no sender or no text is no row");

    std::printf("\n%d/%d passed\n", g_total - g_failed, g_total);
    return g_failed == 0 ? 0 : 1;
}
