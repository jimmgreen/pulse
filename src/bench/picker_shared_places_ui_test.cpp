#include "picker_places_test_api.h"
#include "picker_interaction_test_api.h"
#include "picker_view_switch_test_api.h"
#include "../ui/folder_picker_dialog.h"
#include "../ui/browser_selection.h"
#include "../app/app_model.h"
#include "../app/browser_sidebar.h"
#include "../app/places.h"
#include "../app/picker_places_commands.h"
#include "../app/entry_group.h"
#include "../common/json_utils.h"
#include "../common/utf8_file.h"
#include "../common/picker_places_snapshot.h"
#include "../common/localization.h"
#include "../common/windows_compat.h"
#include <algorithm>
#include <shobjidl.h>
#include <commctrl.h>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace {
using namespace pulse::ui;
namespace places = pulse::picker_places;
namespace fs = std::filesystem;

bool Send(HWND window, UINT message, WPARAM wparam = 0, LPARAM lparam = 0, DWORD_PTR* reply = nullptr) {
    DWORD_PTR result = 0;
    const bool okay = SendMessageTimeoutW(window, message, wparam, lparam,
        SMTO_ABORTIFHUNG | SMTO_BLOCK, 5000, &result) != 0;
    if (reply) *reply = result;
    return okay;
}
template<class Predicate> bool Until(Predicate predicate, const std::atomic<bool>& done) {
    const auto deadline = GetTickCount64() + 8000;
    while (!done && GetTickCount64() < deadline) {
        if (predicate()) return true;
        Sleep(20);
    }
    return false;
}
bool PointFor(HWND window, PickerPlacesTestPoint::Kind kind, const std::wstring& path, POINT& point) {
    PickerPlacesTestPoint query{kind, path.c_str(), {}};
    DWORD_PTR result = 0;
    if (!Send(window, kPickerPlacesTestPointMessage, 0, reinterpret_cast<LPARAM>(&query), &result) || !result) return false;
    point = query.point;
    return true;
}
LPARAM Position(POINT point) { return MAKELPARAM(point.x, point.y); }
bool Click(HWND window, POINT point, DWORD modifiers = 0) {
    return Send(window, WM_LBUTTONDOWN, MK_LBUTTON | modifiers, Position(point)) &&
        Send(window, WM_LBUTTONUP, modifiers, Position(point));
}
bool Drag(HWND window, POINT source, POINT target, DWORD modifiers = 0, bool cancel = false) {
    if (!Send(window, WM_LBUTTONDOWN, MK_LBUTTON | modifiers, Position(source)) ||
        !Send(window, WM_MOUSEMOVE, MK_LBUTTON | modifiers, Position({source.x + 16, source.y + 16})) ||
        !Send(window, WM_MOUSEMOVE, MK_LBUTTON | modifiers, Position(target))) return false;
    if (cancel && !Send(window, WM_KEYDOWN, VK_ESCAPE)) return false;
    return Send(window, WM_LBUTTONUP, modifiers, Position(target));
}
struct Keyboard {
    DWORD target = 0;
    bool attached = false;
    BYTE saved[256]{};
    explicit Keyboard(HWND window) {
        target = GetWindowThreadProcessId(window, nullptr);
        attached = AttachThreadInput(GetCurrentThreadId(), target, TRUE) != FALSE;
        GetKeyboardState(saved);
    }
    bool Control(bool pressed) {
        BYTE state[256]{};
        std::copy(std::begin(saved), std::end(saved), std::begin(state));
        state[VK_CONTROL] = state[VK_LCONTROL] = pressed ? 0x80 : 0;
        return attached && SetKeyboardState(state);
    }
    ~Keyboard() { SetKeyboardState(saved); if (attached) AttachThreadInput(GetCurrentThreadId(), target, FALSE); }
};
struct State {
    std::mutex mutex;
    places::Snapshot shared;
    PickerDialogSnapshot dialog;
    unsigned calls = 0;
};
// Exercise the real bounded request, decoder and owner without registering a
// desktop application or publishing a mapping over the user's Pulse instance.
struct TestPlacesEndpoint {
    pulse::AppState& owner;
    std::function<void()> publish;
    static LRESULT CALLBACK Handle(HWND w, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR ref) {
        if (msg != WM_COPYDATA) return DefSubclassProc(w, msg, wp, lp);
        auto& self = *reinterpret_cast<TestPlacesEndpoint*>(ref);
        const auto* data = reinterpret_cast<const COPYDATASTRUCT*>(lp);
        if (!pulse::HandlePickerManagePlaces(self.owner, data)) return FALSE;
        self.publish();
        return TRUE;
    }
    TestPlacesEndpoint(pulse::AppState& state, std::function<void()> update) : owner(state), publish(std::move(update)) {
        owner.isolatedTest = true;
        owner.hwnd = CreateWindowExW(0, L"STATIC", L"Pulse test sidebar owner", WS_OVERLAPPEDWINDOW,
                                      40, 40, 720, 500, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (owner.hwnd) SetWindowLongPtrW(owner.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&owner));
        if (!owner.hwnd || !SetWindowSubclass(owner.hwnd, Handle, 1, reinterpret_cast<DWORD_PTR>(this))) {
            if (owner.hwnd) DestroyWindow(owner.hwnd);
            owner.hwnd = nullptr;
            throw std::runtime_error("isolated picker places endpoint");
        }
    }
    ~TestPlacesEndpoint() {
        RemoveWindowSubclass(owner.hwnd, Handle, 1);
        SetWindowLongPtrW(owner.hwnd, GWLP_USERDATA, 0);
        DestroyWindow(owner.hwnd);
        owner.hwnd = nullptr;
    }
};
struct TestTagDirectory {
    std::wstring original;
    explicit TestTagDirectory(const fs::path& dir) {
        const auto n = GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", nullptr, 0);
        if (n) {
            original.resize(n);
            original.resize(GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", original.data(), n));
        }
        fs::create_directories(dir);
        if (!SetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", dir.c_str())) throw std::runtime_error("tag data root");
    }
    ~TestTagDirectory() {
        SetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", original.empty() ? nullptr : original.c_str());
    }
};

struct Fixture {
    fs::path parent = fs::absolute(L"bench_data").lexically_normal();
    fs::path root = parent / (L"picker-shared-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    Fixture() {
        fs::create_directories(root / L"source");
        fs::create_directories(root / L"destination");
        fs::create_directories(root / L"elsewhere");
        for (const auto* relative : {L"source\\alpha.txt", L"source\\beta.txt", L"elsewhere\\favorite.txt"}) {
            std::ofstream file(root / relative, std::ios::binary);
            file << "picker shared places regression\n";
            if (!file) throw std::runtime_error("cannot create isolated picker fixture");
        }
    }
    ~Fixture() {
        if (root.parent_path() == parent && root.filename().wstring().starts_with(L"picker-shared-")) {
            std::error_code error; fs::remove_all(root, error);
        }
    }
};

bool Run(FolderPickerSpec spec, State& state, const std::function<bool(HWND, const std::atomic<bool>&)>& drive,
         const std::wstring& expected = {}) {
    std::atomic<HWND> ready{nullptr};
    std::atomic<bool> done{false};
    std::atomic<int> last_event{-1};
    bool driven = false;
    wchar_t capture_base[32768]{};
    static unsigned capture_number = 0;
    std::wstring capture;
    const DWORD capture_length = GetEnvironmentVariableW(L"PULSE_PICKER_TEST_SNAPSHOT", capture_base, 32768);
    if (capture_length && capture_length < 32768)
        capture = std::wstring(capture_base) + L"-shared-" + std::to_wstring(++capture_number) + L".png";
    HANDLE cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!cancel) return false;
    HWND owner = CreateWindowExW(0, L"STATIC", L"Pulse picker shared places test", WS_OVERLAPPEDWINDOW,
        160, 160, 900, 640, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!owner) { CloseHandle(cancel); return false; }
    // Consume any launcher SW_HIDE once, then present a real host like a takeover.
    ShowWindow(owner, SW_HIDE);
    ShowWindow(owner, SW_SHOWNOACTIVATE);
    UpdateWindow(owner);
    spec.cancel_event = cancel;
    spec.on_ready = [&](HWND window) { ready = window; return S_OK; };
    spec.read_shared_places = [&] { std::lock_guard lock(state.mutex); return state.shared; };
    spec.add_shared_favorites = [&](const std::vector<places::StarredItem>& items, const std::wstring& group) {
        std::lock_guard lock(state.mutex);
        ++state.calls;
        for (auto item : items) {
            if (std::none_of(state.shared.starred_items.begin(), state.shared.starred_items.end(),
                [&](const auto& old) { return _wcsicmp(old.path.c_str(), item.path.c_str()) == 0; })) {
                item.group = group;
                state.shared.starred_items.push_back(std::move(item));
            }
        }
        return true;
    };
    spec.on_dialog_event = [&](HWND, PickerDialogEvent event, const PickerDialogSnapshot& snapshot, const std::wstring&) {
        last_event = static_cast<int>(event);
        std::lock_guard lock(state.mutex); state.dialog = snapshot; return S_OK;
    };
    const HDESK desktop = GetThreadDesktop(GetCurrentThreadId());
    std::thread driver([&] {
        if (SetThreadDesktop(desktop) && Until([&] { return ready.load() != nullptr; }, done)) {
            HWND window = ready;
            try { driven = drive(window, done); } catch (...) { driven = false; }
            if (driven && !expected.empty()) {
                const auto deadline = GetTickCount64() + 8000;
                while (!done && IsWindow(window) && GetTickCount64() < deadline) Sleep(15);
            }
            if (!capture.empty() && IsWindow(window)) {
                SetPropW(window, L"Pulse.PickerTestSnapshot", const_cast<wchar_t*>(capture.c_str()));
                // A busy composition queue can defer WM_PAINT to the next frame.
                Until([&] {
                    if (!IsWindow(window)) return true;
                    InvalidateRect(window, nullptr, FALSE);
                    Send(window, WM_PAINT);
                    return !GetPropW(window, L"Pulse.PickerTestSnapshot");
                }, done);
                RemovePropW(window, L"Pulse.PickerTestSnapshot");
            }
            if (IsWindow(window)) PostMessageW(window, WM_CLOSE, 0, 0);
        }
        SetEvent(cancel);
    });
    const auto outcome = ShowFilePickerDetailed(owner, spec, false, {0.0f, 0.47f, 0.83f, 1.0f});
    done = true;
    driver.join();
    DestroyWindow(owner);
    CloseHandle(cancel);
    const bool matched = expected.empty() ? outcome.status == FilePickerStatus::Cancelled :
        outcome.status == FilePickerStatus::Accepted && outcome.result.paths.size() == 1 &&
            SamePickerPath(outcome.result.paths.front(), expected);
    if (!driven || !matched)
        std::printf("[DETAIL] driven=%d ready=%p status=%d error=%lu last_event=%d\n", driven, ready.load(), static_cast<int>(outcome.status), outcome.error, last_event.load());
    return driven && matched;
}
}

