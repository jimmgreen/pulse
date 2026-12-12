// Exercise the actual Win32 panel and its child notifications on a private, never switched
// desktop. Actions stop at the host callback boundary; fixture paths need not exist.
#include "host/overlays/desktop_quick_access.h"
#include "desktop_panel_capture.h"
#include "../../../src/common/localization.h"

#include <commctrl.h>
#include <shlobj.h>
#include <algorithm>
#include <cstdio>
#include <thread>
#include <utility>

namespace {
using namespace pulse::desktop;
using Id = pulse::l10n::StringId;
using pulse::l10n::Get;

constexpr int kSearch = 7101, kScope = 7102, kList = 7103, kAdd = 7104, kName = 7105, kRemove = 7106;
constexpr wchar_t kAlpha[] = L"C:\\PulseQA\\archive-42\\Alpha.txt";
constexpr wchar_t kBeta[] = L"C:\\PulseQA\\Beta.pdf";
constexpr wchar_t kLoose[] = L"C:\\PulseQA\\Loose.zip";
constexpr wchar_t kStaged[] = L"C:\\Staging\\Budget.xlsx";
constexpr wchar_t kExtra[] = L"D:\\Shared\\Prototype.png";

int failures = 0;

bool Check(bool ok, const char* message) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", message);
    if (!ok) ++failures;
    return ok;
}

std::wstring Caption(HWND child) {
    std::wstring result(GetWindowTextLengthW(child) + 1, L'\0');
    result.resize(GetWindowTextW(child, result.data(), static_cast<int>(result.size())));
    return result;
}

model::DesktopModelState Fixture() {
    model::DesktopModelState state;
    state.groups.emplace_back().id = "design";
    state.groups.back().title = L"Sketch board";
    auto item = [&](const wchar_t* path, const wchar_t* name) -> model::DesktopItem& {
        auto& file = state.items.emplace_back();
        file.path = path;
        file.name = name;
        return file;
    };
    item(kAlpha, L"Alpha.txt").pinned_group_id = "design";
    item(kBeta, L"Beta.pdf").pinned_group_id = "design";
    item(kLoose, L"Loose.zip").force_loose = true;
    item(L"C:\\PulseQA\\hidden", L"hidden").hidden_by_mapped_group = true;
    return state;
}

struct TestPanel {
    model::DesktopModelState state = Fixture();
    std::vector<std::wstring> opened, previewed, dragged, edits;
    bool hidden_on_drag = false;
    overlays::DesktopQuickAccess quick;
    HWND hwnd{}, search{}, scope{}, list{}, name{}, add{}, remove{}, hint{};

    bool Open(int project = -1) {
        overlays::QuickActions actions;
        actions.open = [&](const auto& path) { opened.push_back(path); };
        actions.preview = [&](const auto& path) { previewed.push_back(path); };
        actions.drag = [&](const auto& paths) {
            hidden_on_drag = !IsWindowVisible(quick.Window());
            dragged = paths;
        };
        actions.update = [&](auto projects, auto label) {
            state.projects = std::move(projects);
            edits.push_back(std::move(label));
        };
        if (!quick.Open(nullptr, state, {{kStaged, {}, {}}}, std::move(actions), project)) {
            std::printf("[FAIL] DesktopQuickAccess::Open error=%lu\n", GetLastError());
            ++failures;
            return false;
        }
        hwnd = quick.Window();
        search = GetDlgItem(hwnd, kSearch);
        scope = GetDlgItem(hwnd, kScope);
        list = GetDlgItem(hwnd, kList);
        name = GetDlgItem(hwnd, kName);
        add = GetDlgItem(hwnd, kAdd);
        remove = GetDlgItem(hwnd, kRemove);
        hint = FindWindowExW(hwnd, nullptr, L"Static", nullptr);
        return Check(IsWindowVisible(hwnd) && search && scope && list && name && add && remove && hint &&
                         (GetWindowLongPtrW(list, GWL_STYLE) & LVS_OWNERDATA),
                     "Native quick access panel and virtual list are visible on the private desktop");
    }

