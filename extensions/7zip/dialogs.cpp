#include "dialogs.h"
#include "compression_presets.h"
#include "text.h"
#include <pulse/client.hpp>
#include <windows.h>
#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <future>
#include <optional>
#include <vector>

using pulse::sdk::ModelNode;
using pulse::sdk::ModelTree;
using pulse::sdk::View;
using N = PulseUiModelNode;
using T = text::Id;
namespace presets = pulse::seven_zip::presets;

namespace {
std::string Utf8(const std::wstring& value) {
    if (value.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), out.data(), n, nullptr, nullptr);
    return out;
}
std::wstring Wide(const std::string& value) {
    if (value.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), out.data(), n);
    return out;
}
std::string Copy(PulseStringView value) { return value.data && value.length ? std::string(value.data, value.length) : std::string{}; }

constexpr const char* kFormats[] = {"7z", "zip", "tar", "tar.gz", "tar.xz", "tar.bz2"};
constexpr engine::Format kFormatValues[] = {engine::Format::SevenZip, engine::Format::Zip, engine::Format::Tar,
                                            engine::Format::TarGz, engine::Format::TarXz, engine::Format::TarBz2};
constexpr unsigned kLevels[] = {0, 1, 3, 5, 7, 9};
constexpr uint64_t kVolumes[] = {0, 100ull << 20, 700ull << 20, 4092ull << 20, 4700ull * 1000 * 1000};
std::optional<uint64_t> CustomVolume(std::string_view value, bool gib) {
    uint64_t amount = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), amount);
    const auto unit = gib ? 1ull << 30 : 1ull << 20;
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || !amount || amount > INT64_MAX / unit)
        return {};
    return amount * unit;
}
int Index(const std::string& value, int count, int fallback) {
    if (value.size() != 1 || value[0] < '0' || value[0] >= '0' + count) return fallback;
    return value[0] - '0';
}
std::wstring StripExtension(const std::wstring& name) {
    for (const auto* ext : {L".tar.gz", L".tar.xz", L".tar.bz2", L".7z", L".zip", L".tar"}) {
        const size_t length = wcslen(ext);
        if (name.size() > length && _wcsicmp(name.c_str() + name.size() - length, ext) == 0) return name.substr(0, name.size() - length);
    }
    return name;
}
} // namespace

Dialogs::Request::~Request() {
    for (auto& [key, value] : states)
        if ((key == "password" || key == "confirm") && !value.empty())
            SecureZeroMemory(value.data(), value.size());
}

void Dialogs::Enqueue(std::shared_ptr<Request> request) {
    request->owner = this;
    queue_.push_back(std::move(request));
    if (!current_) Next();
}

void Dialogs::Next() {
    while (!current_ && !queue_.empty()) {
        auto request = queue_.front();
        queue_.pop_front();
        if (request->active && !request->active()) continue;
        std::vector<PulseDialogButton> buttons;
        for (const auto& button : request->buttons)
            buttons.push_back({sizeof(PulseDialogButton), button.kind, View(button.id), View(button.text)});
        PulseDialogRequest spec{};
        spec.size = sizeof(spec);
        spec.width = request->width;
        spec.height = request->height;
        spec.default_button = request->default_button;
        spec.cancel_button = request->cancel_button;
        spec.button_count = static_cast<uint32_t>(buttons.size());
        spec.title = View(request->title);
        spec.message = View(request->message);
        spec.heading = View(request->heading);
        spec.icon = request->icon;
        spec.subject_kind = request->subject_kind;
        spec.subject = View(request->subject);
        spec.subject_detail = View(request->subject_detail);
        spec.buttons = buttons.data();
        spec.model = request->tree ? &request->tree->Build() : nullptr;
        current_ = request;
        if (api_.show(api_.context, &spec, request->on_change ? Changed : nullptr, Closed, request.get(), &request->dialog_id) != PULSE_OK) {
            current_.reset();
            if (request->on_closed) request->on_closed(false, {}, request->states);
        } else if (request->shown && current_ == request) {
            request->shown(request->dialog_id);
        }
    }
}

void PULSE_CALL Dialogs::Changed(void* user, uint64_t dialog, const PulseUiState* changes, uint32_t count) {
    auto& request = *static_cast<Request*>(user);
    try {
        States batch;
        for (uint32_t i = 0; i < count; ++i) {
            batch[Copy(changes[i].key)] = Copy(changes[i].value);
            request.states[Copy(changes[i].key)] = Copy(changes[i].value);
        }
        if (request.on_change) request.on_change(*request.owner, dialog, batch, request.states);
    } catch (...) {}
}

void PULSE_CALL Dialogs::Closed(void* user, uint64_t, PulseStatus status, PulseStringView button,
                                const PulseUiState* states, uint32_t count) {
    auto* request = static_cast<Request*>(user);
    auto* owner = request->owner;
    auto keep = owner->current_;  // the request stays alive through its callback
    owner->current_.reset();
    try {
        for (uint32_t i = 0; i < count; ++i) request->states[Copy(states[i].key)] = Copy(states[i].value);
        if (request->on_closed) request->on_closed(status == PULSE_OK, Copy(button), request->states);
    } catch (...) {}
    owner->Next();
}

