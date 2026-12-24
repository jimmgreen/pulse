#include "archive_paths.h"
#include "archive_service.h"
// plugin.cpp - the official Pulse 7-Zip extension: context-menu commands for
// extracting, testing, compressing and checksums, plus archive previews.
#include <windows.h>
#include <pulse/client.hpp>
#include <pulse/commands.h>
#include <pulse/dialogs.h>
#include <pulse/dispatch.h>
#include <pulse/preview.h>
#include <pulse/staging.h>
#include <pulse/tasks.h>
#include "dialogs.h"
#include "engine.h"
#include "jobs.h"
#include "settings.h"
#include "text.h"
#include "vfs_mount.h"
#include <array>
#include <filesystem>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
using pulse::sdk::View;
using T = text::Id;
namespace fs = std::filesystem;

enum class Command { Extract, To, Test, Quick, Add, Hash, Count };
constexpr const char* kFormatNames[] = {"7z", "zip", "tar", "tar.gz", "tar.xz", "tar.bz2"};
constexpr engine::Format kFormats[] = {engine::Format::SevenZip, engine::Format::Zip, engine::Format::Tar,
                                      engine::Format::TarGz, engine::Format::TarXz, engine::Format::TarBz2};
constexpr unsigned kLevels[] = {0, 1, 3, 5, 7, 9};
constexpr const char* kPreviewExtensions[] = {".7z", ".rar", ".tar", ".gz", ".tgz", ".xz", ".bz2", ".iso", ".cab", ".wim", ".001"};

struct Plugin {
    struct PendingCommand { Command command; std::vector<std::wstring> paths; };
    pulse::sdk::Host host;
    PulseCommandsV1 commands{};
    PulseStagingV1 staging{};
    PulseDialogsV1 dialogs_api{};
    PulseDispatchV1 dispatch_api{};
    PulsePreviewV1 preview{};
    std::array<pulse::sdk::CommandRegistration, static_cast<size_t>(Command::Count)> registrations;
    pulse::sdk::CommandRegistration browse_registration;
    pulse::sdk::CommandRegistration names_registration;
    pulse::sdk::CommandRegistration auto_extract_registration;
    PulseIconId browse_icon = PULSE_ICON_FOLDER;
    ArchiveVfsManager vfs;
    pulse::sdk::ContextClient::Subscription navigation;
    pulse::seven_zip::ArchiveService archive_service;
    bool auto_extract = false;  // extract-auto is registered
    std::array<PulseCommandId, static_cast<size_t>(Command::Count)> ids{};
    std::array<std::string, static_cast<size_t>(Command::Count)> titles;
    // What each command was last registered with (title, detail, placement, shown);
    // a settings change re-registers when any of them differs.
    std::array<std::string, static_cast<size_t>(Command::Count)> registered;
    std::vector<PulsePreviewProviderId> previews;
    std::unique_ptr<pulse::sdk::DispatchQueue> dispatch;
    std::unique_ptr<Dialogs> dialogs;
    std::unique_ptr<Jobs> jobs;
    std::unique_ptr<Settings> settings;
    std::optional<pulse::sdk::WorkbenchClient> workbench;
    pulse::sdk::WorkbenchClient::LocaleSubscription locale_sub;
    std::optional<PendingCommand> pending_command;
    std::optional<std::wstring> pending_open;  // an archive opened before the settings loaded
    explicit Plugin(const PulseHostV1& value) : host(value) {}
};

std::wstring Wide(PulseStringView value) {
    if (!value.data || !value.length) return {};
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data, static_cast<int>(value.length), nullptr, 0);
    std::wstring out(static_cast<size_t>(std::max(n, 0)), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data, static_cast<int>(value.length), out.data(), n);
    return out;
}
std::string Utf8(const std::wstring& value) {
    if (value.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), out.data(), n, nullptr, nullptr);
    return out;
}
std::wstring BaseName(const std::vector<std::wstring>& paths, std::optional<bool> folder = std::nullopt) {
    if (paths.size() != 1) {
        return archive_paths::ParentArchiveName(fs::path(paths.front()));
    }
    const fs::path path(paths.front());
    if (archive_paths::RootLength(path.wstring()) == path.wstring().size()) return L"Archive";
    if (!folder) {
        const DWORD attributes = GetFileAttributesW(path.c_str());
        folder = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
    }
    if (*folder) return path.filename().wstring();
    const auto stem = path.stem().wstring();
    return stem.empty() ? path.filename().wstring() : stem;
}

