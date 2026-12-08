// toast_listener.h - the Windows notifications' own text for the Dock's 通知 (app name, title, body), so a row
// says what QQ said instead of only that it asked three times.
//
// UserNotificationListener lists the toasts in the notification centre. An unpackaged process may read them once
// the user allows it (设置 › 隐私和安全性 › 通知 › 通知访问); only the change event needs package identity, so
// the worker reads only when Windows shows that something changed, with no timer: Windows stamps the sender's key
// under HKCU\...\Notifications\Settings on every toast it adds (a registry change notification, 200 ms debounce,
// one more look 1 s and 2 s later should the database lag behind), and the platform's database directory is
// watched too (its log is rewritten in place, so it is often silent; a read after it that found nothing new widens
// the gap before the next one, so the platform's own writes after a read do not turn into a loop). Without access it asks the access state again every 30 s, never the toasts. The first
// read only records what is already there. Nothing in Windows is dismissed or changed.
//
// After Atrium Desktop's native/core/shell/notification_listener.cpp (MIT, wynter-yaxley and contributors).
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

struct ToastNotice {
    uint32_t id = 0;
    std::wstring app;      // the sender's display name (empty for a sender Windows cannot name)
    std::wstring app_id;   // its AppUserModelID
    std::wstring title;    // the first line
    std::wstring body;     // the other lines, joined by newlines
};

enum class ToastAccess : uint8_t {
    Unknown,      // not asked yet, or the platform is not available (nothing to tell the user)
    Allowed,
    Denied,       // off in 设置 › 隐私和安全性 › 通知 (or never decided)
};

class ToastListener {
public:
    ToastListener() = default;
    ToastListener(const ToastListener&) = delete;
    ToastListener& operator=(const ToastListener&) = delete;
    ~ToastListener() { Stop(); }

    // `notify` gets `msg` (on its thread) when new toasts are ready for TakeNew or the access state changed.
    void Start(HWND notify, UINT msg);
    void Stop() noexcept;
    std::vector<ToastNotice> TakeNew();
    ToastAccess Access() const noexcept;

    struct State;

private:
    std::shared_ptr<State> state_;
};

// ---- pure helpers (unit-tested) -------------------------------------------------------------------------------

// wpndatabase.db and its -wal / -journal files, by name, case-insensitive.
inline bool IsWpnDatabaseFile(std::wstring_view name) {
    const size_t slash = name.find_last_of(L"\\/");
    if (slash != std::wstring_view::npos) name.remove_prefix(slash + 1);
    const auto same = [&](std::wstring_view want) {
        if (name.size() != want.size()) return false;
        for (size_t i = 0; i < want.size(); ++i)
            if (std::towlower(name[i]) != want[i]) return false;
        return true;
    };
    return same(L"wpndatabase.db") || same(L"wpndatabase.db-wal") || same(L"wpndatabase.db-journal");
}

// The wait before reading after the database changed: a read that found something keeps the next one close;
// each read in a row that found nothing new doubles the wait, up to 10 s (the platform writes after a read).
inline DWORD WpnReadDelayMs(int idle_reads) {
    constexpr DWORD kSteps[] = {200, 400, 2000, 5000, 10000};
    return kSteps[idle_reads < 0 ? 0 : (idle_reads > 4 ? 4 : idle_reads)];
}

// A toast line as one row shows it: invisible marks (zero-width, bidi, BOM) gone, runs of white space one space.
inline std::wstring CleanToastLine(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    bool space = false;
    for (const wchar_t c : s) {
        if ((c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069) || c == 0xFEFF)
            continue;
        if (std::iswspace(c) || c == 0x3000) {
            space = !out.empty();
            continue;
        }
        if (space) out.push_back(L' ');
        space = false;
        out.push_back(c);
    }
    return out;
}

// The second line of a 通知 row: the title and the body, without repeating the app's name.
inline std::wstring ToastDetail(const std::wstring& app, const std::wstring& title, const std::wstring& body) {
    std::wstring flat;
    for (size_t start = 0; start <= body.size();) {
        const size_t nl = body.find(L'\n', start);
        const std::wstring line = CleanToastLine(std::wstring_view(body).substr(start, nl == std::wstring::npos ? std::wstring::npos : nl - start));
        if (!line.empty()) flat += (flat.empty() ? L"" : L" ") + line;
        if (nl == std::wstring::npos) break;
        start = nl + 1;
    }
    const std::wstring head = CleanToastLine(title);
    if (head.empty() || head == app) return flat;
    if (flat.empty()) return head;
    return head + L"：" + flat;
}

} // namespace pulse::desktop::live