int RunPickerSharedPlacesUiTest() {
    // Like picker_layout_ui_test, use the displayed desktop: readiness requires
    // an actual composed frame, which an inactive CreateDesktop cannot provide.
    // Only process-owned windows and the isolated fixture are driven below.
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(com)) return 3;
    pulse::compat::EnableDpiAwareness();
    pulse::l10n::Initialize(GetModuleHandleW(nullptr), L"en-US");
    int failures = 0;
    auto check = [&](const char* label, bool okay) {
        std::printf("[%s] %s\n", okay ? "PASS" : "FAIL", label); std::fflush(stdout);
        if (!okay) ++failures;
    };
    try {
        Fixture fixture;
        const auto source = (fixture.root / L"source").wstring();
        const auto alpha = (fixture.root / L"source" / L"alpha.txt").wstring();
        const auto beta = (fixture.root / L"source" / L"beta.txt").wstring();
        const auto destination = (fixture.root / L"destination").wstring();
        const auto favorite = (fixture.root / L"elsewhere" / L"favorite.txt").wstring();
        State state;
        state.shared.shared_available = true;
        state.shared.workspaces.push_back({destination, L"Test workspace", 0x4CC2FF});
        state.shared.starred_items.push_back({favorite, 1, {}});
        FolderPickerSpec spec;
        spec.pulse_painted_plain_child = true;
        spec.mode = PickerMode::File; spec.initial_path = source; spec.allow_multiselect = true;
        {
            // Compare the tab path with the same projection the picker uses.
            auto files = std::make_shared<std::vector<pulse::fs::DirEntry>>(7);
            auto groups = std::make_shared<ListGroups>(3);
            (*groups)[0].first = 0; (*groups)[0].count = 1;
            (*groups)[1].first = 1; (*groups)[1].count = 2; (*groups)[1].collapsed = true;
            (*groups)[2].first = 3; (*groups)[2].count = 2;
            PaneViewModel view;
            view.snapshot = files;
            view.view_mode = ViewMode::Details;
            view.filter_map = std::make_shared<PaneViewModel::FilterMap>(PaneViewModel::FilterMap{0, 1, 3, 5, 6});
            view.groups = groups;
            pulse::app::Tab tab;
            tab.snapshot = files;
            tab.SelectOnly(0);
            tab.SelectRange(0, 6, &view);
            std::unordered_set<int> selected;
            int anchor = 0;
            const auto selectable = [](int) { return true; };
            const auto range = [&](int start, int end, bool add) {
                return browser::SelectRange(selected, anchor, start, end, &view, add, selectable);
            };
            check("both browsers skip filtered and collapsed rows", range(0, 6, false) &&
                  selected == std::unordered_set<int>{0, 5, 6} && tab.selected == selected);
            anchor = 3;
            check("collapsed anchor restarts at the target", range(3, 5, false) && anchor == 5 &&
                  selected == std::unordered_set<int>{5});
            check("Ctrl+Shift extends selection without adding invisible rows", range(0, 0, true) &&
                  selected == std::unordered_set<int>{0, 5});
            check("invisible target cannot erase a live selection", !range(0, 1, false) &&
                  selected == std::unordered_set<int>{0, 5});
            check("placeholder rows are not selected", browser::SelectRange(selected, anchor, 0, 6, &view,
                false, [](int row) { return row != 5; }) && selected == std::unordered_set<int>{0, 6});
            check("single-select ignores range and toggle modifiers", browser::Gesture(false, true, true) ==
                browser::Selection::Replace);
        }
        {
            pulse::app::SidebarModel sidebar;
            pulse::app::SidebarEntry builtin;
            builtin.builtin = 0;
            builtin.path = source;
            builtin.label = L"Built-in";
            sidebar.quick_access.push_back(builtin);
            pulse::app::PlacesCatalog catalog;
            catalog.quick_access_paths = {destination};
            const auto visible = pulse::app::BuildBrowserSidebar(sidebar, &catalog, 0);
            const auto hidden = pulse::app::BuildBrowserSidebar(sidebar, &catalog, 1);
            check("shared sidebar suppresses hidden built-ins and keeps custom pins",
                  visible.access.items.size() == 2 && hidden.access.items.size() == 1 &&
                  hidden.access.items.front().path == destination);
        }
        {
            const auto pin = (fixture.root / L"pin").wstring();
            const auto old = (fixture.root / L"old").wstring();
            fs::create_directories(pin);
            fs::create_directories(old);
            state.shared.folders = {{old, L"Old tab", true, true}};
            state.shared.quick_access_available = true;
            state.shared.quick_access = {{pin, L"Pinned folder", false, true}};
            check("ordered sidebar pins take priority over the open-tab history", Run(spec, state,
                [&](HWND window, const auto& done) {
                    POINT point{};
                    return Until([&] { return PointFor(window, PickerPlacesTestPoint::Kind::Sidebar, pin, point); }, done) &&
                        !PointFor(window, PickerPlacesTestPoint::Kind::Sidebar, old, point);
                }));
            state.shared.quick_access.clear();
            check("an explicitly empty sidebar does not repopulate from history", Run(spec, state,
                [&](HWND window, const auto& done) {
                    POINT point{};
                    return Until([&] { return PointFor(window, PickerPlacesTestPoint::Kind::Row, alpha, point); }, done) &&
                        !PointFor(window, PickerPlacesTestPoint::Kind::Sidebar, old, point);
                }));
            state.shared.quick_access_available = false;
            state.shared.folders.clear();
        }
        {
            using K = PickerPlacesTestPoint::Kind;
            using Action = places::ManagePlacesAction;
            auto owner = std::make_unique<pulse::AppState>();
            owner->places.persist = false;
            owner->ctxMenuPrefs.persist = false;
            owner->sidebarQuickAccessHiddenMask = 0;
            constexpr int desktop = static_cast<int>(pulse::app::BuiltinQuickAccess::Desktop);
            pulse::app::SidebarEntry builtin;
            builtin.builtin = desktop;
            builtin.path = destination;
            builtin.label = L"Desktop";
            owner->sidebar.quick_access.push_back(builtin);
            State live;
            live.shared.shared_available = live.shared.quick_access_available = live.shared.sidebar_actions_available = true;
            const auto publish = [&] {
                live.shared.quick_access.clear();
                auto locations = pulse::app::BuildBrowserSidebar(owner->sidebar, &owner->places, owner->sidebarQuickAccessHiddenMask);
                for (const auto& entry : locations.access.items)
                    live.shared.quick_access.push_back({entry.path, entry.label, false, true});
            };
            const auto folder = (fixture.root / L"source" / L"quick-target").wstring();
            fs::create_directories(folder);
            const auto network = (fixture.root / L"network").wstring();
            fs::create_directories(network);
            live.shared.networks = {{network, L"Test network"}};
            publish();
            auto picker = spec;
            TestPlacesEndpoint endpoint(*owner, [&] {
                std::lock_guard lock(live.mutex);
                ++live.calls;
                publish();
            });
            live.shared.endpoint = owner->hwnd;
            live.shared.endpoint_pid = GetCurrentProcessId();
            check("open: cancel and file drops leave pins unchanged, folder drag pins without moving", Run(picker, live,
                [&](HWND w, const auto& done) {
                    POINT quick{}, row{}, file{}, target{};
                    if (!Until([&] { return PointFor(w, K::Row, folder, row) && PointFor(w, K::Row, alpha, file) &&
                        PointFor(w, K::QuickHeader, {}, quick) && PointFor(w, K::QuickRow, destination, target); }, done)) return false;
                    if (!Drag(w, row, quick, 0, true) || !Drag(w, file, quick)) return false;
                    { std::lock_guard lock(live.mutex); if (live.calls) return false; }
                    return Drag(w, row, quick) && Until([&] { return PointFor(w, K::QuickRow, folder, target); }, done) &&
                        fs::is_directory(folder) && fs::is_regular_file(alpha);
                }) && live.calls == 1 && owner->places.IsQuickAccessPinned(folder));
            picker.mode = PickerMode::Save;
            picker.allow_multiselect = false;
            picker.filename = L"example.txt";
            check("save: quick access keeps order, supports drag before a built-in and independent network collapse",
                Run(picker, live, [&](HWND w, const auto& done) {
                    POINT from{}, to{}, head{}, net{};
                    if (!Until([&] { return PointFor(w, K::QuickRow, folder, from) &&
                        PointFor(w, K::QuickRow, destination, to); }, done) || from.y <= to.y ||
                        !Drag(w, from, to) || !Until([&] { return PointFor(w, K::QuickRow, folder, from) &&
                            PointFor(w, K::QuickRow, destination, to) && from.y < to.y; }, done)) return false;
                    return PointFor(w, K::NetworkHeader, {}, head) && PointFor(w, K::Sidebar, network, net) &&
                        Click(w, head) && Until([&] { return !PointFor(w, K::Sidebar, network, net) &&
                            PointFor(w, K::QuickRow, folder, from); }, done);
                }) && live.calls == 2);
            check("mixed extended and display paths resolve to the same pin when reordering",
                pulse::MoveQuickAccessRelative(*owner, folder, destination, true) &&
                pulse::MoveQuickAccessRelative(*owner, L"\\\\?\\" + folder, destination, false));
            check("unpin hides a built-in without dropping other pins, and stale reorder is rejected",
                pulse::ApplyPickerSidebarAction(*owner, {Action::UnpinQuickAccess, {destination}, {}, {}}) &&
                (owner->sidebarQuickAccessHiddenMask & (1u << desktop)) && owner->places.IsQuickAccessPinned(folder) &&
                !pulse::ApplyPickerSidebarAction(*owner, {Action::QuickBefore, {folder, destination}, {}, {}}));
            check("pin restores a hidden built-in without a duplicate catalog entry",
                pulse::ApplyPickerSidebarAction(*owner, {Action::PinQuickAccess, {destination}, {}, {}}) &&
                !(owner->sidebarQuickAccessHiddenMask & (1u << desktop)) && !owner->places.IsQuickAccessPinned(destination));
            if (!owner->compositor.Init(owner->hwnd)) throw std::runtime_error("sidebar editor compositor");
            check("the picker opens the actual Pulse tag manager and quick-access editor and survives both cancellations",
                Run(picker, live, [&](HWND w, const auto& done) {
                    const auto popup = [&](const wchar_t* expected) {
                        struct Match { HWND owner; const wchar_t* name; HWND found; } match{wcscmp(expected, L"PulseFluentMenu") == 0 ? nullptr : owner->hwnd, expected, nullptr};
                        EnumThreadWindows(GetWindowThreadProcessId(w, nullptr), [](HWND candidate, LPARAM value) -> BOOL {
                            auto& m = *reinterpret_cast<Match*>(value);
                            wchar_t name[96]{};
                            GetClassNameW(candidate, name, 96);
                            if (IsWindowVisible(candidate) && wcscmp(m.name, name) == 0 && (!m.owner || GetWindow(candidate, GW_OWNER) == m.owner))
                                m.found = candidate;
                            return TRUE;
                        }, reinterpret_cast<LPARAM>(&match));
                        return match.found;
                    };
                    const auto close = [&](const wchar_t* name) {
                        HWND panel = nullptr;
                        if (!Until([&] { return (panel = popup(name)) != nullptr; }, done)) {
                            std::printf("[DETAIL] panel did not open: %ls\\n", name); return false;
                        }
                        return PostMessageW(panel, WM_KEYDOWN, VK_ESCAPE, 0) &&
                            Until([&] { return !IsWindow(panel); }, done);
                    };
                    POINT hit{};
                    if (!Until([&] { return PointFor(w, K::Sidebar, pulse::app::MakeTagManagerPath(), hit); }, done) ||
                        !PostMessageW(w, WM_LBUTTONDOWN, MK_LBUTTON, Position(hit)) ||
                        !PostMessageW(w, WM_LBUTTONUP, 0, Position(hit)) || !close(L"PulseTagManager")) return false;
                    if (!PointFor(w, K::QuickRow, folder, hit) || !PostMessageW(w, WM_RBUTTONUP, 0, Position(hit))) return false;
                    HWND menu = nullptr;
                    if (!Until([&] {
                        menu = popup(L"PulseFluentMenu");
                        return menu && GetWindowThreadProcessId(menu, nullptr) == GetWindowThreadProcessId(w, nullptr);
                    }, done) || !PostMessageW(menu, WM_KEYDOWN, 'E', 0) || !close(L"PulseQuickAccessEditor")) return false;
                    wchar_t name[80]{};
                    return Send(GetDlgItem(w, 102), WM_GETTEXT, std::size(name), reinterpret_cast<LPARAM>(name)) &&
                        name == picker.filename && PointFor(w, K::QuickRow, folder, hit);
                }));
            const auto elsewhere = (fixture.root / L"elsewhere").wstring();
            check("favorite order follows paths, not stale row offsets",
                owner->places.ToggleStarred(folder, pulse::app::PlaceItemKind::Folder) &&
                owner->places.ToggleStarred(elsewhere, pulse::app::PlaceItemKind::Folder) &&
                pulse::ApplyPickerSidebarAction(*owner, {Action::FavoriteBefore, {elsewhere, folder}, {}, {}}) &&
                owner->places.FindStarred(elsewhere) == owner->places.starred_items.data() &&
                pulse::ApplyPickerSidebarAction(*owner, {Action::FavoriteAfter, {elsewhere, folder}, {}, {}}) &&
                owner->places.FindStarred(folder) == owner->places.starred_items.data());
            const std::wstring unc = LR"(\\example.invalid\picker-test)";
            check("Pulse network pins can be named and unpinned without changing an imported location",
                pulse::ApplyPickerSidebarAction(*owner, {Action::PinNetwork, {unc}, {}, {}}) &&
                pulse::ApplyPickerSidebarAction(*owner, {Action::RenameNetwork, {unc}, {}, L"Alias"}) &&
                owner->places.networks.front().name == L"Alias" &&
                !pulse::ApplyPickerSidebarAction(*owner, {Action::RenameNetwork, {unc + L"-other"}, {}, L"Other"}) &&
                pulse::ApplyPickerSidebarAction(*owner, {Action::UnpinNetwork, {unc}, {}, {}}) && owner->places.networks.empty());
            picker.native_options |= FOS_HIDEPINNEDPLACES;
            check("caller can still hide quick access, network and favorites", Run(picker, live,
                [&](HWND w, const auto& done) {
                    POINT pt{};
                    return Until([&] { return PointFor(w, K::Row, alpha, pt); }, done) &&
                        !PointFor(w, K::QuickHeader, {}, pt) && !PointFor(w, K::NetworkHeader, {}, pt) &&
                        !PointFor(w, K::FavoriteHeader, {}, pt);
                }));
            fs::remove(folder);
        }
        {
            const auto folder = fixture.root / L"tag-data";
            TestTagDirectory isolate(folder);
            const auto quoted = [](const std::wstring& value) {
                std::wstring escaped;
                pulse::json::Escape(value, escaped);
                return L"\"" + escaped + L"\"";
            };
            const auto hidden = (fixture.root / L"elsewhere" / L"hidden.txt").wstring();
            const auto wrong_type = (fixture.root / L"elsewhere" / L"wrong.jpg").wstring();
            std::ofstream(fs::path(hidden)) << "hidden";
            std::ofstream(fs::path(wrong_type)) << "other format";
            const auto places_path = (folder / L"places.json").wstring();
            const auto tags_path = (folder / L"tags.json").wstring();
            const std::wstring initial =
                LR"({"tags_generation":"1","tag_sidebar_mode":0,"tag_groups":[{"id":"work","name":"Projects","collapsed":true}]})";
            const std::wstring tags = std::wstring(LR"({"tags_generation":"2","version":3,"tags":[)") +
                LR"({"id":"first","name":"Review","rgb":0x00AACC,"fav":1,"paths":[)" + quoted(favorite) + L"," +
                quoted(destination) + LR"(]},{"id":"second","name":"设计","rgb":0xF97316,"group":"work","paths":[)" +
                quoted(favorite) + L"," + quoted(hidden) + L"," + quoted(wrong_type) + L"," +
                quoted(hidden + L".missing.txt") + L"]}]}";
            if (!SetFileAttributesW(hidden.c_str(), FILE_ATTRIBUTE_HIDDEN) ||
                !pulse::WriteUtf8FileAtomic(places_path, initial) || !pulse::WriteUtf8FileAtomic(tags_path, tags))
                throw std::runtime_error("write isolated tags");
            const auto catalog = pulse::app::PlacesCatalog::ReadOnlyTags(folder.wstring());
            const auto* memberships = catalog ? catalog->TagIndicesForPath(favorite) : nullptr;
            check("picker reads both memberships, priority, colors and saved tag group state",
                memberships && memberships->size() == 2 && catalog->FavoriteTagIndex(1) == 0 &&
                catalog->tags[1].rgb == 0xF97316 && catalog->tag_groups.size() == 1 && catalog->tag_groups[0].collapsed);
            using K = PickerPlacesTestPoint::Kind;
            const auto point = [](HWND w, K kind, const std::wstring& path, POINT& hit, const auto& done) {
                const bool found = Until([&] { return PointFor(w, kind, path, hit); }, done);
                if (!found) std::printf("[DETAIL] point timeout kind=%d\n", static_cast<int>(kind));
                return found;
            };
            const auto review = pulse::app::MakeTagPath(L"first");
            const auto design = pulse::app::MakeTagPath(L"second");
            const auto work = pulse::app::MakeTagGroupPath(L"work");
            auto picker = spec;
            picker.allow_multiselect = false;
            picker.filters = {{L"Text", L"*.txt"}};
            State isolated;
            isolated.shared.shared_available = true;
            check("tag group folds locally, cross-directory file also found via secondary tag, respect type and hidden",
                Run(picker, isolated, [&](HWND w, const auto& done) {
                    POINT hit{};
                    if (!point(w, K::Sidebar, work, hit, done) || PointFor(w, K::Sidebar, design, hit) ||
                        !Click(w, hit) || !point(w, K::Sidebar, design, hit, done) || !Click(w, hit) ||
                        !point(w, K::TagResult, favorite, hit, done)) return false;
                    return !PointFor(w, K::TagResult, wrong_type, hit) && !PointFor(w, K::TagResult, hidden, hit) &&
                        !PointFor(w, K::TagResult, hidden + L".missing.txt", hit);
                }));
            check("switch tags, narrow results by name, Esc returns to the original folder", Run(picker, isolated,
                [&](HWND w, const auto& done) {
                    POINT hit{};
                    const auto click = [&](const auto& tag) {
                        return point(w, K::Sidebar, tag, hit, done) && Click(w, hit);
                    };
                    if (!click(work) || !click(design) || !click(review) ||
                        !point(w, K::TagResult, favorite, hit, done) ||
                        !point(w, K::TagResult, destination, hit, done)) return false;
                    const HWND address = GetDlgItem(w, 101);
                    if (!Send(address, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L"#Review dest")) ||
                        !point(w, K::TagResult, destination, hit, done) || PointFor(w, K::TagResult, favorite, hit) ||
                        !Send(address, WM_KEYDOWN, VK_ESCAPE)) return false;
                    return point(w, K::Row, alpha, hit, done) && !IsWindowVisible(address) &&
                        !PointFor(w, K::TagResult, destination, hit);
                }));
            check("tag file uses the open validation path and returns the actual file", Run(picker, isolated,
                [&](HWND w, const auto& done) {
                    POINT hit{};
                    return point(w, K::Sidebar, review, hit, done) && Click(w, hit) &&
                        point(w, K::TagResult, favorite, hit, done) && Click(w, hit);
                }, favorite));
            const std::wstring draft = L"施工图 Plan-07.txt";
            for (const bool painted : {true, false}) {
                picker.mode = painted ? PickerMode::Save : PickerMode::File;
                picker.pulse_painted_plain_child = painted;
                picker.filename = draft;
                check(painted ? "save: tagged file changes folder without replacing the draft, LumaText paints Chinese and Latin"
                              : "open: redirected filename uses LumaText and tag folder navigates without accepting",
                    Run(picker, isolated, [&](HWND w, const auto& done) {
                        POINT hit{};
                        const HWND edit = GetDlgItem(w, 102);
                        if (!point(w, K::Sidebar, review, hit, done) ||
                            !Send(edit, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(draft.c_str())) ||
                            !point(w, K::FilenameInk, L"", hit, done) ||
                            !point(w, K::Sidebar, review, hit, done) || !Click(w, hit) ||
                            !point(w, K::TagResult, painted ? favorite : destination, hit, done) || !Click(w, hit)) return false;
                        const auto target = painted ? (fixture.root / L"elsewhere").wstring() : destination;
                        if (!Until([&] {
                            PickerInteractionTest q;
                            return Send(w, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&q)) &&
                                q.directory_ready && SamePickerPath(q.current, target);
                        }, done)) return false;
                        wchar_t text[100]{};
                        return !painted || (Send(edit, WM_GETTEXT, std::size(text), reinterpret_cast<LPARAM>(text)) && text == draft);
                    }));
            }
            picker.pulse_painted_plain_child = true;
            picker.native_options = FOS_HIDEPINNEDPLACES;
            check("caller that hides pinned places does not get a tag entry", Run(picker, isolated,
                [&](HWND w, const auto& done) {
                    POINT hit{};
                    return point(w, K::Row, alpha, hit, done) && !PointFor(w, K::Sidebar, review, hit);
                }));
            std::wstring after_places, after_tags;
            check("no tag edits or group state written by the picker", pulse::ReadUtf8File(places_path, after_places) &&
                pulse::ReadUtf8File(tags_path, after_tags) && initial == after_places && tags == after_tags);
            {
                auto editable = spec;
                State tagged;
                tagged.shared.shared_available = tagged.shared.quick_access_available = tagged.shared.sidebar_actions_available = true;
                editable.manage_shared_places = [&](const places::ManagePlacesRequest& request) {
                    if (request.action != places::ManagePlacesAction::TagItems || request.group != L"first" ||
                        request.paths != std::vector<std::wstring>{alpha}) return false;
                    const std::wstring updated = std::wstring(LR"({"tags_generation":"3","version":3,"tags":[)") +
                        LR"({"id":"first","name":"Review","rgb":0x00AACC,"fav":1,"paths":[)" + quoted(alpha) + L"]}]}";
                    return pulse::WriteUtf8FileAtomic(tags_path, updated);
                };
                check("tag drop sends stable id and file to host, then refreshes matches without reopening",
                    Run(editable, tagged, [&](HWND w, const auto& done) {
                        POINT row{}, target{};
                        if (!point(w, K::Row, alpha, row, done) || !point(w, K::Sidebar, review, target, done) ||
                            !Drag(w, row, target)) return false;
                        if (!point(w, K::TaggedPath, alpha, target, done) || !point(w, K::Sidebar, work, target, done)) return false;
                        if (!point(w, K::Sidebar, review, target, done) || !Click(w, target) ||
                            !point(w, K::TagResult, alpha, target, done) || !fs::is_regular_file(alpha)) return false;
                        // Capture the settled sidebar after the count transition.
                        Sleep(320);
                        return PointFor(w, K::TagResult, alpha, target);
                    }));
                auto owner = std::make_unique<pulse::AppState>();
                owner->places.persist = false;
                pulse::app::ColorTag assigned;
                assigned.id = L"first"; assigned.name = L"Review"; assigned.paths = {alpha};
                owner->places.tags = {assigned};
                owner->places.TagsReordered();
                const places::ManagePlacesRequest again{places::ManagePlacesAction::TagItems, {alpha}, L"first", {}};
                check("repeating an assigned tag is idempotent at the owner",
                    pulse::ApplyPickerSidebarAction(*owner, again) && owner->places.PathsForTag(L"first") == assigned.paths);
                using Action = places::ManagePlacesAction;
                const auto second = owner->places.CreateTag(L"Second", 0x00AACC);
                const auto group = owner->places.CreateTagGroup(L"Group");
                check("tag drag reuses the main order, resolves by id and respects collapsed groups",
                    !second.empty() && !group.empty() &&
                    pulse::ApplyPickerSidebarAction(*owner, {Action::TagsByGroup, {}, {}, {}}) &&
                    pulse::ApplyPickerSidebarAction(*owner, {Action::MoveTag, {}, second, group}) &&
                    owner->places.SetTagGroupCollapsed(group, true) &&
                    pulse::ApplyPickerSidebarAction(*owner, {Action::TagBefore, {}, L"first", pulse::app::MakeTagPath(second)}) &&
                    owner->places.TagGroupOf(*owner->places.FindTag(L"first")) == group &&
                    owner->places.FindTagIndex(L"first") < owner->places.FindTagIndex(second) &&
                    !pulse::ApplyPickerSidebarAction(*owner, {Action::TagBefore, {}, L"first", L"pulse:tag:gone"}));
                check("tag menu rename, favorite and display-mode operations preserve associations",
                    pulse::ApplyPickerSidebarAction(*owner, {Action::RenameTagGroup, {}, group, L"Renamed"}) &&
                    pulse::ApplyPickerSidebarAction(*owner, {Action::FavoriteTag, {}, L"first", {}}) &&
                    pulse::ApplyPickerSidebarAction(*owner, {Action::TagsOnlyFavorites, {}, {}, {}}) &&
                    owner->places.FindTagGroup(group)->name == L"Renamed" &&
                    owner->places.tag_sidebar_mode == pulse::app::TagSidebarMode::FavoritesOnly &&
                    owner->places.PathsForTag(L"first") == assigned.paths);
            }
            pulse::app::TagCatalogSnapshot legacy;
            legacy.tags.push_back({L"Old", 0xCC1122});
            legacy.paths.emplace_back(favorite, 0);
            const auto previous = pulse::app::PlacesCatalog::ReadOnlyTags((folder / L"absent").wstring(), &legacy);
            check("a host with only the legacy grouping supplies a read-only index", previous &&
                previous->tags.size() == 1 && previous->TagIndicesForPath(favorite) && !fs::exists(folder / L"absent"));
            if (!pulse::WriteUtf8FileAtomic(tags_path, LR"({"tags_generation":"3","version":3,"tags":[]})"))
                throw std::runtime_error("clear test tags");
            const auto cleared = pulse::app::PlacesCatalog::ReadOnlyTags(folder.wstring(), &legacy);
            check("explicitly empty tags suppress older associations and default seeding",
                cleared && cleared->tags.empty() && !cleared->TagIndicesForPath(favorite));
        }
        {
            State sidebar;
            sidebar.shared.shared_available = true;
            sidebar.shared.workspaces = {{destination, L"Workspace only"}, {source, L"Workspace alias"}};
            sidebar.shared.starred_items = {{source, 2, {}}, {favorite, 1, {}}};
            for (const auto mode : {PickerMode::File, PickerMode::Save}) {
                auto picker = spec;
                picker.mode = mode;
                picker.allow_multiselect = false;
                picker.host_app_name = L"QQ";
                for (const auto id : {pulse::app::BuiltinQuickAccess::Pictures, pulse::app::BuiltinQuickAccess::Desktop}) {
                    const auto path = pulse::app::ResolveBuiltinQuickAccessFolder(static_cast<int>(id));
                    if (!path.empty()) picker.app_recent_places.push_back({path, {}, {}});
                }
                if (mode == PickerMode::Save) picker.filename = L"kept-output.txt";
                check(mode == PickerMode::File ? "open: only explicit favorites appear, no workspace-only row"
                                              : "save: only explicit favorites appear, no workspace-only row",
                    Run(picker, sidebar, [&](HWND window, const auto& done) {
                        POINT point{};
                        if (!Until([&] { return PointFor(window, PickerPlacesTestPoint::Kind::Row, alpha, point); }, done))
                            return false;
                        if (PointFor(window, PickerPlacesTestPoint::Kind::Sidebar, destination, point) ||
                            !PointFor(window, PickerPlacesTestPoint::Kind::Sidebar, favorite, point) ||
                            !PointFor(window, PickerPlacesTestPoint::Kind::Sidebar, source, point)) return false;
                        if (mode == PickerMode::File) return true;
                        wchar_t name[128]{};
                        return Send(GetDlgItem(window, 102), WM_GETTEXT, 128, reinterpret_cast<LPARAM>(name)) &&
                            name == picker.filename;
                    }));
            }
        }
        wchar_t samples[32768]{};
        const DWORD length = GetEnvironmentVariableW(L"PULSE_BROWSER_MEDIA_FIXTURES", samples, 32768);
        if (length && length < 32768) {
            const wchar_t* folders[] = {L"photos", L"music", L"video", L"models"};
            for (int profile = 1; profile <= 4; ++profile) {
                auto picker = spec;
                picker.initial_path = (fs::path(samples) / folders[profile - 1]).wstring();
                PickerPlacesTestPoint result{};
                const auto valid = Run(picker, state, [&](HWND window, const auto& done) {
                    return Until([&] {
                        result = {};
                        result.kind = PickerPlacesTestPoint::Kind::Media;
                        DWORD_PTR found = 0;
                        return Send(window, kPickerPlacesTestPointMessage, 0, reinterpret_cast<LPARAM>(&result), &found) &&
                            found && result.profile == profile && result.visible_fields > 0 &&
                            result.populated_fields > 0 && result.geometry_field == (profile == 4);
                    }, done);
                });
                std::printf("[DETAIL] folder=%ls profile=%d visible=%d populated=%d geometry=%d\n",
                    folders[profile - 1], result.profile, result.visible_fields, result.populated_fields, result.geometry_field);
                check("real picker media columns match folder and render decoded values", valid);
            }
        }
        if (length && length < 32768) {
            auto picker = spec;
            picker.initial_path = (fs::path(samples) / L"photos").wstring();
            check("right-click photo header hides only that field in the current dialog", Run(picker, state,
                [&](HWND window, const auto& done) {
                    const auto sample = [&](PickerPlacesTestPoint& query) {
                        query = {};
                        query.kind = PickerPlacesTestPoint::Kind::Media;
                        DWORD_PTR found = 0;
                        return Send(window, kPickerPlacesTestPointMessage, 0, reinterpret_cast<LPARAM>(&query), &found) &&
                               found && query.profile == 1;
                    };
                    PickerPlacesTestPoint before{};
                    if (!Until([&] { return sample(before) && (before.fields & before.clicked_field); }, done) ||
                        !PostMessageW(window, WM_RBUTTONUP, 0, Position(before.point))) return false;
                    HWND popup = nullptr;
                    if (!Until([&] {
                        EnumThreadWindows(GetWindowThreadProcessId(window, nullptr), [](HWND candidate, LPARAM value) -> BOOL {
                            wchar_t name[64]{};
                            GetClassNameW(candidate, name, 64);
                            if (!IsWindowVisible(candidate) || std::wstring_view(name) != L"PulseFluentMenu") return TRUE;
                            *reinterpret_cast<HWND*>(value) = candidate;
                            return FALSE;
                        }, reinterpret_cast<LPARAM>(&popup));
                        return popup != nullptr;
                    }, done)) return false;
                    PostMessageW(popup, WM_KEYDOWN, VK_HOME, 0);
                    PostMessageW(popup, WM_KEYDOWN, VK_RETURN, 0);
                    PickerPlacesTestPoint after{};
                    const bool changed = Until([&] {
                        return !IsWindowVisible(popup) && sample(after) &&
                               after.fields == (before.fields & ~before.clicked_field);
                    }, done);
                    if (!changed && IsWindowVisible(popup)) PostMessageW(popup, WM_KEYDOWN, VK_ESCAPE, 0);
                    return changed;
                }));
        }
        if (GetEnvironmentVariableW(L"PULSE_TEST_PICKER_CLIENT_PERF", nullptr, 0)) {
            const auto large = fixture.root / L"many";
            fs::create_directory(large);
            for (int i = 0; i < 600; ++i) {
                std::ofstream file(large / (std::to_wstring(i) + L".txt"));
                if (!file) throw std::runtime_error("large picker fixture");
            }
            auto picker = spec;
            picker.initial_path = large.wstring();
            check("600 rows: same-row hover and scrolling at the edge do no full sync or redraw", Run(picker, state,
                [&](HWND window, const auto& done) {
                    DWORD_PTR status = 2;
                    return Until([&] {
                        return Send(window, kPickerClientPerfTestMessage, 0, 0, &status) && status != 2;
                    }, done) && status == 1;
                }));
        }
        // F7 starts a draft. The dialog enters the folder only after the
        // user confirms a valid name, and never returns it as the file.
        int creation = 0;
        for (auto mode : {PickerMode::File, PickerMode::Save}) {
            for (auto view : {ViewMode::Details, ViewMode::MediumIcons}) {
                auto picker = spec;
                picker.mode = mode;
                picker.allow_multiselect = false;
                if (mode == PickerMode::Save) picker.filename = L"preserve.txt";
                auto parent = fixture.root / (L"draft-" + std::to_wstring(++creation));
                fs::create_directory(parent);
                picker.initial_path = parent.wstring();
                check("F7 draft cancels without writing, confirmed folder opens and preserves save name",
                    Run(picker, state, [&](HWND window, const auto& done) {
                        PickerInteractionTest query;
                        const auto read = [&] {
                            query = {};
                            return Send(window, kPickerInteractionTestMessage, 0, reinterpret_cast<LPARAM>(&query)) && query.directory_ready;
                        };
                        const auto fail = [&](const char* step) {
                            std::fprintf(stderr, "[draft] case=%d step=%s ready=%d edit=%d selected=%zu\n",
                                creation, step, query.directory_ready, !!query.rename_edit, query.selected_paths.size());
                            return false;
                        };
                        if (!Until([&] { return read() && SamePickerPath(parent.wstring(), query.current); }, done)) return fail("load");
                        // SetViewMode remembers the view per picker mode even
                        // with persisted settings disabled. Isolate each case.
                        struct RestoreView {
                            HWND window;
                            int previous;
                            ~RestoreView() {
                                PickerViewSwitchTest restore;
                                restore.begin = true;
                                restore.mode = previous;
                                Send(window, kPickerViewSwitchTestMessage, 0, reinterpret_cast<LPARAM>(&restore));
                            }
                        } restore_view{window, query.mode};
                        PickerViewSwitchTest request;
                        request.begin = true;
                        request.mode = static_cast<int>(view);
                        if (!Send(window, kPickerViewSwitchTestMessage, 0, reinterpret_cast<LPARAM>(&request)) ||
                            !Until([&] { return read() && query.mode == static_cast<int>(view); }, done)) return fail("switch");
                        const auto draft = [&] {
                            return PostMessageW(window, WM_KEYDOWN, VK_F7, 0) &&
                                Until([&] { return read() && query.rename_edit; }, done) &&
                                query.selected_paths.empty() && fs::is_empty(parent);
                        };
                        if (!draft() || !Send(query.rename_edit, WM_KEYDOWN, VK_ESCAPE) ||
                            !Until([&] { return read() && !query.rename_edit; }, done) || !fs::is_empty(parent) ||
                            !SamePickerPath(parent.wstring(), query.current) || !draft()) return fail("cancel");
                        if (!Send(query.rename_edit, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L"bad/name")) ||
                            !Send(query.rename_edit, WM_KEYDOWN, VK_RETURN) || !read() || !query.rename_edit ||
                            !fs::is_empty(parent)) return fail("invalid");
                        const auto created = parent / L"Test folder";
                        if (!Send(query.rename_edit, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L"Test folder")) ||
                            !Send(query.rename_edit, WM_KEYDOWN, VK_RETURN) ||
                            !Until([&] { return read() && !query.rename_edit &&
                                SamePickerPath(query.current, created.wstring()); }, done) || !fs::is_directory(created)) return fail("commit");
                        wchar_t name[128]{};
                        return fs::is_empty(created) && query.selected_paths.empty() &&
                            (mode != PickerMode::Save || (Send(GetDlgItem(window, 102), WM_GETTEXT, 128,
                                reinterpret_cast<LPARAM>(name)) && std::wstring_view(name) == picker.filename));
                    }));
            }
        }
        const auto cloud = (fixture.root / L"Cloud sync").wstring();
        fs::create_directories(cloud);
        state.shared.cloud = {{cloud, L"OneDrive"}, {cloud + L"\\", L"Duplicate"}, {L"shell:invalid", L"Invalid"}};
        for (auto mode : {PickerMode::File, PickerMode::Save}) {
            auto picker = spec;
            picker.mode = mode;
            picker.allow_multiselect = false;
            if (mode == PickerMode::Save) picker.filename = L"cloud-output.txt";
            check(mode == PickerMode::File ? "open: cloud row navigates without accepting" :
                "save: cloud navigation preserves the typed filename", Run(picker, state, [&](HWND window, const auto& done) {
                POINT target{};
                if (!Until([&] { return PointFor(window, PickerPlacesTestPoint::Kind::Sidebar, cloud, target); }, done))
                    return false;
                if (!Click(window, target) || !Until([&] {
                    std::lock_guard lock(state.mutex);
                    return SamePickerPath(state.dialog.folder, cloud);
                }, done)) return false;
                if (!Until([&] { return PointFor(window, PickerPlacesTestPoint::Kind::Sidebar, cloud, target); }, done))
                    return false;
                if (mode != PickerMode::Save) return true;
                wchar_t name[128]{};
                return Send(GetDlgItem(window, 102), WM_GETTEXT, 128, reinterpret_cast<LPARAM>(name)) &&
                    std::wstring(name) == picker.filename && !fs::exists(fs::path(cloud) / picker.filename);
            }));
        }
        auto restricted = spec;
        restricted.native_options |= FOS_HIDEPINNEDPLACES;
        check("cloud rows respect hidden pinned places", Run(restricted, state, [&](HWND window, const auto& done) {
            POINT point{};
            return Until([&] { return PointFor(window, PickerPlacesTestPoint::Kind::Row, alpha, point); }, done) &&
                !PointFor(window, PickerPlacesTestPoint::Kind::Sidebar, cloud, point);
        }));
        state.shared.cloud.clear();
        if (GetEnvironmentVariableW(L"PULSE_PICKER_CLOUD_ONLY", nullptr, 0)) {
            CoUninitialize();
            return failures ? 1 : 0;
        }
        check("multiselect favorite drop adds references, repeated drop stays idempotent", Run(spec, state, [&](HWND window, const auto& done) {
            POINT a{}, b{}, favorite_header{};
            if (!Until([&] { return PointFor(window, PickerPlacesTestPoint::Kind::Row, alpha, a) &&
                PointFor(window, PickerPlacesTestPoint::Kind::Row, beta, b) &&
                PointFor(window, PickerPlacesTestPoint::Kind::FavoriteHeader, L"", favorite_header); }, done)) return false;
            Keyboard keyboard(window);
            if (!Click(window, a) || !keyboard.Control(true) || !Click(window, b, MK_CONTROL) || !keyboard.Control(false)) return false;
            for (unsigned attempt = 1; attempt <= 2; ++attempt) {
                if (!Drag(window, a, favorite_header) || !Until([&] {
                    std::lock_guard lock(state.mutex); return state.calls >= attempt;
                }, done)) return false;
            }
            std::lock_guard lock(state.mutex);
            return state.shared.starred_items.size() == 3 && fs::exists(alpha) && fs::exists(beta);
        }));
        // A workspace is a sidebar drop target only when the user also starred its folder.
        state.shared.starred_items.push_back({destination, 2, {}});
        check("Ctrl workspace drop copies file and preserves source", Run(spec, state, [&](HWND window, const auto& done) {
            POINT a{}, target{};
            if (!Until([&] { return PointFor(window, PickerPlacesTestPoint::Kind::Row, alpha, a) &&
                PointFor(window, PickerPlacesTestPoint::Kind::Sidebar, destination, target); }, done)) return false;
            Keyboard keyboard(window);
            if (!keyboard.Control(true) || !Drag(window, a, target, MK_CONTROL) || !keyboard.Control(false)) return false;
            return Until([&] { return fs::exists(fs::path(destination) / L"alpha.txt"); }, done) && fs::exists(alpha);
        }));
        check("Escape cancels workspace drag without filesystem operation", Run(spec, state, [&](HWND window, const auto& done) {
            POINT b{}, target{};
            if (!Until([&] { return PointFor(window, PickerPlacesTestPoint::Kind::Row, beta, b) &&
                PointFor(window, PickerPlacesTestPoint::Kind::Sidebar, destination, target); }, done)) return false;
            if (!Drag(window, b, target, 0, true) || !Send(window, WM_NULL)) return false;
            return IsWindow(window) && fs::exists(beta) && !fs::exists(fs::path(destination) / L"beta.txt");
        }));
        check("favorite file click locates and selects without accepting dialog", Run(spec, state, [&](HWND window, const auto& done) {
            POINT target{};
            if (!Until([&] { return PointFor(window, PickerPlacesTestPoint::Kind::Sidebar, favorite, target); }, done) || !Click(window, target)) return false;
            return Until([&] {
                std::lock_guard lock(state.mutex);
                return IsWindow(window) && SamePickerPath(state.dialog.folder, (fixture.root / L"elsewhere").wstring()) &&
                    (state.dialog.selection == favorite || std::find(state.dialog.selections.begin(), state.dialog.selections.end(), favorite) != state.dialog.selections.end());
            }, done);
        }));
        spec.mode = PickerMode::Save; spec.filename = L"kept-output.txt"; spec.allow_multiselect = false;
        check("save dialog favorite drag preserves typed filename", Run(spec, state, [&](HWND window, const auto& done) {
            POINT b{}, target{};
            if (!Until([&] { return PointFor(window, PickerPlacesTestPoint::Kind::Row, beta, b) &&
                PointFor(window, PickerPlacesTestPoint::Kind::FavoriteHeader, L"", target); }, done)) return false;
            HWND edit = GetDlgItem(window, 102);
            if (!edit || !Send(edit, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(L"kept-output.txt"))) return false;
            unsigned before = 0; { std::lock_guard lock(state.mutex); before = state.calls; }
            if (!Drag(window, b, target) || !Until([&] { std::lock_guard lock(state.mutex); return state.calls > before; }, done)) return false;
            wchar_t name[256]{};
            if (!Send(edit, WM_GETTEXT, 256, reinterpret_cast<LPARAM>(name))) return false;
            return std::wstring(name) == L"kept-output.txt" && fs::exists(beta);
        }));
    } catch (const std::exception& error) { std::printf("[FAIL] fixture or picker exception: %s\n", error.what()); ++failures; }
    CoUninitialize();
    return failures ? 1 : 0;
}