    int Count() const { return ListView_GetItemCount(list); }
    int SelectedScope() const { return static_cast<int>(SendMessageW(scope, CB_GETCURSEL, 0, 0)); }
    bool SelectScope(int index) const {
        if (SendMessageW(scope, CB_SETCURSEL, index, 0) == CB_ERR) return false;
        SendMessageW(hwnd, WM_COMMAND, MAKEWPARAM(kScope, CBN_SELCHANGE), reinterpret_cast<LPARAM>(scope));
        return SelectedScope() == index;
    }

    // An owner-data list answers LVN_GETDISPINFOW, it does not store text in the list control.
    std::wstring Cell(int row, int col) const {
        NMLVDISPINFOW data{};
        data.hdr = {list, kList, LVN_GETDISPINFOW};
        data.item.mask = LVIF_TEXT;
        data.item.iItem = row;
        data.item.iSubItem = col;
        SendMessageW(hwnd, WM_NOTIFY, kList, reinterpret_cast<LPARAM>(&data));
        return data.item.pszText ? data.item.pszText : L"";
    }

    bool SelectAll() const {
        ListView_SetItemState(list, -1, LVIS_SELECTED, LVIS_SELECTED);
        return Count() > 0 && static_cast<int>(ListView_GetSelectedCount(list)) == Count();
    }

    bool ProjectIs(const std::vector<std::wstring>& paths) const {
        return state.projects.size() == 1 && state.projects.front().name == L"Review" &&
               state.projects.front().paths == paths;
    }

    bool DropFiles(std::initializer_list<const wchar_t*> paths) const {
        std::wstring names;
        for (const auto* path : paths) {
            names += path;
            names.push_back(L'\0');
        }
        names.push_back(L'\0');
        HGLOBAL mem = GlobalAlloc(GHND, sizeof(DROPFILES) + names.size() * sizeof(wchar_t));
        if (!mem) return false;
        auto* data = static_cast<DROPFILES*>(GlobalLock(mem));
        if (!data) {
            GlobalFree(mem);
            return false;
        }
        data->pFiles = sizeof(*data);
        data->fWide = TRUE;
        std::copy(names.begin(), names.end(), reinterpret_cast<wchar_t*>(data + 1));
        GlobalUnlock(mem);
        SendMessageW(hwnd, WM_DROPFILES, reinterpret_cast<WPARAM>(mem), 0); // receiver calls DragFinish
        return true;
    }

    bool Fits(int width_dip) const {
        const int dpi = static_cast<int>(GetDpiForWindow(hwnd));
        if (!dpi || !SetWindowPos(hwnd, nullptr, 0, 0, MulDiv(width_dip, dpi, 96), MulDiv(460, dpi, 96),
                                  SWP_NOMOVE | SWP_NOACTIVATE | SWP_NOZORDER)) return false;
        RECT bounds{};
        GetClientRect(hwnd, &bounds);
        MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&bounds), 2);
        std::vector<RECT> rects;
        for (HWND child : {scope, search, list, hint, name, add, remove}) {
            RECT r{};
            if (!IsWindowVisible(child) || !GetWindowRect(child, &r) || IsRectEmpty(&r) || r.left < bounds.left ||
                r.top < bounds.top || r.right > bounds.right || r.bottom > bounds.bottom) return false;
            for (const auto& other : rects) {
                RECT intersection{};
                if (IntersectRect(&intersection, &r, &other)) return false;
            }
            rects.push_back(r);
        }
        const auto& add_rect = rects[5];
        const auto& remove_rect = rects[6];
        return width_dip < 570 ? remove_rect.top >= add_rect.bottom : remove_rect.left >= add_rect.right;
    }
};