void RegisterArchiveService(Plugin& plugin);
PulseStatus PULSE_CALL Activate(void* value) {
    // Keep the verified format list, not the probe's 7z.dll process.
    const bool ready = !engine::SupportedFormats().empty();
    engine::ShutdownWorkers();
    if (!ready) return PULSE_ERROR_INITIALIZATION;
    // Messaging is optional. Existing menu commands work on older hosts.
    try { RegisterArchiveService(*static_cast<Plugin*>(value)); } catch (...) {}
    return PULSE_OK;
}
void PULSE_CALL Deactivate(void* value) {
    static_cast<Plugin*>(value)->archive_service.Close();
    engine::ShutdownWorkers();
}

struct Destination {
    PulseStatus status = PULSE_ERROR_STATE;
    std::string path;
    static void PULSE_CALL Chosen(void* user, PulseStatus status, PulseStringView path) {
        auto& self = *static_cast<Destination*>(user);
        self.status = status;
        try { if (status == PULSE_OK && path.data && path.length) self.path.assign(path.data, path.length); } catch (...) { self.status = PULSE_ERROR_STATE; }
    }
};

Jobs::ExtractMode ModeOf(const Settings& settings) {
    switch (settings.Mode()) {
    case Settings::ExtractMode::Folder: return Jobs::ExtractMode::Folder;
    case Settings::ExtractMode::Here: return Jobs::ExtractMode::Into;
    default: return Jobs::ExtractMode::Smart;
    }
}

// Everything comes from the extension settings: one click, no dialog, except
// "Extract to…" (a folder picker by design) and "Add to archive…" (options).
void Run(Plugin& plugin, Command command, const std::vector<std::wstring>& paths,
         pulse::seven_zip::ArchiveService::Lease dialog = {}) {
    if (paths.empty() || !plugin.settings->CommandShown(static_cast<int>(command))) return;
    const auto parent = Utf8(archive_paths::Parent(fs::path(paths.front())).wstring());
    auto& settings = *plugin.settings;
    auto& jobs = *plugin.jobs;
    switch (command) {
    case Command::Extract: {
        const auto fixed = settings.FixedFolder();
        for (const auto& path : paths)
            jobs.Extract(path, fixed.empty() ? Utf8(archive_paths::Parent(fs::path(path)).wstring()) : fixed, ModeOf(settings));
        break;
    }
    case Command::To: {
        const auto fixed = settings.FixedFolder();
        Destination chosen;
        if (plugin.staging.choose_destination(plugin.staging.context, View(fixed.empty() ? parent : fixed), Destination::Chosen, &chosen) != PULSE_OK ||
            chosen.status != PULSE_OK || chosen.path.empty()) return;
        if (dialog && !dialog->active) return;
        for (const auto& path : paths) jobs.Extract(path, chosen.path, ModeOf(settings));
        break;
    }
    case Command::Test:
        for (const auto& path : paths) {
            const auto fixed = settings.FixedFolder();
            const auto destination = fixed.empty() ? Utf8(archive_paths::Parent(fs::path(path)).wstring()) : fixed;
            const auto mode = ModeOf(settings);
            jobs.Test(path, [&jobs, path, destination, mode] { jobs.Extract(path, destination, mode); });
        }
        break;
    case Command::Quick: {
        CompressChoice choice;
        choice.options.format = kFormats[settings.Format()];
        choice.options.level = kLevels[settings.Level()];
        choice.name = BaseName(paths) + engine::FormatExtension(choice.options.format);
        jobs.Compress(paths, parent, std::move(choice));
        break;
    }
    case Command::Add: {
        Plugin* self = &plugin;
        Dialogs::CompressSource source;
        source.base = BaseName(paths, dialog ? std::optional<bool>(dialog->folder) : std::nullopt);
        source.count = paths.size();
        const auto first = Utf8(fs::path(paths.front()).filename().wstring());
        source.title = paths.size() == 1 ? first : text::Format(T::SourceMore, first, std::to_string(paths.size() - 1));
        const auto folder = archive_paths::Parent(fs::path(paths.front()));
        source.detail = text::Format(T::SourceSaveTo, Utf8(folder.filename().empty() ? folder.wstring() : folder.filename().wstring()));
        std::error_code folder_error;
        source.folder = dialog ? dialog->folder : fs::is_directory(paths.front(), folder_error);
        plugin.dialogs->ChooseCompression(source, settings.Format(), settings.Level(), {},
            [self, paths, parent, dialog](bool ok, CompressChoice choice) {
                if (dialog && !dialog->Finish()) return;
                if (ok) self->jobs->Compress(paths, parent, std::move(choice));
            });
        break;
    }
    case Command::Hash:
        jobs.Hash(paths);
        break;
    default:
        break;
    }
}

