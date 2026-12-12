#include "host/overlays/group_rule_editor.h"
#include "desktop_panel_capture.h"
#include "../../../src/common/localization.h"
#include "../../../src/ui/FluentTokens.h"

#include <algorithm>
#include <cstdio>
#include <utility>

using namespace pulse;
using namespace pulse::desktop;

namespace {

int failures = 0;
void Check(bool pass, const char* label) {
    std::printf("[%s] %s\n", pass ? "PASS" : "FAIL", label);
    if (!pass) ++failures;
}

std::wstring Text(HWND hwnd) {
    wchar_t value[2048]{};
    GetWindowTextW(hwnd, value, static_cast<int>(std::size(value)));
    return value;
}

template<class F>
bool WaitFor(F ready) {
    const ULONGLONG until = GetTickCount64() + 1500;
    do {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (ready()) return true;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 15, QS_ALLINPUT);
    } while (GetTickCount64() < until);
    return false;
}

// Check each localized label with its real font and available wrapping width.
bool Fits(HWND hwnd) {
    RECT bounds{};
    GetClientRect(hwnd, &bounds);
    for (int id : {201, 202, 203, 210, 211, 212, 213, 214, 215, 111, IDOK, IDCANCEL}) {
        const auto control = GetDlgItem(hwnd, id);
        const auto text = Text(control);
        RECT actual{};
        if (!control || text.empty() || !GetClientRect(control, &actual)) return false;
        HDC dc = GetDC(control);
        auto old = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(control, WM_GETFONT, 0, 0)));
        RECT needed = actual;
        DrawTextW(dc, text.c_str(), -1, &needed, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, old);
        ReleaseDC(control, dc);
        if (needed.right > actual.right || needed.bottom > actual.bottom) {
            std::printf("control %d needs %ldx%ld, has %ldx%ld\n",
                        id, needed.right, needed.bottom, actual.right, actual.bottom);
            return false;
        }
    }
    RECT previous{};
    for (int id = 101; id <= 106; ++id) {
        RECT r{};
        GetWindowRect(GetDlgItem(hwnd, id), &r);
        MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&r), 2);
        RECT overlap{};
        if (r.left < 0 || r.right > bounds.right || IsRectEmpty(&r) || IntersectRect(&overlap, &r, &previous)) return false;
        previous = r;
    }
    return true;
}

bool EditColors(HWND window, bool dark) {
    const HWND edit = GetDlgItem(window, 101);
    HDC dc = GetDC(edit);
    const auto brush = SendMessageW(window, WM_CTLCOLOREDIT, reinterpret_cast<WPARAM>(dc),
                                    reinterpret_cast<LPARAM>(edit));
    const bool matches = brush && GetTextColor(dc) == ui::EditTextColor(dark) &&
                         GetBkColor(dc) == ui::EditBackColor(dark) && GetTextColor(dc) != GetBkColor(dc);
    ReleaseDC(edit, dc);
    return matches;
}