void ProjectsAndFiltering() {
    TestPanel p;
    p.state.settings.dark_mode = true;
    if (!p.Open()) return;
    Check(p.Count() == 4 && !IsWindowVisible(p.remove) && SendMessageW(p.scope, CB_GETCOUNT, 0, 0) == 4,
          "All files include staging and omit the desktop folder hidden by a mapped group");
    const auto dark = ListView_GetBkColor(p.list);
    SetFocus(p.scope);
    SendMessageW(p.scope, CB_SHOWDROPDOWN, TRUE, 0);
    const auto dropped = SendMessageW(p.scope, CB_GETDROPPEDSTATE, 0, 0);
    SendMessageW(p.scope, WM_KEYDOWN, VK_ESCAPE, 0);
    Check(dropped && !SendMessageW(p.scope, CB_GETDROPPEDSTATE, 0, 0) && IsWindowVisible(p.hwnd) &&
              p.SelectedScope() == 0, "Escape closes the native scope dropdown before the panel");
    SetFocus(p.search);
    RECT row{};
    Check(ListView_GetItemRect(p.list, 0, &row, LVIR_BOUNDS) &&
              row.bottom - row.top >= MulDiv(30, static_cast<int>(GetDpiForWindow(p.hwnd)), 96),
          "Rows leave space for the native line height at the current DPI");
    SendMessageW(p.search, WM_IME_STARTCOMPOSITION, 0, 0);
    SetWindowTextW(p.search, L"ARCHIVE-42");
    SendMessageW(p.search, WM_KEYDOWN, VK_RETURN, 0);
    Check(IsWindowVisible(p.hwnd) && p.opened.empty() && p.Count() == 4,
          "Search composition does not open a file or filter uncommitted input");
    SendMessageW(p.search, WM_IME_ENDCOMPOSITION, 0, 0);
    Check(p.Count() == 1 && p.Cell(0, 0) == L"Alpha.txt", "Commit refreshes the matching rows");
    SetWindowTextW(p.search, L"beTa.Pdf");
    Check(p.Count() == 1 && p.Cell(0, 0) == L"Beta.pdf", "Filter by case-insensitive file name");
    SetWindowTextW(p.search, L"ARCHIVE-42");
    Check(p.Count() == 1 && p.Cell(0, 0) == L"Alpha.txt", "A directory component matches through the full path");
    SetWindowTextW(p.search, L"Sketch board");
    Check(p.Count() == 2 && p.Cell(1, 1) == L"Sketch board", "Group titles are searchable");
    SetWindowTextW(p.search, L"not-found-9000");
    Check(p.Count() == 0 && !IsWindowEnabled(p.add) && Caption(p.hint) == Get(Id::DesktopGroupFilterNoMatch),
          "No matches show the empty hint and disable add");
    SetWindowTextW(p.search, L"");
    Check(p.SelectScope(2) && p.Count() == 1 && p.Cell(0, 0) == L"Loose.zip", "Loose-file scope excludes groups and staging");
    Check(p.SelectScope(1) && p.Count() == 1 && p.Cell(0, 0) == L"Budget.xlsx" &&
              p.Cell(0, 1) == Get(Id::DesktopQuickTray), "Staging supplies a fallback display name and its own section");
    if (!Check(p.SelectScope(3) && p.Count() == 2 && p.SelectAll(), "Native multi-selection in a group")) return;
    SetWindowTextW(p.name, L"  Review  ");
    SendMessageW(p.add, BM_CLICK, 0, 0);
    if (!Check(p.ProjectIs({kAlpha, kBeta}) && p.SelectedScope() == 4 && p.edits.size() == 1 &&
                   p.edits.back() == Get(Id::DesktopProjectNew),
               "Create a named project from two selected paths and switch to it")) return;
    Check(p.Fits(670) && p.Fits(420), "Wide and narrow project controls stay inside the client and do not overlap");
    Check(!GetWindowTextLengthW(p.search) && !GetWindowTextLengthW(p.name) &&
              p.Cell(0, 1) == L"C:\\PulseQA\\archive-42" && p.Cell(1, 1) == L"C:\\PulseQA",
          "Field hints never become input and the project detail column contains actual parent paths");
    ListView_SetItemState(p.list, -1, 0, LVIS_SELECTED);
    Check(!IsWindowEnabled(p.add) && !IsWindowEnabled(p.remove),
          "Clearing selection disables actions on a non-empty project");
    ListView_SetItemState(p.list, 0, LVIS_SELECTED, LVIS_SELECTED);
    Check(IsWindowEnabled(p.add) && IsWindowEnabled(p.remove), "Restoring selection reenables the actions");
    SetWindowTextW(p.name, L"review");
    SendMessageW(p.add, BM_CLICK, 0, 0);
    Check(p.ProjectIs({kAlpha, kBeta}) && p.edits.size() == 1, "Adding an existing member is a no-op");
    COMBOBOXINFO info{sizeof(info)};
    if (!Check(p.SelectScope(1) && GetComboBoxInfo(p.name, &info) && info.hwndItem, "Project name editor is reachable")) return;
    SendMessageW(info.hwndItem, WM_IME_STARTCOMPOSITION, 0, 0);
    SetWindowTextW(info.hwndItem, L"草稿");
    SendMessageW(info.hwndItem, WM_KEYDOWN, VK_RETURN, 0);
    SendMessageW(info.hwndItem, WM_KEYDOWN, VK_ESCAPE, 0);
    Check(IsWindowVisible(p.hwnd) && p.edits.size() == 1,
          "IME confirmation and cancellation cannot save a partial project name or dismiss the panel");
    SendMessageW(info.hwndItem, WM_IME_ENDCOMPOSITION, 0, 0);
    SetWindowTextW(info.hwndItem, L"REVIEW");
    SendMessageW(info.hwndItem, WM_KEYDOWN, VK_RETURN, 0);
    Check(p.ProjectIs({kAlpha, kBeta, kStaged}) && p.edits.size() == 2 && p.edits.back() == Get(Id::DesktopProjectAdd),
          "Enter adds staging to the existing case-insensitive project name");
    Check(p.DropFiles({kAlpha, L"c:/pulseqa/ARCHIVE-42/alpha.TXT", kExtra, kExtra}) &&
              p.ProjectIs({kAlpha, kBeta, kStaged, kExtra}) && p.edits.size() == 3,
          "A native file drop adds one new member and deduplicates path spelling variants");

    p.quick.Close();
    model::DesktopModelState recovered;
    if (!Check(model::DeserializeModelStateJson(model::SerializeModelStateJson(p.state), recovered) &&
                   recovered.projects == p.state.projects, "Project members survive the production JSON round-trip")) return;
    p.state = std::move(recovered);
    p.state.settings.dark_mode = false;
    if (!p.Open(0)) return;
    const auto light = ListView_GetBkColor(p.list);
    Check(GetRValue(dark) < GetRValue(light) && p.SelectedScope() == 4 && p.Count() == 4 &&
              p.Cell(3, 0) == L"Prototype.png" && p.Fits(420),
          "Reopen directly in the persisted project with a lighter list and narrow layout");
    SetWindowTextW(p.search, L"nothing-matches-this");
    Check(p.Count() == 0 && !IsWindowEnabled(p.add) && !IsWindowEnabled(p.remove),
          "A filtered-out project cannot remove or dissolve hidden members");
    SetWindowTextW(p.search, L"archive-42");
    if (!Check(p.Count() == 1 && IsWindowEnabled(p.remove), "Filter to the single project member to remove")) return;
    SendMessageW(p.remove, BM_CLICK, 0, 0);
    Check(p.ProjectIs({kBeta, kStaged, kExtra}) && p.edits.size() == 4 && p.edits.back() == Get(Id::DesktopProjectRemove),
          "Removing a filtered member leaves all other paths intact");
    if (!Check(p.Count() == 3 && p.SelectAll(), "Selection spans the remaining project members")) return;
    SendMessageW(p.remove, BM_CLICK, 0, 0);
    Check(p.ProjectIs({}) && p.Count() == 0 && IsWindowEnabled(p.remove) && Caption(p.remove) == Get(Id::DesktopProjectDelete),
          "Only an empty project offers the dissolve action");
    SendMessageW(p.remove, BM_CLICK, 0, 0);
    Check(p.state.projects.empty() && p.SelectedScope() == 0 && !IsWindowVisible(p.remove) &&
              p.edits.size() == 6 && p.edits.back() == Get(Id::DesktopProjectDelete),
          "Dissolving returns to all files and removes the project scope");
}