Command DialogCommand(pulse::sdk::ArchiveAction action) {
    return action == pulse::sdk::ArchiveAction::ExtractTo ? Command::To : Command::Add;
}

void RegisterArchiveService(Plugin& plugin) {
    (void)plugin.archive_service.Open(plugin.host, engine::ArchiveExtensions(),
        [&plugin](std::function<void()> fn) -> PulseStatus {
            if (plugin.settings->Ready()) return plugin.dispatch->Post(std::move(fn));
            return plugin.archive_service.AfterSettings([&plugin, fn = std::move(fn)]() mutable {
                (void)plugin.dispatch->Post(std::move(fn));
            }, [&plugin] { plugin.settings->EnsureLoaded(); });
        },
        [&plugin](pulse::sdk::ArchiveAction action) {
            if (plugin.pending_command || plugin.pending_open) return false;
            // A cold request waits in AfterSettings. The service rechecks
            // this predicate and the original selection on the dispatch turn.
            if (!plugin.settings->Ready()) return true;
            const auto command = DialogCommand(action);
            return plugin.ids[static_cast<size_t>(command)] != 0 &&
                plugin.settings->CommandShown(static_cast<int>(command));
        },
        [&plugin](pulse::seven_zip::ArchiveService::Lease dialog) {
            if (!plugin.settings->Ready()) return;
            std::vector<std::wstring> paths;
            paths.reserve(dialog->paths.size());
            for (const auto& utf8 : dialog->paths) {
                auto path = Wide(View(utf8));
                if (path.empty()) return;
                paths.push_back(std::move(path));
            }
            Run(plugin, DialogCommand(dialog->request.action), paths, dialog);
        });
}

void Invoke(Plugin& plugin, Command command, const PulseContextSelectionSnapshot& selection) {
    if (!selection.entry_count || !selection.entries) return;
    std::vector<std::wstring> paths;
    for (uint32_t i = 0; i < selection.entry_count; ++i) {
        auto path = Wide(selection.entries[i].path);
        if (!path.empty()) paths.push_back(std::move(path));
    }
    if (!plugin.settings->Ready()) {
        // The SDK selection is borrowed for the callback only. Keep the first click and
        // its paths while settings load; never run it with the startup defaults.
        if (!paths.empty() && !plugin.pending_command) plugin.pending_command = Plugin::PendingCommand{command, std::move(paths)};
        plugin.settings->EnsureLoaded();
        return;
    }
    Run(plugin, command, paths);
}

std::string Title(const Plugin& plugin, Command command) {
    const auto& settings = *plugin.settings;
    switch (command) {
    case Command::Extract:
        if (!settings.FixedFolder().empty()) return text::Get(T::CmdFixed);
        return text::Get(settings.Mode() == Settings::ExtractMode::Folder ? T::CmdFolder
                         : settings.Mode() == Settings::ExtractMode::Here ? T::CmdHere : T::CmdSmart);
    case Command::To: return text::Get(T::CmdTo);
    case Command::Test: return text::Get(T::CmdTest);
    case Command::Quick: return text::Format(T::CmdQuick, kFormatNames[settings.Format()]);
    case Command::Add: return text::Get(T::CmdAdd);
    default: return text::Get(T::CmdHash);
    }
}