namespace {
ModelNode Caption(const char* id, const std::string& value) {
    return ModelNode(PULSE_UI_MODEL_TEXT, id).String(&N::text, value).String(&N::role, "caption");
}
ModelNode Section(const char* id, const std::string& value) {
    return ModelNode(PULSE_UI_MODEL_TEXT, id).String(&N::text, value).String(&N::role, "section");
}
// A settings-style row: title and description on the left, the control on the right.
ModelNode Row(const std::string& id, const std::string& title, const std::string& description, ModelNode control,
              const char* description_binding = nullptr) {
    auto detail = ModelNode(PULSE_UI_MODEL_TEXT, (id + "-desc").c_str()).String(&N::text, description).String(&N::role, "caption");
    if (description_binding) detail.String(&N::binding, description_binding);
    return ModelNode(PULSE_UI_MODEL_STACK, (id + "-row").c_str()).String(&N::orientation, "horizontal").String(&N::alignment, "center")
        .Int(&N::gap, 12).Children({
            ModelNode(PULSE_UI_MODEL_STACK, (id + "-text").c_str()).Int(&N::gap, 0).Int(&N::flex, 1).Children({
                ModelNode(PULSE_UI_MODEL_TEXT, (id + "-title").c_str()).String(&N::text, title), std::move(detail)}),
            std::move(control)});
}
ModelNode Card(const char* id, std::vector<ModelNode> children) {
    return ModelNode(PULSE_UI_MODEL_GROUP, id).Bool(&N::bordered, true).Int(&N::gap, 10).Children(std::move(children));
}
// The row's title names the switch; a label here would not fit its 48 DIP column.
ModelNode Switch(const char* id, const char* state, const std::string&) {
    return ModelNode(PULSE_UI_MODEL_SWITCH, id).String(&N::state, state).Int(&N::min_width, 48).Int(&N::max_width, 48);
}
std::string Bool(bool value) { return value ? "true" : "false"; }
std::string Lower(std::string value) {
    for (auto& c : value) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return value;
}
std::string Trim(const std::string& value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    return value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
}
std::string Grouped(uint64_t value) {
    auto digits = std::to_string(value);
    for (int at = static_cast<int>(digits.size()) - 3; at > 0; at -= 3) digits.insert(static_cast<size_t>(at), ",");
    return digits;
}
constexpr T kFormatNotes[] = {T::Fmt7z, T::FmtZip, T::FmtTar, T::FmtTarGz, T::FmtTarXz, T::FmtTarBz2};
constexpr T kLevelNames[] = {T::Level0, T::Level1, T::Level3, T::Level5, T::Level7, T::Level9};
} // namespace

static std::string SizeText(uint64_t bytes) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes); int unit = 0;
    while (value >= 1024.0 && unit < 4) { value /= 1024.0; ++unit; }
    char buffer[32];
    snprintf(buffer, sizeof(buffer), unit == 0 ? "%.0f %s" : value < 10 ? "%.2f %s" : value < 100 ? "%.1f %s" : "%.0f %s", value, units[unit]);
    return buffer;
}
static uint64_t FileBytes(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return 0;
    return (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}
static std::string FormatTag(const std::wstring& archive) {
    auto ext = std::filesystem::path(archive).extension().wstring();
    std::string upper;
    if (!ext.empty())
        for (const auto c : ext.substr(1)) upper += static_cast<char>(c < 128 ? toupper(static_cast<int>(c)) : '?');
    return upper;
}
// "1.24 GB · 7Z" for the subject card.
static std::string ArchiveFacts(const std::wstring& archive) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    std::string facts;
    if (GetFileAttributesExW(archive.c_str(), GetFileExInfoStandard, &data)) facts = SizeText(FileBytes(archive));
    const auto tag = FormatTag(archive);
    if (!tag.empty()) facts += (facts.empty() ? "" : " \xC2\xB7 ") + tag;
    return facts;
}

void Dialogs::ShowTestResult(const std::wstring& archive, uint64_t files, uint64_t bytes, uint64_t seconds, bool can_extract,
                             std::function<void(bool)> done) {
    auto request = std::make_shared<Request>();
    const auto name = Utf8(std::filesystem::path(archive).filename().wstring());
    request->title = text::Get(T::DialogCaption);
    request->heading = text::Format(T::TaskTest, name);
    request->icon = PULSE_DIALOG_ICON_ARCHIVE;
    if (can_extract) request->buttons.push_back({"extract", text::Get(T::CmdSmart), PULSE_DIALOG_BUTTON_STANDARD});
    request->buttons.push_back({"done", text::Get(T::Done), PULSE_DIALOG_BUTTON_PRIMARY});
    request->default_button = can_extract ? 1 : 0;
    request->cancel_button = can_extract ? 1 : 0;
    request->width = 480;
    request->height = 320;
    const auto packed = FileBytes(archive);
    const std::string ratio = bytes && packed
        ? text::Format(T::StatRatioValue, {}, std::to_string(std::max<uint64_t>(1, (packed * 100 + bytes / 2) / bytes))) : "\xE2\x80\x94";
    const std::pair<T, std::string> stats[] = {
        {T::StatFiles, text::Format(T::StatCount, {}, Grouped(files))}, {T::StatUnpacked, SizeText(bytes)},
        {T::StatRatio, ratio}, {T::StatFormat, FormatTag(archive)},
        {T::StatTime, text::Format(T::StatSeconds, {}, std::to_string(std::max<uint64_t>(1, seconds)))}};
    std::vector<ModelNode> cells;
    for (size_t i = 0; i < std::size(stats); ++i) {
        const auto id = "stat" + std::to_string(i);
        cells.push_back(ModelNode(PULSE_UI_MODEL_STACK, (id + "-cell").c_str()).Int(&N::gap, 2).Children({
            Caption((id + "-label").c_str(), text::Get(stats[i].first)),
            ModelNode(PULSE_UI_MODEL_TEXT, (id + "-value").c_str()).String(&N::text, stats[i].second)}));
    }
    std::vector<ModelNode> children;
    children.push_back(ModelNode(PULSE_UI_MODEL_INFO_BAR, "test-ok").String(&N::kind, "success")
        .String(&N::text, text::Get(T::TestOk)).String(&N::message, text::Format(T::TestOkDetail, {}, Grouped(files))));
    children.push_back(Card("stats", {ModelNode(PULSE_UI_MODEL_GRID, "stats-grid").Int(&N::columns, 3).Int(&N::gap, 12)
        .Children(std::move(cells))}));
    request->tree.emplace(ModelNode(PULSE_UI_MODEL_STACK, "test-root").Int(&N::gap, 12).Children(std::move(children)));
    request->on_closed = [done = std::move(done)](bool ok, const std::string& button, const States&) { done(ok && button == "extract"); };
    Enqueue(std::move(request));
}

