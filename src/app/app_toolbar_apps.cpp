// app_toolbar_apps.cpp — pinned apps on the toolbar:
// view model, click, drop mode, the chip ⋯ rows and the 自定义工具栏 section.
// Program data (names, icons, which types an app opens) comes from
// toolbar_apps.h; opening goes through OpsManager::OpenProgramIn with the
// same arguments a program row in the list gets for dropped files.
#include "app_internal.h"
#include "link_resolve.h"
#include "toolbar_apps.h"
#include "selection_caps.h"
#include "../common/json_value.h"
#include "../ui/form_dialog.h"

#include "../common/localization.h"
#include "../ui/command_icons.h"
#include "../ui/toolbar_pin_drag.h"
#include "../ui/drag_drop.h"
#include "../ui/fluent_menu.h"
#include "../ui/toolbar_picker.h"

#include <shlobj.h>

#include <algorithm>
#include <map>

namespace pulse {
namespace {

constexpr size_t kFitScanCap = 256;        // items looked at for the hints
constexpr size_t kSelectionScanCap = 2000; // larger selections: no hints

app::ToolbarAppWork Work(AppState& s) {
    return [&s](std::function<void()> job) { s.worker.EnqueueIo(std::move(job)); };
}

std::wstring Fill(std::wstring text, const wchar_t* token, const std::wstring& value) {
    const size_t at = text.find(token);
    if (at != std::wstring::npos) text.replace(at, wcslen(token), value);
    return text;
}

std::wstring Text(l10n::StringId id) { return l10n::Get(id); }

// The dragged or selected items, as file types with counts. Folders and items
// without a type are `unknown` (they never dim an app).
struct ItemTypes {
    std::map<std::wstring, size_t> exts;
    size_t unknown = 0;
    size_t total = 0;
};

void AddItem(ItemTypes& t, const std::wstring& name, bool is_dir) {
    ++t.total;
    const std::wstring ext = is_dir ? std::wstring() : app::ToolbarFileExt(name);
    if (ext.empty() || ext == L".lnk") ++t.unknown;
    else ++t.exts[ext];
}

ItemTypes TypesOfPaths(const std::vector<std::wstring>& paths) {
    ItemTypes t;
    for (size_t i = 0; i < paths.size() && i < kFitScanCap; ++i) AddItem(t, paths[i], false);
    return t;
}

ItemTypes TypesOfSelection(AppState& s) {
    ItemTypes t;
    const app::Tab* tab = ActiveTab(s);
    if (!tab || !tab->snapshot || IsRecycleTab(tab)) return t;
    const size_t count = tab->SelectedCount();
    if (count == 0 || count > kSelectionScanCap) return t;
    const auto indices = tab->SelectedIndices();
    for (size_t i = 0; i < indices.size() && i < kFitScanCap; ++i) {
        const int index = indices[i];
        if (index < 0 || index >= static_cast<int>(tab->EntryCount())) continue;
        const auto& entry = tab->EntryAt(index);
        AddItem(t, entry.name, entry.is_dir);
    }
    return t;
}

struct FitCount {
    size_t opens = 0, rejects = 0, unknown = 0;
    app::AppFit Fit() const { return app::AppFitFromCounts(opens, rejects, unknown); }
};

FitCount CountFit(AppState& s, const std::wstring& exe, const ItemTypes& types) {
    FitCount c;
    c.unknown = types.unknown;
    for (const auto& [ext, n] : types.exts) {
        const int v = exe.empty() ? -1 : app::ToolbarAppOpens(exe, ext, s.hwnd, Work(s));
        (v > 0 ? c.opens : v == 0 ? c.rejects : c.unknown) += n;
    }
    return c;
}

// Two pins can share a name (a renamed copy, two versions side by side):
// the file name tells them apart in the tooltip, the menus and the dialog.
void Disambiguate(AppState& s, size_t index, app::ToolbarAppInfo& info) {
    for (size_t j = 0; j < s.appPrefs.toolbar_apps.size(); ++j) {
        if (j == index) continue;
        const app::ToolbarAppInfo other = app::ToolbarApp(s.appPrefs.toolbar_apps[j], s.hwnd, Work(s));
        if (!other.name.empty() && _wcsicmp(other.name.c_str(), info.name.c_str()) == 0) {
            info.name += L" (" + fs::StripLnkSuffix(app::ToolbarFileName(info.path)) + L")";
            return;
        }
    }
}

app::ToolbarAppInfo AppAt(AppState& s, size_t index) {
    if (index >= s.appPrefs.toolbar_apps.size()) return {};
    app::ToolbarAppInfo info = app::ToolbarApp(s.appPrefs.toolbar_apps[index], s.hwnd, Work(s));
    Disambiguate(s, index, info);
    return info;
}

// Ready description: the cached one, or read now (a click, a drop, a menu).
app::ToolbarAppInfo AppNow(AppState& s, size_t index) {
    app::ToolbarAppInfo info = AppAt(s, index);
    if (!info.ready && index < s.appPrefs.toolbar_apps.size()) {
        info = app::DescribeToolbarAppNow(s.appPrefs.toolbar_apps[index]);
        Disambiguate(s, index, info);
    }
    return info;
}

// What a click or a drop starts: the program, or the pinned shortcut when it
// does not resolve to one (a Store app's shortcut still starts).
std::wstring LaunchTarget(const app::ToolbarAppInfo& info) {
    return info.exe.empty() ? app::ToolbarPlainPath(info.path) : info.exe;
}

// The items an app takes: every item when `all`; otherwise folders, items the
// app lists in 打开方式 and shortcuts whose target it opens (passed as that
// target, which is what the program can read).
std::vector<std::wstring> ItemsFor(const std::wstring& exe, const std::vector<std::wstring>& items, bool all) {
    if (all || exe.empty()) return items;
    std::vector<std::wstring> out;
    for (const auto& item : items) {
        const std::wstring ext = app::ToolbarFileExt(item);
        const DWORD attrs = GetFileAttributesW(item.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            out.push_back(item);
        } else if (ext == L".lnk") {
            fs::DirEntry entry;
            if (app::ResolveLink(item, entry) && !entry.link_target.empty()) {
                if (entry.link_target_is_dir ||
                    app::ToolbarAppOpensNow(exe, app::ToolbarFileExt(entry.link_target)))
                    out.push_back(entry.link_target);
            }
        } else if (app::ToolbarAppOpensNow(exe, ext)) {
            out.push_back(item);
        }
    }
    return out;
}

void Start(AppState& s, const std::wstring& program, const std::vector<std::wstring>& items) {
    const std::wstring folder = fs::ParentPath(fs::NormalizePath(program));
    s.ops.OpenProgramIn(program, folder, items.empty() ? std::wstring() : ui::DropLaunchArguments(items));
}

const app::ToolbarScript* pinned_script(const AppState& s, size_t index)
{
    if(index >= s.appPrefs.toolbar_apps.size()) return nullptr;
    return app::find_toolbar_script(s.appPrefs.m_toolbar_scripts, s.appPrefs.toolbar_apps[index]);
}

std::wstring script_directory(AppState& s)
{
    const app::Tab* tab = ActiveTab(s);
    if(!tab || tab->current_path.empty() || fs::IsVirtualPath(tab->current_path) ||
       tab->content_results || tab->search_entries || app::IsUncServerRoot(tab->current_path))
        return {};
    return tab->current_path;
}

void run_toolbar_script(AppState& s, const app::ToolbarScript& script)
{
    const std::wstring folder = script_directory(s);
    if(folder.empty())
    {
        s.notification_toast.ShowSnack(s.hwnd, ui::SnackIcon::Window,
            Text(l10n::StringId::ToolbarScriptNeedsFolder), {}, {}, {}, 2600);
        return;
    }

    if(app::toolbar_script_kind(script.m_path) == app::ToolbarScriptKind::Batch &&
       fs::IsUncPath(folder))
    {
        s.notification_toast.ShowSnack(s.hwnd, ui::SnackIcon::Window,
            Text(l10n::StringId::ToolbarScriptNeedsDrive), {}, {}, {}, 3500);
        return;
    }

    const auto launch = app::toolbar_script_launch(script);
    s.ops.OpenProgramIn(launch.m_program, folder, launch.m_arguments);
}

void add_script_field(extensions::UiTree& tree, const std::string& key, l10n::StringId label,
                      const std::wstring& value)
{
    extensions::UiNode caption;
    caption.id = key + "_label";
    caption.type = extensions::UiNodeType::Text;
    caption.text = json::Utf8(Text(label));
    tree.root.children.push_back(std::move(caption));

    extensions::UiNode input;
    input.id = key;
    input.type = extensions::UiNodeType::TextInput;
    input.state = key;
    tree.root.children.push_back(std::move(input));
    tree.state.push_back({key, json::Utf8(value)});
}

bool configure_toolbar_script(AppState& s, HWND owner, ui::ToolbarPickerTile& row)
{
    std::wstring path;
    if(!PickToolbarAppFile(s, owner, path, true) ||
       app::toolbar_script_kind(path) == app::ToolbarScriptKind::Unsupported)
        return false;

    const std::wstring filename = app::ToolbarFileName(path);
    const size_t dot = filename.find_last_of(L'.');
    const std::wstring default_name = dot == 0 ? filename : filename.substr(0, dot);
    const auto* previous = app::find_toolbar_script(s.appPrefs.m_toolbar_scripts, path);
    extensions::UiTree tree;
    tree.root.id = "toolbar_script";
    tree.root.gap = 8;
    add_script_field(tree, "title", l10n::StringId::ToolbarScriptName,
                     previous ? previous->m_name : default_name);
    add_script_field(tree, "arguments", l10n::StringId::ToolbarScriptArguments,
                     previous ? previous->m_arguments : std::wstring{});

    ui::FormDialogSpec spec;
    spec.title = Text(l10n::StringId::ToolbarAddScript);
    spec.message = Text(l10n::StringId::ToolbarScriptFolder);
    spec.form = std::move(tree);
    spec.form_height_dip = 150.0f;
    spec.buttons = {{Text(l10n::StringId::Save), ui::FormDialogButtonKind::Primary},
                    {Text(l10n::StringId::Cancel)}};
    spec.default_button = 0;
    spec.cancel_button = 1;
    bool accepted = false;
    std::wstring name, arguments;
    spec.on_closed = [&](int button, std::vector<extensions::UiStateEntry> fields)
    {
        if(button != 0) return;
        for(const auto& field : fields)
        {
            if(field.key == "title") name = json::Wide(field.value);
            else if(field.key == "arguments") arguments = json::Wide(field.value);
        }
        accepted = true;
    };

    ui::FormDialog dialog;
    if(!dialog.ShowModal(owner, std::move(spec), s.darkMode, s.accentColor) || !accepted)
        return false;

    if(name.find_first_not_of(L" \t") == std::wstring::npos) name = default_name;
    row.value = std::move(path);
    row.label = std::move(name);
    row.m_script_arguments = std::move(arguments);
    row.m_is_script = true;
    row.caption = row.value;
    return true;
}

// Pin suggestions offered by the chip ⋯ flyout, kept for the command ids.
std::vector<app::SuggestedToolbarApp>& MenuSuggestions() {
    static std::vector<app::SuggestedToolbarApp> list;
    return list;
}

// The file types in the current folder, most common first.
std::vector<std::wstring> FolderTypes(AppState& s, size_t cap) {
    std::vector<std::wstring> out;
    const app::Tab* tab = ActiveTab(s);
    if (!tab || !tab->snapshot || IsRecycleTab(tab)) return out;
    std::map<std::wstring, size_t> counts;
    const size_t n = std::min<size_t>(tab->EntryCount(), 5000);
    for (size_t i = 0; i < n; ++i) {
        const auto& entry = tab->EntryAt(static_cast<int>(i));
        if (entry.is_dir) continue;
        const std::wstring ext = app::ToolbarFileExt(entry.name);
        if (!ext.empty() && ext != L".lnk" && ext != L".exe") ++counts[ext];
    }
    std::vector<std::pair<std::wstring, size_t>> sorted(counts.begin(), counts.end());
    std::stable_sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    for (size_t i = 0; i < sorted.size() && out.size() < cap; ++i) out.push_back(sorted[i].first);
    return out;
}

// ".dwg .dxf" — the folder's types an app opens, for the sheet's caption.
std::wstring TypesCaption(const std::wstring& exe, const std::vector<std::wstring>& folder_types) {
    std::wstring out;
    size_t shown = 0;
    for (const auto& ext : folder_types) {
        if (!app::ToolbarAppOpensNow(exe, ext)) continue;
        if (shown == 4) { out += L" …"; break; }
        if (!out.empty()) out += L" ";
        out += ext;
        ++shown;
    }
    return out;
}

}  // namespace

std::vector<app::ToolbarAppSlot> toolbar_app_slots(const AppState& s)
{
    const auto& apps = s.appPrefs.toolbar_apps;
    return app::toolbar_app_slots(std::span(apps).first(std::min(apps.size(), app::kMaxToolbarApps)),
                                  s.appPrefs.m_toolbar_scripts);
}

std::vector<ui::FluentMenuItem> toolbar_script_menu_items(const AppState& s)
{
    std::vector<ui::FluentMenuItem> items;
    const auto& apps = s.appPrefs.toolbar_apps;
    for(size_t i = 0; i < apps.size() && i < app::kMaxToolbarApps; ++i)
    {
        const auto* script = pinned_script(s, i);
        if(!script) continue;

        ui::FluentMenuItem item;
        item.command = app::CmdToolbarAppBase + static_cast<int>(i);
        item.text = script->m_name;
        item.tooltip = script->m_path;
        item.glyph = ui::command_icons::kGlyphScript;
        items.push_back(std::move(item));
    }
    return items;
}

std::vector<ui::WindowViewModel::ToolbarAppPin> ToolbarAppPins(AppState& s)
{
    std::vector<ui::WindowViewModel::ToolbarAppPin> out;
    const auto slots = toolbar_app_slots(s);
    if(slots.empty()) return out;
    const ItemTypes types = s.toolbarDropMode ? TypesOfPaths(s.toolbarDropSources) : TypesOfSelection(s);
    for(const auto& slot : slots)
    {
        ui::WindowViewModel::ToolbarAppPin pin;
        pin.m_app_index = slot.m_app_index;
        pin.m_script_group = slot.m_script_group;
        if(const auto* script = pinned_script(s, slot.m_app_index))
        {
            pin.name = slot.m_script_group ? Text(l10n::StringId::ToolbarScripts) : script->m_name;
            pin.m_is_script = true;
        }
        else
        {
            const app::ToolbarAppInfo info = AppAt(s, slot.m_app_index);
            pin.name = info.name;
            pin.icon = info.icon;
            if(types.total > 0) pin.fit = static_cast<int>(CountFit(s, info.exe, types).Fit());
        }
        out.push_back(std::move(pin));
    }
    return out;
}

void OpenWithToolbarApp(AppState& s, size_t app, const std::vector<std::wstring>& items, bool all) {
    if(app >= s.appPrefs.toolbar_apps.size() || pinned_script(s, app)) return;
    const app::ToolbarAppInfo info = AppNow(s, app);
    Start(s, LaunchTarget(info), ItemsFor(info.exe, items, all));
}

void DropOnToolbarApp(AppState& s, size_t slot, const std::vector<std::wstring>& items, bool all)
{
    const auto slots = toolbar_app_slots(s);
    if(slot >= slots.size()) return;
    const size_t app = slots[slot].m_app_index;
    if(pinned_script(s, app)) return;
    const app::ToolbarAppInfo info = AppNow(s, app);
    std::vector<std::wstring> handed = ItemsFor(info.exe, items, all);
    const size_t count = handed.size();
    Start(s, LaunchTarget(info), handed);
    // As in the prototype: the icon gulps the drop, then a note says what
    // went where.
    ui::GulpToolbarApp(&s.renderer, static_cast<int>(slot));
    if (count > 0 && s.hwnd)
        s.notification_toast.ShowSnack(s.hwnd, ui::SnackIcon::Window,
            Fill(Fill(Text(l10n::StringId::ToolbarAppOpened), L"{app}", info.name), L"{n}", std::to_wstring(count)),
            std::wstring{}, {}, std::wstring{}, 2600);
}

void RunToolbarApp(AppState& s, size_t app, bool from_toolbar)
{
    if(app >= s.appPrefs.toolbar_apps.size()) return;
    if(const auto* script = pinned_script(s, app))
    {
        if(from_toolbar) run_toolbar_script(s, *script);
        return;
    }
    const app::Tab* tab = ActiveTab(s);
    std::vector<std::wstring> selected;
    if (tab && !IsRecycleTab(tab) && tab->SelectedCount() > 0) selected = SelectedFullPaths(*tab);
    // Opens the selected items it takes; with none of them (or nothing
    // selected) the click just starts the program.
    OpenWithToolbarApp(s, app, selected, false);
}

std::wstring ToolbarAppName(AppState& s, size_t app) {
    return app < s.appPrefs.toolbar_apps.size() ? AppNow(s, app).name : std::wstring();
}

bool PinToolbarApp(AppState& s, const std::wstring& path) {
    if (!app::AddToolbarAppPath(s.appPrefs.toolbar_apps, path)) return false;
    if (!s.isolatedTest) s.appPrefs.Save();
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

std::wstring ToolbarAppTooltip(AppState& s, size_t slot)
{
    const auto slots = toolbar_app_slots(s);
    if(slot >= slots.size()) return {};
    if(slots[slot].m_script_group) return Text(l10n::StringId::ToolbarScripts);
    const size_t app = slots[slot].m_app_index;
    if(const auto* script = pinned_script(s, app)) return script->m_name + L"\n" + script->m_path;
    const app::ToolbarAppInfo info = AppAt(s, app);
    const ItemTypes types = TypesOfSelection(s);
    const FitCount c = types.total > 0 ? CountFit(s, info.exe, types) : FitCount{};
    switch (c.Fit()) {
    case app::AppFit::All: return Fill(Text(l10n::StringId::ShellOpenApp), L"{app}", info.name);
    case app::AppFit::Some:
        return Fill(Fill(Text(l10n::StringId::ToolbarAppOpenSome), L"{app}", info.name), L"{n}",
                    std::to_wstring(c.opens + c.unknown));
    case app::AppFit::None: return Fill(Text(l10n::StringId::ToolbarAppCannotOpen), L"{app}", info.name);
    default: return Fill(Text(l10n::StringId::ToolbarAppTip), L"{app}", info.name);
    }
}

void UpdateToolbarDropMode(AppState& s, const std::vector<std::wstring>& sources) {
    // A single program among the dragged items can be pinned (no COM here:
    // a shortcut is checked when it is dropped).
    std::wstring program;
    if (sources.size() == 1) {
        const std::wstring& source = sources.front();
        const std::wstring ext = app::ToolbarFileExt(source);
        if ((ext == L".lnk" || ui::IsDropLaunchProgram(source)) &&
            !app::ProgramListHas(s.appPrefs.toolbar_apps, source) &&
            s.appPrefs.toolbar_apps.size() < app::kMaxToolbarApps)
            program = source;
    }
    const bool mode = !s.appPrefs.toolbar_apps.empty() || !program.empty();
    if (mode != s.toolbarDropMode || program != s.toolbarDropProgram || sources != s.toolbarDropSources) {
        s.toolbarDropMode = mode;
        s.toolbarDropProgram = std::move(program);
        s.toolbarDropSources = mode ? sources : std::vector<std::wstring>{};
        InvalidateRect(s.hwnd, nullptr, FALSE);
    }
}

bool ResolveToolbarAppDrop(AppState& s, const ui::WindowViewModel& vm, const ui::HitTestResult& hit,
                           const std::vector<std::wstring>& sources, POINT pt, DWORD key_state,
                           DWORD allowed, DWORD& effect) {
    s.dropToolbarApp = -1;
    s.dropToolbarForce = false;
    s.dropToolbarPin = false;
    if (!vm.toolbar_drop_mode) return false;
    const DWORD open_effect = (allowed & DROPEFFECT_COPY) ? DROPEFFECT_COPY
        : (allowed & DROPEFFECT_LINK) ? DROPEFFECT_LINK : DROPEFFECT_NONE;
    const auto badge = [&](std::wstring text) {
        s.dropBadge = std::move(text);
        s.dropBadgeX = static_cast<float>(pt.x);
        s.dropBadgeY = static_cast<float>(pt.y);
        InvalidateRect(s.hwnd, nullptr, FALSE);
    };
    if (hit.region == ui::HitTestResult::ToolbarPinLabel) {
        effect = DROPEFFECT_NONE;
        if (!s.toolbarDropProgram.empty() && open_effect != DROPEFFECT_NONE) {
            s.dropToolbarPin = true;
            badge(Fill(Text(l10n::StringId::ToolbarPinApp), L"{app}",
                       fs::StripLnkSuffix(app::ToolbarFileName(s.toolbarDropProgram))));
            effect = (allowed & DROPEFFECT_LINK) ? DROPEFFECT_LINK : open_effect;
        } else {
            InvalidateRect(s.hwnd, nullptr, FALSE);
        }
        return true;
    }
    const int from = static_cast<int>(vm.toolbar_pins.size());
    if (hit.region != ui::HitTestResult::ToolbarPin || hit.index < from) return false;
    const size_t slot = static_cast<size_t>(hit.index - from);
    if(slot >= vm.toolbar_apps.size()) return false;
    const auto& pin = vm.toolbar_apps[slot];
    const size_t app = pin.m_app_index;
    if(app >= s.appPrefs.toolbar_apps.size()) return false;
    s.springRow = -1;
    effect = DROPEFFECT_NONE;
    if(pin.m_is_script)
    {
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return true;
    }
    const app::ToolbarAppInfo info = AppAt(s, app);
    // A program is not handed itself.
    if (open_effect == DROPEFFECT_NONE || (!info.exe.empty() && ui::DropIntoOwnFolder(sources, info.exe))) {
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return true;
    }
    const bool shift = (key_state & MK_SHIFT) != 0;
    const FitCount c = CountFit(s, info.exe, TypesOfPaths(sources));
    const app::AppFit fit = c.Fit();
    s.dropToolbarApp = static_cast<int>(slot);
    if (fit == app::AppFit::None && !shift) {
        // Outline stays off: nothing would open. Shift forces it.
        s.dropToolbarApp = -1;
        badge(Fill(Text(l10n::StringId::ToolbarAppCannotOpen), L"{app}", info.name) + L" · " +
              Text(l10n::StringId::ToolbarAppForceHint));
        return true;
    }
    s.dropToolbarForce = shift && fit != app::AppFit::All && fit != app::AppFit::Neutral;
    if (s.dropToolbarForce)
        badge(Fill(Text(l10n::StringId::ToolbarAppForceOpen), L"{app}", info.name));
    else if (fit == app::AppFit::Some)
        badge(Fill(Fill(Text(l10n::StringId::ToolbarAppOpenSome), L"{app}", info.name), L"{n}",
                   std::to_wstring(c.opens + c.unknown + (sources.size() > kFitScanCap ? sources.size() - kFitScanCap : 0))));
    else
        badge(Fill(Text(l10n::StringId::ShellOpenApp), L"{app}", info.name));
    effect = open_effect;
    return true;
}

std::vector<ui::FluentMenuItem> ToolbarAppMenuItems(AppState& s) {
    std::vector<ui::FluentMenuItem> items;
    MenuSuggestions().clear();
    const app::Tab* tab = ActiveTab(s);
    if (!tab || IsRecycleTab(tab) || tab->SelectedCount() == 0) return items;
    const ItemTypes types = TypesOfSelection(s);
    // 用 <pinned app> 打开, for the apps that open some of the selection.
    for (size_t i = 0; i < s.appPrefs.toolbar_apps.size() && i < app::kMaxToolbarApps; ++i) {
        if(pinned_script(s, i)) continue;
        const app::ToolbarAppInfo info = AppNow(s, i);
        const app::AppFit fit = types.total > 0 ? CountFit(s, info.exe, types).Fit() : app::AppFit::Neutral;
        if (fit == app::AppFit::None) continue;
        ui::FluentMenuItem item;
        item.command = app::CmdToolbarAppBase + static_cast<int>(i);
        item.text = Fill(Text(l10n::StringId::ShellOpenApp), L"{app}", info.name);
        item.icon = info.icon;
        items.push_back(std::move(item));
    }
    // 固定到工具栏 ▸ the programs Windows recommends for the selected types.
    if (s.appPrefs.toolbar_apps.size() < app::kMaxToolbarApps && !types.exts.empty()) {
        std::vector<std::wstring> exts;
        for (const auto& [ext, n] : types.exts) exts.push_back(ext);
        std::vector<std::wstring> exclude = s.appPrefs.toolbar_apps;
        for (size_t i = 0; i < s.appPrefs.toolbar_apps.size(); ++i) {
            const app::ToolbarAppInfo info = AppAt(s, i);
            if (!info.exe.empty()) exclude.push_back(info.exe);
        }
        auto& suggestions = MenuSuggestions();
        suggestions = app::SuggestToolbarApps(exts, exclude, 6);
        if (!suggestions.empty()) {
            ui::FluentMenuItem pin;
            pin.text = Text(l10n::StringId::PinToToolbar);
            pin.glyph = L"\xE718";
            for (size_t i = 0; i < suggestions.size(); ++i) {
                ui::FluentMenuItem child;
                child.command = app::CmdToolbarPinAppBase + static_cast<int>(i);
                child.text = suggestions[i].name;
                child.icon = suggestions[i].icon;
                pin.children.push_back(std::move(child));
            }
            items.push_back(std::move(pin));
        }
    }
    return items;
}

bool RunToolbarAppMenuCommand(AppState& s, int command, bool from_toolbar)
{
    if(command >= app::CmdToolbarAppBase && command < app::CmdToolbarAppBase + static_cast<int>(app::kMaxToolbarApps))
    {
        RunToolbarApp(s, static_cast<size_t>(command - app::CmdToolbarAppBase), from_toolbar);
        return true;
    }
    if (command >= app::CmdToolbarPinAppBase && command < app::CmdToolbarPinAppBase + 16) {
        const auto& suggestions = MenuSuggestions();
        const size_t i = static_cast<size_t>(command - app::CmdToolbarPinAppBase);
        if (i < suggestions.size()) PinToolbarApp(s, suggestions[i].exe);
        return true;
    }
    return false;
}

void FillToolbarAppRows(AppState& s, ui::ToolbarCustomizeSpec& spec) {
    spec.add_app_text = Text(l10n::StringId::ToolbarAddApp);
    spec.add_app_caption = Text(l10n::StringId::ToolbarAddAppCaption);
    spec.max_apps = app::kMaxToolbarApps;
    const std::vector<std::wstring> folder_types = FolderTypes(s, 12);
    std::vector<std::wstring> exclude = s.appPrefs.toolbar_apps;
    for(size_t i = 0; i < s.appPrefs.toolbar_apps.size(); ++i)
    {
        ui::ToolbarCustomizeRow row;
        if(const auto* script = pinned_script(s, i))
        {
            row.value = s.appPrefs.toolbar_apps[i];
            row.label = script->m_name;
            row.caption = script->m_path;
            row.m_is_script = true;
            row.m_script_arguments = script->m_arguments;
        }
        else
        {
            const app::ToolbarAppInfo info = AppNow(s, i);
            row.value = info.path;
            row.label = info.name;
            row.icon = info.icon;
            row.caption = TypesCaption(info.exe, folder_types);
            if(!info.exe.empty()) exclude.push_back(info.exe);
        }
        row.checked = true;
        spec.apps.push_back(std::move(row));
    }
    // Two unpinned programs this folder's files open with (此文件夹常用).
    if (!folder_types.empty()) {
        const std::vector<std::wstring> top(folder_types.begin(),
                                            folder_types.begin() + std::min<size_t>(folder_types.size(), 6));
        for (auto& suggestion : app::SuggestToolbarApps(top, exclude, 2)) {
            ui::ToolbarCustomizeRow row;
            row.value = suggestion.exe;
            row.label = suggestion.name;
            row.icon = suggestion.icon;
            row.badge = Text(l10n::StringId::ToolbarAppCommonHere);
            row.caption = TypesCaption(suggestion.exe, folder_types);
            spec.apps.push_back(std::move(row));
        }
    }
    spec.add_app = [&s, folder_types](HWND owner, ui::ToolbarCustomizeRow& row) {
        std::wstring path;
        if (!PickToolbarAppFile(s, owner, path)) return false;
        const app::ToolbarAppInfo info = app::DescribeToolbarAppNow(path);
        if (info.exe.empty() || !ui::IsDropLaunchProgram(info.exe)) {
            MessageBeep(MB_ICONWARNING);
            return false;
        }
        row.value = path;
        row.label = info.name;
        row.icon = info.icon;
        row.caption = TypesCaption(info.exe, folder_types);
        return true;
    };
    spec.m_add_script = [&s](HWND owner, ui::ToolbarCustomizeRow& row)
    {
        return configure_toolbar_script(s, owner, row);
    };
}

bool ApplyToolbarAppRows(AppState& s, const std::vector<ui::ToolbarPickerTile>& rows)
{
    std::vector<std::wstring> apps;
    std::vector<app::ToolbarScript> scripts;
    for(const auto& row : rows)
    {
        if(!row.checked || !app::AddToolbarAppPath(apps, row.value)) continue;
        if(row.m_is_script) scripts.push_back({row.value, row.label, row.m_script_arguments});
    }

    if(apps == s.appPrefs.toolbar_apps && scripts == s.appPrefs.m_toolbar_scripts) return false;
    s.appPrefs.toolbar_apps = std::move(apps);
    s.appPrefs.m_toolbar_scripts = std::move(scripts);
    return true;
}

}  // namespace pulse