int RunPickerPlacesActionsUiTest() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(com)) return 3;
    pulse::compat::EnableDpiAwareness();
    pulse::l10n::Initialize(GetModuleHandleW(nullptr), L"en-US");
    bool okay = false;
    try {
        Fixture fixture;
        const auto first = (fixture.root / L"source").wstring();
        const auto second = (fixture.root / L"destination").wstring();
        const auto member = (fixture.root / L"elsewhere").wstring();
        const std::wstring group = L"pulse:star-group:actions-test";
        State state;
        state.shared.shared_available = true;
        state.shared.starred_groups = {{L"actions-test", L"Actions test group"}};
        state.shared.starred_items = {{first, 2, {}}, {second, 2, {}}, {member, 2, L"actions-test"}};
        FolderPickerSpec spec;
        spec.pulse_painted_plain_child = true;
        spec.mode = PickerMode::File;
        spec.initial_path = first;
        const auto both = (fixture.root / L"common-and-quick").wstring();
        fs::create_directories(both);
        spec.host_app_name = L"Test";
        spec.app_recent_places.push_back({both, {}, {}});
        state.shared.quick_access_available = state.shared.sidebar_actions_available = true;
        state.shared.quick_access = {{both, L"Quick copy", false, true}};
        spec.manage_shared_places = [&](const places::ManagePlacesRequest& request) {
            using Action = places::ManagePlacesAction;
            std::lock_guard lock(state.mutex);
            if (request.paths != std::vector<std::wstring>{both}) return false;
            if (request.action == Action::UnpinQuickAccess) state.shared.quick_access.clear();
            else if (request.action == Action::PinQuickAccess) state.shared.quick_access = {{both, L"Quick copy", false, true}};
            else return false;
            ++state.calls;
            return true;
        };
        okay = Run(spec, state, [&](HWND window, const auto& done) {
            struct Menus { HWND first = nullptr; unsigned count = 0; };
            const auto menus = [&] {
                Menus result;
                EnumThreadWindows(GetWindowThreadProcessId(window, nullptr), [](HWND candidate, LPARAM value) -> BOOL {
                    wchar_t name[64]{};
                    GetClassNameW(candidate, name, 64);
                    if (IsWindowVisible(candidate) && std::wstring(name) == L"PulseFluentMenu") {
                        auto& result = *reinterpret_cast<Menus*>(value);
                        if (!result.first) result.first = candidate;
                        ++result.count;
                    }
                    return TRUE;
                }, reinterpret_cast<LPARAM>(&result));
                return result;
            };
            const auto fail = [&](const char* phase) {
                const auto open = menus();
                std::printf("[DETAIL] places actions phase=%s window=%p visible_menus=%u\n", phase, window, open.count);
                std::fflush(stdout);
                if (open.first) {
                    PostMessageW(open.first, WM_KEYDOWN, VK_ESCAPE, 0);
                    PostMessageW(open.first, WM_KEYDOWN, VK_ESCAPE, 0);
                }
                return false;
            };
            const auto visible = [&](const std::wstring& path) {
                POINT point{};
                return PointFor(window, PickerPlacesTestPoint::Kind::Sidebar, path, point);
            };
            const auto menu_action = [&](const std::wstring& path, WPARAM key, bool restore, bool quick = false) {
                POINT point{};
                using K = PickerPlacesTestPoint::Kind;
                const auto kind = path.empty() ? K::FavoriteHeader : quick ? K::QuickRow : K::Sidebar;
                if (!PointFor(window, kind, path, point) ||
                    !PostMessageW(window, WM_RBUTTONUP, 0, Position(point))) return false;
                if (!Until([&] { return menus().count == 1; }, done)) return false;
                HWND menu = menus().first;
                if (restore) {
                    if (!PostMessageW(menu, WM_KEYDOWN, 'R', 0) ||
                        !Until([&] { return menus().count == 2; }, done)) return false;
                }
                if (!PostMessageW(menu, WM_KEYDOWN, key, 0)) return false;
                return Until([&] { return menus().count == 0; }, done);
            };
            if (!Until([&] { return visible(first) && visible(second) && visible(group) && visible(member); }, done))
                return fail("initial sidebar rows");
            if (!menu_action(first, 'H', false) || !Until([&] { return !visible(first) && visible(second); }, done))
                return fail("hide first favorite");
            if (!menu_action(second, 'H', false) || !Until([&] { return !visible(first) && !visible(second); }, done))
                return fail("hide second favorite");
            if (!menu_action(L"", VK_RETURN, true) || !Until([&] { return visible(first) && !visible(second); }, done))
                return fail("restore first only via R Enter");
            if (!menu_action(L"", 'A', true) || !Until([&] { return visible(first) && visible(second); }, done))
                return fail("restore all via R A");
            if (!menu_action(group, 'H', false) || !Until([&] {
                return !visible(group) && !visible(member) && visible(first) && visible(second);
            }, done)) return fail("hide group and members");
            if (!menu_action(L"", VK_RETURN, true) || !Until([&] { return visible(group) && visible(member); }, done))
                return fail("restore group and members");
            const auto pinned = [&] {
                POINT point{};
                return PointFor(window, PickerPlacesTestPoint::Kind::QuickRow, both, point);
            };
            if (!pinned() || !menu_action(both, 'Q', false, true) ||
                !Until([&] { return !pinned() && visible(both); }, done)) return fail("unpin only the quick-access copy");
            if (!menu_action(both, 'Q', false) || !Until(pinned, done)) return fail("pin again from app history");
            { std::lock_guard lock(state.mutex); if (state.calls != 2) return fail("one command per click"); }
            std::printf("[PASS] quick access unpin leaves the same app-history row visible and usable to pin again\n");
            return true;
        });
    } catch (const std::exception& error) {
        std::printf("[DETAIL] places actions fixture or picker exception: %s\n", error.what());
    }
    std::printf("[%s] picker places menus hide, restore one/all, and restore groups without orphan members\n", okay ? "PASS" : "FAIL");
    std::fflush(stdout);
    CoUninitialize();
    return okay ? 0 : 1;
}

