// pulse::sdk::App (app.hpp) against an in-process fake host: entry/ABI checks,
// lifecycle and cleanup on failure, command registration / retitling on locale
// change / flags / invocation, previews, feedback clipping; plus the LocalText,
// Format and Selection helpers and a header generated from strings.tsv.
#include <pulse/app.hpp>
#include "app_strings.gen.hpp"
#include <cstdio>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

using namespace pulse::sdk;
namespace {
int failures = 0, passes = 0;
void Check(bool value, const char* label) {
    std::printf("[%s] %s\n", value ? "PASS" : "FAIL", label);
    value ? ++passes : ++failures;
}
std::string Str(PulseStringView v) { return v.data ? std::string(v.data, v.length) : std::string(); }
bool ValidUtf8(std::string_view s) {
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        const size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (!n || i + n > s.size()) return false;
        for (size_t k = 1; k < n; ++k) if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        i += n;
    }
    return true;
}

// ------------------------------------------------------------------ fake host
struct FakeHost {
    struct Cmd {
        std::string id, title, detail, group;
        uint32_t key = 0, modifiers = 0, group_icon = 0;
        uint32_t kinds = 0, min = 0, max = 0, flags = 0, exclude = 0, updates = 0;
        std::vector<std::string> extensions;
        PulseCommandFn invoke = nullptr;
        void* user = nullptr;
        bool live = true;
    };
    struct Prev { std::string extension; uint32_t flags = 0; bool live = true; };
    std::map<PulseCommandId, Cmd> commands;
    std::map<PulsePreviewProviderId, Prev> previews;
    PulseCommandId next_command = 100;
    PulsePreviewProviderId next_preview = 500;
    std::string language = "zh-CN";
    PulseWorkbenchLocaleFn locale_fn = nullptr;
    void* locale_user = nullptr;
    int locale_unsubscribes = 0;
    std::vector<std::pair<std::string, std::string>> snacks;
    bool legacy_flags = false;
    bool offer = true;  // false: every interface is unavailable

    PulseHostV1 Host() { return {sizeof(PulseHostV1), PULSE_ABI_VERSION_1, this, &FakeHost::Query}; }
    size_t LiveCommands() const { size_t n = 0; for (const auto& [id, c] : commands) n += c.live ? 1 : 0; return n; }
    size_t LivePreviews() const { size_t n = 0; for (const auto& [id, p] : previews) n += p.live ? 1 : 0; return n; }
    Cmd* Find(std::string_view id) {
        for (auto& [key, c] : commands) if (c.live && c.id == id) return &c;
        return nullptr;
    }
    void FireLocale(const char* tag) {
        language = tag;
        PulseHostLocale l{};
        l.size = sizeof(l);
        std::snprintf(l.language_tag, sizeof(l.language_tag), "%s", tag);
        if (locale_fn) locale_fn(locale_user, &l);
    }
    static FakeHost& Self(void* ctx) { return *static_cast<FakeHost*>(ctx); }