// The context menu's second line: where Extract puts things, what Quick compress makes.
// {stem}/{base} are filled in by the host for the current selection.
std::string Detail(const Plugin& plugin, Command command) {
    const auto& settings = *plugin.settings;
    std::string detail;
    if (command == Command::Extract) {
        const auto fixed = settings.FixedFolder();
        const auto mode = settings.Mode();
        if (!fixed.empty()) detail = text::Format(mode == Settings::ExtractMode::Here ? T::HintFixedHere : T::HintFixed, fixed);
        else detail = text::Get(mode == Settings::ExtractMode::Folder ? T::HintFolder
                                : mode == Settings::ExtractMode::Here ? T::HintHere : T::HintSmart);
    } else if (command == Command::Quick) {
        static constexpr T kLevelNames[] = {T::Level0, T::Level1, T::Level3, T::Level5, T::Level7, T::Level9};
        const int format = settings.Format();
        if (kFormats[format] == engine::Format::Tar) detail = text::Get(T::HintTar);
        else detail = text::Format(T::HintQuick, Utf8(engine::FormatExtension(kFormats[format])), text::Get(kLevelNames[settings.Level()]));
    }
    // The host takes at most 160 bytes; a long fixed folder drops the line rather than the command.
    return detail.size() <= 160 ? detail : std::string{};
}

const std::vector<PulseStringView>& ArchiveExtensionViews() {
    static const auto archive_list = engine::ArchiveExtensions();
    static const auto archive_views = [] {
        std::vector<PulseStringView> views;
        for (const auto& ext : archive_list) views.push_back(View(ext));
        return views;
    }();
    return archive_views;
}

PulseStatus Register(Plugin& plugin, Command command) {
    const auto& archive_views = ArchiveExtensionViews();
    struct Spec { const char* id; uint32_t icon, kinds, max; bool archives; };
    static constexpr Spec kSpecs[] = {
        {"extract", PULSE_COMMAND_ICON_EXTRACT, PULSE_COMMAND_FILES, 64, true},
        {"extract-to", PULSE_COMMAND_ICON_EXTRACT, PULSE_COMMAND_FILES, 64, true},
        {"test-archive", PULSE_COMMAND_ICON_DEFAULT, PULSE_COMMAND_FILES, 64, true},
        {"quick-compress", PULSE_COMMAND_ICON_ARCHIVE, PULSE_COMMAND_FILES | PULSE_COMMAND_DIRECTORIES, 4096, false},
        {"add-to-archive", PULSE_COMMAND_ICON_ARCHIVE, PULSE_COMMAND_FILES | PULSE_COMMAND_DIRECTORIES, 4096, false},
        {"checksums", PULSE_COMMAND_ICON_DEFAULT, PULSE_COMMAND_FILES, 64, false},
    };
    const auto index = static_cast<size_t>(command);
    const auto& spec = kSpecs[index];
    const auto title = Title(plugin, command);
    const auto detail = Detail(plugin, command);
    const bool submenu = plugin.settings->MenuSubmenu();
    const bool shown = plugin.settings->CommandShown(static_cast<int>(index));
    plugin.registered[index] = std::string(shown ? "1" : "0") + (submenu ? "1" : "0") + '\n' + title + '\n' + detail;
    if (!shown) {
        // Turned off in the settings: not in the menu, the palette or the toolbar.
        plugin.registrations[index].Reset();
        plugin.ids[index] = 0;
        plugin.titles[index] = title;
        return PULSE_OK;
    }
    const std::string group = text::Get(T::SettingsTitle);
    PulseCommandDescriptor descriptor{};
    descriptor.size = sizeof(descriptor);
    descriptor.id = View(spec.id);
    descriptor.title = View(title);
    descriptor.detail = View(detail);
    descriptor.group = View(group);
    uint32_t flags = submenu ? PULSE_COMMAND_GROUP_SUBMENU : 0u;
    if (command == Command::Extract || command == Command::Quick) flags |= PULSE_COMMAND_PRIMARY;
    descriptor.flags = flags;
    descriptor.icon = spec.icon;
    descriptor.kinds = spec.kinds;
    descriptor.min_selection = 1;
    descriptor.max_selection = spec.max;
    if (spec.archives) {
        descriptor.extensions = archive_views.data();
        descriptor.extension_count = static_cast<uint32_t>(archive_views.size());
    }
    Plugin* self = &plugin;
    const auto status = plugin.registrations[index].Register(plugin.commands, descriptor,
        [self, command](PulseCommandId, const PulseContextSelectionSnapshot& selection) {
            try { Invoke(*self, command, selection); } catch (...) {}
        });
    if (status == PULSE_OK) {
        plugin.ids[index] = plugin.registrations[index].Id();
        plugin.titles[index] = title;
    }
    return status;
}