namespace {
bool AliasTaken(const pulse::seven_zip::PasswordList& list, const std::wstring& name) {
    return std::any_of(list.names.begin(), list.names.end(), [&](const auto& other) {
        return CompareStringOrdinal(name.c_str(), -1, Wide(other).c_str(), -1, TRUE) == CSTR_EQUAL;
    });
}

std::string SuggestAlias(const std::wstring& archive, const pulse::seven_zip::PasswordList& list) {
    auto stem = std::filesystem::path(archive).stem().wstring();
    for (size_t i = 1;; ++i) {
        auto suffix = i == 1 ? std::wstring{} : L" (" + std::to_wstring(i) + L")";
        size_t limit = 32 - suffix.size();
        if (stem.size() > limit && IS_HIGH_SURROGATE(stem[limit - 1])) --limit;
        auto name = Trim(Utf8(stem.substr(0, limit))) + Utf8(suffix);
        if (!AliasTaken(list, Wide(name))) return name;
    }
}
} // namespace

void Dialogs::AskPassword(const std::wstring& archive, bool retry, bool remembering,
                          std::function<void(bool, std::wstring, bool)> done, PendingSave pending) {
    vault_->Submit(std::make_shared<pulse::seven_zip::PasswordAction>(),
        [this, archive, retry, remembering, done = std::move(done), pending](const auto& result) {
            PasswordForm(archive, retry, remembering, done, result->snapshot, {}, {}, pending);
        });
}

bool Dialogs::BrowsePassword(pulse::sdk::DispatchQueue& dispatch, const std::wstring& archive, bool retry,
                             const engine::Cancelled& cancelled, std::wstring& password) {
    if (cancelled()) return false;
    auto answer = std::make_shared<std::promise<std::wstring>>();
    auto result = answer->get_future();
    if (dispatch.Post([this, archive, retry, weak = std::weak_ptr(answer)] {
        if (weak.expired()) return;
        vault_->Submit(std::make_shared<pulse::seven_zip::PasswordAction>(), [this, archive, retry, weak](const auto& list) {
            PasswordForm(archive, retry, false, [weak](bool ok, std::wstring value, bool) {
                if (auto reply = weak.lock()) reply->set_value(ok ? std::move(value) : std::wstring{});
            }, list->snapshot, {}, [weak] { return !weak.expired(); });
        });
    }) != PULSE_OK) return false;
    while (result.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
        if (!cancelled()) continue;
        answer.reset();
        dispatch.Post([this] {
            if (current_ && current_->active && !current_->active() && api_.close)
                api_.close(api_.context, current_->dialog_id);
        });
        return false;
    }
    password = result.get();
    return !password.empty() && !cancelled();
}