    static void Copy(Cmd& c, const PulseCommandDescriptor& d) {
        c.title = Str(d.title);
        c.key = d.virtual_key; c.modifiers = d.modifiers;
        if (d.size >= sizeof(d)) c.group_icon = d.group_icon;
        c.kinds = d.kinds; c.min = d.min_selection; c.max = d.max_selection;
        c.exclude = d.exclude_extensions;
        c.extensions.clear();
        for (uint32_t i = 0; i < d.extension_count; ++i) c.extensions.push_back(Str(d.extensions[i]));
        c.invoke = d.invoke; c.user = d.user;
        if (d.size > PULSE_COMMAND_DESCRIPTOR_SIZE_V1) {
            c.detail = Str(d.detail); c.group = Str(d.group); c.flags = d.flags;
        }
    }
    static PulseStatus PULSE_CALL Register(void* ctx, const PulseCommandDescriptor* d, PulseCommandId* out) {
        if (!d || !out || !d->id.length || !d->title.length || !d->invoke) return PULSE_ERROR_ARGUMENT;
        auto& self = Self(ctx);
        Cmd c; c.id = Str(d->id);
        Copy(c, *d);
        *out = self.next_command++;
        self.commands[*out] = std::move(c);
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL Unregister(void* ctx, PulseCommandId id) {
        auto& self = Self(ctx);
        const auto it = self.commands.find(id);
        if (it == self.commands.end() || !it->second.live) return PULSE_ERROR_ARGUMENT;
        it->second.live = false;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL Update(void* ctx, PulseCommandId id, const PulseCommandDescriptor* d) {
        auto& self = Self(ctx);
        const auto it = self.commands.find(id);
        if (!d || it == self.commands.end() || !it->second.live) return PULSE_ERROR_ARGUMENT;
        Copy(it->second, *d);
        ++it->second.updates;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL SetFlags(void* ctx, PulseCommandId id, uint32_t flags) {
        auto& self = Self(ctx);
        const auto it = self.commands.find(id);
        if (it == self.commands.end() || !it->second.live) return PULSE_ERROR_ARGUMENT;
        if (self.legacy_flags && (flags & ~static_cast<uint32_t>(PULSE_COMMAND_ALL_FLAGS)))
            return PULSE_ERROR_ARGUMENT;
        it->second.flags = flags;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL AddProvider(void* ctx, const PulsePreviewProvider* p, PulsePreviewProviderId* out) {
        if (!p || !out || !p->callback) return PULSE_ERROR_ARGUMENT;
        auto& self = Self(ctx);
        Prev v; v.extension = Str(p->extension);
        v.flags = p->size >= offsetof(PulsePreviewProvider, flags) + sizeof(uint32_t) ? p->flags : 0;
        *out = self.next_preview++;
        self.previews[*out] = v;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL RemoveProvider(void* ctx, PulsePreviewProviderId id) {
        auto& self = Self(ctx);
        const auto it = self.previews.find(id);
        if (it == self.previews.end() || !it->second.live) return PULSE_ERROR_ARGUMENT;
        it->second.live = false;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL QueryLocale(void* ctx, PulseHostLocale* out) {
        if (!out) return PULSE_ERROR_ARGUMENT;
        *out = {};
        out->size = sizeof(*out);
        std::snprintf(out->language_tag, sizeof(out->language_tag), "%s", Self(ctx).language.c_str());
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL SubscribeLocale(void* ctx, PulseWorkbenchLocaleFn fn, void* user, PulseLocaleSubscription* out) {
        auto& self = Self(ctx);
        if (!fn || !out || self.locale_fn) return PULSE_ERROR_STATE;
        self.locale_fn = fn; self.locale_user = user;
        *out = 7;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL UnsubscribeLocale(void* ctx, PulseLocaleSubscription id) {
        auto& self = Self(ctx);
        if (id != 7 || !self.locale_fn) return PULSE_ERROR_ARGUMENT;
        self.locale_fn = nullptr; self.locale_user = nullptr;
        ++self.locale_unsubscribes;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL ShowSnack(void* ctx, const PulseSnackRequest* r, PulseWorkbenchActionFn, void*, PulseNotificationId* out) {
        if (!r) return PULSE_ERROR_ARGUMENT;
        Self(ctx).snacks.emplace_back(Str(r->text), Str(r->detail));
        if (out) *out = 1;
        return PULSE_OK;
    }
    template<class T> static PulseStatus Give(void* out, uint32_t out_size, const T& table) {
        if (out_size < sizeof(T)) return PULSE_ERROR_ABI;
        std::memcpy(out, &table, sizeof(T));
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL Query(void* ctx, PulseStringView name, uint32_t version, void* out, uint32_t out_size) {
        auto& self = Self(ctx);
        const std::string n = Str(name);
        if (!self.offer) return PULSE_ERROR_UNAVAILABLE;
        if (n == PULSE_COMMANDS_INTERFACE_NAME && version == PULSE_COMMANDS_VERSION_2) {
            PulseCommandsV2 t{};
            t.size = sizeof(t); t.version = version; t.context = ctx;
            t.register_command = Register; t.unregister_command = Unregister;
            t.update_command = Update; t.set_command_flags = SetFlags;
            return Give(out, out_size, t);
        }
        if (n == PULSE_PREVIEW_INTERFACE_NAME && version == PULSE_PREVIEW_VERSION_1) {
            PulsePreviewV1 t{};
            t.size = sizeof(t); t.version = version; t.context = ctx;
            t.register_provider = AddProvider; t.unregister_provider = RemoveProvider;
            return Give(out, out_size, t);
        }
        if (n == PULSE_WORKBENCH_INTERFACE_NAME && version == PULSE_WORKBENCH_VERSION_3) {
            PulseWorkbenchV3 t{};
            t.size = sizeof(t); t.version = version; t.context = ctx;
            t.show_snack = ShowSnack;
            t.query_locale = QueryLocale; t.subscribe_locale = SubscribeLocale; t.unsubscribe_locale = UnsubscribeLocale;
            return Give(out, out_size, t);
        }
        return PULSE_ERROR_UNAVAILABLE;
    }
};

// --------------------------------------------------------------- probe plugin
enum class Mode { Normal, Throw, Fail };
Mode g_mode = Mode::Normal;
int g_starts = 0, g_stops = 0, g_language_changes = 0, g_invoked = 0;
PulseStatus g_preview_status = PULSE_ERROR_STATE, g_bg_status = PULSE_ERROR_STATE;
Selection g_last;
class Probe;
Probe* g_probe = nullptr;

class Probe : public App {
public:
    explicit Probe(const PulseHostV1& host) : App(host) { g_probe = this; }
    ~Probe() override { if (g_probe == this) g_probe = nullptr; }
    LocalText Name() const override { return Tr("探针", "探針", "Probe"); }
    PulseStatus OnStart() override {
        ++g_starts;
        const PulseStatus st = Command("tidy", app_strings::Hello())
            .Detail(app_strings::Moved("{stem}", "D:\\out"))
            .Group(Tr("整理", "整理", "Tidy"), true).GroupIcon(PULSE_COMMAND_ICON_ARCHIVE)
            .Shortcut("Ctrl+Shift+T")
            .Files(1, 8).Extensions({".txt", ".md"})
            .Toolbar().Primary()
            .Run([](const Selection& s) { ++g_invoked; g_last = s; });
        if (st != PULSE_OK) return st;
        g_bg_status = Command("bg", "背景").Background().Hidden().Run([](const Selection&) {});
        g_preview_status = AddPreview(".probe", [](const PreviewContext&) { return PULSE_OK; },
                                      PULSE_PREVIEW_PROVIDER_THUMBNAIL);
        if (g_mode == Mode::Throw) throw std::runtime_error("boom");
        return g_mode == Mode::Fail ? PULSE_ERROR_LOAD : PULSE_OK;
    }
    void OnStop() override { ++g_stops; }
    void OnLanguageChanged() override { ++g_language_changes; }
    using App::Text;
};

void ResetCounters(Mode mode) {
    g_mode = mode;
    g_starts = g_stops = g_language_changes = g_invoked = 0;
    g_preview_status = g_bg_status = PULSE_ERROR_STATE;
    g_last = {};
}

struct Loaded {
    PulsePluginV1 plugin{sizeof(PulsePluginV1), PULSE_ABI_VERSION_1, nullptr, nullptr, nullptr, nullptr};
    PulseStatus entry = PULSE_ERROR_STATE;
    explicit Loaded(const PulseHostV1& host) { entry = detail::AppEntry<Probe>(&host, &plugin); }
    PulseStatus Activate() { return plugin.activate(plugin.instance); }
    void Deactivate() { plugin.deactivate(plugin.instance); }
    ~Loaded() { if (entry == PULSE_OK && plugin.destroy) plugin.destroy(plugin.instance); }
};

// ---------------------------------------------------------------------- tests
void TestHelpers() {
    const LocalText full = Tr("简", "繁", "En");
    const LocalText zh_only = Tr("只有中文", "", "");
    Check(full.In(Language::ChineseSimplified) == "简" && full.In(Language::ChineseTraditional) == "繁" &&
          full.In(Language::English) == "En", "LocalText picks each language");
    Check(zh_only.In(Language::ChineseTraditional) == "只有中文" && zh_only.In(Language::English) == "只有中文",
          "LocalText falls back to Simplified Chinese");
    Check(LocalText("same").In(Language::English) == "same" && LocalText("same").In(Language::ChineseTraditional) == "same",
          "single-string LocalText is used everywhere");
    Check(LocalText().Empty() && !zh_only.Empty(), "LocalText::Empty");
    Check(LanguageFromTag("en-US") == Language::English && LanguageFromTag("ja-JP") == Language::English &&
          LanguageFromTag("zh-CN") == Language::ChineseSimplified && LanguageFromTag("zh-TW") == Language::ChineseTraditional &&
          LanguageFromTag("zh-Hant-HK") == Language::ChineseTraditional && LanguageFromTag("zh-HK") == Language::ChineseTraditional,
          "LanguageFromTag maps host tags");
    Check(Format("{0} + {1} = {0}{1}", {"a", "b"}) == "a + b = ab", "Format substitutes and repeats arguments");
    Check(Format("{2} {x} {", {"a"}) == "{2} {x} {", "Format leaves unknown placeholders untouched");
    const SelectedItem file{"C:\\d\\report.final.txt", "report.final.txt", false};
    const SelectedItem dot{"C:\\d\\.bashrc", ".bashrc", false};
    const SelectedItem dir{"C:\\d\\pkg.v2", "pkg.v2", true};
    Check(file.Stem() == "report.final" && file.Extension() == ".txt", "SelectedItem stem/extension of a file");
    Check(dot.Stem() == ".bashrc" && dot.Extension().empty(), "dotfile has no extension");
    Check(dir.Stem() == "pkg.v2" && dir.Extension().empty(), "folders keep their full name");
}

void TestGeneratedStrings() {
    Check(app_strings::Hello().In(Language::ChineseSimplified) == "你好" &&
          app_strings::Hello().In(Language::ChineseTraditional) == "妳好" &&
          app_strings::Hello().In(Language::English) == "Hello", "generated accessor has all three languages");
    const auto moved = app_strings::Moved("3", "D:\\out");
    Check(moved.In(Language::ChineseSimplified) == "已移动 3 个文件到 D:\\out" &&
          moved.In(Language::ChineseTraditional) == "已移動 3 個檔案到 D:\\out" &&
          moved.In(Language::English) == "Moved 3 files to D:\\out", "generated accessor formats its arguments");
    Check(app_strings::OnlyChinese().In(Language::English) == "仅中文" &&
          app_strings::OnlyChinese().In(Language::ChineseTraditional) == "仅中文", "generated empty columns fall back");
    Check(app_strings::Tricky().In(Language::ChineseSimplified) == "引号\"、反斜杠\\、换行\n、问号?\?=" &&
          app_strings::Tricky().In(Language::English) == "quote\" back\\slash\tTab?\?=", "generated literals keep escapes");
}

void TestEntryChecks() {
    FakeHost fake;
    PulseHostV1 host = fake.Host();
    PulsePluginV1 plugin{sizeof(PulsePluginV1), PULSE_ABI_VERSION_1, nullptr, nullptr, nullptr, nullptr};
    host.size = sizeof(PulseHostV1) - 1;
    Check(detail::AppEntry<Probe>(&host, &plugin) == PULSE_ERROR_ABI && !plugin.instance, "short host table is rejected");
    host = fake.Host();
    host.version = PULSE_ABI_VERSION_1 + 1;
    Check(detail::AppEntry<Probe>(&host, &plugin) == PULSE_ERROR_ABI, "unknown host ABI version is rejected");
    host = fake.Host();
    plugin.version = PULSE_ABI_VERSION_1 + 1;
    Check(detail::AppEntry<Probe>(&host, &plugin) == PULSE_ERROR_ABI, "unknown plugin table version is rejected");
    Check(detail::AppEntry<Probe>(nullptr, &plugin) == PULSE_ERROR_ABI, "null host is rejected");
}

void TestLifecycle() {
    ResetCounters(Mode::Normal);
    FakeHost fake;
    const PulseHostV1 host = fake.Host();
    {
        Loaded loaded(host);
        Check(loaded.entry == PULSE_OK && loaded.plugin.instance && loaded.plugin.activate && loaded.plugin.deactivate &&
              loaded.plugin.destroy, "entry fills the plugin table");
        Check(fake.commands.empty() && g_starts == 0, "nothing registers before activation");
        Check(loaded.Activate() == PULSE_OK && g_starts == 1, "activation runs OnStart once");
        Check(fake.LiveCommands() == 2 && g_bg_status == PULSE_OK, "both commands registered");
        auto* tidy = fake.Find("tidy");
        Check(tidy && tidy->key == 'T' && tidy->modifiers == (PULSE_COMMAND_CTRL | PULSE_COMMAND_SHIFT) &&
              tidy->group_icon == PULSE_COMMAND_ICON_ARCHIVE, "parse shortcut and submit submenu icon");
        const auto before = fake.next_command;
        const auto handler = [](const Selection&) {};
        Check(g_probe->Command("invalid", "Invalid").Shortcut("Shift+T").Run(handler) == PULSE_ERROR_ARGUMENT &&
              g_probe->Command("invalid", "Invalid").Shortcut('T', 8).Run(handler) == PULSE_ERROR_ARGUMENT &&
              fake.next_command == before, "malformed shortcut never reaches host");
        const auto parsed = ParseShortcut(" Alt + CtRL + f24 ");
        Check(parsed && parsed->key == 0x87 && parsed->modifiers == (ShortcutModifier::Ctrl | ShortcutModifier::Alt) &&
              ParseShortcut("F1")->key == 0x70 && ParseShortcut("ctrl+z")->key == 'Z' &&
              ParseShortcut("alt+0")->key == '0', "shortcut modifiers, digits and function keys");
        for (const auto* invalid : {"", "A", "0", "Shift+9", "F0", "F01", "F25", "Ctrl++A", "Ctrl+",
                                    "Ctrl+Ctrl+X", "Win+A", "Ctrl+X+Z", "Alt+F1x", "Alt+中"})
            Check(!ParseShortcut(invalid), "reject malformed shortcut");
        Check(!ParseShortcut(std::string_view("Ctrl+X\0", 7)) && !ParseShortcut(std::string(80, ' ')),
              "reject embedded NUL and oversized shortcut");
        auto* bg = fake.Find("bg");
        Check(tidy && tidy->title == "你好" && tidy->detail == "已移动 {stem} 个文件到 D:\\out" && tidy->group == "整理",
              "descriptor text uses the host language (zh-CN)");
        Check(tidy && tidy->kinds == PULSE_COMMAND_FILES && tidy->min == 1 && tidy->max == 8 &&
              tidy->extensions == std::vector<std::string>{".txt", ".md"} && tidy->exclude == 0,
              "descriptor selection rules");
        Check(tidy && (tidy->flags & PULSE_COMMAND_TOOLBAR) && (tidy->flags & PULSE_COMMAND_PRIMARY) &&
              (tidy->flags & PULSE_COMMAND_GROUP_SUBMENU), "descriptor flags (toolbar, primary, submenu)");
        Check(bg && bg->kinds == PULSE_COMMAND_BACKGROUND && bg->min == 0 && (bg->flags & PULSE_COMMAND_HIDDEN) &&
              bg->title == "背景", "background command descriptor");
        Check(g_preview_status == PULSE_OK && fake.LivePreviews() == 1 && fake.previews.begin()->second.extension == ".probe" &&
              fake.previews.begin()->second.flags == PULSE_PREVIEW_PROVIDER_THUMBNAIL, "AddPreview registers a thumbnail provider");
        Check(fake.locale_fn != nullptr && g_probe && g_probe->CurrentLanguage() == Language::ChineseSimplified,
              "locale subscribed, starts in Simplified Chinese");

        fake.FireLocale("en-US");
        Check(tidy && tidy->title == "Hello" && tidy->detail == "Moved {stem} files to D:\\out" && tidy->group == "Tidy" &&
              tidy->updates == 1, "locale change retitles commands");
        Check(g_language_changes == 1 && g_probe->CurrentLanguage() == Language::English && g_probe->Text(Tr("中", "中", "en")) == "en",
              "OnLanguageChanged and Text follow the host");
        Check(tidy && (tidy->flags & PULSE_COMMAND_TOOLBAR) && (tidy->flags & PULSE_COMMAND_GROUP_SUBMENU),
              "retitling keeps descriptor flags");
        Check(tidy && tidy->key == 'T' && tidy->modifiers == (PULSE_COMMAND_CTRL | PULSE_COMMAND_SHIFT) &&
              tidy->group_icon == PULSE_COMMAND_ICON_ARCHIVE, "retitling keeps shortcut and submenu icon");
        fake.FireLocale("en-GB");
        Check(g_language_changes == 1 && tidy && tidy->updates == 1, "same language: no retitle");
        fake.FireLocale("zh-TW");
        Check(tidy && tidy->title == "妳好" && g_language_changes == 2, "Traditional Chinese");

        auto* handle = g_probe->FindCommand("bg");
        Check(handle && handle->Id() != 0 && g_probe->FindCommand("missing") == nullptr, "FindCommand");
        Check(handle && handle->SetHidden(false) == PULSE_OK && bg && !(bg->flags & PULSE_COMMAND_HIDDEN), "SetHidden(false)");
        Check(handle && handle->SetChecked(true) == PULSE_OK && bg && (bg->flags & PULSE_COMMAND_CHECKED) &&
              !(bg->flags & PULSE_COMMAND_HIDDEN), "SetChecked keeps the other flags");
        auto* grouped = g_probe->FindCommand("tidy");
        Check(grouped && grouped->SetEnabled(false) == PULSE_OK && grouped->SetContextMenu(false) == PULSE_OK &&
              tidy && (tidy->flags & PULSE_COMMAND_DISABLED) && (tidy->flags & PULSE_COMMAND_NO_CONTEXT_MENU) &&
              (tidy->flags & PULSE_COMMAND_GROUP_SUBMENU) && (tidy->flags & PULSE_COMMAND_TOOLBAR),
              "changing toolbar state keeps the existing submenu and pin");
        Check(grouped && grouped->SetEnabled(true) == PULSE_OK && grouped->SetContextMenu(true) == PULSE_OK,
              "restore command surfaces");
        fake.legacy_flags = true;
        Check(handle && handle->SetEnabled(false) == PULSE_ERROR_ARGUMENT &&
              handle->SetChecked(false) == PULSE_OK && bg && !(bg->flags & PULSE_COMMAND_DISABLED),
              "a rejected new bit does not poison a later V2 update");
        fake.legacy_flags = false;

        const char* dir = "C:\\work";
        const PulseContextSelectionEntry entries[] = {
            {sizeof(PulseContextSelectionEntry), 0, {"C:\\work\\a.txt", 13}, {"a.txt", 5}},
            {sizeof(PulseContextSelectionEntry), PULSE_CONTEXT_ENTRY_DIRECTORY, {"C:\\work\\sub", 11}, {"sub", 3}},
        };
        const PulseContextSelectionSnapshot snapshot{sizeof(snapshot), 42, {dir, 7}, entries, 2};
        if (tidy && tidy->invoke) tidy->invoke(tidy->user, 100, &snapshot);
        Check(g_invoked == 1 && g_last.directory == "C:\\work" && g_last.revision == 42 && g_last.Count() == 2 &&
              g_last.Files() == 1 && g_last.Folders() == 1 && g_last.First().name == "a.txt" && g_last.items[1].directory,
              "command handler gets an owned selection copy");

        const std::string long_ascii(300, 'x');
        std::string long_chinese;
        for (int i = 0; i < 100; ++i) long_chinese += "汉";
        Check(g_probe->Toast(long_ascii, Tone::Info, long_chinese) == PULSE_OK && fake.snacks.size() == 1, "Toast reaches the host");
        Check(!fake.snacks.empty() && fake.snacks[0].first.size() == 256 && fake.snacks[0].second.size() <= 256 &&
              fake.snacks[0].second.size() % 3 == 0 && ValidUtf8(fake.snacks[0].second),
              "Toast clips to 256 bytes on a UTF-8 boundary");

        loaded.Deactivate();
        Check(g_stops == 1 && fake.LiveCommands() == 0 && fake.LivePreviews() == 0 && fake.locale_unsubscribes == 1,
              "deactivation runs OnStop and releases commands, previews and the locale subscription");
        Check(g_probe && g_probe->Command("late", "迟到").Files().Run([](const Selection&) {}) == PULSE_ERROR_STATE &&
              fake.LiveCommands() == 0, "registering after stop is refused");
        Check(g_probe && g_probe->AddPreview(".late", [](const PreviewContext&) { return PULSE_OK; }) == PULSE_ERROR_STATE &&
              fake.LivePreviews() == 0, "previews after stop are refused");
        Check(g_probe && g_probe->AddStatusItem(StatusItem{}) == PULSE_ERROR_STATE &&
              g_probe->OnFolderChange([](const FolderContext&) {}) == PULSE_ERROR_STATE &&
              g_probe->OnFileOperation([](const FileEvent&) {}) == PULSE_ERROR_STATE,
              "status items and event hooks after stop are refused");
        loaded.Deactivate();
        Check(g_stops == 1, "a second deactivate does not run OnStop again");
    }
    Check(g_probe == nullptr, "destroy deletes the instance");
}

void TestFailureCleanup(Mode mode, PulseStatus expected, const char* label) {
    ResetCounters(mode);
    FakeHost fake;
    {
        Loaded loaded(fake.Host());
        const PulseStatus status = loaded.Activate();
        std::string text = std::string(label) + ": activate reports the failure";
        Check(status == expected, text.c_str());
        text = std::string(label) + ": everything registered so far is released";
        Check(fake.commands.size() == 2 && fake.LiveCommands() == 0 && fake.previews.size() == 1 && fake.LivePreviews() == 0 &&
              fake.locale_fn == nullptr, text.c_str());
        text = std::string(label) + ": OnStop runs once";
        Check(g_stops == 1, text.c_str());
    }
    std::string text = std::string(label) + ": destroy after a failed start";
    Check(g_probe == nullptr && g_stops == 1, text.c_str());
}

void TestNoInterfaces() {
    ResetCounters(Mode::Normal);
    FakeHost fake;
    fake.offer = false;
    Loaded loaded(fake.Host());
    Check(loaded.entry == PULSE_OK, "entry works without host interfaces");
    Check(loaded.Activate() == PULSE_ERROR_UNAVAILABLE && fake.commands.empty(), "commands without pulse.commands: UNAVAILABLE");
    Check(g_probe && g_probe->CurrentLanguage() == Language::ChineseSimplified, "no workbench: Simplified Chinese default");
    Check(g_probe && g_probe->Toast("x") == PULSE_ERROR_UNAVAILABLE, "Toast without workbench: UNAVAILABLE");
}

// -------------------------------------------- client.hpp & lazy App services
struct ServiceMockHost {
    bool offer = true;
    uint32_t max_fileops_version = PULSE_FILEOPS_VERSION_4;
    std::map<std::string, int> query_counts;

    // Deferred callbacks keyed by request id so tests exercise both completion and RAII cancel.
    uint64_t next_id = 10;
    std::map<uint64_t, std::function<void()>> deferred;
    std::vector<uint64_t> cancelled_ids;

    // pulse.directories state
    std::map<PulseDirectoryId, std::string> open_dirs;
    std::vector<PulseDirectoryId> closed_dirs;
    struct DirWatchEntry { PulseDirectoryWatchId id; PulseDirectoryId dir; PulseDirectoryChangeFn fn; void* user; };
    std::vector<DirWatchEntry> dir_watches;
    std::vector<PulseDirectoryWatchId> unwatched_dirs;

    // pulse.fileops state
    struct FileOpState { uint32_t op = 0; bool terminal = false; bool cancelled = false; uint32_t total_items = 2; };
    std::map<PulseFileOperationRequestId, FileOpState> fileops;

    // pulse.ui.mount state
    std::map<uint64_t, uint32_t> panel_mounts;
    struct MountSub { uint64_t tok; uint64_t panel; PulseUiMountChangedFn fn; void* user; };
    std::vector<MountSub> mount_subs;
    std::vector<uint64_t> unsub_mounts;

    // pulse.staging state
    bool choose_accept = true;
    std::map<PulseStageId, PulseStageState> stages;
    std::vector<PulseStageId> released_stages;

    // pulse.ui.events state
    struct UiEventSub { uint64_t tok; uint64_t panel; PulseUiStateChangedFn fn; void* user; };
    std::vector<UiEventSub> ui_event_subs;
    std::vector<uint64_t> unsub_ui_events;

    // pulse.ui.data state
    struct DataProv { uint64_t id; PulseUiDataRequestFn req; PulseUiDataCancelFn cancel; void* user; };
    std::vector<DataProv> data_providers;
    std::vector<uint64_t> unregistered_providers;
    int bind_calls = 0, unbind_calls = 0, data_req_calls = 0, publish_calls = 0;

    // pulse.ui.model state
    std::vector<uint64_t> closed_panels;

    // pulse.diagnostics V2 logs
    std::vector<std::tuple<uint32_t, std::string, std::string>> diag_logs;

    // pulse.actions state
    uint32_t action_tabs = 1;
    uint32_t action_active_tab = 0;
    uint32_t action_layout = PULSE_ACTION_LAYOUT_SINGLE;
    uint32_t action_panes = 1;
    uint32_t action_focused_pane = 0;
    uint32_t action_view_mode = PULSE_ACTION_VIEW_DETAILS;
    uint32_t action_sort_col = PULSE_ACTION_SORT_NAME;
    uint32_t action_sort_desc = 0;
    int action_select_calls = 0;

    // pulse.preview V2 state
    std::string preview_ext;
    PulsePreviewCommandCallback preview_on_cmd = nullptr;
    void* preview_user = nullptr;
    std::string preview_last_state_key;
    std::string preview_last_state_val;
    int preview_update_model_calls = 0;

    // pulse.resources KV store
    std::map<std::string, std::string> kv{{"theme", "dark"}};
    uint64_t kv_version = 3;

    // pulse.decorators V1 state
    std::vector<PulseDecoratorHandle> dec_handles;
    std::vector<PulseDecoratorHandle> dec_unregistered;
    std::vector<std::string> dec_invalidated;
    PulseItemDecoratorQueryFn dec_item_fn = nullptr;
    void* dec_item_user = nullptr;
    PulseDetailsQueryFn dec_details_fn = nullptr;
    void* dec_details_user = nullptr;

    // pulse.sidebar V1 state
    std::vector<PulseSidebarSectionHandle> sidebar_sections;
    std::vector<PulseSidebarSectionHandle> sidebar_unregistered;
    std::map<std::string, std::pair<std::string, uint32_t>> sidebar_badges;
    PulseSidebarActivateFn sidebar_activate_fn = nullptr;
    PulseSidebarToggleExpandFn sidebar_expand_fn = nullptr;
    void* sidebar_item_user = nullptr;

    // pulse.ai.tools V1 state
    std::vector<PulseAiToolHandle> ai_tools;
    std::vector<PulseAiToolHandle> ai_tools_unreg;
    std::vector<PulseAiContextHandle> ai_contexts;
    std::vector<PulseAiContextHandle> ai_contexts_unreg;
    PulseAiToolInvokeFn ai_tool_fn = nullptr;
    void* ai_tool_user = nullptr;
    PulseAiContextFn ai_ctx_fn = nullptr;
    void* ai_ctx_user = nullptr;

    // pulse.commands V3 state
    uint32_t max_commands_version = PULSE_COMMANDS_VERSION_3;
    std::vector<PulseMenuProviderHandle> menu_providers;
    std::vector<PulseMenuProviderHandle> menu_providers_unreg;
    PulseMenuProviderFn menu_provider_fn = nullptr;
    void* menu_provider_user = nullptr;

    PulseHostV1 Host() noexcept { return {sizeof(PulseHostV1), PULSE_ABI_VERSION_1, this, &Query}; }
    void PumpAll() {
        auto copy = std::move(deferred);
        deferred.clear();
        for (auto& [id, fn] : copy) { (void)id; if (fn) fn(); }
    }
    static ServiceMockHost& Self(void* ctx) noexcept { return *static_cast<ServiceMockHost*>(ctx); }
    template<class T> static PulseStatus Give(void* out, uint32_t out_size, const T& table) noexcept {
        if (!out || out_size < sizeof(T)) return PULSE_ERROR_ARGUMENT;
        std::memcpy(out, &table, sizeof(T));
        return PULSE_OK;
    }

    // ---- pulse.files ----
    static PulseStatus PULSE_CALL FilesCurDir(void* ctx, PulseFilesCompletionFn cb, void* user, PulseFilesRequestId* out) {
        auto& s = Self(ctx);
        const uint64_t id = s.next_id++;
        *out = id;
        s.deferred[id] = [id, cb, user]() {
            PulseFilesReply r{};
            r.size = sizeof(r); r.operation = PULSE_FILES_CONTEXT; r.request_id = id; r.status = PULSE_OK;
            r.directory.directory = View("D:\\work"); r.directory.selection_name = View("a.txt");
            r.directory.view_mode = View("details"); r.directory.selection_count = 1;
            cb(user, &r);
        };
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL FilesList(void* ctx, PulseStringView, uint32_t limit, PulseFilesCompletionFn cb, void* user, PulseFilesRequestId* out) {
        auto& s = Self(ctx);
        if (limit == 0) return PULSE_ERROR_ARGUMENT;
        const uint64_t id = s.next_id++;
        *out = id;
        s.deferred[id] = [id, cb, user]() {
            const PulseFileEntry e{View("ent-1"), View("doc.md"), 42, 100, 0x20, 0};
            PulseFilesReply r{};
            r.size = sizeof(r); r.operation = PULSE_FILES_LIST; r.request_id = id; r.status = PULSE_OK;
            r.page.entries = &e; r.page.count = 1; r.page.total = 1; r.page.next_cursor = View("c2");
            cb(user, &r);
        };
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL FilesPrepareRename(void* ctx, const PulseRenameInput* in, uint32_t count, PulseFilesCompletionFn cb, void* user, PulseFilesRequestId* out) {
        auto& s = Self(ctx);
        if (!in || count == 0) return PULSE_ERROR_ARGUMENT;
        const std::string entry = Str(in[0].entry);
        const std::string leaf = Str(in[0].new_leaf_name);
        const uint64_t id = s.next_id++;
        *out = id;
        s.deferred[id] = [id, entry, leaf, cb, user]() {
            const PulseRenameRow row{View(entry), View("old.md"), View(leaf), PULSE_RENAME_READY, 0};
            PulseFilesReply r{};
            r.size = sizeof(r); r.operation = PULSE_FILES_PREPARE_RENAME; r.request_id = id; r.status = PULSE_OK;
            r.plan.plan_id = View("plan-7"); r.plan.expires_in_ms = 60000; r.plan.rows = &row; r.plan.count = 1;
            cb(user, &r);
        };
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL FilesCommitRename(void* ctx, PulseStringView plan, PulseFilesCompletionFn cb, void* user, PulseFilesRequestId* out) {
        auto& s = Self(ctx);
        if (!plan.length) return PULSE_ERROR_ARGUMENT;
        const uint64_t id = s.next_id++;
        *out = id;
        s.deferred[id] = [id, cb, user]() {
            PulseFilesReply r{};
            r.size = sizeof(r); r.operation = PULSE_FILES_COMMIT_RENAME; r.request_id = id; r.status = PULSE_OK;
            r.task.task_id = 77; r.task.terminal = 0;
            cb(user, &r);
        };
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL FilesTaskGet(void* ctx, uint64_t tid, PulseFilesCompletionFn cb, void* user, PulseFilesRequestId* out) {
        auto& s = Self(ctx);
        const uint64_t id = s.next_id++;
        *out = id;
        s.deferred[id] = [id, tid, cb, user]() {
            const PulseFileTaskItem item{View("D:\\a"), View("D:\\b"), PULSE_FILE_TASK_MOVED, 0, 0, 0};
            PulseFilesReply r{};
            r.size = sizeof(r); r.operation = PULSE_FILES_TASK_GET; r.request_id = id; r.status = PULSE_OK;
            r.task.task_id = tid; r.task.items = &item; r.task.count = 1; r.task.terminal = 1; r.task.completed = 1;
            cb(user, &r);
        };
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL FilesTaskCancel(void* ctx, uint64_t tid, PulseFilesCompletionFn cb, void* user, PulseFilesRequestId* out) {
        auto& s = Self(ctx);
        const uint64_t id = s.next_id++;
        *out = id;
        s.deferred[id] = [id, tid, cb, user]() {
            PulseFilesReply r{};
            r.size = sizeof(r); r.operation = PULSE_FILES_TASK_CANCEL; r.request_id = id; r.status = PULSE_OK;
            r.cancel_accepted = 1; r.task.task_id = tid; r.task.cancel_requested = 1;
            cb(user, &r);
        };
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL CancelDeferred(void* ctx, uint64_t id) {
        auto& s = Self(ctx);
        s.cancelled_ids.push_back(id);
        return s.deferred.erase(id) ? PULSE_OK : PULSE_ERROR_STATE;
    }

    // ---- pulse.resources ----
    static PulseStatus PULSE_CALL ResStat(void* ctx, PulseStringView entry, PulseResourcesCompletionFn cb, void* user, PulseResourcesRequestId* out) {
        auto& s = Self(ctx);
        const std::string e = Str(entry);
        const uint64_t id = s.next_id++;
        *out = id;
        s.deferred[id] = [id, e, cb, user]() {
            PulseResourcesReply r{};
            r.size = sizeof(r); r.operation = PULSE_RESOURCES_STAT; r.request_id = id; r.status = PULSE_OK;
            r.file_stat.name = View(e); r.file_stat.size_bytes = 512; r.file_stat.flags = PULSE_RESOURCE_FILE_DIRECTORY;
            cb(user, &r);
        };
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL ResGet(void* ctx, PulseResourcesCompletionFn cb, void* user, PulseResourcesRequestId* out) {
        auto& s = Self(ctx);
        const uint64_t id = s.next_id++;
        *out = id;
        s.deferred[id] = [&s, id, cb, user]() {
            std::vector<PulseSetting> items;
            for (const auto& [k, v] : s.kv) items.push_back({View(k), View(v)});
            PulseResourcesReply r{};
            r.size = sizeof(r); r.operation = PULSE_RESOURCES_SETTINGS_GET; r.request_id = id; r.status = PULSE_OK;
            r.settings.version = s.kv_version;
            r.settings.values = items.empty() ? nullptr : items.data();
            r.settings.count = static_cast<uint32_t>(items.size());
            cb(user, &r);
        };
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL ResSet(void* ctx, PulseStringView key, PulseStringView val, uint32_t del, uint64_t ver,
                                         PulseResourcesCompletionFn cb, void* user, PulseResourcesRequestId* out) {
        auto& s = Self(ctx);
        const std::string k = Str(key), v = Str(val);
        const uint64_t id = s.next_id++;
        *out = id;
        s.deferred[id] = [&s, id, k, v, del, ver, cb, user]() {
            PulseResourcesReply r{};
            r.size = sizeof(r); r.operation = PULSE_RESOURCES_SETTINGS_SET; r.request_id = id;
            if (ver != s.kv_version) {
                r.status = PULSE_ERROR_STATE; r.error = View("version_conflict");
                cb(user, &r);
                return;
            }
            if (del) s.kv.erase(k); else s.kv[k] = v;
            ++s.kv_version;
            std::vector<PulseSetting> items;
            for (const auto& [ik, iv] : s.kv) items.push_back({View(ik), View(iv)});
            r.status = PULSE_OK; r.settings.version = s.kv_version;
            r.settings.values = items.empty() ? nullptr : items.data();
            r.settings.count = static_cast<uint32_t>(items.size());
            cb(user, &r);
        };
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL ResAudit(void* ctx, uint32_t limit, PulseResourcesCompletionFn cb, void* user, PulseResourcesRequestId* out) {
        auto& s = Self(ctx);
        if (limit == 0) return PULSE_ERROR_ARGUMENT;
        const uint64_t id = s.next_id++;
        *out = id;
        s.deferred[id] = [id, cb, user]() {
            const PulseAuditEntry a{1, 1234, View("settings_set"), View("ok")};
            PulseResourcesReply r{};
            r.size = sizeof(r); r.operation = PULSE_RESOURCES_AUDIT_LIST; r.request_id = id; r.status = PULSE_OK;
            r.audit.entries = &a; r.audit.count = 1;
            cb(user, &r);
        };
        return PULSE_OK;
    }

    // ---- pulse.directories ----
    static PulseStatus PULSE_CALL DirOpen(void* ctx, PulseStringView path, PulseDirectoryCompletionFn cb, void* user, PulseDirectoryRequestId* out) {
        auto& s = Self(ctx);
        const std::string p = Str(path);
        const uint64_t req = s.next_id++;
        const uint64_t dir = s.next_id++;
        s.open_dirs[dir] = p;
        *out = req;
        s.deferred[req] = [req, dir, p, cb, user]() {
            PulseDirectoryReply r{};
            r.size = sizeof(r); r.operation = PULSE_DIRECTORY_OPEN; r.request_id = req; r.status = PULSE_OK;
            r.directory_id = dir; r.snapshot_id = 11; r.path = View(p); r.total = 1; r.next_offset = UINT32_MAX;
            cb(user, &r);
        };
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL DirRefresh(void* ctx, PulseDirectoryId dir, PulseDirectoryCompletionFn cb, void* user, PulseDirectoryRequestId* out) {
        auto& s = Self(ctx);
        if (!s.open_dirs.contains(dir)) return PULSE_ERROR_STATE;
        const std::string p = s.open_dirs[dir];
        const uint64_t req = s.next_id++;
        *out = req;
        s.deferred[req] = [req, dir, p, cb, user]() {
            PulseDirectoryReply r{};
            r.size = sizeof(r); r.operation = PULSE_DIRECTORY_REFRESH; r.request_id = req; r.status = PULSE_OK;
            r.directory_id = dir; r.snapshot_id = 12; r.path = View(p); r.total = 2; r.next_offset = UINT32_MAX;
            cb(user, &r);
        };
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL DirList(void* ctx, PulseDirectoryId dir, uint64_t snap, uint32_t, uint32_t limit,
                                          PulseDirectoryCompletionFn cb, void* user, PulseDirectoryRequestId* out) {
        auto& s = Self(ctx);
        if (!s.open_dirs.contains(dir) || limit == 0) return PULSE_ERROR_ARGUMENT;
        const std::string p = s.open_dirs[dir];
        const uint64_t req = s.next_id++;
        *out = req;
        s.deferred[req] = [req, dir, snap, p, cb, user]() {
            const PulseDirectoryRow row{99, View("sub"), 0, 0, 0x10, PULSE_DIRECTORY_ENTRY_FOLDER};
            PulseDirectoryReply r{};
            r.size = sizeof(r); r.operation = PULSE_DIRECTORY_LIST; r.request_id = req; r.status = PULSE_OK;
            r.directory_id = dir; r.snapshot_id = snap; r.path = View(p);
            r.total = 1; r.rows = &row; r.count = 1; r.next_offset = UINT32_MAX;
            cb(user, &r);
        };
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL DirOpenEntry(void* ctx, PulseDirectoryId dir, uint64_t snap, uint64_t,
                                               PulseDirectoryCompletionFn cb, void* user, PulseDirectoryRequestId* out) {
        auto& s = Self(ctx);
        const uint64_t req = s.next_id++;
        *out = req;
        s.deferred[req] = [req, dir, snap, cb, user]() {
            PulseDirectoryReply r{};
            r.size = sizeof(r); r.operation = PULSE_DIRECTORY_OPEN_ENTRY; r.request_id = req; r.status = PULSE_OK;
            r.directory_id = dir; r.snapshot_id = snap; r.next_offset = UINT32_MAX;
            cb(user, &r);
        };
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL DirWatch(void* ctx, PulseDirectoryId dir, PulseDirectoryChangeFn cb, void* user, PulseDirectoryWatchId* out) {
        auto& s = Self(ctx);
        const uint64_t id = s.next_id++;
        s.dir_watches.push_back({id, dir, cb, user});
        *out = id;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL DirUnwatch(void* ctx, PulseDirectoryWatchId id) {
        auto& s = Self(ctx);
        s.unwatched_dirs.push_back(id);
        std::erase_if(s.dir_watches, [id](const DirWatchEntry& e) { return e.id == id; });
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL DirClose(void* ctx, PulseDirectoryId id) {
        auto& s = Self(ctx);
        s.closed_dirs.push_back(id);
        return s.open_dirs.erase(id) ? PULSE_OK : PULSE_ERROR_STATE;
    }

    // ---- pulse.fileops ----
    static PulseStatus PULSE_CALL FileOpsSubmit(void* ctx, uint32_t op, PulseFileOperationRequestId* out) {
        auto& s = Self(ctx);
        const uint64_t id = s.next_id++;
        s.fileops[id] = {op, false, false, 2};
        *out = id;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL FileOpsGet(void* ctx, PulseFileOperationRequestId id, PulseFileOperation* out) {
        auto& s = Self(ctx);
        const auto it = s.fileops.find(id);
        if (it == s.fileops.end() || !out || out->size < sizeof(PulseFileOperation)) return PULSE_ERROR_STATE;
        out->request_id = id;
        out->state = it->second.terminal ? PULSE_FILEOPS_COMPLETED : PULSE_FILEOPS_RUNNING;
        out->terminal = it->second.terminal ? 1u : 0u;
        out->succeeded = it->second.terminal ? 1u : 0u;
        out->total_items = it->second.total_items;
        out->completed_items = it->second.terminal ? it->second.total_items : 1u;
        out->percent = it->second.terminal ? 100u : 50u;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL FileOpsCancel(void* ctx, PulseFileOperationRequestId id) {
        auto& s = Self(ctx);
        const auto it = s.fileops.find(id);
        if (it == s.fileops.end()) return PULSE_ERROR_STATE;
        it->second.cancelled = true;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL FileOpsSubmitDir(void* ctx, uint32_t op, PulseDirectoryId, PulseFileOperationRequestId* out) {
        return FileOpsSubmit(ctx, op, out);
    }
    static PulseStatus PULSE_CALL FileOpsSubmitEntries(void* ctx, uint32_t op, PulseDirectoryId, uint64_t,
                                                       const uint64_t*, uint32_t count, PulseDirectoryId,
                                                       PulseFileOperationRequestId* out) {
        if (count == 0) return PULSE_ERROR_ARGUMENT;
        return FileOpsSubmit(ctx, op, out);
    }
    static PulseStatus PULSE_CALL FileOpsSubmitTree(void* ctx, PulseDirectoryId, uint64_t, uint64_t, PulseDirectoryId,
                                                    PulseFileOperationRequestId* out) {
        return FileOpsSubmit(ctx, PULSE_FILEOPS_COPY_DIRECTORY_TREE_TO_DIRECTORY, out);
    }
    static PulseStatus PULSE_CALL FileOpsGetItem(void* ctx, PulseFileOperationRequestId id, uint32_t idx,
                                                 char* buf, uint32_t cap, PulseFileOperationItem* out) {
        auto& s = Self(ctx);
        if (!s.fileops.contains(id) || !out || out->size < sizeof(PulseFileOperationItem)) return PULSE_ERROR_STATE;
        static constexpr std::string_view kPath = "nested\\file.txt";
        out->index = idx;
        out->state = PULSE_FILEOPS_ITEM_COMPLETED;
        out->transferred_bytes = 128;
        out->path_bytes = static_cast<uint32_t>(kPath.size() + 1);
        if (!buf || cap < out->path_bytes) return PULSE_ERROR_ARGUMENT;
        std::memcpy(buf, kPath.data(), kPath.size());
        buf[kPath.size()] = '\0';
        return PULSE_OK;
    }

    // ---- pulse.ui.mount ----
    static PulseStatus PULSE_CALL MountSet(void* ctx, uint64_t panel, uint32_t placement) {
        Self(ctx).panel_mounts[panel] = placement;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL MountGet(void* ctx, uint64_t panel, PulseUiMountInfo* info) {
        if (!info || info->size != sizeof(PulseUiMountInfo)) return PULSE_ERROR_ARGUMENT;
        auto& s = Self(ctx);
        info->placement = s.panel_mounts.contains(panel) ? s.panel_mounts[panel] : PULSE_UI_MOUNT_WINDOW;
        info->width_dip = 480; info->height_dip = 320; info->dpi = 96; info->dark = 1; info->focused = 1; info->revision = 5;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL MountSubFn(void* ctx, uint64_t panel, PulseUiMountChangedFn cb, void* user, uint64_t* tok) {
        auto& s = Self(ctx);
        const uint64_t t = s.next_id++;
        s.mount_subs.push_back({t, panel, cb, user});
        *tok = t;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL MountUnsub(void* ctx, uint64_t tok) {
        auto& s = Self(ctx);
        s.unsub_mounts.push_back(tok);
        std::erase_if(s.mount_subs, [tok](const MountSub& m) { return m.tok == tok; });
        return PULSE_OK;
    }

    // ---- pulse.staging ----
    static PulseStatus PULSE_CALL StageCreate(void* ctx, PulseStringView dest, PulseStageCreateFn cb, void* user) {
        auto& s = Self(ctx);
        if (!dest.length || !cb) return PULSE_ERROR_ARGUMENT;
        const uint64_t id = s.next_id++;
        s.stages[id] = PULSE_STAGE_READY;
        const std::string dir = Str(dest) + "\\.pulse-stage";
        cb(user, PULSE_OK, id, View(dir));
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL StageCommit(void* ctx, PulseStageId id) {
        auto& s = Self(ctx);
        if (!s.stages.contains(id)) return PULSE_ERROR_STATE;
        s.stages[id] = PULSE_STAGE_RUNNING;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL StageGet(void* ctx, PulseStageId id, PulseStageSnapshotFn cb, void* user) {
        auto& s = Self(ctx);
        if (!s.stages.contains(id) || !cb) return PULSE_ERROR_STATE;
        PulseStageSnapshot snap{};
        snap.size = sizeof(snap); snap.id = id; snap.task_id = 50; snap.state = s.stages[id];
        snap.percent = 75; snap.completed_items = 3; snap.total_items = 4;
        cb(user, &snap);
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL StageCancel(void* ctx, PulseStageId id) {
        auto& s = Self(ctx);
        if (!s.stages.contains(id)) return PULSE_ERROR_STATE;
        s.stages[id] = PULSE_STAGE_CANCELLED;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL StageRelease(void* ctx, PulseStageId id) {
        auto& s = Self(ctx);
        if (!s.stages.contains(id)) return PULSE_ERROR_STATE;
        if (s.stages[id] == PULSE_STAGE_RUNNING) return PULSE_ERROR_STATE;
        s.stages.erase(id);
        s.released_stages.push_back(id);
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL StageChoose(void* ctx, PulseStringView init, PulseStageChooseFn cb, void* user) {
        auto& s = Self(ctx);
        if (!cb) return PULSE_ERROR_ARGUMENT;
        if (s.choose_accept) cb(user, PULSE_OK, init.length ? init : View("D:\\dest"));
        else cb(user, PULSE_ERROR_STATE, {});
        return PULSE_OK;
    }

    // ---- pulse.ui.events ----
    static PulseStatus PULSE_CALL UiEvSub(void* ctx, uint64_t panel, PulseStringView, uint32_t, PulseUiStateChangedFn cb, void* user, uint64_t* tok) {
        auto& s = Self(ctx);
        const uint64_t t = s.next_id++;
        s.ui_event_subs.push_back({t, panel, cb, user});
        *tok = t;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL UiEvUnsub(void* ctx, uint64_t tok) {
        auto& s = Self(ctx);
        s.unsub_ui_events.push_back(tok);
        std::erase_if(s.ui_event_subs, [tok](const UiEventSub& e) { return e.tok == tok; });
        return PULSE_OK;
    }

    // ---- pulse.ui.data ----
    static PulseStatus PULSE_CALL DataReg(void* ctx, PulseUiDataRequestFn req, PulseUiDataCancelFn cancel, void* user, uint64_t* out) {
        auto& s = Self(ctx);
        const uint64_t id = s.next_id++;
        s.data_providers.push_back({id, req, cancel, user});
        *out = id;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL DataUnreg(void* ctx, uint64_t id) {
        auto& s = Self(ctx);
        s.unregistered_providers.push_back(id);
        std::erase_if(s.data_providers, [id](const DataProv& p) { return p.id == id; });
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL DataBind(void* ctx, uint64_t, PulseStringView, uint64_t, const PulseUiDataBinding* b) {
        if (!b || b->size != sizeof(PulseUiDataBinding)) return PULSE_ERROR_ARGUMENT;
        ++Self(ctx).bind_calls;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL DataUnbind(void* ctx, uint64_t, PulseStringView) { ++Self(ctx).unbind_calls; return PULSE_OK; }
    static PulseStatus PULSE_CALL DataRequest(void* ctx, uint64_t, PulseStringView, uint32_t) { ++Self(ctx).data_req_calls; return PULSE_OK; }
    static PulseStatus PULSE_CALL DataPublish(void* ctx, uint64_t, const PulseUiDataPage*) { ++Self(ctx).publish_calls; return PULSE_OK; }

    // ---- pulse.ui.model ----
    static PulseStatus PULSE_CALL UiModelCreate(void* ctx, PulseStringView, const PulseUiModelTree*, uint64_t* out) {
        *out = Self(ctx).next_id++;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL UiModelClose(void* ctx, uint64_t panel) {
        Self(ctx).closed_panels.push_back(panel);
        return PULSE_OK;
    }

    // ---- minimal stubs for other lazy services ----
    static PulseStatus PULSE_CALL StubVfsReg(void*, const PulseVfsMountDesc*, PulseVfsMountHandle*) { return PULSE_OK; }
    static PulseStatus PULSE_CALL StubAssocQuery(void*, const PulseStringView*, uint32_t, PulseAssociationsStatusFn, void*, PulseAssociationRequestId*) { return PULSE_OK; }
    static PulseStatus PULSE_CALL StubTraySnap(void*, PulseTraySnapshotFn, void*) { return PULSE_OK; }
    static PulseStatus PULSE_CALL StubSearchQuery(void*, const PulseSearchRequest*, PulseSearchReplyFn, void*, PulseSearchRequestId*) { return PULSE_OK; }
    static PulseStatus PULSE_CALL StubShellTags(void*, PulseColorTagListFn, void*) { return PULSE_OK; }
    static PulseStatus PULSE_CALL StubDiagLast(void*, PulseDiagnosticFn, void*) { return PULSE_OK; }
    static PulseStatus PULSE_CALL StubDiagClear(void*) { return PULSE_OK; }
    static PulseStatus PULSE_CALL StubDiagLog(void* ctx, uint32_t lvl, PulseStringView cat, PulseStringView msg) {
        Self(ctx).diag_logs.emplace_back(lvl, Str(cat), Str(msg));
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL MountSupported(void*, uint32_t* out_mask) {
        if (!out_mask) return PULSE_ERROR_ARGUMENT;
        *out_mask = (1u << PULSE_UI_MOUNT_WINDOW) | (1u << PULSE_UI_MOUNT_SIDEBAR) |
                    (1u << PULSE_UI_MOUNT_WORKSPACE) | (1u << PULSE_UI_MOUNT_SIDEBAR_RIGHT) |
                    (1u << PULSE_UI_MOUNT_BOTTOM);
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL ActOk(void*) { return PULSE_OK; }
    static PulseStatus PULSE_CALL ActTabNew(void* ctx) { ++Self(ctx).action_tabs; Self(ctx).action_active_tab = Self(ctx).action_tabs - 1; return PULSE_OK; }
    static PulseStatus PULSE_CALL ActTabClose(void* ctx) {
        auto& s = Self(ctx);
        if (s.action_tabs <= 1) return PULSE_ERROR_STATE;
        --s.action_tabs;
        if (s.action_active_tab >= s.action_tabs) s.action_active_tab = s.action_tabs - 1;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL ActTabActivate(void* ctx, uint32_t idx) {
        auto& s = Self(ctx);
        if (idx >= s.action_tabs) return PULSE_ERROR_ARGUMENT;
        s.action_active_tab = idx;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL ActTabPin(void*, uint32_t, uint32_t) { return PULSE_OK; }
    static PulseStatus PULSE_CALL ActTabColor(void*, uint32_t, uint32_t) { return PULSE_OK; }
    static PulseStatus PULSE_CALL ActTabQuery(void* ctx, PulseTabState* out) {
        if (!out || out->size < sizeof(PulseTabState)) return PULSE_ERROR_ARGUMENT;
        auto& s = Self(ctx);
        out->count = s.action_tabs; out->active_index = s.action_active_tab; out->active_pinned = 0; out->active_color = 0; out->reserved = 0;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL ActSetLayout(void* ctx, uint32_t preset) {
        auto& s = Self(ctx);
        s.action_layout = preset;
        s.action_panes = preset == PULSE_ACTION_LAYOUT_SINGLE ? 1u : preset == PULSE_ACTION_LAYOUT_FOUR_GRID ? 4u : 2u;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL ActPaneFocus(void* ctx, uint32_t idx) {
        auto& s = Self(ctx);
        if (idx >= s.action_panes) return PULSE_ERROR_ARGUMENT;
        s.action_focused_pane = idx;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL ActPaneQuery(void* ctx, PulsePaneState* out) {
        if (!out || out->size < sizeof(PulsePaneState)) return PULSE_ERROR_ARGUMENT;
        auto& s = Self(ctx);
        out->layout_preset = s.action_layout; out->count = s.action_panes; out->focused_index = s.action_focused_pane;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL ActViewMode(void* ctx, uint32_t mode) { Self(ctx).action_view_mode = mode; return PULSE_OK; }
    static PulseStatus PULSE_CALL ActViewSort(void* ctx, uint32_t col, uint32_t desc) {
        Self(ctx).action_sort_col = col; Self(ctx).action_sort_desc = desc; return PULSE_OK;
    }
    static PulseStatus PULSE_CALL ActSel(void* ctx) { ++Self(ctx).action_select_calls; return PULSE_OK; }
    static PulseStatus PULSE_CALL PrevReg1(void* ctx, const PulsePreviewProvider* p, PulsePreviewProviderId* out) {
        if (!p || !out) return PULSE_ERROR_ARGUMENT;
        Self(ctx).preview_ext = Str(p->extension);
        *out = Self(ctx).next_id++;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL PrevUnreg(void*, PulsePreviewProviderId) { return PULSE_OK; }
    static PulseStatus PULSE_CALL PrevReg2(void* ctx, const PulsePreviewProviderV2* p, PulsePreviewProviderId* out) {
        if (!p || !out) return PULSE_ERROR_ARGUMENT;
        auto& s = Self(ctx);
        s.preview_ext = Str(p->extension);
        s.preview_on_cmd = p->on_command;
        s.preview_user = p->user;
        *out = s.next_id++;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL PrevSetStates(void* ctx, uint64_t, const PulseUiState* states, uint32_t count) {
        if (count > 0 && states) {
            Self(ctx).preview_last_state_key = Str(states[0].key);
            Self(ctx).preview_last_state_val = Str(states[0].value);
        }
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL PrevUpdateModel(void* ctx, uint64_t, const PulseUiModelTree*) {
        ++Self(ctx).preview_update_model_calls;
        return PULSE_OK;
    }

    // ---- pulse.decorators V1 ----
    static PulseStatus PULSE_CALL DecRegItem(void* ctx, const PulseItemDecoratorDesc* d, PulseDecoratorHandle* out) {
        if (!d || !out || !d->query) return PULSE_ERROR_ARGUMENT;
        auto& s = Self(ctx);
        const uint64_t h = s.next_id++;
        s.dec_handles.push_back(h);
        s.dec_item_fn = d->query;
        s.dec_item_user = d->user;
        *out = h;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL DecRegDetails(void* ctx, const PulseDetailsProviderDesc* d, PulseDecoratorHandle* out) {
        if (!d || !out || !d->query) return PULSE_ERROR_ARGUMENT;
        auto& s = Self(ctx);
        const uint64_t h = s.next_id++;
        s.dec_handles.push_back(h);
        s.dec_details_fn = d->query;
        s.dec_details_user = d->user;
        *out = h;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL DecInvalidate(void* ctx, PulseDecoratorHandle, PulseStringView path) {
        Self(ctx).dec_invalidated.push_back(Str(path));
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL DecUnregister(void* ctx, PulseDecoratorHandle h) {
        auto& s = Self(ctx);
        s.dec_unregistered.push_back(h);
        std::erase(s.dec_handles, h);
        return PULSE_OK;
    }

    // ---- pulse.sidebar V1 ----
    static PulseStatus PULSE_CALL SidebarRegSec(void* ctx, const PulseSidebarSectionDesc* d, PulseSidebarSectionHandle* out) {
        if (!d || !out || !d->id.length) return PULSE_ERROR_ARGUMENT;
        auto& s = Self(ctx);
        const uint64_t h = s.next_id++;
        s.sidebar_sections.push_back(h);
        *out = h;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL SidebarUnregSec(void* ctx, PulseSidebarSectionHandle h) {
        auto& s = Self(ctx);
        s.sidebar_unregistered.push_back(h);
        std::erase(s.sidebar_sections, h);
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL SidebarUpsert(void* ctx, PulseSidebarSectionHandle, const PulseSidebarItemDesc* d) {
        if (!d || !d->id.length) return PULSE_ERROR_ARGUMENT;
        auto& s = Self(ctx);
        s.sidebar_activate_fn = d->on_activate;
        s.sidebar_expand_fn = d->on_toggle_expand;
        s.sidebar_item_user = d->user;
        s.sidebar_badges[Str(d->id)] = {Str(d->badge_text), d->badge_tone};
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL SidebarRemove(void* ctx, PulseSidebarSectionHandle, PulseStringView id) {
        Self(ctx).sidebar_badges.erase(Str(id));
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL SidebarSetBadge(void* ctx, PulseSidebarSectionHandle, PulseStringView id,
                                                  PulseStringView badge, uint32_t tone) {
        Self(ctx).sidebar_badges[Str(id)] = {Str(badge), tone};
        return PULSE_OK;
    }

    // ---- pulse.ai.tools V1 ----
    static PulseStatus PULSE_CALL AiRegTool(void* ctx, const PulseAiToolDesc* d, PulseAiToolHandle* out) {
        if (!d || !out || !d->invoke) return PULSE_ERROR_ARGUMENT;
        auto& s = Self(ctx);
        const uint64_t h = s.next_id++;
        s.ai_tools.push_back(h);
        s.ai_tool_fn = d->invoke;
        s.ai_tool_user = d->user;
        *out = h;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL AiUnregTool(void* ctx, PulseAiToolHandle h) {
        auto& s = Self(ctx);
        s.ai_tools_unreg.push_back(h);
        std::erase(s.ai_tools, h);
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL AiRegCtx(void* ctx, const PulseAiContextProviderDesc* d, PulseAiContextHandle* out) {
        if (!d || !out || !d->provide) return PULSE_ERROR_ARGUMENT;
        auto& s = Self(ctx);
        const uint64_t h = s.next_id++;
        s.ai_contexts.push_back(h);
        s.ai_ctx_fn = d->provide;
        s.ai_ctx_user = d->user;
        *out = h;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL AiUnregCtx(void* ctx, PulseAiContextHandle h) {
        auto& s = Self(ctx);
        s.ai_contexts_unreg.push_back(h);
        std::erase(s.ai_contexts, h);
        return PULSE_OK;
    }

    // ---- pulse.commands V3 ----
    static PulseStatus PULSE_CALL CmdRegStub(void* ctx, const PulseCommandDescriptor*, PulseCommandId* out) {
        if (!out) return PULSE_ERROR_ARGUMENT;
        *out = Self(ctx).next_id++;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL CmdUnregStub(void*, PulseCommandId) { return PULSE_OK; }
    static PulseStatus PULSE_CALL CmdUpdateStub(void*, PulseCommandId, const PulseCommandDescriptor*) { return PULSE_OK; }
    static PulseStatus PULSE_CALL CmdFlagsStub(void*, PulseCommandId, uint32_t) { return PULSE_OK; }
    static PulseStatus PULSE_CALL CmdRegMenu(void* ctx, const PulseMenuProviderDesc* d, PulseMenuProviderHandle* out) {
        if (!d || !out || !d->query) return PULSE_ERROR_ARGUMENT;
        auto& s = Self(ctx);
        const uint64_t h = s.next_id++;
        s.menu_providers.push_back(h);
        s.menu_provider_fn = d->query;
        s.menu_provider_user = d->user;
        *out = h;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL CmdUnregMenu(void* ctx, PulseMenuProviderHandle h) {
        auto& s = Self(ctx);
        s.menu_providers_unreg.push_back(h);
        std::erase(s.menu_providers, h);
        return PULSE_OK;
    }

    static PulseStatus PULSE_CALL Query(void* ctx, PulseStringView name, uint32_t version, void* out, uint32_t out_size) {
        auto& s = Self(ctx);
        const std::string n = Str(name);
        ++s.query_counts[n];
        if (!s.offer) return PULSE_ERROR_UNAVAILABLE;

        if (n == PULSE_FILES_INTERFACE_NAME && version == PULSE_FILES_VERSION_1) {
            PulseFilesV1 t{sizeof(t), version, ctx, FilesCurDir, FilesList, FilesPrepareRename,
                           FilesCommitRename, FilesTaskGet, FilesTaskCancel, CancelDeferred};
            return Give(out, out_size, t);
        }
        if (n == PULSE_RESOURCES_INTERFACE_NAME && version == PULSE_RESOURCES_VERSION_1) {
            PulseResourcesV1 t{sizeof(t), version, ctx, ResStat, ResGet, ResSet, ResAudit, CancelDeferred};
            return Give(out, out_size, t);
        }
        if (n == PULSE_DIRECTORIES_INTERFACE_NAME && version == PULSE_DIRECTORIES_VERSION_1) {
            PulseDirectoriesV1 t{sizeof(t), version, ctx, DirOpen, DirRefresh, DirList, DirOpenEntry,
                                 DirWatch, DirUnwatch, DirClose, CancelDeferred};
            return Give(out, out_size, t);
        }
        if (n == PULSE_FILEOPS_INTERFACE_NAME) {
            if (version > s.max_fileops_version) return PULSE_ERROR_ABI;
            if (version == PULSE_FILEOPS_VERSION_4) {
                PulseFileOpsV4 t{sizeof(t), version, ctx, FileOpsSubmit, FileOpsGet, FileOpsCancel,
                                 FileOpsSubmitDir, FileOpsSubmitEntries, FileOpsSubmitTree, FileOpsGetItem};
                return Give(out, out_size, t);
            }
            if (version == PULSE_FILEOPS_VERSION_3) {
                PulseFileOpsV3 t{sizeof(t), version, ctx, FileOpsSubmit, FileOpsGet, FileOpsCancel,
                                 FileOpsSubmitDir, FileOpsSubmitEntries};
                return Give(out, out_size, t);
            }
            if (version == PULSE_FILEOPS_VERSION_2) {
                PulseFileOpsV2 t{sizeof(t), version, ctx, FileOpsSubmit, FileOpsGet, FileOpsCancel, FileOpsSubmitDir};
                return Give(out, out_size, t);
            }
            if (version == PULSE_FILEOPS_VERSION_1) {
                PulseFileOpsV1 t{sizeof(t), version, ctx, FileOpsSubmit, FileOpsGet, FileOpsCancel};
                return Give(out, out_size, t);
            }
            return PULSE_ERROR_ABI;
        }
        if (n == PULSE_UI_MOUNT_INTERFACE_NAME) {
            if (version == PULSE_UI_MOUNT_VERSION_2) {
                PulseUiMountV2 t{sizeof(t), version, ctx, MountSet, MountGet, MountSubFn, MountUnsub, MountSupported};
                return Give(out, out_size, t);
            }
            if (version == PULSE_UI_MOUNT_VERSION_1) {
                PulseUiMountV1 t{sizeof(t), version, ctx, MountSet, MountGet, MountSubFn, MountUnsub};
                return Give(out, out_size, t);
            }
            return PULSE_ERROR_ABI;
        }
        if (n == PULSE_PREVIEW_INTERFACE_NAME) {
            if (version == PULSE_PREVIEW_VERSION_2) {
                PulsePreviewV2 t{sizeof(t), version, ctx, PrevReg1, PrevUnreg, PrevReg2, PrevSetStates, PrevUpdateModel};
                return Give(out, out_size, t);
            }
            if (version == PULSE_PREVIEW_VERSION_1) {
                PulsePreviewV1 t{sizeof(t), version, ctx, PrevReg1, PrevUnreg};
                return Give(out, out_size, t);
            }
            return PULSE_ERROR_ABI;
        }
        if (n == PULSE_ACTIONS_INTERFACE && version == PULSE_ACTIONS_VERSION_1) {
            PulseActionsV1 t{sizeof(t), version, ctx,
                             ActOk, ActOk, ActOk, ActOk,
                             ActTabNew, ActTabClose, ActTabNew, ActTabActivate, ActTabPin, ActTabColor, ActTabQuery,
                             ActSetLayout, ActPaneFocus, ActPaneQuery,
                             ActViewMode, ActViewSort,
                             ActSel, ActSel, ActSel};
            return Give(out, out_size, t);
        }
        if (n == PULSE_STAGING_INTERFACE_NAME && version == PULSE_STAGING_VERSION_1) {
            PulseStagingV1 t{sizeof(t), version, ctx, StageCreate, StageCommit, StageGet, StageCancel, StageRelease, StageChoose};
            return Give(out, out_size, t);
        }
        if (n == PULSE_UI_EVENTS_INTERFACE_NAME && version == PULSE_UI_EVENTS_VERSION_1) {
            PulseUiEventsV1 t{sizeof(t), version, ctx, UiEvSub, UiEvUnsub};
            return Give(out, out_size, t);
        }
        if (n == PULSE_UI_DATA_INTERFACE && version == PULSE_UI_DATA_VERSION) {
            PulseUiDataV1 t{sizeof(t), version, ctx, DataReg, DataUnreg, DataBind, DataUnbind, DataRequest, DataPublish};
            return Give(out, out_size, t);
        }
        if (n == PULSE_UI_MODEL_INTERFACE && version == PULSE_UI_MODEL_VERSION) {
            PulseUiModelV1 t{};
            t.size = sizeof(t); t.version = version; t.context = ctx;
            t.create = UiModelCreate; t.close = UiModelClose;
            return Give(out, out_size, t);
        }
        if (n == PULSE_VFS_INTERFACE_NAME && version == PULSE_VFS_VERSION_1) {
            PulseVfsV1 t{}; t.size = sizeof(t); t.version = version; t.context = ctx; t.register_mount = StubVfsReg;
            return Give(out, out_size, t);
        }
        if (n == PULSE_ASSOCIATIONS_INTERFACE_NAME && version == PULSE_ASSOCIATIONS_VERSION_1) {
            PulseAssociationsV1 t{}; t.size = sizeof(t); t.version = version; t.context = ctx; t.query = StubAssocQuery;
            return Give(out, out_size, t);
        }
        if (n == PULSE_TRAY_INTERFACE_NAME && version == PULSE_TRAY_VERSION_1) {
            PulseTrayV1 t{}; t.size = sizeof(t); t.version = version; t.context = ctx; t.snapshot = StubTraySnap;
            return Give(out, out_size, t);
        }
        if (n == PULSE_SEARCH_INTERFACE_NAME && version == PULSE_SEARCH_VERSION_1) {
            PulseSearchV1 t{}; t.size = sizeof(t); t.version = version; t.context = ctx; t.query = StubSearchQuery;
            return Give(out, out_size, t);
        }
        if (n == PULSE_SHELL_INTERFACE_NAME && version == PULSE_SHELL_VERSION_1) {
            PulseShellV1 t{}; t.size = sizeof(t); t.version = version; t.context = ctx; t.get_tag_catalog = StubShellTags;
            return Give(out, out_size, t);
        }
        if (n == PULSE_DIAGNOSTICS_INTERFACE_NAME) {
            if (version == PULSE_DIAGNOSTICS_VERSION_2) {
                PulseDiagnosticsV2 t{sizeof(t), version, ctx, StubDiagLast, StubDiagClear, StubDiagLog};
                return Give(out, out_size, t);
            }
            if (version == PULSE_DIAGNOSTICS_VERSION_1) {
                PulseDiagnosticsV1 t{sizeof(t), version, ctx, StubDiagLast, StubDiagClear};
                return Give(out, out_size, t);
            }
            return PULSE_ERROR_ABI;
        }
        if (n == PULSE_DECORATORS_INTERFACE && version == PULSE_DECORATORS_VERSION_1) {
            PulseDecoratorsV1 t{sizeof(t), version, ctx, DecRegItem, DecRegDetails, DecInvalidate, DecUnregister};
            return Give(out, out_size, t);
        }
        if (n == PULSE_SIDEBAR_INTERFACE && version == PULSE_SIDEBAR_VERSION_1) {
            PulseSidebarV1 t{sizeof(t), version, ctx, SidebarRegSec, SidebarUnregSec, SidebarUpsert, SidebarRemove,
                             SidebarSetBadge};
            return Give(out, out_size, t);
        }
        if (n == PULSE_AI_TOOLS_INTERFACE && version == PULSE_AI_TOOLS_VERSION_1) {
            PulseAiToolsV1 t{sizeof(t), version, ctx, AiRegTool, AiUnregTool, AiRegCtx, AiUnregCtx};
            return Give(out, out_size, t);
        }
        if (n == PULSE_COMMANDS_INTERFACE_NAME) {
            if (version > s.max_commands_version) return PULSE_ERROR_ABI;
            if (version == PULSE_COMMANDS_VERSION_3) {
                PulseCommandsV3 t{sizeof(t), version, ctx, CmdRegStub, CmdUnregStub, CmdUpdateStub, CmdFlagsStub,
                                  CmdRegMenu, CmdUnregMenu};
                return Give(out, out_size, t);
            }
            if (version == PULSE_COMMANDS_VERSION_2) {
                PulseCommandsV2 t{sizeof(t), version, ctx, CmdRegStub, CmdUnregStub, CmdUpdateStub, CmdFlagsStub};
                return Give(out, out_size, t);
            }
            if (version == PULSE_COMMANDS_VERSION_1) {
                PulseCommandsV1 t{sizeof(t), version, ctx, CmdRegStub, CmdUnregStub};
                return Give(out, out_size, t);
            }
            return PULSE_ERROR_ABI;
        }
        return PULSE_ERROR_UNAVAILABLE;
    }
};

void TestNewClients() {
    ServiceMockHost mock;
    const Host host(mock.Host());

    // 1. FilesClient: context, list, prepare/commit rename, task get/cancel, RAII cancel.
    {
        auto files = FilesClient::TryQuery(host);
        Check(files.has_value() && files->Available(), "FilesClient attaches");
        FilesReplyData got;
        auto req = files->CurrentDirectory([&](const FilesReplyData& r) { got = r; });
        Check(req.has_value() && req->Pending(), "FilesClient::CurrentDirectory returns pending Request");
        mock.PumpAll();
        Check(!req->Pending() && got.directory.directory == "D:\\work" && got.directory.selection_name == "a.txt",
              "FilesClient::CurrentDirectory delivers owned reply");

        FilesReplyData list_got;
        auto list_req = files->List("", 16, [&](const FilesReplyData& r) { list_got = r; });
        mock.PumpAll();
        Check(list_req.has_value() && list_got.page.entries.size() == 1 && list_got.page.entries[0].name == "doc.md" &&
                  list_got.page.next_cursor == "c2",
              "FilesClient::List delivers entries and cursor");

        FilesReplyData prep_got, commit_got, task_got, tcancel_got;
        auto prep_req = files->PrepareRename({{"ent-1", "new.md"}}, [&](const FilesReplyData& r) { prep_got = r; });
        mock.PumpAll();
        Check(prep_req.has_value() && prep_got.plan.plan_id == "plan-7" && prep_got.plan.rows.size() == 1 &&
                  prep_got.plan.rows[0].new_leaf_name == "new.md",
              "FilesClient::PrepareRename delivers plan");
        auto commit_req = files->CommitRename("plan-7", [&](const FilesReplyData& r) { commit_got = r; });
        auto tget_req = files->TaskGet(77, [&](const FilesReplyData& r) { task_got = r; });
        auto tcan_req = files->TaskCancel(77, [&](const FilesReplyData& r) { tcancel_got = r; });
        mock.PumpAll();
        Check(commit_req.has_value() && commit_got.task.task_id == 77 && task_got.task.completed &&
                  task_got.task.items.size() == 1 && tcan_req.has_value() && tcancel_got.cancel_accepted &&
                  tcancel_got.task.cancel_requested,
              "FilesClient commit/task_get/task_cancel round trip");

        bool cancelled_called = false;
        const size_t cancels_before = mock.cancelled_ids.size();
        {
            auto doomed = files->List("", 8, [&](const FilesReplyData&) { cancelled_called = true; });
            Check(doomed.has_value() && doomed->Pending(), "FilesClient RAII request starts pending");
        }
        mock.PumpAll();
        Check(!cancelled_called && mock.cancelled_ids.size() == cancels_before + 1,
              "FilesClient::Request cancels on destruction");
    }

    // 2. ResourcesClient: stat, settings_get/set/delete, conflict, audit_list, RAII cancel.
    {
        auto res = ResourcesClient::TryQuery(host);
        Check(res.has_value() && res->Available(), "ResourcesClient attaches");
        ResourcesReplyData stat_got, get_got, set_got, del_got, audit_got;
        auto r1 = res->Stat("ent-1", [&](const ResourcesReplyData& r) { stat_got = r; });
        auto r2 = res->SettingsGet([&](const ResourcesReplyData& r) { get_got = r; });
        auto r3 = res->AuditList(16, [&](const ResourcesReplyData& r) { audit_got = r; });
        mock.PumpAll();
        Check(r1.has_value() && stat_got.file_stat.name == "ent-1" && stat_got.file_stat.IsDirectory() &&
                  r2.has_value() && get_got.settings.version == 3 && get_got.settings.values.size() == 1 &&
                  r3.has_value() && audit_got.audit.size() == 1 && audit_got.audit[0].operation == "settings_set",
              "ResourcesClient stat/settings_get/audit_list round trip");

        auto r4 = res->SettingsSet("accent", "blue", 3, [&](const ResourcesReplyData& r) { set_got = r; });
        mock.PumpAll();
        Check(r4.has_value() && set_got.status == PULSE_OK && set_got.settings.version == 4,
              "ResourcesClient::SettingsSet increments version");
        auto r5 = res->SettingsDelete("accent", 4, [&](const ResourcesReplyData& r) { del_got = r; });
        mock.PumpAll();
        Check(r5.has_value() && del_got.status == PULSE_OK && del_got.settings.version == 5 &&
                  del_got.settings.values.size() == 1,
              "ResourcesClient::SettingsDelete removes key");
    }

    // 3. DirectoriesClient: open, refresh, list, open_entry, watch, RAII Handle/Watch/Request.
    {
        auto dirs = DirectoriesClient::TryQuery(host);
        Check(dirs.has_value() && dirs->Available(), "DirectoriesClient attaches");
        DirectoryReplyData open_got, ref_got, list_got, entry_got;
        auto r_open = dirs->Open("D:\\dir", [&](const DirectoryReplyData& r) { open_got = r; });
        mock.PumpAll();
        Check(r_open.has_value() && open_got.directory_id != 0 && open_got.snapshot_id == 11 && open_got.Exhausted(),
              "DirectoriesClient::Open delivers directory_id and snapshot");

        {
            auto handle = dirs->Adopt(open_got.directory_id);
            Check(handle.Active() && handle.Id() == open_got.directory_id, "DirectoriesClient::Adopt owns handle");
            auto r_ref = dirs->Refresh(handle.Id(), [&](const DirectoryReplyData& r) { ref_got = r; });
            auto r_list = dirs->List(handle.Id(), 12, 0, 16, [&](const DirectoryReplyData& r) { list_got = r; });
            auto r_ent = dirs->OpenEntry(handle.Id(), 12, 99, [&](const DirectoryReplyData& r) { entry_got = r; });
            mock.PumpAll();
            Check(r_ref.has_value() && ref_got.snapshot_id == 12 &&
                      r_list.has_value() && list_got.rows.size() == 1 && list_got.rows[0].IsFolder() &&
                      r_ent.has_value() && entry_got.operation == PULSE_DIRECTORY_OPEN_ENTRY,
                  "DirectoriesClient refresh/list/open_entry round trip");

            DirectoryChangeData changed;
            {
                auto watch = dirs->WatchDirectory(handle.Id(), [&](const DirectoryChangeData& c) { changed = c; });
                Check(watch.has_value() && watch->Active() && mock.dir_watches.size() == 1, "DirectoriesClient::WatchDirectory subscribes");
                PulseDirectoryChange raw{sizeof(raw), PULSE_DIRECTORY_INVALIDATED, watch->Id(), handle.Id(), 9, PULSE_OK, 1, View("")};
                mock.dir_watches[0].fn(mock.dir_watches[0].user, &raw);
                Check(changed.kind == PULSE_DIRECTORY_INVALIDATED && changed.sequence == 9 && changed.overflow,
                      "DirectoriesClient::Watch delivers change");
            }
            Check(mock.dir_watches.empty() && mock.unwatched_dirs.size() == 1, "DirectoriesClient::Watch unwatches on destruction");
        }
        Check(mock.open_dirs.empty() && mock.closed_dirs.size() == 1, "DirectoriesClient::Handle closes on destruction");
    }

    // 4. FileOpsClient: V4 negotiation, V2/V3/V4 calls, two-step GetItem, RAII Operation, V2 downgrade.
    {
        auto fops = FileOpsClient::TryQuery(host);
        Check(fops.has_value() && fops->Version() == 4 && fops->SupportsV2() && fops->SupportsV3() && fops->SupportsV4(),
              "FileOpsClient negotiates V4");

        FileOpsClient::Operation op;
        Check(fops->SubmitDirectoryTree(1, 2, 3, 4, op) == PULSE_OK && op.Active(), "FileOpsClient::SubmitDirectoryTree returns Operation");
        PulseFileOperation snap{};
        Check(op.Get(snap) == PULSE_OK && !snap.terminal && snap.percent == 50, "FileOpsClient::Operation::Get reads running state");
        mock.fileops[op.Id()].terminal = true;
        Check(op.Get(snap) == PULSE_OK && snap.terminal && op.Terminal(), "FileOpsClient::Operation tracks terminal state");

        FileOperationItemData item;
        Check(op.GetItem(1, item) == PULSE_OK && item.path == "nested\\file.txt" && item.transferred_bytes == 128 &&
                  item.state == PULSE_FILEOPS_ITEM_COMPLETED,
              "FileOpsClient::GetItem resolves path via two-step sizing");

        PulseFileOperationRequestId running_id = 0;
        {
            FileOpsClient::Operation auto_cancel;
            Check(fops->SubmitToDirectory(PULSE_FILEOPS_COPY_SELECTION_TO_DIRECTORY, 4, auto_cancel) == PULSE_OK,
                  "FileOpsClient::SubmitToDirectory V2 works");
            running_id = auto_cancel.Id();
        }
        Check(mock.fileops[running_id].cancelled, "FileOpsClient::Operation cancels non-terminal request on destruction");

        PulseFileOperationRequestId entries_id = 0;
        Check(fops->SubmitEntries(PULSE_FILEOPS_COPY_ENTRIES_TO_DIRECTORY, 1, 2, {10, 20}, 4, entries_id) == PULSE_OK && entries_id != 0,
              "FileOpsClient::SubmitEntries V3 works");

        mock.max_fileops_version = PULSE_FILEOPS_VERSION_2;
        auto fops_v2 = FileOpsClient::TryQuery(host);
        Check(fops_v2.has_value() && fops_v2->Version() == 2 && fops_v2->SupportsV2() && !fops_v2->SupportsV3() && !fops_v2->SupportsV4(),
              "FileOpsClient gracefully degrades to V2");
        Check(fops_v2->SubmitEntries(PULSE_FILEOPS_COPY_ENTRIES_TO_DIRECTORY, 1, 2, {10}, 4, entries_id) == PULSE_ERROR_UNAVAILABLE,
              "FileOpsClient V2 reports UNAVAILABLE for V3+ operations");
        mock.max_fileops_version = PULSE_FILEOPS_VERSION_4;
    }

    // 5. UiMountClient: Set/Get/Subscribe + RAII unsubscribe.
    {
        auto mount = UiMountClient::TryQuery(host);
        Check(mount.has_value() && mount->Available(), "UiMountClient attaches");
        Check(mount->Set(42, PULSE_UI_MOUNT_SIDEBAR) == PULSE_OK, "UiMountClient::Set works");
        PulseUiMountInfo info{};
        Check(mount->Get(42, info) == PULSE_OK && info.placement == PULSE_UI_MOUNT_SIDEBAR && info.width_dip == 480,
              "UiMountClient::Get fills size and reads placement");
        uint64_t got_panel = 0;
        uint32_t got_placement = 0;
        {
            auto sub = mount->Subscribe(42, [&](uint64_t p, const PulseUiMountInfo& i) { got_panel = p; got_placement = i.placement; });
            Check(sub.has_value() && sub->Active() && mock.mount_subs.size() == 1, "UiMountClient::Subscribe works");
            mock.mount_subs[0].fn(mock.mount_subs[0].user, 42, &info);
            Check(got_panel == 42 && got_placement == PULSE_UI_MOUNT_SIDEBAR, "UiMountClient::Subscription delivers changes");
        }
        Check(mock.mount_subs.empty() && mock.unsub_mounts.size() == 1, "UiMountClient::Subscription unsubscribes on destruction");
    }

    // 6. StagingClient: ChooseDestination, CreateStage, Stage Commit/Get/Cancel/Release/RAII.
    {
        auto staging = StagingClient::TryQuery(host);
        Check(staging.has_value() && staging->Available(), "StagingClient attaches");
        std::string chosen;
        Check(staging->ChooseDestination("D:\\init", chosen) == PULSE_OK && chosen == "D:\\init",
              "StagingClient::ChooseDestination returns chosen path");
        mock.choose_accept = false;
        Check(staging->ChooseDestination("D:\\init", chosen) == PULSE_ERROR_STATE && chosen.empty(),
              "StagingClient::ChooseDestination reports user cancellation");
        mock.choose_accept = true;

        PulseStageId created_id = 0;
        {
            StagingClient::Stage owned_stage;
            const PulseStatus st = staging->CreateStage("D:\\dest", [&](PulseStatus s, StagingClient::Stage stage) {
                if (s == PULSE_OK) owned_stage = std::move(stage);
            });
            Check(st == PULSE_OK && owned_stage.Active() && owned_stage.Path() == "D:\\dest\\.pulse-stage",
                  "StagingClient::CreateStage hands RAII Stage to callback");
            created_id = owned_stage.Id();
            StageSnapshotData snap;
            Check(owned_stage.Commit() == PULSE_OK && owned_stage.Get(snap) == PULSE_OK &&
                      snap.state == PULSE_STAGE_RUNNING && snap.percent == 75,
                  "StagingClient::Stage Commit/Get work");
            Check(owned_stage.Release() == PULSE_ERROR_STATE && owned_stage.Active(),
                  "StagingClient::Stage retains id when Release fails on running stage");
            Check(owned_stage.Cancel() == PULSE_OK && owned_stage.Get(snap) == PULSE_OK && snap.Terminal(),
                  "StagingClient::Stage Cancel transitions to terminal");
        }
        Check(std::find(mock.released_stages.begin(), mock.released_stages.end(), created_id) != mock.released_stages.end(),
              "StagingClient::Stage releases terminal stage on destruction");
    }

    // 7. UiEventsClient, UiDataClient, UiModelClient.
    {
        auto events = UiEventsClient::TryQuery(host);
        Check(events.has_value() && events->Available(), "UiEventsClient attaches");
        std::string ev_key, ev_val;
        {
            auto sub = events->SubscribeState(9, "", PULSE_UI_STATE_ALL, [&](uint64_t, const UiStateBatchData& b) {
                if (!b.changes.empty()) { ev_key = b.changes[0].key; ev_val = b.changes[0].value; }
            });
            Check(sub.has_value() && sub->Active() && mock.ui_event_subs.size() == 1, "UiEventsClient::SubscribeState works");
            const PulseUiStateChange ch{View("k"), View("v"), 1, PULSE_UI_STATE_USER, 0};
            const PulseUiStateBatch batch{1, &ch, 1, 0};
            mock.ui_event_subs[0].fn(mock.ui_event_subs[0].user, 9, &batch);
            Check(ev_key == "k" && ev_val == "v", "UiEventsClient delivers owned state batch");
        }
        Check(mock.ui_event_subs.empty() && mock.unsub_ui_events.size() == 1, "UiEventsClient::Subscription unsubscribes on destruction");

        auto data = UiDataClient::TryQuery(host);
        Check(data.has_value() && data->Available(), "UiDataClient attaches");
        std::string req_node;
        uint64_t cancelled_req = 0;
        {
            auto prov = data->RegisterProvider(
                [&](const UiDataRequestData& r) { req_node = r.node; },
                [&](uint64_t req_id) { cancelled_req = req_id; });
            Check(prov.has_value() && prov->Active() && mock.data_providers.size() == 1, "UiDataClient::RegisterProvider works");
            UiDataBindingSpec spec;
            spec.page_size = 32;
            spec.filter_state = "filter";
            Check(data->Bind(9, "table", prov->Id(), spec) == PULSE_OK &&
                      data->Request(9, "table", PULSE_UI_DATA_REFRESH) == PULSE_OK &&
                      data->Publish(1, PulseUiDataPage{}) == PULSE_OK &&
                      data->Unbind(9, "table") == PULSE_OK,
                  "UiDataClient Bind/Request/Publish/Unbind work");
            const PulseUiDataRequest raw_req{sizeof(raw_req), 32, 55, prov->Id(), 9, View("table"), View(""), View(""), View("")};
            mock.data_providers[0].req(mock.data_providers[0].user, &raw_req);
            mock.data_providers[0].cancel(mock.data_providers[0].user, 55);
            Check(req_node == "table" && cancelled_req == 55, "UiDataClient callbacks deliver request and cancel");
        }
        Check(mock.data_providers.empty() && mock.unregistered_providers.size() == 1, "UiDataClient::Provider unregisters on destruction");

        auto model = UiModelClient::TryQuery(host);
        Check(model.has_value() && model->Available(), "UiModelClient attaches");
        {
            Panel panel;
            ModelTree tree(ModelNode(PULSE_UI_MODEL_STACK, "root"));
            Check(model->CreatePanel("Test", tree, panel) == PULSE_OK && panel.Id() != 0, "UiModelClient::CreatePanel creates Panel");
        }
        Check(mock.closed_panels.size() == 1, "Panel created via UiModelClient closes on destruction");
    }

    // 8. L1 additions: ActionsClient, DiagnosticsClient V2 Log, UiMountClient V2, PreviewClient V2.
    {
        auto actions = ActionsClient::TryQuery(host);
        Check(actions.has_value() && actions->Available(), "ActionsClient attaches");
        PulseTabState ts{};
        PulsePaneState ps{};
        Check(actions->TabNew() == PULSE_OK && actions->TabQueryState(ts) == PULSE_OK && ts.count == 2 &&
                  actions->SetLayout(PULSE_ACTION_LAYOUT_TWO_VERTICAL) == PULSE_OK &&
                  actions->PaneFocus(1) == PULSE_OK && actions->PaneQueryState(ps) == PULSE_OK &&
                  ps.layout_preset == PULSE_ACTION_LAYOUT_TWO_VERTICAL && ps.count == 2 && ps.focused_index == 1 &&
                  actions->ViewSetMode(PULSE_ACTION_VIEW_TILES) == PULSE_OK &&
                  actions->ViewSetSort(PULSE_ACTION_SORT_SIZE, true) == PULSE_OK &&
                  actions->SelectionSelectAll() == PULSE_OK && actions->SelectionInvert() == PULSE_OK &&
                  actions->SelectionClear() == PULSE_OK && mock.action_select_calls == 3 &&
                  mock.action_view_mode == PULSE_ACTION_VIEW_TILES &&
                  mock.action_sort_col == PULSE_ACTION_SORT_SIZE && mock.action_sort_desc == 1u,
              "ActionsClient wraps navigation/tab/pane/view/selection operations");

        auto diag = DiagnosticsClient::TryQuery(host);
        Check(diag.has_value() && diag->SupportsLog() &&
                  diag->LogInfo("sdk.test", "hello log") == PULSE_OK &&
                  mock.diag_logs.size() == 1 && std::get<1>(mock.diag_logs[0]) == "sdk.test",
              "DiagnosticsClient negotiates V2 and exposes Log");

        auto mount = UiMountClient::TryQuery(host);
        uint32_t mask = 0;
        Check(mount.has_value() && mount->SupportsV2() && mount->SupportedPlacements(mask) == PULSE_OK &&
                  (mask & (1u << PULSE_UI_MOUNT_BOTTOM)) != 0 &&
                  mount->Set(42, PULSE_UI_MOUNT_BOTTOM) == PULSE_OK &&
                  mock.panel_mounts[42] == PULSE_UI_MOUNT_BOTTOM,
              "UiMountClient negotiates V2 and exposes SupportedPlacements/BOTTOM");

        auto prev = PreviewClient::TryQuery(host);
        Check(prev.has_value() && prev->SupportsV2(), "PreviewClient negotiates V2");
        std::string fired_cmd;
        PreviewClient::Provider prov;
        Check(prev->RegisterInteractive(
                  ".demo",
                  [](const PreviewContext& req) { return req.PublishMarkdown("# Demo"); },
                  [&](uint64_t sid, std::string_view, std::string_view cmd) {
                      fired_cmd = std::string(cmd);
                      (void)prev->SetState(sid, "k", "v");
                  },
                  0, prov) == PULSE_OK &&
                  mock.preview_ext == ".demo" && mock.preview_on_cmd != nullptr,
              "PreviewClient::RegisterInteractive registers V2 interactive provider");
        mock.preview_on_cmd(mock.preview_user, 99, View("C:\\a.demo"), View("refresh"));
        ModelTree mtree(ModelNode(PULSE_UI_MODEL_STACK, "root"));
        Check(fired_cmd == "refresh" && mock.preview_last_state_key == "k" && mock.preview_last_state_val == "v" &&
                  prev->UpdateModel(99, mtree) == PULSE_OK && mock.preview_update_model_calls == 1,
              "PreviewClient V2 dispatches on_command, SetState, and UpdateModel");
    }

    // 9. L2 additions: DecoratorsClient, SidebarClient, AiToolsClient, CommandsClient V3.
    {
        auto dec = DecoratorsClient::TryQuery(host);
        Check(dec.has_value() && dec->Available(), "DecoratorsClient attaches");
        bool got_item_dec = false;
        bool got_details_sec = false;
        {
            DecoratorSpec spec{"git.rows", "Git Rows", ".cpp"};
            auto reg_item = dec->RegisterItemDecorator(spec, [](const DecoratorItem& item) -> std::optional<ItemDecoration> {
                if (item.path.empty()) return std::nullopt;
                ItemDecoration d;
                d.flags = PULSE_DECORATOR_ROW_TINT | PULSE_DECORATOR_NAME_COLOR;
                d.row_tone = PULSE_DECORATOR_TONE_ACCENT;
                d.name_tone = PULSE_DECORATOR_TONE_SUCCESS;
                d.pills.push_back({"MOD", PULSE_DECORATOR_TONE_WARNING, 0});
                d.badges.push_back({"sparkle", PULSE_DECORATOR_TONE_ACCENT, PULSE_DECORATOR_CORNER_TOP_RIGHT});
                return d;
            });
            DecoratorSpec dspec{"git.card", "Git Info", ""};
            auto reg_det = dec->RegisterDetailsProvider(dspec, [](const DecoratorItem&) -> std::optional<DetailsSection> {
                DetailsSection s;
                s.title = "Git";
                s.rows.push_back({"SHA", "abc1234", PULSE_DECORATOR_TONE_DEFAULT, true});
                return s;
            });
            Check(reg_item.has_value() && reg_item->Active() && reg_det.has_value() && reg_det->Active() &&
                      reg_item->Invalidate("C:\\a.cpp") == PULSE_OK && mock.dec_invalidated.size() == 1,
                  "DecoratorsClient registers item/details providers and invalidates");
            PulseDecoratorItem raw_item{sizeof(raw_item), 0, View("C:\\a.cpp"), 12, 100};
            PulseItemDecorationBatch batch{};
            batch.size = sizeof(batch);
            batch.count = 1;
            batch.items = &raw_item;
            batch.context = &got_item_dec;
            batch.set_decoration = [](void* c, uint32_t, const PulseItemDecoration* v) -> PulseStatus {
                if (v && v->pill_count == 1 && v->badge_count == 1) *static_cast<bool*>(c) = true;
                return PULSE_OK;
            };
            Check(mock.dec_item_fn(mock.dec_item_user, &batch) == PULSE_OK && got_item_dec,
                  "DecoratorsClient item trampoline bridges pills and badges");
            PulseDetailsRequest dreq{};
            dreq.size = sizeof(dreq);
            dreq.item = &raw_item;
            dreq.context = &got_details_sec;
            dreq.set_section = [](void* c, const PulseDetailsSection* s) -> PulseStatus {
                if (s && s->row_count == 1 && s->rows[0].monospace == 1u) *static_cast<bool*>(c) = true;
                return PULSE_OK;
            };
            Check(mock.dec_details_fn(mock.dec_details_user, &dreq) == PULSE_OK && got_details_sec,
                  "DecoratorsClient details trampoline bridges monospace rows");
        }
        Check(mock.dec_handles.empty() && mock.dec_unregistered.size() == 2,
              "DecoratorsClient::Registration unregisters on destruction");

        auto sb = SidebarClient::TryQuery(host);
        Check(sb.has_value() && sb->Available(), "SidebarClient attaches");
        std::string activated_id, toggled_id;
        bool toggled_state = false;
        {
            SidebarSectionSpec sspec{"sec1", "Workspace", "WS", "folder"};
            auto sec = sb->RegisterSection(sspec);
            Check(sec.has_value() && sec->Active() && mock.sidebar_sections.size() == 1, "SidebarClient registers section");
            SidebarItemSpec ispec;
            ispec.id = "repo-a";
            ispec.label = "Repo A";
            ispec.action_kind = PULSE_SIDEBAR_ACTION_COMMAND;
            ispec.flags = PULSE_SIDEBAR_ITEM_EXPANDABLE;
            ispec.on_activate = [&](std::string_view id) { activated_id = std::string(id); };
            ispec.on_toggle_expand = [&](std::string_view id, bool exp) { toggled_id = std::string(id); toggled_state = exp; };
            Check(sec->UpsertItem(ispec) == PULSE_OK &&
                      sec->SetItemBadge("repo-a", "3", PULSE_SIDEBAR_TONE_ACCENT) == PULSE_OK &&
                      mock.sidebar_badges["repo-a"].first == "3",
                  "SidebarClient::Section UpsertItem and SetItemBadge work");
            mock.sidebar_activate_fn(mock.sidebar_item_user, sec->Raw(), View("repo-a"));
            mock.sidebar_expand_fn(mock.sidebar_item_user, sec->Raw(), View("repo-a"), 1u);
            Check(activated_id == "repo-a" && toggled_id == "repo-a" && toggled_state,
                  "SidebarClient callbacks forward activate and expand events");
            Check(sec->RemoveItem("repo-a") == PULSE_OK && !mock.sidebar_badges.contains("repo-a"),
                  "SidebarClient::Section RemoveItem removes entry");
        }
        Check(mock.sidebar_sections.empty() && mock.sidebar_unregistered.size() == 1,
              "SidebarClient::Section unregisters on destruction");

        auto ai = AiToolsClient::TryQuery(host);
        Check(ai.has_value() && ai->Available(), "AiToolsClient attaches");
        std::string tool_out, ctx_out;
        {
            AiToolSpec tspec{"hash", "Hash", "Compute file hash", R"({"type":"object"})", PULSE_AI_RISK_READ_ONLY, 5000};
            auto treg = ai->RegisterTool(tspec, [](const AiToolInvocationView& inv) -> PulseStatus {
                return inv.SetResultJson(R"({"ok":true})");
            });
            AiContextProviderSpec cspec{"git", "Git context"};
            auto creg = ai->RegisterContextProvider(cspec, [](const AiContextRequestView& req) -> PulseStatus {
                return req.SetContext(req.Directory());
            });
            Check(treg.has_value() && treg->Active() && creg.has_value() && creg->Active(),
                  "AiToolsClient registers tool and context provider");
            PulseAiToolInvocation tinv{};
            tinv.size = sizeof(tinv);
            tinv.arguments_json = View("{}");
            tinv.context = &tool_out;
            tinv.set_result_json = [](void* c, PulseStringView j) -> PulseStatus {
                *static_cast<std::string*>(c) = Str(j);
                return PULSE_OK;
            };
            Check(mock.ai_tool_fn(mock.ai_tool_user, &tinv) == PULSE_OK && tool_out == R"({"ok":true})",
                  "AiToolsClient tool trampoline delivers result JSON");
            PulseAiContextRequest creq{};
            creq.size = sizeof(creq);
            creq.directory = View("D:\\repo");
            creq.context = &ctx_out;
            creq.set_context = [](void* c, PulseStringView t) -> PulseStatus {
                *static_cast<std::string*>(c) = Str(t);
                return PULSE_OK;
            };
            Check(mock.ai_ctx_fn(mock.ai_ctx_user, &creq) == PULSE_OK && ctx_out == "D:\\repo",
                  "AiToolsClient context trampoline delivers context text");
        }
        Check(mock.ai_tools.empty() && mock.ai_tools_unreg.size() == 1 &&
                  mock.ai_contexts.empty() && mock.ai_contexts_unreg.size() == 1,
              "AiToolsClient RAII handles unregister on destruction");

        auto cmds = CommandsClient::TryQuery(host);
        Check(cmds.has_value() && cmds->SupportsV3() && cmds->Version() == PULSE_COMMANDS_VERSION_3,
              "CommandsClient negotiates V3");
        bool menu_hook_ran = false;
        {
            auto prov = cmds->RegisterMenuProvider([&](const MenuQueryView& q) -> PulseStatus {
                menu_hook_ran = !q.Cancelled();
                return PULSE_OK;
            });
            Check(prov.has_value() && prov->Active() && mock.menu_providers.size() == 1,
                  "CommandsClient::RegisterMenuProvider works");
            PulseMenuQuery mq{};
            mq.size = sizeof(mq);
            Check(mock.menu_provider_fn(mock.menu_provider_user, &mq) == PULSE_OK && menu_hook_ran,
                  "CommandsClient menu provider trampoline runs");
        }
        Check(mock.menu_providers.empty() && mock.menu_providers_unreg.size() == 1,
              "CommandsClient::MenuProvider unregisters on destruction");

        mock.max_commands_version = PULSE_COMMANDS_VERSION_2;
        auto cmds_v2 = CommandsClient::TryQuery(host);
        Check(cmds_v2.has_value() && cmds_v2->SupportsV2() && !cmds_v2->SupportsV3() &&
                  !cmds_v2->RegisterMenuProvider([](const MenuQueryView&) { return PULSE_OK; }).has_value(),
              "CommandsClient gracefully degrades to V2 without menu provider");
        mock.max_commands_version = PULSE_COMMANDS_VERSION_3;
    }
}

class SettingsOnDemandApp final : public App {
public:
    using App::App;
    bool PreloadSettings() const noexcept override { return false; }
};

void TestDispatchLifetime() {
    struct Dispatcher {
        PulseDispatchCallback call = nullptr;
        void* user = nullptr;
        static PulseStatus PULSE_CALL Post(void* state, PulseDispatchCallback fn, void* user, uint64_t* token) {
            auto& self = *static_cast<Dispatcher*>(state);
            self.call = fn;
            self.user = user;
            *token = 1;
            return PULSE_OK;
        }
        static PulseStatus PULSE_CALL Cancel(void*, uint64_t) { return PULSE_ERROR_STATE; }
    } dispatcher;
    PulseDispatchV1 table{sizeof(table), PULSE_DISPATCH_VERSION, &dispatcher, Dispatcher::Post, Dispatcher::Cancel};
    DispatchQueue queue(table);
    auto capture = std::make_shared<int>(42);
    const std::weak_ptr<int> watch = capture;
    int delivered = 0;
    Check(queue.Post([&delivered, capture] { delivered = *capture; }) == PULSE_OK,
          "one-shot dispatch queued");
    capture.reset();
    Check(!watch.expired() && dispatcher.call, "dispatch owns closure until delivery");
    if (dispatcher.call) dispatcher.call(dispatcher.user);
    Check(delivered == 42 && watch.expired(), "release closure before next post, even with no further work");
}

void TestSettingsOnDemand() {
    ServiceMockHost mock;
    const auto host = mock.Host();
    SettingsOnDemandApp app(host);
    Check(app.StartInternal() == PULSE_OK && !mock.query_counts[PULSE_RESOURCES_INTERFACE_NAME],
          "opt-out leaves resources untouched on startup");
    auto& settings = app.Settings();
    Check(settings.Available() && !settings.Ready() && &settings == &app.Settings() &&
          mock.query_counts[PULSE_RESOURCES_INTERFACE_NAME] == 1, "settings first access attaches once");
    app.StopInternal();
    Check(!app.Settings().Available() && !app.Settings().Ready() &&
          mock.query_counts[PULSE_RESOURCES_INTERFACE_NAME] == 1, "stop releases settings and does not reattach");
    Check(app.StartInternal() == PULSE_OK && mock.query_counts[PULSE_RESOURCES_INTERFACE_NAME] == 1 &&
          app.Settings().Available() && mock.query_counts[PULSE_RESOURCES_INTERFACE_NAME] == 2,
          "new activation has an independent lazy settings cache");
    app.StopInternal();
}

class LazyProbeApp : public App {
public:
    using App::App;
    PulseStatus OnStart() override { return PULSE_OK; }
};

void TestAppLazyServices() {
    ServiceMockHost mock;
    const PulseHostV1 raw_host = mock.Host();
    PulsePluginV1 plugin{sizeof(PulsePluginV1), PULSE_ABI_VERSION_1, nullptr, nullptr, nullptr, nullptr};
    Check(detail::AppEntry<LazyProbeApp>(&raw_host, &plugin) == PULSE_OK, "LazyProbeApp entry succeeds");
    auto* app = static_cast<LazyProbeApp*>(plugin.instance);
    Check(plugin.activate(plugin.instance) == PULSE_OK, "LazyProbeApp activates cleanly");

    // Verify NONE of the lazy services were eagerly queried during StartInternal().
    Check(mock.query_counts[PULSE_VFS_INTERFACE_NAME] == 0 &&
              mock.query_counts[PULSE_ASSOCIATIONS_INTERFACE_NAME] == 0 &&
              mock.query_counts[PULSE_TRAY_INTERFACE_NAME] == 0 &&
              mock.query_counts[PULSE_SEARCH_INTERFACE_NAME] == 0 &&
              mock.query_counts[PULSE_SHELL_INTERFACE_NAME] == 0 &&
              mock.query_counts[PULSE_FILES_INTERFACE_NAME] == 0 &&
              mock.query_counts[PULSE_DIRECTORIES_INTERFACE_NAME] == 0 &&
              mock.query_counts[PULSE_FILEOPS_INTERFACE_NAME] == 0 &&
              mock.query_counts[PULSE_ACTIONS_INTERFACE] == 0 &&
              mock.query_counts[PULSE_STAGING_INTERFACE_NAME] == 0 &&
              mock.query_counts[PULSE_UI_MOUNT_INTERFACE_NAME] == 0 &&
              mock.query_counts[PULSE_UI_DATA_INTERFACE] == 0 &&
              mock.query_counts[PULSE_UI_EVENTS_INTERFACE_NAME] == 0 &&
              mock.query_counts[PULSE_UI_MODEL_INTERFACE] == 0 &&
              mock.query_counts[PULSE_DIAGNOSTICS_INTERFACE_NAME] == 0 &&
              mock.query_counts[PULSE_DECORATORS_INTERFACE] == 0 &&
              mock.query_counts[PULSE_SIDEBAR_INTERFACE] == 0 &&
              mock.query_counts[PULSE_AI_TOOLS_INTERFACE] == 0,
          "App::StartInternal does not eagerly query lazy services");

    const int res_before = mock.query_counts[PULSE_RESOURCES_INTERFACE_NAME];
    Check(res_before == 1, "existing App plugins still preload settings");

    // First access queries each service once; second access returns the cached pointer.
    Check(app->Vfs() != nullptr && app->Vfs() == app->Vfs() && mock.query_counts[PULSE_VFS_INTERFACE_NAME] == 1, "App::Vfs lazy + cached");
    Check(app->Associations() != nullptr && app->Associations() == app->Associations() && mock.query_counts[PULSE_ASSOCIATIONS_INTERFACE_NAME] == 1, "App::Associations lazy + cached");
    Check(app->Tray() != nullptr && app->Tray() == app->Tray() && mock.query_counts[PULSE_TRAY_INTERFACE_NAME] == 1, "App::Tray lazy + cached");
    Check(app->Search() != nullptr && app->Search() == app->Search() && mock.query_counts[PULSE_SEARCH_INTERFACE_NAME] == 1, "App::Search lazy + cached");
    Check(app->Shell() != nullptr && app->Shell() == app->Shell() && mock.query_counts[PULSE_SHELL_INTERFACE_NAME] == 1, "App::Shell lazy + cached");
    Check(app->Files() != nullptr && app->Files() == app->Files() && mock.query_counts[PULSE_FILES_INTERFACE_NAME] == 1, "App::Files lazy + cached");
    Check(app->Directories() != nullptr && app->Directories() == app->Directories() && mock.query_counts[PULSE_DIRECTORIES_INTERFACE_NAME] == 1, "App::Directories lazy + cached");
    Check(app->FileOps() != nullptr && app->FileOps()->Version() == 4 && app->FileOps() == app->FileOps() && mock.query_counts[PULSE_FILEOPS_INTERFACE_NAME] == 1, "App::FileOps lazy + cached");
    Check(app->Actions() != nullptr && app->Actions() == app->Actions() && mock.query_counts[PULSE_ACTIONS_INTERFACE] == 1, "App::Actions lazy + cached");
    Check(app->Staging() != nullptr && app->Staging() == app->Staging() && mock.query_counts[PULSE_STAGING_INTERFACE_NAME] == 1, "App::Staging lazy + cached");
    Check(app->UiMount() != nullptr && app->UiMount() == app->UiMount() && mock.query_counts[PULSE_UI_MOUNT_INTERFACE_NAME] == 1, "App::UiMount lazy + cached");
    Check(app->UiData() != nullptr && app->UiData() == app->UiData() && mock.query_counts[PULSE_UI_DATA_INTERFACE] == 1, "App::UiData lazy + cached");
    Check(app->UiEvents() != nullptr && app->UiEvents() == app->UiEvents() && mock.query_counts[PULSE_UI_EVENTS_INTERFACE_NAME] == 1, "App::UiEvents lazy + cached");
    Check(app->UiModel() != nullptr && app->UiModel() == app->UiModel() && mock.query_counts[PULSE_UI_MODEL_INTERFACE] == 1, "App::UiModel lazy + cached");
    Check(app->Diagnostics() != nullptr && app->Diagnostics() == app->Diagnostics() && mock.query_counts[PULSE_DIAGNOSTICS_INTERFACE_NAME] == 1, "App::Diagnostics lazy + cached");
    Check(app->Resources() != nullptr && app->Resources() == app->Resources() && mock.query_counts[PULSE_RESOURCES_INTERFACE_NAME] == res_before + 1, "App::Resources lazy + cached");
    Check(app->Decorators() != nullptr && app->Decorators() == app->Decorators() && mock.query_counts[PULSE_DECORATORS_INTERFACE] == 1, "App::Decorators lazy + cached");
    Check(app->Sidebar() != nullptr && app->Sidebar() == app->Sidebar() && mock.query_counts[PULSE_SIDEBAR_INTERFACE] == 1, "App::Sidebar lazy + cached");
    Check(app->AiTools() != nullptr && app->AiTools() == app->AiTools() && mock.query_counts[PULSE_AI_TOOLS_INTERFACE] == 1, "App::AiTools lazy + cached");
    Check(app->Commands() != nullptr && app->Commands()->SupportsV3() &&
              app->SetMenuProvider([](const MenuQueryView&) { return PULSE_OK; }) == PULSE_OK &&
              mock.menu_providers.size() == 1,
          "App::Commands negotiates V3 and SetMenuProvider registers hook");

    // Deactivate resets cached lazy services; unavailable host caches nullptr cleanly.
    plugin.deactivate(plugin.instance);
    mock.offer = false;
    Check(app->Vfs() == nullptr && app->Files() == nullptr && app->FileOps() == nullptr && app->Actions() == nullptr &&
              app->Staging() == nullptr && app->UiMount() == nullptr && app->Resources() == nullptr &&
              app->Decorators() == nullptr && app->Sidebar() == nullptr && app->AiTools() == nullptr &&
              app->Commands() == nullptr && mock.menu_providers.empty(),
          "Lazy services reset on deactivate and gracefully return nullptr when unavailable");
    plugin.destroy(plugin.instance);
}
}  // namespace

int main() {
    TestHelpers();
    TestGeneratedStrings();
    TestEntryChecks();
    TestLifecycle();
    TestFailureCleanup(Mode::Throw, PULSE_ERROR_INITIALIZATION, "OnStart throws");
    TestFailureCleanup(Mode::Fail, PULSE_ERROR_LOAD, "OnStart fails");
    TestNoInterfaces();
    TestNewClients();
    TestDispatchLifetime();
    TestSettingsOnDemand();
    TestAppLazyServices();
    std::printf("%d PASS, %d FAIL\n", passes, failures);
    return failures ? 1 : 0;
}