PulseStatus RegisterBrowseCommand(Plugin& plugin) {
    if (!plugin.vfs.Available()) {
        plugin.browse_registration.Reset();
        return PULSE_OK;
    }
    const auto& archive_views = ArchiveExtensionViews();
    const std::string group = text::Get(T::SettingsTitle);
    const std::string title = text::Get(T::CmdBrowseArchive);
    const std::string detail = text::Get(T::CmdBrowseDetail);
    PulseCommandDescriptor descriptor{};
    descriptor.size = sizeof(descriptor);
    descriptor.id = View("browse-archive");
    descriptor.title = View(title);
    descriptor.detail = View(detail);
    descriptor.group = View(group);
    descriptor.flags = plugin.settings->MenuSubmenu() ? PULSE_COMMAND_GROUP_SUBMENU : 0u;
    descriptor.icon = plugin.browse_icon;
    descriptor.kinds = PULSE_COMMAND_FILES;
    descriptor.min_selection = 1;
    descriptor.max_selection = 1;
    descriptor.extensions = archive_views.data();
    descriptor.extension_count = static_cast<uint32_t>(archive_views.size());
    Plugin* self = &plugin;
    return plugin.browse_registration.Register(plugin.commands, descriptor,
        [self](PulseCommandId, const PulseContextSelectionSnapshot& selection) {
            try {
                if (selection.entry_count == 1 && selection.entries &&
                    (selection.entries[0].flags & PULSE_CONTEXT_ENTRY_DIRECTORY) == 0u) {
                    const auto path = Wide(selection.entries[0].path);
                    if (!path.empty()) (void)self->vfs.OpenArchive(path, false);
                }
            } catch (...) {}
        });
}

// What opening an archive runs: Pulse's own double-click on an archive nothing opens, and any app's
// once 接管压缩包 made it Pulse's (--ext-open ... archive-open, or legacy pulse:extract:). The id stays
// extract-auto for the manifest handler and older hosts; it follows 双击压缩包时: 打开浏览 mounts the
// archive in the current tab, 智能解压 extracts next to it. (在 Pulse 里打开 is the host's preview and
// only reaches here from a stale association; browsing is the closest non-extracting answer.)
void OpenArchiveOnDoubleClick(Plugin& plugin, const std::wstring& path) {
    if (plugin.settings->OpenBehavior() != 0 && plugin.vfs.Available() && plugin.vfs.OpenArchive(path, false) == PULSE_OK) return;
    // Opening an archive is independent of the menu's destination/mode preferences.
    plugin.jobs->Extract(path, Utf8(archive_paths::Parent(fs::path(path)).wstring()), Jobs::ExtractMode::Smart);
}

bool WantsAutoExtract(const Plugin& plugin) {
    return plugin.settings->CommandShown(static_cast<int>(Command::Extract)) || plugin.settings->TakeOver();
}
PulseStatus RegisterAutoExtract(Plugin& plugin) {
    plugin.auto_extract = WantsAutoExtract(plugin);
    if (!plugin.auto_extract) {
        plugin.auto_extract_registration.Reset();
        return PULSE_OK;
    }
    static constexpr const char* extensions[] = {
        ".7z", ".zip", ".rar", ".tar", ".gz", ".tgz", ".xz", ".txz", ".bz2", ".tbz2", ".tbz",
        ".lzma", ".z", ".cab", ".arj", ".lzh", ".lha", ".cpio", ".zipx"
    };
    static const auto views = [] {
        std::vector<PulseStringView> result;
        for (const auto* extension : extensions) result.push_back(View(extension));
        return result;
    }();
    PulseCommandDescriptor descriptor{};
    descriptor.size = sizeof(descriptor);
    descriptor.id = View("extract-auto");
    descriptor.title = View(text::Get(T::CmdSmart));
    descriptor.flags = PULSE_COMMAND_HIDDEN;
    descriptor.icon = PULSE_COMMAND_ICON_EXTRACT;
    descriptor.kinds = PULSE_COMMAND_FILES;
    descriptor.min_selection = descriptor.max_selection = 1;
    descriptor.extensions = views.data();
    descriptor.extension_count = static_cast<uint32_t>(views.size());
    Plugin* self = &plugin;
    return plugin.auto_extract_registration.Register(plugin.commands, descriptor,
        [self](PulseCommandId, const PulseContextSelectionSnapshot& selection) {
            try {
                if (selection.entry_count != 1 || !selection.entries) return;
                const auto path = Wide(selection.entries[0].path);
                if (path.empty()) return;
                auto extension = Utf8(fs::path(path).extension().wstring());
                for (auto& ch : extension) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
                bool supported = false;
                for (const auto* candidate : extensions) if (extension == candidate) supported = true;
                if (!supported) return;
                if (!self->settings->Ready()) {
                    // A cold start from another app: never act on the defaults; run once the choice has loaded.
                    if (!self->pending_open) self->pending_open = path;
                    self->settings->EnsureLoaded();
                    return;
                }
                OpenArchiveOnDoubleClick(*self, path);
            } catch (...) {}
        });
}