void Dialogs::PasswordForm(const std::wstring& archive, bool retry, bool remembering, PasswordDone done,
                           Snapshot list, const std::string& error, std::function<bool()> active, PendingSave pending) {
    if (active && !active()) return;
    auto request = std::make_shared<Request>();
    request->active = active;
    request->title = text::Get(T::DialogCaption);
    request->heading = text::Get(T::PasswordTitle);
    request->icon = PULSE_DIALOG_ICON_KEY;
    request->message = text::Get(active ? T::ArchiveVaultBrowseHint : T::PasswordHint);
    request->subject_kind = PULSE_DIALOG_SUBJECT_ARCHIVE;
    request->subject = Utf8(std::filesystem::path(archive).filename().wstring());
    request->subject_detail = active ? FormatTag(archive) : ArchiveFacts(archive);
    request->buttons = {{"ok", text::Get(active ? T::ArchiveVaultUnlock : T::PasswordStart), PULSE_DIALOG_BUTTON_PRIMARY},
                        {"cancel", text::Get(T::Cancel), PULSE_DIALOG_BUTTON_STANDARD}};
    request->default_button = 0;
    request->cancel_button = 1;
    request->width = 440;
    request->height = pending ? 550 : 440;
    std::vector<ModelNode> children;
    if (!error.empty())
        children.push_back(ModelNode(PULSE_UI_MODEL_INFO_BAR, "password-error").String(&N::kind, "error").String(&N::message, error));
    else if (retry)
        children.push_back(ModelNode(PULSE_UI_MODEL_INFO_BAR, "password-wrong").String(&N::kind, "error")
            .String(&N::message, text::Get(T::PasswordWrong)));
    if (!list || !list->names.empty()) children.push_back(PasswordPicker(list));
    children.push_back(ModelNode(PULSE_UI_MODEL_STACK, "password-block").Int(&N::gap, 6)
        .String(&N::visible_binding, "state.manual").Children({
        ModelNode(PULSE_UI_MODEL_TEXT, "password-label").String(&N::text, text::Get(T::PasswordLabel)),
        ModelNode(PULSE_UI_MODEL_TEXT_INPUT, "password-input").String(&N::text, text::Get(T::PasswordLabel))
            .String(&N::placeholder, text::Get(T::PasswordLabel)).String(&N::state, "password").String(&N::kind, "password")}));
    if (remembering)
        children.push_back(Card("keep", {Row("keep", text::Get(T::RememberSwitch), text::Get(T::RememberSwitchDesc),
                                             Switch("keep-input", "keep", text::Get(T::RememberSwitch)))})
            .String(&N::visible_binding, "state.manual"));
    if (pending && list) {
        children.push_back(ModelNode(PULSE_UI_MODEL_CHECKBOX, "save-after").String(&N::state, "saveAfter")
            .String(&N::visible_binding, "state.manual").String(&N::text, text::Get(T::ArchiveVaultAfter)));
        children.push_back(ModelNode(PULSE_UI_MODEL_STACK, "alias-block").Int(&N::gap, 6)
            .String(&N::visible_binding, "state.showAlias").Children({
                ModelNode(PULSE_UI_MODEL_TEXT_INPUT, "save-alias").String(&N::state, "alias")
                    .String(&N::text, text::Get(T::ArchiveVaultName)).String(&N::placeholder, text::Get(T::ArchiveVaultName)),
                Caption("save-privacy", text::Get(T::ArchiveVaultPrivacy))}));
    }
    request->tree.emplace(ModelNode(PULSE_UI_MODEL_STACK, "password-root").Int(&N::gap, 12).Children(std::move(children)));
    request->tree->State("password", "").State("keep", remembering ? "true" : "false")
        .State("saved", "0").State("manual", "true");
    if (pending && list) {
        const bool editing = pending->kind == pulse::seven_zip::PasswordAction::Save;
        request->tree->State("saveAfter", Bool(editing)).State("showAlias", Bool(editing))
            .State("alias", editing ? pending->name : SuggestAlias(archive, *list));
    }
    request->on_change = [can_save = pending && list](Dialogs& dialogs, uint64_t id, const States& changes, const States& all) {
        if (!changes.contains("saved") && !changes.contains("saveAfter")) return;
        const auto wants = all.find("saveAfter");
        const bool manual = !Selected(all);
        const PulseUiState update[] = {{View("manual"), View(manual ? "true" : "false")},
            {View("showAlias"), View(manual && wants != all.end() && wants->second == "true" ? "true" : "false")}};
        dialogs.api_.set_states(dialogs.api_.context, id, update, can_save ? 2 : 1);
    };
    request->on_closed = [this, archive, retry, remembering, list, active, pending, done = std::move(done)](
        bool ok, const std::string& button, const States& states) {
        if (active && !active()) return;
        if (!ok || button != "ok") { done(false, {}, false); return; }
        const auto at = states.find("password");
        const auto keep = states.find("keep");
        const bool remember = remembering && keep != states.end() && keep->second == "true";
        if (pending && list) {
            pending->snapshot.reset();
            const bool save = !Selected(states) && states.contains("saveAfter") && states.at("saveAfter") == "true";
            pending->kind = save ? pulse::seven_zip::PasswordAction::Save : pulse::seven_zip::PasswordAction::List;
            pending->name = save && states.contains("alias") ? Trim(states.at("alias")) : std::string{};
        }
        if (Selected(states)) {
            ResolvePassword(list, states, [this, archive, retry, remembering, done, active, pending](std::wstring password) {
                if (!password.empty()) { done(true, std::move(password), false); return; }
                vault_->Submit(std::make_shared<pulse::seven_zip::PasswordAction>(), [=, this](const auto& result) {
                    PasswordForm(archive, retry, remembering, done, result->snapshot, text::Get(T::ArchiveVaultChanged), active, pending);
                });
            });
        } else if (at == states.end() || at->second.empty()) {
            PasswordForm(archive, retry, remembering, done, list, text::Get(T::ArchiveVaultRequired), active, pending);
        } else {
            if (pending && list && pending->kind == pulse::seven_zip::PasswordAction::Save) {
                const auto& alias = pending->name;
                const auto wide = Wide(alias);
                if (wide.empty() || wide.size() > 32 || alias.find_first_of("\r\n\t") != alias.npos ||
                    AliasTaken(*list, wide)) {
                    PasswordForm(archive, retry, remembering, done, list, text::Get(T::ArchiveVaultNameError), active, pending);
                    return;
                }
                // Only intent and revision leave the form. The task supplies
                // the verified secret after a successful host commit.
                pending->snapshot = list;
            }
            done(true, Wide(at->second), remember);
        }
    };
    Enqueue(std::move(request));
}

void Dialogs::ChooseCompression(const CompressSource& source, int format, int level, const std::string& error,
                                std::function<void(bool, CompressChoice)> done) {
    vault_->Submit(std::make_shared<pulse::seven_zip::PasswordAction>(),
        [this, source, format, level, error, done = std::move(done)](const auto& result) {
            auto load = std::make_shared<pulse::seven_zip::PasswordAction>();
            load->preset_store = true;
            vault_->Submit(load, [this, source, format, level, error, done, list = result->snapshot](const auto& profiles) {
                auto form = source;
                form.presets = profiles->snapshot;
                CompressionForm(form, format, level, profiles->snapshot ? error : text::Get(T::ArchivePresetFailed), done, list);
            });
        });
}

