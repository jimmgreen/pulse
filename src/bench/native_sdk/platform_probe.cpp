// This DLL is built only by test_native_platform.py and uses public SDK headers.
#include <pulse/app.hpp>
#include <windows.h>
#include <oleacc.h>
#include <oleauto.h>
#include <vector>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <utility>
#include "service_checks.inc"

namespace {
using namespace pulse::sdk;
class PlatformProbe final : public App {
    std::filesystem::path root_;
    std::ostringstream log_;
    int failures_ = 0;
    bool tested_ = false;
    PulseUiModelV1 panel_{};
    uint64_t panel_id_ = 0;
    bool page_ready_ = false;
    uint64_t state_subscription_ = 0;
    // Only this private desktop's hidden host thread sees the modifiers.
    // Do not alter the system keyboard state or inject global input.
    bool SampleShortcut(UINT key) {
        HWND owner = nullptr;
        EnumThreadWindows(GetCurrentThreadId(), [](HWND hwnd, LPARAM value) -> BOOL {
            DWORD pid = 0;
            wchar_t name[96]{};
            if (GetWindowThreadProcessId(hwnd, &pid) != GetCurrentThreadId() ||
                pid != GetCurrentProcessId() || IsWindowVisible(hwnd) || !IsWindowEnabled(hwnd) ||
                !GetClassNameW(hwnd, name, ARRAYSIZE(name)) || std::wstring_view(name) != L"PulseMainWindow")
                return TRUE;
            *reinterpret_cast<HWND*>(value) = hwnd;
            return FALSE;
        }, reinterpret_cast<LPARAM>(&owner));
        BYTE saved[256]{}, down[256]{};
        if (!owner || !GetKeyboardState(saved)) return false;
        down[VK_CONTROL] = down[VK_LCONTROL] = down[VK_MENU] = down[VK_LMENU] = 0x80;
        if (!SetKeyboardState(down)) return false;
        const LPARAM bits = 1 | (static_cast<LPARAM>(MapVirtualKeyW(key, MAPVK_VK_TO_VSC)) << 16);
        SendMessageW(owner, WM_KEYDOWN, key, bits);
        SendMessageW(owner, WM_KEYUP, key, bits | 0xc0000000u);
        return SetKeyboardState(saved) != FALSE;
    }