PulseStatus RegisterZipNames(Plugin& plugin) {
    PulseCommandDescriptor descriptor{};
    descriptor.size = sizeof(descriptor);
    descriptor.id = View("zip-names");
    descriptor.title = View(text::Get(T::ArchiveZipFix));
    descriptor.detail = View(text::Get(T::ArchiveZipFixHint));
    descriptor.group = View(text::Get(T::SettingsTitle));
    descriptor.flags = plugin.settings->MenuSubmenu() ? PULSE_COMMAND_GROUP_SUBMENU : 0u;
    descriptor.icon = PULSE_COMMAND_ICON_EXTRACT;
    descriptor.kinds = PULSE_COMMAND_FILES;
    descriptor.min_selection = descriptor.max_selection = 1;
    const auto ext = View(".zip");
    descriptor.extensions = &ext;
    descriptor.extension_count = 1;
    return plugin.names_registration.Register(plugin.commands, descriptor,
        [&plugin](PulseCommandId, const PulseContextSelectionSnapshot& selection) {
            if (selection.entry_count != 1 || !selection.entries) return;
            const auto path = Wide(selection.entries[0].path);
            if (path.empty()) return;
            plugin.dialogs->ChooseZipNames(*plugin.dispatch, path, plugin.vfs.Available(), [&plugin, path](uint32_t cp, bool browse) {
                if (browse) { (void)plugin.vfs.OpenArchive(path, false, cp); return; }
                Destination chosen;
                const auto folder = Utf8(archive_paths::Parent(fs::path(path)).wstring());
                if (plugin.staging.choose_destination(plugin.staging.context, View(folder), Destination::Chosen, &chosen) == PULSE_OK &&
                    chosen.status == PULSE_OK && !chosen.path.empty()) plugin.jobs->Extract(path, chosen.path, ModeOf(*plugin.settings), cp);
            });
        });
}

PulseStatus RegisterCommands(Plugin& plugin) {
    for (size_t i = 0; i < static_cast<size_t>(Command::Count); ++i) {
        const auto status = Register(plugin, static_cast<Command>(i));
        if (status != PULSE_OK) return status;
    }
    const auto browse_st = RegisterBrowseCommand(plugin);
    if (browse_st != PULSE_OK) return browse_st;
    const auto names_st = RegisterZipNames(plugin);
    if (names_st != PULSE_OK) return names_st;
    return RegisterAutoExtract(plugin);
}

// Settings changed: menu titles that name the behavior follow it.
void Refresh(Plugin& plugin) {
    auto pending = std::exchange(plugin.pending_command, std::nullopt);
    plugin.archive_service.SettingsLoaded(plugin.settings->Ready() && !pending && !plugin.pending_open);
    if (!plugin.settings->Ready()) return;
    plugin.jobs->RememberPasswords(plugin.settings->RememberPasswords());
    bool changed = false;
    for (size_t index = 0; index < static_cast<size_t>(Command::Count); ++index) {
        const auto command = static_cast<Command>(index);
        const auto signature = std::string(plugin.settings->CommandShown(static_cast<int>(index)) ? "1" : "0") +
            (plugin.settings->MenuSubmenu() ? "1" : "0") + '\n' + Title(plugin, command) + '\n' + Detail(plugin, command);
        changed = changed || plugin.registered[index] != signature;
    }
    // The host lists commands in registration order, so re-register all of them to keep the menu order.
    if (changed) RegisterCommands(plugin);
    else if (plugin.auto_extract != WantsAutoExtract(plugin)) RegisterAutoExtract(plugin);
    if (pending) Run(plugin, pending->command, pending->paths);
    if (auto open = std::exchange(plugin.pending_open, std::nullopt)) OpenArchiveOnDoubleClick(plugin, *open);
}

