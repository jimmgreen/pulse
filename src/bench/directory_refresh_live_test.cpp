// Live GUI acceptance for pulse.directories V2 refresh_current.
//
// Compiled into a development Pulse.exe (PULSE_WITH_TEST_HOOKS) and started
// with --test-instance when PULSE_DIRECTORY_REFRESH_LIVE_TEST=1. It runs the
// real window in an isolated profile (PULSE_TEST_DATA_DIR), loads the
// test.refresh-current native fixture, and drives it through the public SDK
// only. Not shipped.
#include "../app/app_internal.h"
#include "../app/window_factory.h"
#include "directory_refresh_live_test.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
using pulse::ActiveTab;
using pulse::AppState;
using pulse::ForEachPane;
using pulse::GetAppState;

std::vector<std::string> g_failures;
int g_checks = 0;
std::wstring g_profile;
std::wstring g_event_base;
std::wstring g_event_names[2];
std::wstring g_command_path;
std::wstring g_log_path;
HANDLE g_events[2] = {};
std::ofstream g_report;

std::string Utf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), bytes, nullptr, nullptr);
    return out;
}

void Check(bool ok, const char* name) {
    ++g_checks;
    if (g_report) {
        g_report << (ok ? "PASS " : "FAIL ") << name << "\n";
        g_report.flush();
    }
    if (!ok) g_failures.emplace_back(name);
}

void Pump(DWORD milliseconds) {
    const ULONGLONG deadline = GetTickCount64() + milliseconds;
    MSG msg{};
    do {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (GetTickCount64() >= deadline) break;
        Sleep(2);
    } while (true);
}

template <class Predicate>
bool WaitFor(Predicate predicate, DWORD milliseconds) {
    const ULONGLONG deadline = GetTickCount64() + milliseconds;
    do {
        if (predicate()) return true;
        Pump(10);
    } while (GetTickCount64() < deadline);
    return predicate();
}