void Activation() {
    TestPanel p;
    if (!p.Open()) return;
    SetWindowTextW(p.search, L"Archive-42");
    SendMessageW(p.search, WM_KEYDOWN, VK_RETURN, 0);
    Check(p.opened == std::vector<std::wstring>{kAlpha} && !IsWindowVisible(p.hwnd),
          "Enter in the search field opens the current match and hides the panel");
    if (!p.Open() || !Check(p.SelectScope(1), "Reopen in staging for preview")) return;
    SendMessageW(p.list, WM_KEYDOWN, VK_SPACE, 0);
    Check(p.previewed == std::vector<std::wstring>{kStaged} && !IsWindowVisible(p.hwnd),
          "Space on the staged item invokes preview with the full path");
    if (!p.Open() || !Check(p.SelectScope(3) && p.SelectAll(), "Reopen and select the group for drag-out")) return;
    NMLISTVIEW drag{};
    drag.hdr = {p.list, kList, LVN_BEGINDRAG};
    drag.iItem = 0;
    SendMessageW(p.hwnd, WM_NOTIFY, kList, reinterpret_cast<LPARAM>(&drag));
    Check(p.hidden_on_drag && p.dragged == std::vector<std::wstring>{kAlpha, kBeta},
          "The drag notification hides the panel before handing both paths to the host");
    if (!p.Open()) return;
    SendMessageW(p.search, WM_KEYDOWN, VK_ESCAPE, 0);
    Check(!IsWindowVisible(p.hwnd) && p.opened.size() == 1 && p.previewed.size() == 1 && p.edits.empty(),
          "Escape dismisses without triggering open, preview or project edits");

    for (int i = 0; i < 1001; ++i) {
        auto& item = p.state.items.emplace_back();
        item.name = L"item-" + std::to_wstring(i) + L".txt";
        item.path = L"C:\\PulseQA\\" + item.name;
    }
    if (!p.Open()) return;
    if (!Check(p.SelectScope(1) && p.Count() == 1, "A large model can narrow to a single staged file")) return;
    SetWindowTextW(p.search, L"absent");
    Check(p.Count() == 0, "A small scope filters synchronously even in a large model");
    SetWindowTextW(p.search, L"");
    if (!Check(p.SelectScope(0) && p.Count() > 1000, "Clearing the scope restores all rows")) return;
    SetWindowTextW(p.search, L"Alpha");
    SetWindowTextW(p.search, L"item-987.txt");
    SendMessageW(p.search, WM_KEYDOWN, VK_RETURN, 0);
    Check(p.opened.size() == 2 && p.opened.back() == L"C:\\PulseQA\\item-987.txt" && !IsWindowVisible(p.hwnd),
          "Enter flushes the latest pending search on a list larger than 1000 items");
}

