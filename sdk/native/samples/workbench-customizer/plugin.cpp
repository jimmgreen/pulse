#include <pulse/app.hpp>
#include <pulse/kit.hpp>
#include <algorithm>
#include <charconv>
#include "strings.gen.hpp"

using namespace pulse::sdk;
namespace {
std::string Label(std::string text, size_t limit) {
    for (char& c : text) if (static_cast<unsigned char>(c) < 32 || c == 127) c = ' ';
    if (text.size() <= limit) return text;
    while (limit && (static_cast<unsigned char>(text[limit]) & 0xc0u) == 0x80u) --limit;
    text.resize(limit);
    return text;
}

class Customizer final : public App {
    SidebarClient::Section section_;
    Panel panel_;
    bool picking_ = false;

    // Preferences are local to this plugin. Pulse owns persistence and
    // displays them on its normal extension settings page.
    ModelTree Preferences() {
        using namespace kit;
        return ModelTree(Page("workbench-page", {
            Section("customize", Text(strings::Title()), {
                SwitchRow("counts", Text(strings::ShowCount()), {}, "counts", "icon:hash"),
                ChoiceRow("split", Text(strings::SplitDirection()), {}, "split",
                          {Text(strings::SideBySide()), Text(strings::Stacked())}),
                ChoiceRow("sort", Text(strings::SortOrder()), {}, "sort",
                          {Text(strings::Ascending()), Text(strings::Descending())}),
                ModelNode::SettingsRow("click", Text(strings::ClickAction()), {},
                    ModelNode(PULSE_UI_MODEL_SELECT, "click.input").Text(Text(strings::ClickAction())).State("click")
                        .Options({Text(strings::Actions()), Text(strings::FolderPanel()), Text(strings::Layout()),
                                  Text(strings::Options())}).MinWidth(180).MaxWidth(300), {}, false),
            }),
        }));
    }
    std::string Order() { return Settings().GetInt("sort", 0) == 1 ? "nameDesc" : "nameAsc"; }
    LocalText ClickLabel() {
        switch (Settings().GetInt("click", 0)) {
        case 1: return strings::FolderPanel();
        case 2: return strings::Layout();
        case 3: return strings::Options();
        default: return strings::Actions();
        }
    }
    void ApplyPreferences() {
        if (panel_.Id()) (void)panel_.Set("order", Order());
        const auto current = CurrentSelection();
        (void)UpdateStatusItem("selection", Chip(current ? current->Count() : 0));
        (void)SetStatusItemVisible("selection", Settings().GetBool("counts", true));
    }
    void Warn() { Toast(Text(strings::Unavailable()), Tone::Warning); }
    void OpenPanel() {
        auto* model = UiModel();
        if (!model) { Warn(); return; }
        // Keep the user's filter and current page when the panel is already open.
        if (panel_.Id()) {
            PulseUiMountV3 mount{};
            if (HostApi().Query(PULSE_UI_MOUNT_INTERFACE, 3, mount) == PULSE_OK && mount.activate &&
                mount.activate(mount.context, panel_.Id()) == PULSE_OK) return;
        }
        ModelDataSource data;
        data.filter = "query";
        data.sort = "order";
        data.status = "status";
        data.error = "error";
        ModelNode files(PULSE_UI_MODEL_VIRTUAL_LIST, "items");
        files.DataSource(data).MinHeight(260);
        ModelNode root(PULSE_UI_MODEL_STACK, "workbench");
        root.Gap(8).Children({
            ModelNode::Label("folder", "").HostBinding("context.directory"),
            ModelNode::Label("selection", "").HostBinding("context.selectionName"),
            ModelNode::Input("filter", Text(strings::Filter()), "query"),
            ModelNode(PULSE_UI_MODEL_STACK, "tools").Horizontal().Gap(6).Children({
                ModelNode::Button("refresh", Text(strings::Refresh()), "reload"),
                ModelNode::Button("next", Text(strings::Next()), "more")
            }),
            std::move(files),
            ModelNode::Label("issue", "").HostBinding("state.error")
        });
        ModelTree tree(std::move(root));
        tree.State("query", "").State("order", Order()).State("status", "idle").State("error", "")
            .DataAction("reload", "items", "refresh").DataAction("more", "items", "nextPage");
        if (model->CreatePanel(Text(strings::FolderPanel()), tree, panel_) != PULSE_OK) { Warn(); return; }
        // A narrow host can fall back to a separate window.
        if (auto* mount = UiMount()) (void)mount->Set(panel_.Id(), PULSE_UI_MOUNT_SIDEBAR_RIGHT);
    }
    void Toggle() {
        auto* actions = Actions();
        PulsePaneState pane{};
        const auto split = Settings().GetInt("split", 0) == 1 ?
            PULSE_ACTION_LAYOUT_TWO_HORIZONTAL : PULSE_ACTION_LAYOUT_TWO_VERTICAL;
        if (!actions || actions->PaneQueryState(pane) != PULSE_OK ||
            actions->SetLayout(pane.count == 1 ? split : PULSE_ACTION_LAYOUT_SINGLE) != PULSE_OK)
            Warn();
    }
    void Browse(bool settings) {
        if (picking_) return;
        auto* palette = Palette();
        auto* picker = Pickers();
        std::vector<PaletteItem> source;
        if (!palette || !picker || palette->List(source) != PULSE_OK) { Warn(); return; }
        auto rows = std::make_shared<std::vector<PaletteItem>>();
        for (auto& item : source) {
            if ((item.id == "settings.set") != settings) continue;
            rows->push_back(std::move(item));
        }
        if (rows->empty()) { Warn(); return; }
        Show(rows, settings, 0);
    }
    void Show(std::shared_ptr<std::vector<PaletteItem>> rows, bool settings, size_t offset) {
        // Page the full list so growth in the host registry never silently hides items.
        constexpr size_t page = 510;
        const size_t end = (std::min)(rows->size(), offset + page);
        struct Labels { std::string id, title, detail, shortcut; };
        std::vector<Labels> text;
        std::vector<PulseQuickPickItem> items;
        text.reserve(page + 2);
        items.reserve(page + 2);
        auto add = [&](Labels labels, uint32_t flags) {
            auto& t = text.emplace_back(std::move(labels));
            PulseQuickPickItem item{};
            item.size = sizeof(item);
            item.flags = flags;
            item.id = View(t.id);
            item.title = View(t.title);
            item.detail = View(t.detail);
            item.shortcut = View(t.shortcut);
            items.push_back(item);
        };
        if (offset) add({"previous", Text(strings::Previous()), {}, {}}, 0);
        for (size_t i = offset; i < end; ++i) {
            const auto& row = rows->at(i);
            auto title = row.title.empty() ? row.id : row.title;
            if (!row.choice.empty()) title += " · " + row.choice;
            if (row.Checked()) title = "✓ " + title;
            auto detail = row.group + "  " + (row.key.empty() ? row.id : row.key);
            if (!row.disabledReason.empty()) detail += " · " + row.disabledReason;
            else if (!row.value.empty()) detail += " · " + row.value;
            add({std::to_string(i), Label(title, 256), Label(detail, 256), Label(row.shortcut, 64)},
                row.Enabled() ? PULSE_QUICK_PICK_ITEM_NONE : PULSE_QUICK_PICK_ITEM_DISABLED);
        }
        if (end < rows->size()) add({"next", Text(strings::Next()), {}, {}}, 0);
        const auto title = Text(settings ? strings::Options() : strings::Actions());
        PulseQuickPickRequest request{};
        request.size = sizeof(request);
        request.title = View(title);
        request.item_count = static_cast<uint32_t>(items.size());
        request.items = items.data();
        picking_ = true;
        const auto status = Pickers()->QuickPick(request, [this, rows, settings, offset, end](const PickerResultData& result) {
            picking_ = false;
            if (result.outcome == PULSE_PICKER_CANCELLED) return;
            if (result.outcome != PULSE_PICKER_ACCEPTED) { Warn(); return; }
            const auto id = result.selected_id;
            // Return from the modal picker before attempting a second modal call.
            if (Post([this, id, rows, settings, offset, end] {
                if (id == "next" && end < rows->size()) { Show(rows, settings, end); return; }
                if (id == "previous" && offset >= page) { Show(rows, settings, offset - page); return; }
                size_t index = 0;
                auto parsed = std::from_chars(id.data(), id.data() + id.size(), index);
                if (parsed.ec != std::errc{} || parsed.ptr != id.data() + id.size() || index < offset || index >= end)
                    return;
                auto* palette = Palette();
                const auto applied = palette ? palette->Invoke(rows->at(index)) : PULSE_ERROR_UNAVAILABLE;
                if (applied == PULSE_ERROR_STATE) Toast(Text(strings::Changed()), Tone::Warning);
                else if (applied != PULSE_OK && applied != PULSE_ERROR_PERMISSION) Warn();
            }) != PULSE_OK) Warn();
        });
        if (status != PULSE_OK) { picking_ = false; Warn(); }
    }