void Dialogs::CompressionForm(const CompressSource& source, int format, int level, const std::string& error,
                              CompressionDone done, Snapshot list, const States& previous) {
    auto request = std::make_shared<Request>();
    format = format < 0 || format > 5 ? 0 : format;
    level = level < 0 || level > 5 ? 3 : level;
    // Everything the visible fields depend on, from the format and the password switch.
    const auto derived = [](int f, bool protect, int lvl) {
        const bool encryptable = f <= 1, protecting = encryptable && protect;
        return States{{"ext", std::string(".") + kFormats[f]}, {"fmtdesc", text::Get(kFormatNotes[f])},
                      {"encryptable", Bool(encryptable)}, {"sevenzip", Bool(f == 0)}, {"leveled", Bool(f != 2)},
                      {"levelname", f == 2 ? text::Get(T::LevelTar) : text::Get(kLevelNames[lvl])},
                      {"protecting", Bool(protecting)}, {"sevenprotect", Bool(protecting && f == 0)},
                      {"zipprotect", Bool(protecting && f == 1)},
                      {"protectdesc", !protecting ? text::Get(T::ProtectOff) : f == 0 ? text::Get(T::Protect7z) : text::Get(T::ProtectZip)}};
    };
    request->title = text::Get(T::DialogCaption);
    request->heading = text::Get(T::AddTitle);
    request->subject_kind = source.folder ? PULSE_DIALOG_SUBJECT_FOLDER : PULSE_DIALOG_SUBJECT_FILE;
    request->subject = source.title;
    request->subject_detail = source.detail;
    request->buttons = {{"start", text::Get(T::AddStart), PULSE_DIALOG_BUTTON_PRIMARY}, {"cancel", text::Get(T::Cancel), PULSE_DIALOG_BUTTON_STANDARD}};
    if (source.presets) request->buttons.insert(request->buttons.begin() + 1,
        {"preset", text::Get(source.presets->names.empty() ? T::ArchivePresetSave : T::ArchivePresetManage), PULSE_DIALOG_BUTTON_STANDARD});
    request->default_button = 0;
    request->cancel_button = static_cast<uint32_t>(request->buttons.size() - 1);
    request->width = 560;
    request->height = 640;  // a ceiling: the host fits the dialog to the visible fields
    auto select = [](const char* id, const char* state, std::vector<std::string> options) {
        return ModelNode(PULSE_UI_MODEL_SELECT, id).String(&N::state, state).Options(std::move(options))
            .Int(&N::min_width, 180).Int(&N::max_width, 180);
    };
    auto secret = [](const char* id, const char* state, const char* placeholder) {
        return ModelNode(PULSE_UI_MODEL_TEXT_INPUT, id).String(&N::text, placeholder).String(&N::placeholder, placeholder)
            .String(&N::state, state).String(&N::kind, "password");
    };
    std::vector<std::string> levels;
    for (const auto id : kLevelNames) levels.push_back(text::Get(id));
    std::vector<ModelNode> children;
    if (!error.empty())
        children.push_back(ModelNode(PULSE_UI_MODEL_INFO_BAR, "error").String(&N::kind, "error").String(&N::message, error));
    else if (previous.contains("savedPreset"))
        children.push_back(ModelNode(PULSE_UI_MODEL_INFO_BAR, "preset-saved").String(&N::kind, "success")
            .String(&N::message, text::Format(T::ArchivePresetApplied, previous.at("savedPreset"))));
    if (source.presets && !source.presets->names.empty()) {
        std::vector<std::string> options{text::Get(T::ArchivePresetCustom)};
        options.insert(options.end(), source.presets->names.begin(), source.presets->names.end());
        children.push_back(ModelNode(PULSE_UI_MODEL_STACK, "preset-row").String(&N::orientation, "horizontal")
            .String(&N::alignment, "center").Int(&N::gap, 12).Children({
                ModelNode(PULSE_UI_MODEL_TEXT, "preset-label").String(&N::text, text::Get(T::ArchivePresetPick)),
                ModelNode(PULSE_UI_MODEL_SELECT, "preset-input").String(&N::state, "preset")
                    .String(&N::text, text::Get(T::ArchivePresetPick)).Options(std::move(options)).Int(&N::flex, 1)}));
    }
    if (source.count > 1) {
        children.push_back(ModelNode(PULSE_UI_MODEL_SEGMENTED, "batch-input").String(&N::state, "batch")
            .Options({text::Get(T::ArchiveBatchTogether), text::Get(T::ArchiveBatchSeparate)}));
        children.push_back(ModelNode(PULSE_UI_MODEL_TEXT, "batch-preview").String(&N::binding, "state.batchhint")
            .String(&N::role, "caption").String(&N::visible_binding, "state.separate"));
    }
    children.push_back(ModelNode(PULSE_UI_MODEL_STACK, "name-block").Int(&N::gap, 6)
        .String(&N::visible_binding, "state.together").Children({
        ModelNode(PULSE_UI_MODEL_TEXT, "name-label").String(&N::text, text::Get(T::AddName)),
        ModelNode(PULSE_UI_MODEL_TEXT_INPUT, "name-input").String(&N::text, text::Get(T::AddName)).String(&N::state, "name")
            .String(&N::badge_text, "state.ext")}));
    children.push_back(ModelNode(PULSE_UI_MODEL_STACK, "format-block").Int(&N::gap, 6).Children({
        ModelNode(PULSE_UI_MODEL_TEXT, "format-label").String(&N::text, text::Get(T::AddFormat)),
        ModelNode(PULSE_UI_MODEL_SEGMENTED, "format-input").String(&N::state, "format").Options({kFormats, kFormats + 6}),
        ModelNode(PULSE_UI_MODEL_TEXT, "format-note").String(&N::binding, "state.fmtdesc").String(&N::role, "caption")}));
    children.push_back(ModelNode(PULSE_UI_MODEL_STACK, "level-block").Int(&N::gap, 0).Children({
        ModelNode(PULSE_UI_MODEL_STACK, "level-head").String(&N::orientation, "horizontal").String(&N::alignment, "center").Children({
            ModelNode(PULSE_UI_MODEL_TEXT, "level-label").String(&N::text, text::Get(T::AddLevel)).Int(&N::flex, 1),
            ModelNode(PULSE_UI_MODEL_TEXT, "level-name").String(&N::binding, "state.levelname").String(&N::role, "caption")
                .String(&N::alignment, "right").Int(&N::min_width, 160).Int(&N::max_width, 160)}),
        ModelNode(PULSE_UI_MODEL_SLIDER, "level-input").String(&N::state, "level").Int(&N::stops, 6).Options(levels)
            .String(&N::enabled_binding, "state.leveled")}));
    std::vector<ModelNode> protection;
    protection.push_back(Row("protect", text::Get(T::ProtectTitle), {},
        Switch("protect-input", "protect", text::Get(T::ProtectTitle)), "state.protectdesc"));
    if (!list || !list->names.empty())
        protection.push_back(PasswordPicker(list).String(&N::visible_binding, "state.protecting"));
    protection.push_back(
        ModelNode(PULSE_UI_MODEL_GRID, "password-grid").Int(&N::columns, 2).Int(&N::gap, 10).String(&N::visible_binding, "state.manual")
            .Children({secret("password-input", "password", text::Get(T::PasswordLabel)),
                       secret("confirm-input", "confirm", text::Get(T::AddConfirm))}));
    protection.push_back(ModelNode(PULSE_UI_MODEL_CHECKBOX, "encrypt-names").String(&N::state, "names").String(&N::text, text::Get(T::AddEncryptNames))
            .String(&N::visible_binding, "state.sevenprotect"));
    protection.push_back(ModelNode(PULSE_UI_MODEL_STACK, "zipmethod-row").String(&N::orientation, "horizontal").String(&N::alignment, "center")
            .String(&N::visible_binding, "state.zipprotect").Children({
                ModelNode(PULSE_UI_MODEL_TEXT, "zipmethod-label").String(&N::text, text::Get(T::AddZipMethod)).Int(&N::flex, 1),
                select("zipmethod-input", "zipmethod", {text::Get(T::ZipAes), text::Get(T::ZipCrypto)})}));
    protection.push_back(ModelNode(PULSE_UI_MODEL_INFO_BAR, "mismatch").String(&N::kind, "error").String(&N::message, text::Get(T::AddMismatch))
            .String(&N::visible_binding, "state.mismatch"));
    children.push_back(Card("protect", std::move(protection)).String(&N::visible_binding, "state.encryptable"));
    children.push_back(Caption("more-label", text::Get(T::AddMore)));
    children.push_back(Card("more", {
        Row("volume", text::Get(T::AddVolume), text::Get(T::VolumeDesc),
            select("volume-input", "volume", {text::Get(T::VolumeNone), "100 MB", "700 MB (CD)", "4092 MB (FAT32)", "4.7 GB (DVD)",
                                              text::Get(T::ArchiveBatchCustom)})),
        ModelNode(PULSE_UI_MODEL_STACK, "volume-custom").String(&N::orientation, "horizontal").Int(&N::gap, 10)
            .String(&N::visible_binding, "state.custom").Children({
                ModelNode(PULSE_UI_MODEL_TEXT_INPUT, "volume-amount").String(&N::state, "amount").Int(&N::flex, 1)
                    .String(&N::text, text::Get(T::ArchiveBatchAmount)).String(&N::placeholder, text::Get(T::ArchiveBatchAmount)),
                select("volume-unit", "unit", {"MiB", "GiB"})}),
        Row("solid", text::Get(T::SolidTitle), text::Get(T::SolidDesc), Switch("solid-input", "solid", text::Get(T::SolidTitle)))
            .String(&N::visible_binding, "state.sevenzip"),
        Row("verify", text::Get(T::ArchiveBatchVerify), text::Get(T::ArchiveBatchVerifyHint),
            Switch("verify-input", "verify", text::Get(T::ArchiveBatchVerify)))}));
    request->tree.emplace(ModelNode(PULSE_UI_MODEL_STACK, "compress-content").Int(&N::gap, 14).Children(std::move(children)));
    auto& tree = *request->tree;
    const auto prior = [&](const char* key, const char* fallback) {
        const auto at = previous.find(key);
        return at == previous.end() ? std::string(fallback) : at->second;
    };
    const bool protected_retry = format <= 1 && prior("protect", "false") == "true";
    const bool separate = source.count > 1 && prior("batch", "0") == "1";
    const auto batch_hint = [count = std::to_string(source.count)](int f) {
        return text::Format(T::ArchiveBatchHint, kFormats[f], count);
    };
    tree.State("name", Utf8(source.base)).State("format", std::to_string(format)).State("level", std::to_string(level))
        .State("preset", prior("preset", "0"))
        .State("batch", separate ? "1" : "0").State("together", Bool(!separate)).State("separate", Bool(separate))
        .State("batchhint", batch_hint(format)).State("custom", Bool(prior("volume", "0") == "5"))
        .State("amount", prior("amount", "")).State("unit", prior("unit", "0")).State("verify", prior("verify", "false"))
        .State("protect", Bool(protected_retry)).State("saved", "0").State("manual", Bool(protected_retry))
        .State("volume", prior("volume", "0")).State("password", "").State("confirm", "").State("names", prior("names", "true"))
        .State("zipmethod", prior("zipmethod", "0")).State("solid", prior("solid", "true")).State("mismatch", "false");
    for (const auto& [key, value] : derived(format, protected_retry, level)) tree.State(key, value);
    request->states = {{"name", Utf8(source.base)}, {"format", std::to_string(format)}, {"level", std::to_string(level)},
                       {"protect", Bool(protected_retry)}, {"saved", "0"}, {"password", ""}, {"confirm", ""}};
    request->on_change = [derived, batch_hint, profiles = source.presets, multi = source.count > 1,
                          form = request.get()](Dialogs& dialogs, uint64_t dialog, const States& changes, const States& all) {
        const auto get = [&](const char* key) { const auto at = all.find(key); return at == all.end() ? std::string{} : at->second; };
        std::vector<std::pair<std::string, std::string>> updates;
        if (changes.contains("preset") && profiles) {
            const size_t index = presets::Index(changes);
            if (!index || index > profiles->presets.size()) return;
            States values;
            if (!presets::Decode(profiles->presets[index - 1], values)) return;
            if (!multi) values["batch"] = "0";
            const int f = Index(values["format"], 6, 0);
            values.merge(derived(f, values["protect"] == "true", Index(values["level"], 6, 3)));
            values["custom"] = Bool(values["volume"] == "5");
            values["separate"] = Bool(values["batch"] == "1");
            values["together"] = Bool(values["batch"] != "1");
            values["batchhint"] = batch_hint(f);
            values["manual"] = values["protecting"];
            values["saved"] = "0";
            values["password"] = values["confirm"] = "";
            values["mismatch"] = "false";
            std::vector<PulseUiState> views;
            for (const auto& [key, value] : values) views.push_back({View(key), View(value)});
            if (dialogs.api_.set_states(dialogs.api_.context, dialog, views.data(), static_cast<uint32_t>(views.size())) == PULSE_OK) {
                for (const auto& [key, value] : values) form->states[key] = value;
            }
            return;
        }
        if (changes.contains("batch")) {
            updates.push_back({"separate", Bool(get("batch") == "1")});
            updates.push_back({"together", Bool(get("batch") != "1")});
        }
        if (changes.contains("format")) updates.push_back({"batchhint", batch_hint(Index(get("format"), 6, 0))});
        if (changes.contains("volume")) updates.push_back({"custom", Bool(get("volume") == "5")});
        if (changes.contains("format") || changes.contains("protect") || changes.contains("level"))
            for (const auto& item : derived(Index(get("format"), 6, 0), get("protect") == "true", Index(get("level"), 6, 3)))
                updates.push_back(item);
        const bool manual = Index(get("format"), 6, 0) <= 1 && get("protect") == "true" && !Selected(all);
        if (changes.contains("format") || changes.contains("protect") || changes.contains("saved"))
            updates.push_back({"manual", Bool(manual)});
        if (!updates.empty() || changes.contains("password") || changes.contains("confirm")) {
            const auto confirm = get("confirm");
            updates.push_back({"mismatch", Bool(manual && !confirm.empty() && get("password") != confirm)});
        }
        if (updates.empty()) return;
        std::vector<PulseUiState> views;
        for (const auto& [key, value] : updates) views.push_back({View(key), View(value)});
        dialogs.api_.set_states(dialogs.api_.context, dialog, views.data(), static_cast<uint32_t>(views.size()));
    };
    request->on_closed = [this, done = std::move(done), source, list](bool ok, const std::string& button, const States& states) {
        if (!ok || (button != "start" && button != "preset")) { done(false, {}); return; }
        const auto get = [&](const char* key) { const auto at = states.find(key); return at == states.end() ? std::string{} : at->second; };
        CompressChoice choice;
        const int format_index = Index(get("format"), 6, 0);
        const int level_index = Index(get("level"), 6, 3);
        choice.options.format = kFormatValues[format_index];
        choice.options.level = kLevels[level_index];
        choice.separate = source.count > 1 && get("batch") == "1";
        choice.verify = get("verify") == "true";
        const auto volume = get("volume") == "5" ? CustomVolume(Trim(get("amount")), get("unit") == "1")
                                                  : std::optional<uint64_t>{kVolumes[Index(get("volume"), 5, 0)]};
        choice.options.volume_size = volume.value_or(0);
        choice.options.solid = get("solid") != "false";
        choice.options.zip_aes = get("zipmethod") != "1";
        const bool protect = format_index <= 1 && get("protect") == "true";
        // Retain only non-secret settings when a validation error reopens the
        // form. A stale selection must never be rebound by its numeric index.
        States retry{{"protect", Bool(protect)}, {"volume", get("volume")}, {"names", get("names")},
                           {"preset", get("preset")}, {"format", std::to_string(format_index)}, {"level", std::to_string(level_index)},
                           {"amount", get("amount")}, {"unit", get("unit")}, {"batch", get("batch")}, {"verify", get("verify")},
                           {"zipmethod", get("zipmethod")}, {"solid", get("solid")}};
        const auto password = get("password"), confirm = get("confirm");
        auto stem = StripExtension(Wide(get("name")));
        while (!stem.empty() && (stem.back() == L' ' || stem.back() == L'.')) stem.pop_back();
        std::string error;
        if (button == "preset" && volume && source.presets) {
            auto again = source;
            again.base = Wide(get("name"));
            retry["amount"] = Trim(retry["amount"]);
            EditPreset(again, std::move(retry), done, list);
            return;
        }
        if (!choice.separate && (stem.empty() || stem.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos))
            error = text::Get(T::AddBadName);
        else if (!volume) error = text::Get(T::ArchiveBatchInvalid);
        else if (protect && !Selected(states) && password.empty()) error = text::Get(T::ArchiveVaultRequired);
        else if (protect && !Selected(states) && password != confirm) error = text::Get(T::AddMismatch);
        if (!error.empty()) {  // reopen with the problem stated
            auto again = source;
            if (!stem.empty()) again.base = stem;
            CompressionForm(again, format_index, level_index, error, done, list, retry);
            return;
        }
        if (!choice.separate) choice.name = stem + engine::FormatExtension(choice.options.format);
        if (protect) {
            choice.options.encrypt_names = format_index == 0 && get("names") != "false";
            auto finish = [this, choice = std::move(choice), source, stem, format_index, level_index, done, list, retry]
                          (std::wstring secret) mutable {
                auto again = source;
                again.base = stem;
                if (secret.empty()) {
                    vault_->Submit(std::make_shared<pulse::seven_zip::PasswordAction>(), [=, this](const auto& result) {
                        CompressionForm(again, format_index, level_index, text::Get(T::ArchiveVaultChanged),
                                        done, result->snapshot, retry);
                    });
                    return;
                }
                // Match 7-Zip's ZipHandlerOut and WzAes limits before starting
                // a job. Never normalize, truncate or downgrade the password.
                if (choice.options.format == engine::Format::Zip) {
                    const bool ascii = std::all_of(secret.begin(), secret.end(),
                        [](wchar_t ch) { return ch >= 0x20 && ch <= 0x7f; });
                    if (!ascii || (choice.options.zip_aes && secret.size() > 99)) {
                        const auto message = ascii ? T::ArchiveVaultZipLength : T::ArchiveVaultZipChars;
                        SecureZeroMemory(secret.data(), secret.size() * sizeof(wchar_t));
                        CompressionForm(again, format_index, level_index, text::Get(message), done, list, retry);
                        return;
                    }
                }
                choice.options.password = std::move(secret);
                done(true, std::move(choice));
            };
            if (Selected(states)) {
                ResolvePassword(list, states, std::move(finish));
            } else finish(Wide(password));
            return;
        }
        done(true, std::move(choice));
    };
    Enqueue(std::move(request));
}