bool WriteCommand(const std::string& path, const std::string& mode) {
    std::ofstream out(g_command_path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << "event1=" << Utf8(g_event_names[0]) << "\n";
    out << "event2=" << Utf8(g_event_names[1]) << "\n";
    out << "path=" << path << "\n";
    out << "mode=" << mode << "\n";
    out.flush();
    return static_cast<bool>(out);
}

void Signal() {
    for (HANDLE event : g_events)
        if (event) SetEvent(event);
}

std::vector<std::string> ReadLog() {
    std::vector<std::string> lines;
    std::ifstream in(g_log_path, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

size_t CountPrefix(const std::vector<std::string>& lines, const std::string& prefix, size_t from = 0) {
    size_t count = 0;
    for (size_t i = from; i < lines.size(); ++i)
        if (lines[i].rfind(prefix, 0) == 0) ++count;
    return count;
}

bool HasLine(const std::vector<std::string>& lines, const std::string& part, size_t from = 0) {
    for (size_t i = from; i < lines.size(); ++i)
        if (lines[i].find(part) != std::string::npos) return true;
    return false;
}

bool WaitLog(const std::string& part, size_t from, DWORD milliseconds) {
    return WaitFor([&] { return HasLine(ReadLog(), part, from); }, milliseconds);
}

bool WaitLogCount(const std::string& prefix, size_t count, size_t from, DWORD milliseconds) {
    return WaitFor([&] { return CountPrefix(ReadLog(), prefix, from) >= count; }, milliseconds);
}

bool WaitReady(size_t count, DWORD milliseconds) {
    return WaitFor([&] { return CountPrefix(ReadLog(), "ready|") >= count; }, milliseconds);
}

bool HasEntry(const pulse::app::Tab& tab, const std::wstring& name) {
    for (size_t i = 0; i < tab.EntryCount(); ++i)
        if (tab.EntryAt(i).name == name) return true;
    return false;
}

bool SamePath(const std::wstring& a, const std::wstring& b) {
    const auto left = pulse::fs::NormalizePath(a);
    const auto right = pulse::fs::NormalizePath(b);
    return !left.empty() && !right.empty() && _wcsicmp(left.c_str(), right.c_str()) == 0;
}

std::vector<pulse::app::Tab*> TabsAt(AppState& state, const std::wstring& path) {
    std::vector<pulse::app::Tab*> tabs;
    ForEachPane(state, [&](pulse::app::Pane& pane) {
        if (pane.ActiveTab() && SamePath(pane.ActiveTab()->current_path, path)) tabs.push_back(pane.ActiveTab());
    });
    return tabs;
}

bool WaitTab(AppState& state, const std::wstring& path, size_t entries, DWORD milliseconds) {
    return WaitFor([&] {
        const auto* tab = ActiveTab(state);
        return tab && SamePath(tab->current_path, path) && !tab->loading && tab->EntryCount() == entries;
    }, milliseconds);
}

void WriteFile(const fs::path& path) {
    std::ofstream out(path, std::ios::binary);
    out << "fixture";
}

void CreateFixtures() {
    const auto root = fs::path(g_profile) / L"fixture-main";
    const auto other = fs::path(g_profile) / L"fixture-other";
    std::error_code error;
    size_t other_count = 0;
    for (fs::directory_iterator it(other, error), end; !error && it != end; it.increment(error))
        if (it->is_regular_file(error)) ++other_count;
    if (fs::exists(root / L"sub", error) && fs::exists(root / L"测试文件.txt", error) && other_count == 50)
        return;
    fs::remove_all(root, error);
    fs::create_directories(root / L"sub", error);
    for (int i = 0; i < 300; ++i) {
        wchar_t name[32]{};
        swprintf_s(name, L"file-%03d.txt", i);
        WriteFile(root / name);
    }
    WriteFile(root / L"测试文件.txt");
    fs::remove_all(other, error);
    fs::create_directories(other, error);
    for (int i = 0; i < 50; ++i) {
        wchar_t name[32]{};
        swprintf_s(name, L"other-%03d.txt", i);
        WriteFile(other / name);
    }
}

struct TabSnapshot {
    std::wstring path;
    size_t entries = 0;
    std::wstring selected;
    float scroll = 0.0f;
    size_t back = 0;
    size_t forward = 0;
    uint64_t generation = 0;
    pulse::ui::ViewMode view = pulse::ui::ViewMode::Details;
    pulse::ui::SortColumn sort = pulse::ui::SortColumn::Name;
    pulse::ui::SortDirection direction = pulse::ui::SortDirection::Asc;
    int group = 0;
    int folder_sort = 0;
};

TabSnapshot Snapshot(const pulse::app::Tab& tab) {
    TabSnapshot out;
    out.path = tab.current_path;
    out.entries = tab.EntryCount();
    out.selected = tab.selected_index >= 0 && static_cast<size_t>(tab.selected_index) < tab.EntryCount()
        ? tab.EntryAt(static_cast<size_t>(tab.selected_index)).name : std::wstring{};
    out.scroll = tab.scroll_y;
    out.back = tab.back_stack.size();
    out.forward = tab.forward_stack.size();
    out.generation = tab.applied_generation;
    out.view = tab.view_mode;
    out.sort = tab.sort_column;
    out.direction = tab.sort_direction;
    out.group = tab.group_by;
    out.folder_sort = tab.folder_sort;
    return out;
}

int RunAfterStartup(HWND hwnd, AppState& state_in) {
    AppState* state = &state_in;
    if (!WaitFor([&] { return state->startupComplete && IsWindowVisible(hwnd); }, 30000)) return 2;
    const ULONGLONG deadline = GetTickCount64() + 60000;
    auto wait = [&](auto predicate, DWORD ms) {
        const ULONGLONG until = std::min<ULONGLONG>(GetTickCount64() + ms, deadline);
        while (GetTickCount64() < until) {
            if (predicate()) return true;
            Pump(10);
        }
        return predicate();
    };

    CreateFixtures();
    const auto main = (fs::path(g_profile) / L"fixture-main").wstring();
    const auto other = (fs::path(g_profile) / L"fixture-other").wstring();
    pulse::NavigateTo(*state, main);
    Check(wait([&] { auto* t = ActiveTab(*state); return t && SamePath(t->current_path, main) && !t->loading && t->EntryCount() == 302; }, 15000),
          "main fixture loads 302 entries");
    Check(WaitReady(1, 10000), "fixture extension started");

    auto* tab = ActiveTab(*state);
    if (!tab) {
        Check(false, "active tab exists");
        return 1;
    }

    // A distinctive sort/view/selection/scroll state that a refresh must not disturb.
    tab->view_mode = pulse::ui::ViewMode::Details;
    tab->sort_column = pulse::ui::SortColumn::Size;
    tab->sort_direction = pulse::ui::SortDirection::Desc;
    tab->group_by = 0;
    tab->folder_sort = 0;
    tab->SelectOnly(100);
    tab->scroll_y = 700.0f;
    InvalidateRect(hwnd, nullptr, FALSE);
    UpdateWindow(hwnd);
    Pump(80);
    const TabSnapshot before = Snapshot(*tab);

    WriteFile(fs::path(main) / L"added-file.txt");
    fs::remove(fs::path(main) / L"file-001.txt");
    fs::rename(fs::path(main) / L"file-002.txt", fs::path(main) / L"renamed-file.txt");
    Pump(150);
    const uint64_t generation_before_request = tab->applied_generation;
    size_t mark = ReadLog().size();
    Check(WriteCommand(Utf8(main), "normal"), "normal refresh command written");
    Signal();
    Check(WaitLogCount("accept|", 1, mark, 5000) && WaitLog("tag=normal|status=0", mark, 10000),
          "normal refresh accepted and completed OK");
    Check(wait([&] { return tab->EntryCount() == 302 && !tab->loading; }, 10000), "normal refresh applied");
    const TabSnapshot after = Snapshot(*tab);
    Check(HasEntry(*tab, L"added-file.txt"), "external add appears");
    Check(!HasEntry(*tab, L"file-001.txt"), "external delete disappears");
    Check(HasEntry(*tab, L"renamed-file.txt") && !HasEntry(*tab, L"file-002.txt"), "external rename appears");
    Check(after.path == before.path, "refresh keeps current path");
    Check(after.back == before.back && after.forward == before.forward, "refresh keeps navigation history");
    Check(after.view == before.view && after.sort == before.sort && after.direction == before.direction &&
              after.group == before.group && after.folder_sort == before.folder_sort,
          "refresh keeps view, sort, grouping and folders-first");
    Check(after.selected == before.selected, "refresh keeps selected item");
    Check(std::fabs(after.scroll - before.scroll) < 1.0f, "refresh keeps scroll position");
    Check(after.generation > generation_before_request, "refresh advanced the listing generation");
    Check(tab->last_listing_error == 0, "refresh reports no listing error");

    // Same path in a second pane: both consumers update. Pulse has one tab per
    // pane, so a split pane is the layout equivalent of two tabs on one folder.
    pulse::ApplyLayoutPreset(*state, pulse::app::LayoutPreset::TwoVertical);
    std::vector<pulse::app::Pane*> panes;
    ForEachPane(*state, [&](pulse::app::Pane& pane) { panes.push_back(&pane); });
    if (panes.size() >= 2) {
        pulse::FocusPane(*state, panes[1]);
        pulse::NavigateTo(*state, main);
    }
    Check(wait([&] { return TabsAt(*state, main).size() == 2 && !ActiveTab(*state)->loading; }, 10000),
          "second same-path pane opens");
    WriteFile(fs::path(main) / L"same-tab-added.txt");
    mark = ReadLog().size();
    WriteCommand(Utf8(main), "normal");
    Signal();
    Check(WaitLog("tag=normal|status=0", mark, 10000), "same-path refresh completed");
    Check(wait([&] {
              const auto tabs = TabsAt(*state, main);
              return tabs.size() == 2 && std::all_of(tabs.begin(), tabs.end(), [](auto* t) { return t->EntryCount() == 303; });
          }, 10000), "same-path tabs both update");

    // Two accepted requests in one UI task may join a queued pass or start a
    // fresh pass if enumeration has begun; both must complete exactly once.
    auto* active = ActiveTab(*state);
    const uint64_t double_generation = active->applied_generation;
    mark = ReadLog().size();
    WriteCommand(Utf8(main), "double");
    Signal();
    Check(WaitLogCount("accept|", 2, mark, 5000), "double refresh accepted twice");
    Check(WaitLogCount("complete|", 2, mark, 10000), "double refresh completes both callers");
    Check(wait([&] { return active->applied_generation > double_generation; }, 10000),
          "double refresh applies a new listing");
    const size_t accepts = CountPrefix(ReadLog(), "accept|", mark);
    Pump(1500);
    Check(CountPrefix(ReadLog(), "accept|", mark) == accepts, "double refresh does not loop");

    // A stale navigation revision is rejected without touching the list.
    const uint64_t stale_generation = active->applied_generation;
    const size_t stale_entries = active->EntryCount();
    mark = ReadLog().size();
    WriteCommand(Utf8(main), "stale");
    Signal();
    Check(WaitLog("reject|", mark, 5000), "stale refresh rejected");
    const auto stale_lines = ReadLog();
    const bool state_error = std::any_of(stale_lines.begin() + static_cast<std::ptrdiff_t>(mark), stale_lines.end(),
        [](const std::string& line) { return line.rfind("reject|", 0) == 0 && line.find("status=5") != std::string::npos; });
    Check(state_error, "stale refresh returns PULSE_ERROR_STATE");
    Pump(500);
    Check(active->applied_generation == stale_generation && active->EntryCount() == stale_entries,
          "stale refresh leaves the list untouched");

    // A refresh racing a directory change must not land on the new tab.
    pulse::NavigateTo(*state, main);
    wait([&] { auto* t = ActiveTab(*state); return t && SamePath(t->current_path, main) && !t->loading && t->EntryCount() == 303; }, 10000);
    mark = ReadLog().size();
    WriteCommand(Utf8(main), "normal");
    Signal();
    WaitLog("accept|", mark, 5000);
    pulse::NavigateTo(*state, other);
    Check(wait([&] {
              auto* t = ActiveTab(*state);
              return t && SamePath(t->current_path, other) && !t->loading && t->EntryCount() == 50;
          }, 10000), "rapid switch lands on the other folder");
    Pump(1200);
    Check(SamePath(ActiveTab(*state)->current_path, other) && ActiveTab(*state)->EntryCount() == 50,
          "late refresh completion cannot overwrite the new folder");

    // Second window: a request for one window's path never refreshes the other.
    // The rapid-switch case above left the first window on `other`; put it back
    // on the main fixture so the two windows show different folders again.
    pulse::NavigateTo(*state, main);
    Check(wait([&] {
              auto* t = ActiveTab(*state);
              return t && SamePath(t->current_path, main) && !t->loading && t->EntryCount() == 303;
          }, 10000), "first window returns to main");
    HWND second = pulse::OpenPulseWindow(*state, pulse::WindowInit{other});
    Check(second != nullptr, "second window opens");
    AppState* second_state = second ? GetAppState(second) : nullptr;
    Check(second_state && wait([&] {
              return second_state->startupComplete && ActiveTab(*second_state) &&
                  SamePath(ActiveTab(*second_state)->current_path, other) && !ActiveTab(*second_state)->loading &&
                  ActiveTab(*second_state)->EntryCount() == 50 && ActiveTab(*second_state)->applied_generation != 0;
          }, 15000), "second window loads its folder");
    Check(WaitReady(2, 10000), "fixture extension starts in the second window");
    Check(WaitLog("watch|inst=2", 0, 5000), "second window fixture is listening");

    if (second_state) {
        const uint64_t other_generation = ActiveTab(*second_state)->applied_generation;
        WriteFile(fs::path(main) / L"multi-window.txt");
        mark = ReadLog().size();
        WriteCommand(Utf8(main), "normal");
        Signal();
        Check(WaitLog("tag=normal|status=0", mark, 10000), "first window refresh completed");
        Check(wait([&] { return TabsAt(*state, main).front()->EntryCount() == 304; }, 10000),
              "first window sees its new file");
        Check(ActiveTab(*second_state) && ActiveTab(*second_state)->EntryCount() == 50 &&
                  ActiveTab(*second_state)->applied_generation == other_generation,
              "second window is isolated from the first window's refresh");
        Check(HasLine(ReadLog(), "skip|", mark), "second window's fixture ignores the foreign path");

        WriteFile(fs::path(other) / L"only-second.txt");
        mark = ReadLog().size();
        WriteCommand(Utf8(other), "normal");
        Signal();
        Check(WaitLog("tag=normal|status=0", mark, 10000), "second window refresh completed");
        Check(wait([&] { return ActiveTab(*second_state)->EntryCount() == 51; }, 10000),
              "second window sees its own new file");
        Check(ActiveTab(*state)->EntryCount() == 304, "first window is isolated from the second window's refresh");
    }

    DestroyWindow(second);
    Check(WaitFor([&] { return !IsWindow(second); }, 5000), "second window closes");
    Check(WaitLog("stop|", mark, 5000), "fixture extension stops with its window");

    // Cancel suppresses the completion even when accepted.
    mark = ReadLog().size();
    WriteCommand(Utf8(main), "cancel");
    Signal();
    Check(WaitLog("cancel|", mark, 5000), "cancel request reaches a pending refresh");
    Pump(800);
    bool cancel_completed = false;
    const auto cancel_lines = ReadLog();
    for (size_t i = mark; i < cancel_lines.size(); ++i)
        if (cancel_lines[i].rfind("complete|", 0) == 0 && cancel_lines[i].find("tag=cancel|") != std::string::npos)
            cancel_completed = true;
    Check(!cancel_completed, "cancel suppresses the completion callback");

    if (g_report) g_report << "CHECKS " << g_checks << " FAILURES " << g_failures.size() << "\n";
    return g_failures.empty() ? 0 : 1;
}

}  // namespace

namespace pulse::app {

int RunDirectoryRefreshLiveTest(AppState& state, HWND hwnd) {
    wchar_t profile[32768]{};
    if (!GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", profile, ARRAYSIZE(profile))) return 2;
    g_profile = profile;
    g_log_path = (std::filesystem::path(profile) / L"refresh-plugin.log").wstring();
    g_command_path = (std::filesystem::path(profile) / L"refresh-command.txt").wstring();
    std::error_code error;
    std::filesystem::create_directories(profile, error);
    g_event_base = L"Local\\PulseRefreshFixture_" + std::to_wstring(GetCurrentProcessId());
    for (int i = 0; i < 2; ++i) {
        g_event_names[i] = g_event_base + L"_" + std::to_wstring(i + 1);
        g_events[i] = CreateEventW(nullptr, FALSE, FALSE, g_event_names[i].c_str());
        if (!g_events[i]) return 2;
    }
    g_report.open(std::filesystem::path(profile) / L"refresh-live-report.txt", std::ios::binary | std::ios::trunc);
    WriteCommand({}, "idle");
    const int rc = RunAfterStartup(hwnd, state);
    for (HANDLE &event : g_events) {
        if (event) {
            CloseHandle(event);
            event = nullptr;
        }
    }
    return rc;
}

}  // namespace pulse::app