int RunPickerFilesystemDropUiTest() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(com)) return 3;
    pulse::compat::EnableDpiAwareness();
    pulse::l10n::Initialize(GetModuleHandleW(nullptr), L"en-US");
    bool okay = false;
    try {
        Fixture fixture;
        const auto source = fixture.root / L"source";
        const auto child = source / L"child";
        fs::create_directory(child);
        State state;
        FolderPickerSpec spec;
        spec.pulse_painted_plain_child = true;
        spec.mode = PickerMode::File;
        spec.initial_path = source.wstring();
        okay = Run(spec, state, [&](HWND window, const auto& done) {
            POINT alpha{}, beta{}, target{};
            if (!Until([&] {
                return PointFor(window, PickerPlacesTestPoint::Kind::Row, (source / L"alpha.txt").wstring(), alpha) &&
                    PointFor(window, PickerPlacesTestPoint::Kind::Row, child.wstring(), target);
            }, done)) {
                std::printf("[DETAIL] filesystem drop: source or child row unavailable\n"); return false;
            }
            Keyboard keyboard(window);
            if (!keyboard.Control(true) || !Drag(window, alpha, target, MK_CONTROL) || !keyboard.Control(false) ||
                !Until([&] { return fs::exists(child / L"alpha.txt"); }, done) || !fs::exists(source / L"alpha.txt")) {
                std::printf("[DETAIL] filesystem drop: Ctrl copy into child failed or removed source\n"); return false;
            }
            if (!Until([&] {
                return PointFor(window, PickerPlacesTestPoint::Kind::Row, (source / L"beta.txt").wstring(), beta) &&
                    PointFor(window, PickerPlacesTestPoint::Kind::Row, child.wstring(), target);
            }, done) || !Drag(window, beta, target, 0, true) || !Send(window, WM_NULL) ||
                fs::exists(child / L"beta.txt") || !fs::exists(source / L"beta.txt")) {
                std::printf("[DETAIL] filesystem drop: Escape did not preserve source and destination\n"); return false;
            }
            if (!keyboard.Control(true) || !Send(window, WM_KEYDOWN, 'Z') || !keyboard.Control(false) ||
                !Until([&] { return !fs::exists(child / L"alpha.txt"); }, done) ||
                !fs::exists(source / L"alpha.txt")) {
                std::printf("[DETAIL] filesystem drop: Ctrl+Z did not undo copy after cancelled drag\n"); return false;
            }
            if (!Until([&] { return PointFor(window, PickerPlacesTestPoint::Kind::Row, child.wstring(), target); }, done)) return false;
            const auto external = (fixture.root / L"elsewhere" / L"favorite.txt").wstring();
            PickerOleTestDrop incoming{external.c_str(), target};
            DWORD_PTR accepted = 0;
            if (!Send(window, kPickerOleTestMessage, 0, reinterpret_cast<LPARAM>(&incoming), &accepted) ||
                !accepted || incoming.effect != DROPEFFECT_COPY ||
                !Until([&] { return fs::exists(child / L"favorite.txt"); }, done) || !fs::exists(external)) {
                std::printf("[DETAIL] filesystem drop: registered OLE target did not accept external CF_HDROP copy\n"); return false;
            }
            return true;
        });
    } catch (const std::exception& error) {
        std::printf("[DETAIL] filesystem drop fixture or picker exception: %s\n", error.what());
    }
    std::printf("[%s] picker internal copy, cancelled drop, Ctrl+Z and external CF_HDROP copy\n", okay ? "PASS" : "FAIL");
    std::fflush(stdout);
    CoUninitialize();
    return okay ? 0 : 1;
}