void Dialogs::ShowChecksums(const std::vector<engine::HashResult>& results, std::function<void(bool)> done) {
    auto request = std::make_shared<Request>();
    request->title = text::Get(T::DialogCaption);
    request->heading = text::Get(T::HashTitle);
    request->icon = PULSE_DIALOG_ICON_CHECKSUM;
    request->buttons = {{"copy", text::Get(T::HashCopyAll), PULSE_DIALOG_BUTTON_PRIMARY}, {"close", text::Get(T::Close), PULSE_DIALOG_BUTTON_STANDARD}};
    request->default_button = 0;
    request->cancel_button = 1;
    request->width = 600;
    request->height = 640;
    std::vector<ModelNode> children;
    std::vector<std::pair<std::string, std::string>> known;  // value, algorithm
    constexpr size_t kShown = 8;
    for (size_t index = 0; index < results.size() && index < kShown; ++index) {
        const auto& item = results[index];
        const auto id = "file" + std::to_string(index);
        std::vector<ModelNode> rows;
        rows.push_back(ModelNode(PULSE_UI_MODEL_STACK, (id + "-head").c_str()).Int(&N::gap, 0).Children({
            Section((id + "-name").c_str(), Utf8(std::filesystem::path(item.path).filename().wstring())),
            Caption((id + "-size").c_str(), item.error.empty() ? text::Format(T::HashBytes, Grouped(item.size)) : item.error)}));
        if (item.error.empty()) {
            const std::pair<const char*, const std::string*> values[] = {{"CRC32", &item.crc32}, {"SHA-1", &item.sha1}, {"SHA-256", &item.sha256}};
            for (const auto& [name, value] : values) {
                known.push_back({*value, name});
                const auto key = id + "-" + Lower(name);
                rows.push_back(ModelNode(PULSE_UI_MODEL_STACK, (key + "-row").c_str()).String(&N::orientation, "horizontal")
                    .String(&N::alignment, "center").Int(&N::gap, 12).Children({
                        ModelNode(PULSE_UI_MODEL_TEXT, (key + "-label").c_str()).String(&N::text, name).String(&N::role, "caption")
                            .Int(&N::min_width, 64).Int(&N::max_width, 64),
                        ModelNode(PULSE_UI_MODEL_TEXT, (key + "-value").c_str()).String(&N::text, *value).String(&N::role, "caption").Int(&N::flex, 1)}));
            }
        }
        children.push_back(Card(id.c_str(), std::move(rows)).Int(&N::gap, 4));
    }
    children.push_back(ModelNode(PULSE_UI_MODEL_STACK, "verify-block").Int(&N::gap, 6).Children({
        ModelNode(PULSE_UI_MODEL_STACK, "verify-head").String(&N::orientation, "horizontal").String(&N::alignment, "center").Children({
            ModelNode(PULSE_UI_MODEL_TEXT, "verify-label").String(&N::text, text::Get(T::HashVerify)).Int(&N::flex, 1),
            ModelNode(PULSE_UI_MODEL_TEXT, "verify-hint").String(&N::text, text::Get(T::HashVerifyHint)).String(&N::role, "caption")
                .String(&N::alignment, "right").Int(&N::min_width, 280).Int(&N::max_width, 280)}),
        ModelNode(PULSE_UI_MODEL_TEXT_INPUT, "verify-input").String(&N::text, text::Get(T::HashVerify))
            .String(&N::placeholder, text::Get(T::HashVerifyPlaceholder)).String(&N::state, "verify"),
        ModelNode(PULSE_UI_MODEL_TEXT, "verdict").String(&N::binding, "state.verdict").String(&N::role, "caption")
            .String(&N::visible_binding, "state.checked")}));
    request->tree.emplace(ModelNode(PULSE_UI_MODEL_STACK, "hash-content").Int(&N::gap, 12).Children(std::move(children)));
    request->tree->State("verify", "").State("verdict", "").State("checked", "false");
    request->on_change = [known](Dialogs& dialogs, uint64_t dialog, const States& changes, const States&) {
        const auto at = changes.find("verify");
        if (at == changes.end()) return;
        const auto pasted = Lower(Trim(at->second));
        std::string verdict;
        if (!pasted.empty()) {
            verdict = text::Get(T::HashNoMatch);
            for (const auto& [value, name] : known)
                if (value == pasted) { verdict = text::Format(T::HashMatch, name); break; }
        }
        const std::string checked = Bool(!pasted.empty());
        const PulseUiState views[] = {{View("verdict"), View(verdict)}, {View("checked"), View(checked)}};
        dialogs.api_.set_states(dialogs.api_.context, dialog, views, 2);
    };
    request->on_closed = [done = std::move(done)](bool ok, const std::string& button, const States&) { done(ok && button == "copy"); };
    Enqueue(std::move(request));
}