void OnLocaleChanged(Plugin& plugin, const PulseHostLocale& locale) {
    try {
        const auto previous = text::CurrentLanguage();
        text::SetHostLanguage(locale.language_tag);
        if (text::CurrentLanguage() == previous) return;
        if (plugin.settings) plugin.settings->RefreshLanguage();
        if (plugin.settings && plugin.settings->Ready()) Refresh(plugin);
        else RegisterCommands(plugin);
    } catch (...) {}
}

PulseStatus PULSE_CALL Preview(void*, const PulsePreviewRequest* request) {
    if (!request || request->size < sizeof(*request) || !request->publish || !request->cancelled || !request->path.data ||
        !request->path.length || request->path.length > 131072) return PULSE_ERROR_ARGUMENT;
    try {
        const auto cancelled = [&] { return request->cancelled(request->context) != 0; };
        auto budget = engine::PreviewBudget();
        budget.max_entries = 4096;
        const auto listing = engine::List(Wide(request->path), cancelled, {}, 4096, budget);
        if (cancelled() || listing.status == engine::Status::Cancelled) return PULSE_ERROR_STATE;
        if (listing.status != engine::Status::Ok) return PULSE_ERROR_UNAVAILABLE;
        std::vector<std::string> names;
        names.reserve(listing.entries.size());
        std::vector<PulsePreviewArchiveEntry> entries;
        entries.reserve(listing.entries.size());
        for (const auto& entry : listing.entries) {
            auto name = Utf8(entry.path);
            std::replace(name.begin(), name.end(), '\\', '/');
            names.push_back(std::move(name));
        }
        for (size_t i = 0; i < listing.entries.size(); ++i) {
            const auto& entry = listing.entries[i];
            entries.push_back({View(names[i]), entry.size, entry.packed, entry.modified,
                               (entry.dir ? PULSE_PREVIEW_ENTRY_DIRECTORY : 0u) | (entry.encrypted ? PULSE_PREVIEW_ENTRY_ENCRYPTED : 0u)});
        }
        const auto format = Utf8(listing.format);
        PulsePreviewResult result{};
        result.size = sizeof(result);
        result.kind = PULSE_PREVIEW_ARCHIVE;
        result.format = View(format);
        result.incomplete = listing.truncated ? 1u : 0u;
        result.entries = entries.data();
        result.entry_count = static_cast<uint32_t>(entries.size());
        return request->publish(request->context, &result);
    } catch (...) { return PULSE_ERROR_INITIALIZATION; }
}

PulseStatus RegisterPreviews(Plugin& plugin) {
    if (plugin.host.Query(PULSE_PREVIEW_INTERFACE_NAME, PULSE_PREVIEW_VERSION_1, plugin.preview) != PULSE_OK) return PULSE_OK;  // optional
    for (const auto* ext : kPreviewExtensions) {
        PulsePreviewProvider provider{};
        provider.size = sizeof(provider);
        provider.callback = Preview;
        provider.user = &plugin;
        provider.extension = View(ext);
        PulsePreviewProviderId id = 0;
        if (plugin.preview.register_provider(plugin.preview.context, &provider, &id) == PULSE_OK) plugin.previews.push_back(id);
    }
    return PULSE_OK;
}

void PULSE_CALL Destroy(void* value) {
    auto* plugin = static_cast<Plugin*>(value);
    plugin->archive_service.Close();
    plugin->navigation.Reset();
    plugin->locale_sub.Reset();
    plugin->workbench.reset();
    if (plugin->jobs) plugin->jobs->CancelAll();
    for (auto& registration : plugin->registrations) registration.Reset();
    plugin->browse_registration.Reset();
    plugin->names_registration.Reset();
    plugin->auto_extract_registration.Reset();
    if (plugin->preview.context) for (const auto id : plugin->previews) plugin->preview.unregister_provider(plugin->preview.context, id);
    plugin->vfs.Clear();
    if (plugin->dispatch) plugin->dispatch->Close();
    plugin->jobs.reset();
    plugin->settings.reset();
    plugin->dialogs.reset(); // Cancel and join filename previews before shutting down worker IPC.
    engine::ShutdownWorkers();
    delete plugin;
}
} // namespace