    // The parent shot does not include the independently composited dock.
    // Read the host's real accessible rows, then change the sibling filter.
    inline static PlatformProbe* watching_ = nullptr;
    UINT_PTR timer_ = 0;
    int stage_ = 0;
    bool descending_ = false;
    void EndWatch() noexcept {
        if (timer_) KillTimer(nullptr, timer_);
        timer_ = 0;
        if (watching_ == this) watching_ = nullptr;
    }
    void CheckRows(HWND child) {
        if (!timer_ || stage_ >= 4) return;
        wchar_t name[96]{};
        const HWND tree = GetParent(child);
        if (!tree || !GetClassNameW(tree, name, ARRAYSIZE(name)) || std::wstring_view(name) != L"PulseExtensionTree" ||
            !GetClassNameW(child, name, ARRAYSIZE(name)) || _wcsicmp(name, L"Static") != 0 ||
            !(GetWindowLongW(child, GWL_STYLE) & SS_NOTIFY)) return;
        HWND edit = FindWindowExW(tree, nullptr, L"Edit", nullptr);
        if (!edit || GetWindowThreadProcessId(edit, nullptr) != GetCurrentThreadId()) return;
        IAccessible* raw = nullptr;
        if (AccessibleObjectFromWindow(child, static_cast<DWORD>(OBJID_CLIENT), IID_IAccessible, reinterpret_cast<void**>(&raw)) != S_OK ||
            !raw) return;
        const auto release = [](IAccessible* value) { value->Release(); };
        const std::unique_ptr<IAccessible, decltype(release)> access(raw, release);
        long count = 0;
        if (raw->get_accChildCount(&count) != S_OK || count < 0 || count > 2) return;
        std::vector<std::wstring> names;
        for (long i = 1; i <= count; ++i) {
            VARIANT index{};
            index.vt = VT_I4;
            index.lVal = i;
            BSTR row_name = nullptr;
            if (raw->get_accName(index, &row_name) != S_OK || !row_name) return;
            names.emplace_back(row_name, SysStringLen(row_name));
            SysFreeString(row_name);
        }
        const std::vector<std::wstring> expected = descending_ ? std::vector<std::wstring>{L"中文.txt", L"alpha.txt"} :
            std::vector<std::wstring>{L"alpha.txt", L"中文.txt"};
        if (stage_ == 0 && names == expected) {
            RECT first{}, second{};
            GetWindowRect(child, &first);
            GetWindowRect(edit, &second);
            Check(first.right > first.left && first.bottom > first.top && second.bottom <= first.top,
                  "accessible sample list has positive bounds below its edit");
            Check(true, descending_ ? "sample panel uses saved descending order" :
                                      "sample panel shows both fixture files in name order");
            ++stage_;
            Check(SetWindowTextW(edit, L"中文") != FALSE, "set Unicode filter on private panel");
        } else if (stage_ == 1 && names == std::vector<std::wstring>{L"中文.txt"}) {
            ++stage_;
            Check(true, "only Unicode match remains");
            Check(SetWindowTextW(edit, L"ALPHA") != FALSE, "change filter on private panel");
        } else if (stage_ == 2 && names == std::vector<std::wstring>{L"alpha.txt"}) {
            ++stage_;
            Check(true, "case insensitive filter replaces old rows");
            Check(SetWindowTextW(edit, L"") != FALSE, "clear private filter");
        } else if (stage_ == 3 && names == expected) {
            ++stage_;
            Check(true, "both files restored after clearing filter");
            EndWatch();
        }
    }
    static void CALLBACK InspectPanel(HWND, UINT, UINT_PTR id, DWORD) noexcept {
        auto* self = watching_;
        if (!self || self->timer_ != id) return;
        EnumThreadWindows(GetCurrentThreadId(), [](HWND top, LPARAM data) -> BOOL {
            EnumChildWindows(top, [](HWND child, LPARAM value) -> BOOL {
                auto& probe = *reinterpret_cast<PlatformProbe*>(value);
                if (GetWindowThreadProcessId(child, nullptr) != GetCurrentThreadId()) return TRUE;
                try { probe.CheckRows(child); } catch (...) { probe.EndWatch(); }
                return probe.timer_ != 0;
            }, data);
            return reinterpret_cast<PlatformProbe*>(data)->timer_ != 0;
        }, reinterpret_cast<LPARAM>(self));
    }
    bool interactive_ = false;
    bool sample_invoked_ = false;
    bool sample_selected_ = false;
    bool modal_cancelled_ = false;
    bool modal_accepted_ = false;
    bool interactive_done_ = false;
    void TestWorkbench() {
        if (sample_invoked_) return;
        sample_invoked_ = true;
        Check(SampleShortcut(VK_F8), "dispatch sample shortcut on isolated owner");
    }
    void ConfirmSetting() {
        auto* palette = Palette();
        if (!palette || interactive_done_) return;
        interactive_done_ = true;
        std::vector<PaletteItem> rows;
        if (palette->List(rows) != PULSE_OK) return;
        const auto current = [](const std::vector<PaletteItem>& choices) {
            for (const auto& item : choices)
                if (item.key == "theme" && item.Checked()) return item.choiceKey;
            return std::string{};
        };
        const auto initial = current(rows);
        const std::string target = initial == "light" ? "dark" : "light";
        if (initial.empty()) { Check(false, "theme identity missing"); return; }
        auto result = palette->Run("settings.set", "theme", target);
        modal_cancelled_ = result == PULSE_ERROR_PERMISSION && palette->List(rows) == PULSE_OK && current(rows) == initial;
        Check(modal_cancelled_, "dismissed setting leaves current theme unchanged");
        if (!modal_cancelled_) return;
        result = palette->Run("settings.set", "theme", target);
        modal_accepted_ = result == PULSE_OK && palette->List(rows) == PULSE_OK && current(rows) == target;
        Check(modal_accepted_, "confirmed setting updates the isolated theme");
        Check(SampleShortcut(VK_F9), "dispatch sample directory shortcut");
        watching_ = this;
        timer_ = SetTimer(nullptr, 0, 110, InspectPanel);
        Check(timer_ != 0, "observe isolated workbench panel");
    }
    PulseStatus OpenContextPanel() {
        if (HostApi().Query(PULSE_UI_MODEL_INTERFACE, 1, panel_) != PULSE_OK) return PULSE_ERROR_UNAVAILABLE;
        PulseUiModelNode children[3]{};
        for (auto& node : children) node.size = sizeof(node);
        children[0].id = View("directory");
        children[0].type = PULSE_UI_MODEL_TEXT;
        children[0].binding = {1, View("context.directory")};
        children[1].id = View("selection");
        children[1].type = PULSE_UI_MODEL_TEXT;
        children[1].binding = {1, View("context.selectionCount")};
        PulseUiModelDataSource source{};
        source.size = sizeof(source);
        source.source = View("context.directoryEntries");
        source.status_state = {1, View("status")};
        source.error_state = {1, View("error")};
        source.page_size = {1, 1};
        children[2].id = View("files");
        children[2].type = PULSE_UI_MODEL_VIRTUAL_LIST;
        children[2].data_source = &source;
        children[2].min_height = {1, 180};
        PulseUiModelNode root{};
        root.size = sizeof(root);
        root.type = PULSE_UI_MODEL_STACK;
        root.id = View("main");
        root.children = {1, children, 3};
        PulseUiState states[] = {{View("status"), View("idle")}, {View("error"), {}}};
        PulseUiModelTree tree{};
        tree.size = sizeof(tree);
        tree.root = &root;
        tree.states = states;
        tree.state_count = 2;
        return panel_.create(panel_.context, View("SDK context"), &tree, &panel_id_);
    }
    SidebarClient::Section sidebar_;
    void Check(bool ok, const std::string& name) {
        if (!ok) ++failures_;
        log_ << (ok ? "[PASS] " : "[FAIL] ") << name << "\n";
    }
    template<class Table> void Service(const char* name, uint32_t version) {
        Table table{};
        const auto status = HostApi().Query(name, version, table);
        Check(status == PULSE_OK && table.size == sizeof(Table) && table.version == version,
              std::string(name) + " v" + std::to_string(version) + " status=" + std::to_string(status) +
              " size=" + std::to_string(table.size) + "/" + std::to_string(sizeof(Table)));
    }
    bool cards_ = false;
    void TestCards() {
        auto* palette = Palette();
        auto* actions = Actions();
        std::vector<PaletteItem> rows;
        auto refresh = [&] {
            return palette->List(rows) == PULSE_OK && !rows.empty();
        };
        auto find = [&](std::string_view id, std::string_view key = {}) {
            for (const auto& row : rows) if (row.id == id && row.key == key) return row;
            return PaletteItem{};
        };
        auto disabled = [&] {
            if (!refresh()) return false;
            for (const auto* id : {"folder.look", "folder.pick_cover", "folder.toggle_cover"}) {
                auto row = find(id);
                if (!row.token || row.Enabled() || row.disabledReason.empty()) return false;
            }
            return true;
        };
        auto select = [&](std::string_view name) {
            ActionViewPage view;
            if (actions->ViewRead(view) != PULSE_OK || view.total != 3 || view.items.size() != 3) return false;
            for (uint32_t i = 0; i < view.items.size(); ++i) {
                if (view.items[i].name == name && view.items[i].Directory() == (name == "Album"))
                    return actions->SelectionApply(view.revision, std::span<const uint32_t>(&i, 1)) == PULSE_OK;
            }
            return false;
        };
        Check(select("Album") && disabled(), "folder actions disabled when cards are off");
        const auto original_flags = find("settings.set", "folder_cards").flags;
        Check((original_flags & (PULSE_PALETTE_SWITCH | PULSE_PALETTE_CHECKED)) == PULSE_PALETTE_SWITCH,
              "private profile starts with folder cards off");
        Check(find("settings.set", "zebra_rows").token && !find("settings.set", "zebra_rows").Checked(), "read the private profile's explicit row style");
        const auto changed = palette->Run("settings.set", "folder_cards");
        const bool updated = refresh();
        const auto after = find("settings.set", "folder_cards");
        log_ << "folder_cards initial=" << original_flags << " status=" << changed << " refreshed=" << updated
             << " flags=" << after.flags << " reason=" << after.disabledReason << "\n";
        Check(changed == PULSE_OK, "enable cards with confirmation");
        Check(updated && after.Checked(), "read back enabled folder cards");
        Check(actions->SelectionClear() == PULSE_OK && disabled(), "empty selection cannot edit a folder");
        Check(palette->Run("select.all") == PULSE_OK && disabled(), "multiple selection cannot edit a folder");
        Check(select("alpha.txt") && disabled(), "non-picture cannot become a cover");
        Check(select("Album") && refresh(), "select one folder");
        std::set<std::string> keys;
        bool eligible = true;
        for (const auto& row : rows) if (row.id == "folder.look") {
            eligible &= row.Enabled() && row.Confirmation() && row.Checked() == (row.choiceKey == "default");
            keys.insert(row.choiceKey);
        }
        Check(eligible && keys == std::set<std::string>{"default", "silver", "champagne", "violet", "crimson",
              "jade", "mist", "plum", "orange", "green", "blue", "purple", "pink", "gray"},
              "fourteen distinct folder appearance choices");
        Check(find("folder.pick_cover").Enabled() && find("folder.pick_cover").Confirmation() &&
              !find("folder.toggle_cover").Enabled(), "only picker is available on a folder");
        Check(palette->Run("folder.look", {}, "blue") == PULSE_OK && refresh() &&
              std::any_of(rows.begin(), rows.end(), [](const auto& item) {
                  return item.id == "folder.look" && item.choiceKey == "blue" && item.Checked();
              }), "apply and read back blue folder appearance");
        Check(select("cover.png") && refresh(), "select a cover image");
        const auto original = find("folder.toggle_cover");
        Check(original.Enabled() && original.Confirmation() && !original.title.empty() &&
              !find("folder.pick_cover").Enabled() && !find("folder.look").Enabled(),
              "picture can only toggle the containing folder cover");
        Check(palette->Invoke(original) == PULSE_OK && refresh() && find("folder.toggle_cover").Enabled() &&
              find("folder.toggle_cover").title != original.title, "set folder cover");
        Check(palette->Run("folder.toggle_cover") == PULSE_OK && refresh() &&
              find("folder.toggle_cover").title == original.title, "clear folder cover");
        Check(palette->Run("settings.set", "folder_cards") == PULSE_OK && disabled() &&
              !find("settings.set", "folder_cards").Checked(), "disable cards again and read back state");
    }
    void Exercise() {
        std::vector<PaletteItem> rows;
        auto* palette = Palette();
        auto* actions = Actions();
        if (!palette || !actions) { Check(false, "required services"); return; }
        ActionViewPage page;
        auto read = actions->ViewRead(page);
        if (read != PULSE_OK || page.total != (cards_ ? 3u : 2u)) return;
        if (tested_) return;
        tested_ = true;
        if (cards_) { TestCards(); return; }
        Check(palette->List(rows) == PULSE_OK && !rows.empty(), "live host palette");
        std::set<std::string> settings, ids;
        PaletteItem first;
        bool secure = false;
        for (const auto& row : rows) {
            if (row.id == "settings.set") settings.insert(row.key);
            else ids.insert(row.id);
            if (row.id == "select.all") first = row;
            if (row.id == "app.exit") secure = row.UserOnly() && !row.Enabled();
            log_ << "ROW " << row.id << "\t" << row.key << "\t" << row.variant << "\t" << row.option
                 << "\t" << row.choiceKey << "\t" << row.flags << "\t" << row.title << "\t" << row.choice << "\n";
        }
        log_ << "COUNTS rows=" << rows.size() << " actions=" << ids.size() << " settings=" << settings.size() << "\n";
        Check(ids.size() > 40 && settings.size() > 10 && secure, "live actions, settings and protected exit");
        Check(first.Enabled() && palette->Invoke(first) == PULSE_OK, "invoke select.all");
        const auto selection = CurrentSelection();
        Check(selection && selection->Count() == 2, "two selected items visible through pulse.context");
        Check(palette->Invoke(first) == PULSE_ERROR_STATE, "token replay rejected");
        for (const auto& [id, grant] : std::vector<std::pair<std::string, std::string>>{
                {"file.recycle", "files.deleteCurrentSelection"}, {"file.rename", "files.renameCurrentDirectory"},
                {"file.copy", "files.transferCurrentSelection"}, {"nav.open", "files.open"}}) {
            if (palette->List(rows) != PULSE_OK) { Check(false, "selection permission discovery"); return; }
            const auto it = std::find_if(rows.begin(), rows.end(), [&](const auto& item) { return item.id == id; });
            Check(it != rows.end() && !it->Enabled() && it->disabledReason.find(grant) != std::string::npos &&
                  palette->Invoke(*it) == PULSE_ERROR_PERMISSION, "reject undeclared " + grant);
        }
        Check(palette->Run("settings.set", "confirm_delete") == PULSE_ERROR_PERMISSION,
              "delete confirmation policy stays under user control");
        Check(palette->List(rows) == PULSE_OK && !rows.empty(), "refresh action list");
        PaletteItem stale;
        for (const auto& row : rows) if (row.id == "select.clear") stale = row;
        Check(actions->SelectionClear() == PULSE_OK, "change selection through actions");
        Check(stale.token && palette->Invoke(stale) == PULSE_ERROR_STATE, "stale choice refused");
        Check(palette->Run("select.all") == PULSE_OK && palette->Run("select.clear") == PULSE_OK, "semantic id dispatch");
        PulsePaneState pane{};
        Check(actions->SetLayout(PULSE_ACTION_LAYOUT_TWO_VERTICAL) == PULSE_OK &&
              actions->PaneQueryState(pane) == PULSE_OK && pane.count == 2, "split panes");
        Check(actions->SetLayout(PULSE_ACTION_LAYOUT_SINGLE) == PULSE_OK &&
              actions->PaneQueryState(pane) == PULSE_OK && pane.count == 1, "restore single pane");
        Check(palette->Run("missing.sdk.action") == PULSE_ERROR_UNAVAILABLE, "unknown action");
        if (interactive_) {
            (void)Post([this] { TestWorkbench(); });
            return;
        }
        const auto created = OpenContextPanel();
        Check(created == PULSE_OK && panel_id_, "owner-scoped context panel status=" + std::to_string(created));
        if (panel_id_) {
            PulseUiEventsV1 events{};
            const auto observe = [](void* raw, uint64_t, const PulseUiStateBatch* batch) noexcept {
                if (!batch) return;
                auto& self = *static_cast<PlatformProbe*>(raw);
                for (uint32_t i = 0; i < batch->count; ++i) {
                    const auto& value = batch->changes[i].value;
                    if (value.data && std::string_view(value.data, value.length) == "ready")
                        self.page_ready_ = true;
                }
            };
            Check(HostApi().Query(PULSE_UI_EVENTS_INTERFACE_NAME, 1, events) == PULSE_OK &&
                  events.subscribe_state(events.context, panel_id_, View("status"), PULSE_UI_STATE_ALL, observe, this,
                                         &state_subscription_) == PULSE_OK, "observe live data status");
            PulseUiMountV1 mount{};
            if (HostApi().Query(PULSE_UI_MOUNT_INTERFACE, 1, mount) == PULSE_OK)
                Check(mount.set(mount.context, panel_id_, PULSE_UI_MOUNT_SIDEBAR) == PULSE_OK, "dock context panel");
        }
    }
public:
    using App::App;
    bool PreloadSettings() const noexcept override { return false; }
    PulseStatus OnStart() override {
        wchar_t desktop[128]{}, expected[128]{}, profile[32768]{};
        DWORD length = 0;
        const auto n = GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", profile, ARRAYSIZE(profile));
        const auto d = GetEnvironmentVariableW(L"PULSE_PLATFORM_DESKTOP", expected, ARRAYSIZE(expected));
        if (!n || n >= ARRAYSIZE(profile) || !d || d >= ARRAYSIZE(expected) ||
            !GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, desktop, sizeof(desktop), &length) ||
            !std::wstring_view(expected).starts_with(L"PulsePlatform_") || std::wstring_view(expected) != desktop ||
            !std::filesystem::is_regular_file(std::filesystem::path(profile) / expected)) return PULSE_ERROR_STATE;
        root_ = profile;
        log_ << "PID " << GetCurrentProcessId() << "\n";
        descending_ = GetEnvironmentVariableW(L"PULSE_PLATFORM_DESCENDING", nullptr, 0) != 0;
        cards_ = GetEnvironmentVariableW(L"PULSE_PLATFORM_CARDS", nullptr, 0) != 0;
        interactive_ = GetEnvironmentVariableW(L"PULSE_PLATFORM_INTERACTIVE", nullptr, 0) != 0;
        if (interactive_) {
            Check(OnSelectionChange([this](const FolderContext& context) {
                if (!sample_invoked_ || sample_selected_ || context.selection_count != 2) return;
                sample_selected_ = true;
                (void)Post([this] { ConfirmSetting(); });
            }) == PULSE_OK, "watch workbench selection result");
        }
        PULSE_CHECK_ALL_SERVICES
        auto* side = Sidebar();
        SidebarSectionSpec section;
        section.id = "test-section"; section.title = "SDK";
        Check(side && side->RegisterSection(section, sidebar_) == PULSE_OK, "register sidebar section");
        SidebarItemSpec item;
        item.id = "entry"; item.label = "SDK entry"; item.action_kind = PULSE_SIDEBAR_ACTION_COMMAND;
        item.on_activate = [](std::string_view) {};
        Check(sidebar_.UpsertItem(item) == PULSE_OK, "add sidebar command");
        StatusItem chip;
        chip.id = "ready"; chip.text = "SDK";
        Check(AddStatusItem(chip) == PULSE_OK && UpdateStatusItem("ready", chip) == PULSE_OK, "add and update status item");
        Check(OnFolderChange([this](const FolderContext&) {
            if (!tested_) (void)Post([this] { Exercise(); });
        }) == PULSE_OK, "observe directory");
        return Post([this] { Exercise(); });
    }
    void OnStop() override {
        EndWatch();
        sidebar_.Reset();
        if (root_.empty()) return;
        Check(tested_, "fixture loaded");
        if (interactive_) {
            Check(stage_ == 4, "directory filter round trip stage=" + std::to_string(stage_));
            Check(sample_selected_ && modal_cancelled_ && modal_accepted_, "workbench selection and preference round trip");
        } else if (!cards_) Check(page_ready_, "asynchronous directory page reached ready");
        std::ofstream(root_ / "platform.txt", std::ios::binary) << log_.str() << "failures=" << failures_ << "\n";
        root_.clear();
    }
};
}
PULSE_APP(PlatformProbe)