void DuplicateNames() {
    TestPanel p;
    p.state.projects.push_back({L"Review", {L"C:\\Draft.docx", L"\\\\server\\Design\\Draft.docx"}});
    if (!p.Open(0)) return;
    Check(p.Count() == 2 && p.Cell(0, 0) == p.Cell(1, 0) && p.Cell(0, 1) == L"C:\\" &&
              p.Cell(1, 1) == L"\\\\server\\Design",
          "Drive roots and UNC parents distinguish equal file names without opening either path");
    SetWindowTextW(p.search, L"review");
    Check(p.Count() == 2, "Project names remain searchable when rows display their parent directories");
}

void CaptureExamples() {
    if (!GetEnvironmentVariableW(L"PULSE_DESKTOP_PANEL_CAPTURE", nullptr, 0)) return;
    TestPanel p;
    pulse::l10n::SetLanguage(L"zh-CN");
    p.state.groups[0].title = L"设计文档";
    p.state.projects.push_back({L"十二月发布", {
        L"D:\\Design\\封面设计 · 第二版.fig", L"D:\\Design\\插图与图标.zip",
        L"D:\\Review\\评审记录.docx", L"D:\\Review\\打印样张.pdf",
        L"D:\\Design\\发布用图.png", L"D:\\Design\\项目进度.xlsx",
        L"D:\\Design\\调色参考.jpg", L"D:\\Design\\活动说明.txt"
    }});
    p.state.settings.dark_mode = true;
    if (!p.Open(0)) return;
    SetFocus(p.list);
    ListView_SetItemState(p.list, 1, LVIS_SELECTED, LVIS_SELECTED);
    Check(ListView_GetSelectedCount(p.list) == 2 && test::CapturePanel(p.hwnd, L"quick-dark.bmp"),
          "Capture the dark project panel with two selected members");
    p.quick.Close();
    p.state.settings.dark_mode = false;
    if (!p.Open(0)) return;
    SetWindowTextW(p.search, L"Design");
    SetFocus(p.search);
    Check(p.Count() == 6 && test::CapturePanel(p.hwnd, L"quick-light.bmp"),
          "Capture a filtered project in light mode");
    SetWindowTextW(p.search, L"");
    SetFocus(p.add);
    Check(p.Fits(420) && test::CapturePanel(p.hwnd, L"quick-narrow.bmp"),
          "Capture the narrow project with keyboard focus on the primary action");
    SetWindowTextW(p.search, L"无匹配项");
    Check(!p.Count() && !IsWindowEnabled(p.remove) && test::CapturePanel(p.hwnd, L"quick-empty.bmp"),
          "Capture the empty search state and disabled controls");
}