PULSE_PLUGIN_SDK_PREVIEW()
extern "C" __declspec(dllexport) PulseStatus PULSE_CALL PulsePluginEntryV1(const PulseHostV1* host, PulsePluginV1* out) {
    if (!host || !out || host->size < sizeof(*host) || out->size < sizeof(*out) ||
        host->version != PULSE_ABI_VERSION_1 || out->version != PULSE_ABI_VERSION_1) return PULSE_ERROR_ABI;
    auto* plugin = new (std::nothrow) Plugin(*host);
    if (!plugin) return PULSE_ERROR_INITIALIZATION;
    *out = {sizeof(*out), PULSE_ABI_VERSION_1, plugin, Activate, Deactivate, Destroy};
    PulseTasksV1 tasks{};
    if (plugin->host.Query(PULSE_TASKS_INTERFACE_NAME, PULSE_TASKS_VERSION_1, tasks) != PULSE_OK ||
        plugin->host.Query(PULSE_STAGING_INTERFACE_NAME, PULSE_STAGING_VERSION_1, plugin->staging) != PULSE_OK ||
        plugin->host.Query(PULSE_COMMANDS_INTERFACE_NAME, PULSE_COMMANDS_VERSION_1, plugin->commands) != PULSE_OK ||
        plugin->host.Query(PULSE_DIALOGS_INTERFACE_NAME, PULSE_DIALOGS_VERSION_1, plugin->dialogs_api) != PULSE_OK ||
        plugin->host.Query(PULSE_DISPATCH_INTERFACE, PULSE_DISPATCH_VERSION, plugin->dispatch_api) != PULSE_OK)
        return PULSE_ERROR_UNAVAILABLE;
    try {
        plugin->dispatch = std::make_unique<pulse::sdk::DispatchQueue>(plugin->dispatch_api);
        plugin->dialogs = std::make_unique<Dialogs>(plugin->dialogs_api, [plugin](std::function<void()> fn) {
            return plugin->dispatch->Post(std::move(fn)) == PULSE_OK;
        });
        const auto diagnostics = pulse::sdk::DiagnosticsClient::TryQuery(plugin->host);
        plugin->jobs = std::make_unique<Jobs>(tasks, plugin->staging, *plugin->dispatch, *plugin->dialogs,
            diagnostics ? *diagnostics : pulse::sdk::DiagnosticsClient{});
        plugin->settings = std::make_unique<Settings>();
        plugin->workbench = pulse::sdk::WorkbenchClient::TryQuery(plugin->host);
        if (plugin->workbench && plugin->workbench->SupportsV3()) {
            PulseHostLocale locale{};
            if (plugin->workbench->QueryLocale(locale) == PULSE_OK) {
                text::SetHostLanguage(locale.language_tag);
            }
        }
        if (plugin->vfs.Initialize(plugin->host)) {
            plugin->vfs.SetPrompt([plugin](const std::wstring& archive, bool retry, const engine::Cancelled& cancelled,
                                          std::wstring& password) {
                return plugin->dialogs->BrowsePassword(*plugin->dispatch, archive, retry, cancelled, password);
            });
            if (auto context = pulse::sdk::ContextClient::TryQuery(plugin->host)) {
                context->Subscribe([plugin](const pulse::sdk::FolderContext& folder) {
                    if (folder.FolderChanged()) plugin->vfs.Navigation(folder.directory);
                }, plugin->navigation);
            }
        }
        if (auto icons = pulse::sdk::IconsClient::TryQuery(plugin->host)) {
            PulseIconId id = 0;
            if (icons->Resolve("sevenzip-browse", id) == PULSE_OK && id != 0) {
                plugin->browse_icon = id;
            }
        }
    } catch (...) { return PULSE_ERROR_INITIALIZATION; }
    // Commands first (default titles), then settings; their load renames them.
    auto status = RegisterCommands(*plugin);
    if (status != PULSE_OK) return status;
    try {
        status = plugin->settings->Initialize(plugin->host, plugin->staging, *plugin->dispatch,
            [plugin] { try { Refresh(*plugin); } catch (...) {} }, [plugin] { plugin->dialogs->ManagePasswords(); });
        if (status != PULSE_OK) return status;
        if (plugin->workbench && plugin->workbench->SupportsV3()) {
            if (auto sub = plugin->workbench->SubscribeLocale([plugin](const PulseHostLocale& next) {
                    OnLocaleChanged(*plugin, next);
                })) {
                plugin->locale_sub = std::move(*sub);
            }
        }
    } catch (...) { return PULSE_ERROR_INITIALIZATION; }
    return status == PULSE_OK ? RegisterPreviews(*plugin) : status;
}