void Exercise(HWND owner) {
    model::DesktopModelState state;
    state.settings.organize_enabled = true;
    model::DesktopGroup base;
    base.id = "base";
    base.title = L"Documents";
    base.rule.extensions = {L".pdf"};
    model::DesktopGroup target;
    target.id = "edit";
    target.title = L"报告";
    target.rule.tag_id = L"blue";
    target.rule.modified_within_days = 7;
    target.rule.name_prefixes = {L"legacy, literal"};
    target.filter_text = L"shown";
    state.groups = {base, target};
    model::DesktopItem file;
    file.name = L"报告-2026-final.pdf";
    file.tag_id = L"blue";
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    const auto ticks = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    file.modified_unix_ms = static_cast<int64_t>(ticks / 10000) - 11644473600000LL;
    state.items.push_back(file);
    file.force_loose = true;
    state.items.push_back(file);
    file.name = L"报告-draft-2026-final.pdf";
    file.force_loose = false;
    state.items.push_back(file);

    int calls = 0;
    overlays::GroupRuleEditor editor;
    model::GroupRule committed;
    const auto apply = [&](const std::string& id, const model::GroupRule& rule) {
        Check(!editor.Window() && id == "edit", "close before committing to the original group id");
        ++calls;
        committed = rule;
    };
    const RECT anchor{29000, 29000, 29020, 29020};
    Check(!editor.Open(owner, anchor, state, 2, apply), "reject missing group");
    state.groups[0].mapped_folder_path = L"C:\\fixture";
    Check(!editor.Open(owner, anchor, state, 0, apply), "reject mapped folder");
    state.groups[0].mapped_folder_path.clear();
    const auto open = [&] {
        const auto ok = editor.Open(owner, anchor, state, 1, apply);
        Check(ok && IsWindow(editor.Window()), "create real modeless rule editor");
        return ok;
    };
    if (!open()) return;
    const HWND window = editor.Window();
    const auto edit = [&](int i) { return GetDlgItem(window, 101 + i); };
    RECT bounds{};
    GetWindowRect(window, &bounds);
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor);
    Check(bounds.left >= monitor.rcWork.left && bounds.right <= monitor.rcWork.right &&
          bounds.top >= monitor.rcWork.top && bounds.bottom <= monitor.rcWork.bottom,
          "anchor is clamped to the monitor work area");
    Check(Fits(window) && EditColors(window, true) && Text(edit(1)) == L"legacy, literal",
          "dark English layout, edit colors and existing criteria");
    SetWindowTextW(edit(0), L"*.PDF, docx，.pdf");
    SetWindowTextW(edit(1), L"报告, Monthly report");
    SetWindowTextW(edit(2), L"2026");
    SetWindowTextW(edit(3), L"final");
    SetWindowTextW(edit(4), L"draft；副本");
    SetWindowTextW(edit(5), L"80");
    Check(WaitFor([&] {
        const auto status = Text(GetDlgItem(window, 111));
        return status.find(L"In this group 1") != status.npos && status.find(L"Conflicts 1") != status.npos &&
               status.find(L"Manual overrides 1") != status.npos &&
               SendDlgItemMessageW(window, 110, LB_GETCOUNT, 0, 0) == 2;
    }), "typing refreshes assignment, conflicts and forced-loose counts without applying");
    if (GetEnvironmentVariableW(L"PULSE_DESKTOP_PANEL_CAPTURE", nullptr, 0)) {
        Check(test::CapturePanel(window, L"rules-dark.bmp"), "print dark editor with live preview");
    }
    SetWindowPos(window, nullptr, 0, 0, MulDiv(386, static_cast<int>(GetDpiForWindow(window)), 96), 540,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    Check(Fits(window), "English help and preview counts wrap in a narrow window");
    SetWindowPos(window, nullptr, 0, 0, bounds.right - bounds.left, bounds.bottom - bounds.top,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    Check(calls == 0 && state.groups[1].rule == target.rule, "preview is read-only");
    SetWindowTextW(edit(0), L"*.pdf,../*");
    Check(WaitFor([&] { return !IsWindowEnabled(GetDlgItem(window, IDOK)); }), "invalid extension disables Apply");
    SendMessageW(window, WM_COMMAND, IDOK, 0);
    Check(editor.Window() == window && !calls, "invalid extension cannot commit even through Enter");
    SetWindowTextW(edit(0), L"*.PDF, docx，.pdf");
    SetWindowTextW(edit(5), L"100");
    SendMessageW(window, WM_COMMAND, IDOK, 0);
    Check(editor.Window() == window && !calls, "out-of-range priority cannot commit");
    SetWindowTextW(edit(5), L"80");
    SendMessageW(edit(5), WM_KEYDOWN, VK_TAB, 0);
    Check(GetFocus() == GetDlgItem(window, 110), "tab moves from priority to preview");
    std::swap(state.groups.front(), state.groups.back());
    state.groups[0].rule.tag_id = L"updated";
    SendMessageW(edit(5), WM_KEYDOWN, VK_RETURN, 0);
    Check(calls == 1 && !editor.Window() && committed.priority == 80 && committed.tag_id == L"updated" &&
          committed.modified_within_days == 7 && state.groups[0].filter_text == target.filter_text &&
          committed.extensions == std::vector<std::wstring>{L".pdf", L".docx"} &&
          committed.name_prefixes == std::vector<std::wstring>{L"报告", L"Monthly report"} &&
          committed.name_contains == std::vector<std::wstring>{L"2026"} &&
          committed.name_suffixes == std::vector<std::wstring>{L"final"} &&
          committed.name_excludes == std::vector<std::wstring>{L"draft", L"副本"},
          "Enter re-resolves reordered group, normalizes lists and preserves concurrent tag edits");
    std::swap(state.groups.front(), state.groups.back());

    l10n::SetLanguage(L"zh-CN");
    state.settings.dark_mode = false;
    if (!open()) return;
    RECT suggested{0, 0, 750, 640};
    SendMessageW(editor.Window(), WM_DPICHANGED, MAKELONG(144, 144), reinterpret_cast<LPARAM>(&suggested));
    Check(Fits(editor.Window()) && EditColors(editor.Window(), false), "light Chinese layout and colors fit at 150 percent DPI");
    if (GetEnvironmentVariableW(L"PULSE_DESKTOP_PANEL_CAPTURE", nullptr, 0)) {
        Check(test::CapturePanel(editor.Window(), L"rules-light.bmp"), "print light editor at 150 percent DPI");
    }
    SetWindowPos(editor.Window(), nullptr, 0, 0, 560, 440, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    int low = 0;
    int high = 0;
    Check(Fits(editor.Window()) && GetScrollRange(editor.Window(), SB_VERT, &low, &high) &&
          high > low, "narrow layout wraps labels and allows vertical scrolling");
    SendMessageW(GetDlgItem(editor.Window(), 101), WM_KEYDOWN, VK_ESCAPE, 0);
    Check(calls == 1 && !editor.Window(), "Escape cancels");
    if (!open()) return;
    SendMessageW(editor.Window(), WM_COMMAND, IDOK, 0);
    Check(calls == 1 && !editor.Window(), "unchanged legacy separators produce no spurious undo entry");
    if (!open()) return;
    SetDlgItemTextW(editor.Window(), 106, L"35");
    state.groups.pop_back();
    SendMessageW(editor.Window(), WM_COMMAND, IDOK, 0);
    Check(calls == 1 && !editor.Window(), "deleted target cancels pending commit");
    state.groups.push_back(target);
    if (!open()) return;
    DestroyWindow(owner);
    Check(!editor.Window() && calls == 1, "owner teardown cancels without callback");
}

} // namespace

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const auto name = L"PulseRuleEditorTest-" + std::to_wstring(GetCurrentProcessId());
    HDESK original = GetThreadDesktop(GetCurrentThreadId());
    HDESK isolated = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!isolated || !SetThreadDesktop(isolated)) {
        std::printf("[FAIL] isolated desktop unavailable, error %lu\n", GetLastError());
        return 2;
    }
    l10n::Initialize(GetModuleHandleW(nullptr), L"en-US");
    HWND owner = CreateWindowExW(0, L"STATIC", L"test", WS_POPUP, 0, 0, 240, 80,
                                 nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    Check(owner != nullptr, "create isolated owner");
    if (owner) Exercise(owner);
    if (IsWindow(owner)) DestroyWindow(owner);
    SetThreadDesktop(original);
    CloseDesktop(isolated);
    return failures == 0 ? 0 : 1;
}