constexpr std::wstring_view kDesktopPrefix = L"PulseQuickAccessQA-";

int Run(std::wstring_view expected) {
    wchar_t actual[128]{};
    DWORD bytes = 0;
    const auto desktop = GetThreadDesktop(GetCurrentThreadId());
    if (!desktop || !expected.starts_with(kDesktopPrefix) ||
        !GetUserObjectInformationW(desktop, UOI_NAME, actual, sizeof(actual), &bytes) || actual != expected) {
        std::puts("[FAIL] Child is not on its designated private desktop");
        return 2;
    }
    if (!SetThreadDesktop(desktop)) {
        std::printf("[FAIL] SetThreadDesktop failed (error %lu)\n", GetLastError());
        return 2;
    }
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(hr)) {
        std::printf("[FAIL] COM initialization failed (0x%08lx)\n", static_cast<unsigned long>(hr));
        return 2;
    }
    pulse::l10n::Initialize(GetModuleHandleW(nullptr), L"en-US");
    ProjectsAndFiltering();
    Activation();
    DuplicateNames();
    CaptureExamples();
    Check(!FindWindowW(L"Pulse.Desktop.QuickAccess", nullptr),
          "Quick access destroys its windows, including the last hidden panel, before GUI teardown");
    CoUninitialize();
    return failures ? 1 : 0;
}

struct ProcessHandle {
    HANDLE value = nullptr;
    ~ProcessHandle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

struct WindowAudit {
    DWORD child;
    unsigned visited = 0;
    unsigned remaining = 0;
};

BOOL CALLBACK InspectWindow(HWND window, LPARAM data) {
    auto& audit = *reinterpret_cast<WindowAudit*>(data);
    ++audit.visited;
    DWORD pid = 0;
    const auto tid = GetWindowThreadProcessId(window, &pid);
    if (pid == audit.child || pid == GetCurrentProcessId()) {
        wchar_t cls[128]{};
        GetClassNameW(window, cls, 128);
        std::printf("  remaining window process=%lu thread=%lu class=%ls visible=%d\n",
                    pid, tid, cls, IsWindowVisible(window));
        ++audit.remaining;
    }
    return TRUE;
}

bool InspectAfterExit(HDESK desktop, std::wstring_view name, DWORD child) {
    WindowAudit audit{child};
    SetLastError(ERROR_SUCCESS);
    const bool enumerated = EnumDesktopWindows(desktop, InspectWindow, reinterpret_cast<LPARAM>(&audit)) != FALSE;
    const DWORD error = GetLastError();
    if (enumerated) return audit.remaining == 0;
    std::printf("  EnumDesktopWindows returned zero (error=%lu visited=%u)\n", error, audit.visited);
    if (audit.visited || (error != ERROR_SUCCESS && error != ERROR_INVALID_HANDLE)) return false;

    // An empty desktop can produce no enumeration callbacks and a zero return. Verify the
    // actual window tree on a fresh, non-COM thread before accepting that result.
    bool empty = false;
    std::thread inspect([&] {
        wchar_t actual[128]{};
        DWORD bytes = 0;
        if (!SetThreadDesktop(desktop) ||
            !GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, actual, sizeof(actual), &bytes) ||
            actual != name) {
            std::printf("  Could not bind the inspection thread to the test desktop (error=%lu)\n", GetLastError());
            return;
        }
        const HWND root = GetDesktopWindow();
        if (!root || !IsWindow(root)) {
            std::puts("  Invalid private desktop window");
            return;
        }
        SetLastError(ERROR_SUCCESS);
        const HWND first = GetWindow(root, GW_CHILD);
        const DWORD lookup_error = GetLastError();
        std::printf("  Verified private desktop root=%p first child=%p lookup error=%lu\n",
                    static_cast<void*>(root), static_cast<void*>(first), lookup_error);
        empty = !first && lookup_error == ERROR_SUCCESS;
    });
    inspect.join();
    return empty;
}