    StatusItem Chip(size_t count) {
        StatusItem chip;
        chip.id = "selection";
        chip.text = Text(strings::Selection(std::to_string(count)));
        chip.tooltip = Text(ClickLabel());
        chip.tone = PULSE_STATUS_TONE_ACCENT;
        chip.on_click = [this] {
            switch (Settings().GetInt("click", 0)) {
            case 1: OpenPanel(); break;
            case 2: Toggle(); break;
            case 3: Browse(true); break;
            default: Browse(false); break;
            }
        };
        return chip;
    }
public:
    using App::App;
    PulseStatus OnStart() override {
        auto status = Command("toggle-split", strings::Layout()).Anything().Background().Icon(PULSE_ICON_TABS).Toolbar()
            .Run([this](const Selection&) { Toggle(); });
        if (status != PULSE_OK) return status;
        status = Command("browse-actions", strings::Actions()).Anything().Background().Icon(PULSE_ICON_SEARCH).Toolbar()
            .Shortcut("Ctrl+Alt+F8").Run([this](const Selection&) { Browse(false); });
        if (status != PULSE_OK) return status;
        status = Command("browse-settings", strings::Options()).Anything().Background().Icon(PULSE_ICON_GEAR)
            .Run([this](const Selection&) { Browse(true); });
        if (status != PULSE_OK) return status;
        status = Command("folder-panel", strings::FolderPanel()).Anything().Background().Icon(PULSE_ICON_FOLDER)
            .Shortcut("Ctrl+Alt+F9").Run([this](const Selection&) { OpenPanel(); });
        if (status != PULSE_OK) return status;
        if (auto* sidebar = Sidebar()) {
            SidebarSectionSpec section;
            section.id = "workbench";
            section.title = Text(strings::Title());
            if (sidebar->RegisterSection(section, section_) == PULSE_OK) {
                auto add = [&](std::string id, LocalText title) {
                    SidebarItemSpec item;
                    item.id = std::move(id);
                    item.label = Text(title);
                    item.action_kind = PULSE_SIDEBAR_ACTION_COMMAND;
                    item.on_activate = [this](std::string_view key) {
                        if (key == "layout") Toggle();
                        else if (key == "folder") OpenPanel();
                        else Browse(key == "settings");
                    };
                    (void)section_.UpsertItem(item);
                };
                add("actions", strings::Actions());
                add("settings", strings::Options());
                add("layout", strings::Layout());
                add("folder", strings::FolderPanel());
            }
        }
        const auto current = CurrentSelection();
        if (AddStatusItem(Chip(current ? current->Count() : 0)) == PULSE_OK) {
            (void)OnSelectionChange([this](const auto& context) {
                (void)UpdateStatusItem("selection", Chip(context.selection_count));
            });
        }
        Settings().OnReady([this] { ApplyPreferences(); });
        Settings().OnChanged([this] { ApplyPreferences(); });
        if (SettingsPages()) {
            const auto page = SettingsPage({strings::Title(), [this] { return Preferences(); },
                {{"counts", "true"}, {"split", "0"}, {"sort", "0"}, {"click", "0"}}, {}});
            if (page != PULSE_OK && page != PULSE_ERROR_UNAVAILABLE) return page;
        }
        return PULSE_OK;
    }
    void OnStop() override {
        picking_ = false;
        panel_.Close();
        section_.Reset();
    }
};
}
PULSE_APP(Customizer)