// Windows text services may keep their own input-indicator thread on the GUI desktop
// after the panel and its creating thread exit. Let the entire GUI process finish first.
int RunChild(HDESK desktop, std::wstring& name) {
    wchar_t exe[32768]{};
    const DWORD n = GetModuleFileNameW(nullptr, exe, ARRAYSIZE(exe));
    if (!n || n >= ARRAYSIZE(exe)) {
        std::puts("[FAIL] Cannot resolve the test program");
        return 2;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    ProcessHandle reader, writer, input;
    input.value = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (input.value == INVALID_HANDLE_VALUE || !CreatePipe(&reader.value, &writer.value, &sa, 0) ||
        !SetHandleInformation(reader.value, HANDLE_FLAG_INHERIT, 0)) {
        std::printf("[FAIL] Test output pipe failed (error %lu)\n", GetLastError());
        return 2;
    }
    STARTUPINFOW start{sizeof(start)};
    start.lpDesktop = name.data();
    start.dwFlags = STARTF_USESTDHANDLES;
    start.hStdInput = input.value;
    start.hStdOutput = start.hStdError = writer.value;
    auto command = L"\"" + std::wstring(exe) + L"\" --private-quick-access " + name;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(exe, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &start, &process)) {
        std::printf("[FAIL] Starting private test process failed (error %lu)\n", GetLastError());
        return 2;
    }
    CloseHandle(process.hThread);
    CloseHandle(writer.value);
    writer.value = nullptr;
    char buffer[4096]{};
    DWORD count = 0;
    while (ReadFile(reader.value, buffer, sizeof(buffer), &count, nullptr)) {
        std::fwrite(buffer, 1, count, stdout);
    }
    const bool read_ok = GetLastError() == ERROR_BROKEN_PIPE;
    DWORD code = 2;
    const bool exited = WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0 &&
                        GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hProcess);
    if (!read_ok || !exited || code) {
        std::printf("[FAIL] Private GUI test exit=%lu output_ok=%d\n", code, read_ok);
        return 2;
    }
    return Check(InspectAfterExit(desktop, name, process.dwProcessId),
                 "No test or text-service windows remain on the private desktop") ? 0 : 2;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 3 && std::wstring_view(argv[1]) == L"--private-quick-access") return Run(argv[2]);
    const auto original = GetThreadDesktop(GetCurrentThreadId());
    if (!original) {
        std::printf("[FAIL] GetThreadDesktop failed (error %lu)\n", GetLastError());
        return 2;
    }
    auto name = std::wstring(kDesktopPrefix) + std::to_wstring(GetCurrentProcessId()) + L"-" +
                std::to_wstring(GetTickCount64());
    // Keep the closing thread on its original desktop.
    HDESK desktop = nullptr;
    std::thread creator([&] {
        desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
        if (!desktop) std::printf("[FAIL] CreateDesktopW failed (error %lu)\n", GetLastError());
    });
    creator.join();
    if (!desktop) return 2;
    const int result = RunChild(desktop, name);
    const bool unchanged = Check(GetThreadDesktop(GetCurrentThreadId()) == original,
                                 "The closing thread kept its original desktop");
    if (!CloseDesktop(desktop)) {
        std::printf("[FAIL] CloseDesktop failed (error %lu)\n", GetLastError());
        WindowAudit audit{};
        EnumDesktopWindows(desktop, InspectWindow, reinterpret_cast<LPARAM>(&audit));
        return 2;
    }
    std::puts("[PASS] Closed the private desktop handle");
    return unchanged ? result : 2;
}
