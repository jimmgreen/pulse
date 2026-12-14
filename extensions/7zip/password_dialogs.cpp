#include "dialogs.h"
#include "compression_presets.h"
#include "text.h"

#include <charconv>
#include <utility>

using pulse::sdk::ModelNode;
using pulse::sdk::View;
using pulse::seven_zip::PasswordAction;
using pulse::seven_zip::VaultError;
using N = PulseUiModelNode;
using T = text::Id;
namespace presets = pulse::seven_zip::presets;

namespace {
const std::string& Field(const Dialogs::States& states, const char* key) {
    static const std::string empty;
    const auto at = states.find(key);
    return at == states.end() ? empty : at->second;
}

const char* Problem(VaultError error) {
    switch (error) {
    case VaultError::Changed: return text::Get(T::ArchiveVaultChanged);
    case VaultError::Name: return text::Get(T::ArchiveVaultNameError);
    case VaultError::Required: return text::Get(T::ArchiveVaultRequired);
    case VaultError::Full: return text::Get(T::ArchiveVaultFull);
    default: return text::Get(T::ArchiveVaultFailed);
    }
}

ModelNode Picker(const std::vector<std::string>& names, T first) {
    std::vector<std::string> options{text::Get(first)};
    options.insert(options.end(), names.begin(), names.end());
    return ModelNode(PULSE_UI_MODEL_SELECT, "saved-picker").String(&N::state, "saved")
        .String(&N::text, text::Get(T::ArchiveVaultSaved)).Options(std::move(options));
}

ModelNode FieldBlock(const std::string& key, T title, T placeholder, bool password) {
    auto input = ModelNode(PULSE_UI_MODEL_TEXT_INPUT, key + "-input").String(&N::text, text::Get(title))
        .String(&N::state, key).String(&N::placeholder, text::Get(placeholder));
    if (password) input.String(&N::kind, "password");
    return ModelNode(PULSE_UI_MODEL_STACK, key + "-block").Int(&N::gap, 6).Children({
        ModelNode(PULSE_UI_MODEL_TEXT, key + "-label").String(&N::text, text::Get(title)), std::move(input)});
}
} // namespace

size_t Dialogs::Selected(const States& states) {
    const auto& s = Field(states, "saved");
    if (s.empty()) return 0;
    size_t index = 0;
    const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), index);
    return error == std::errc{} && end == s.data() + s.size() ? index : SIZE_MAX;
}

ModelNode Dialogs::PasswordPicker(Snapshot list) {
    if (!list)
        return ModelNode(PULSE_UI_MODEL_INFO_BAR, "vault-error").String(&N::kind, "error")
            .String(&N::message, text::Get(T::ArchiveVaultFailed));
    return ModelNode(PULSE_UI_MODEL_STACK, "saved-block").Int(&N::gap, 6).Children({
        ModelNode(PULSE_UI_MODEL_TEXT, "saved-label").String(&N::text, text::Get(T::ArchiveVaultSaved)),
        Picker(list->names, T::ArchiveVaultManual)});
}

void Dialogs::ResolvePassword(Snapshot list, const States& states, std::function<void(std::wstring)> done) {
    auto action = std::make_shared<PasswordAction>();
    action->kind = PasswordAction::Use;
    action->snapshot = std::move(list);
    action->selection = Selected(states);
    vault_->Submit(action, [done = std::move(done)](const auto& result) {
        done(result->error == VaultError::None ? std::move(result->password) : std::wstring{});
    });
}

void Dialogs::EditPreset(CompressSource source, States options, CompressionDone done, Snapshot passwords,
                          const std::string& error) {
    const auto selected = presets::Index(options);
    if (!source.presets || selected > source.presets->names.size()) { done(false, {}); return; }
    const auto name = selected ? source.presets->names[selected - 1] : std::string{};
    const auto back = [this, source, options, done, passwords](Snapshot fresh, size_t index, const std::string& problem,
                                                                bool saved = false) {
        auto again = source;
        again.presets = std::move(fresh);
        auto state = options;
        state["preset"] = std::to_string(index);
        if (saved && index && again.presets && index <= again.presets->names.size())
            state["savedPreset"] = again.presets->names[index - 1];
        CompressionForm(again, state.at("format")[0] - '0', state.at("level")[0] - '0', problem, done, passwords, state);
    };
    auto request = std::make_shared<Request>();
    request->title = text::Get(T::DialogCaption);
    request->heading = text::Get(T::ArchivePresetPick);
    request->message = text::Get(T::ArchivePresetNotice);
    request->width = 460;
    request->height = 300;
    request->buttons = {{"save", text::Get(T::ArchiveVaultSave), PULSE_DIALOG_BUTTON_PRIMARY}};
    std::vector<ModelNode> children;
    if (!error.empty()) children.push_back(ModelNode(PULSE_UI_MODEL_INFO_BAR, "notice")
        .String(&N::kind, "error").String(&N::message, error));
    children.push_back(FieldBlock("label", T::ArchivePresetName, T::ArchivePresetExample, false));
    if (selected) {
        request->buttons.push_back({"remove", text::Get(T::ArchiveVaultRemove), PULSE_DIALOG_BUTTON_STANDARD});
        children.push_back(ModelNode(PULSE_UI_MODEL_CHECKBOX, "save-as").String(&N::state, "copy")
            .String(&N::text, text::Get(T::ArchivePresetSaveAs)));
    }
    request->cancel_button = static_cast<uint32_t>(request->buttons.size());
    request->buttons.push_back({"cancel", text::Get(T::Cancel), PULSE_DIALOG_BUTTON_STANDARD});
    request->tree.emplace(ModelNode(PULSE_UI_MODEL_STACK, "edit-preset").Int(&N::gap, 12).Children(std::move(children)));
    request->tree->State("label", options.contains("draftName") ? options.at("draftName") : name)
        .State("copy", options.contains("draftCopy") ? options.at("draftCopy") : "false");
    request->on_closed = [this, source, options, selected, name, back, done, passwords](
        bool ok, const std::string& button, const States& values) {
        if (!ok || (button != "save" && button != "remove")) { back(source.presets, selected, {}); return; }
        auto action = std::make_shared<PasswordAction>();
        action->preset_store = true;
        action->kind = button == "save" ? PasswordAction::Save : PasswordAction::Delete;
        action->selection = button == "save" && Field(values, "copy") == "true" ? 0 : selected;
        action->snapshot = source.presets;
        action->name = Field(values, "label");
        action->password = presets::Encode(options);
        auto apply = [this, source, options, action, done, passwords, back] {
            vault_->Submit(action, [this, source, options, action, done, passwords, back](const auto& result) {
                if (result->error == VaultError::Changed) {
                    auto load = std::make_shared<PasswordAction>();
                    load->preset_store = true;
                    vault_->Submit(load, [back](const auto& fresh) {
                        back(fresh->snapshot, 0, text::Get(T::ArchivePresetChanged));
                    });
                } else if (result->error == VaultError::Name || result->error == VaultError::Full) {
                    auto draft = options;
                    draft["draftName"] = action->name;
                    draft["draftCopy"] = !action->selection ? "true" : "false";
                    EditPreset(source, std::move(draft), done, passwords, text::Get(result->error == VaultError::Full ?
                        T::ArchivePresetFull : T::ArchivePresetInvalid));
                } else if (result->error != VaultError::None) {
                    back(source.presets, 0, text::Get(T::ArchivePresetFailed));
                } else {
                    const auto index = action->kind == PasswordAction::Delete ? 0 :
                                       action->selection ? action->selection : result->snapshot->names.size();
                    back(result->snapshot, index, {}, action->kind == PasswordAction::Save);
                }
            });
        };
        if (button == "save") { apply(); return; }
        auto confirm = std::make_shared<Request>();
        confirm->title = text::Get(T::DialogCaption);
        confirm->heading = text::Get(T::ArchivePresetPick);
        confirm->message = text::Format(T::ArchivePresetDelete, name);
        confirm->buttons = {{"delete", text::Get(T::ArchiveVaultDelete), PULSE_DIALOG_BUTTON_DANGER},
                            {"cancel", text::Get(T::Cancel), PULSE_DIALOG_BUTTON_STANDARD}};
        confirm->default_button = confirm->cancel_button = 1;
        confirm->on_closed = [apply, back, source, selected](bool accepted, const std::string& id, const States&) {
            if (accepted && id == "delete") apply();
            else back(source.presets, selected, {});
        };
        Enqueue(std::move(confirm));
    };
    Enqueue(std::move(request));
}

void Dialogs::ManagePasswords() {
    vault_->Submit(std::make_shared<PasswordAction>(), [this](const auto& result) {
        ShowManager(result->snapshot, {}, false, 1);
    });
}

void Dialogs::SaveAfterExtraction(PendingSave pending) {
    if (!pending || !pending->snapshot || pending->password.empty()) return;
    vault_->Submit(std::move(pending), [this](const auto& result) {
        if (result->error == VaultError::None) return;
        auto notice = std::make_shared<Request>();
        notice->title = text::Get(T::DialogCaption);
        notice->heading = text::Get(T::ArchiveVaultAfterError);
        notice->message = Problem(result->error);
        notice->buttons = {{"close", text::Get(T::Close), PULSE_DIALOG_BUTTON_PRIMARY}};
        notice->cancel_button = 0;
        Enqueue(std::move(notice));
    });
}

void Dialogs::ChangePassword(std::shared_ptr<PasswordAction> action) {
    const auto selected = action->selection;
    const auto list = action->snapshot;
    const bool removing = action->kind == PasswordAction::Delete;
    const bool first = action->first;
    vault_->Submit(action, [this, list, selected, removing, first](const auto& result) {
        if (result->error == VaultError::Changed) {
            vault_->Submit(std::make_shared<PasswordAction>(), [this](const auto& fresh) {
                ShowManager(fresh->snapshot, Problem(VaultError::Changed), false, 0);
            });
        } else if (result->error != VaultError::None) {
            ShowManager(list, Problem(result->error), false, selected);
        } else {
            const auto next = removing ? 0 : first ? 1 : selected ? selected : result->snapshot->names.size();
            ShowManager(result->snapshot, text::Get(removing ? T::ArchiveVaultRemoved : T::ArchiveVaultSavedOk), true, next);
        }
    });
}

void Dialogs::ShowManager(Snapshot list, const std::string& notice, bool success, size_t selected) {
    auto request = std::make_shared<Request>();
    request->title = text::Get(T::DialogCaption);
    request->heading = text::Get(T::ArchiveVaultManager);
    request->icon = PULSE_DIALOG_ICON_KEY;
    request->message = text::Get(T::ArchiveVaultPrivacy);
    request->width = 488;
    if (!list) {
        request->message = text::Get(T::ArchiveVaultFailed);
        request->buttons = {{"close", text::Get(T::Close), PULSE_DIALOG_BUTTON_STANDARD}};
        request->cancel_button = 0;
        Enqueue(std::move(request));
        return;
    }
    if (selected > list->names.size()) selected = 0;
    request->height = 580;
    request->buttons = {{"save", text::Get(T::ArchiveVaultSave), PULSE_DIALOG_BUTTON_PRIMARY}};
    std::vector<ModelNode> children;
    if (!notice.empty())
        children.push_back(ModelNode(PULSE_UI_MODEL_INFO_BAR, "notice").String(&N::kind, success ? "success" : "error")
            .String(&N::message, notice));
    if (!list->names.empty()) {
        children.push_back(ModelNode(PULSE_UI_MODEL_STACK, "entry").Int(&N::gap, 6).Children({
            ModelNode(PULSE_UI_MODEL_TEXT, "entry-label").String(&N::text, text::Get(T::ArchiveVaultSaved)),
            Picker(list->names, T::ArchiveVaultNew)}));
        request->buttons.push_back({"remove", text::Get(T::ArchiveVaultRemove), PULSE_DIALOG_BUTTON_STANDARD});
    } else {
        children.push_back(ModelNode(PULSE_UI_MODEL_TEXT, "empty").String(&N::text, text::Get(T::ArchiveVaultEmpty))
            .String(&N::role, "caption"));
    }
    request->cancel_button = static_cast<uint32_t>(request->buttons.size());
    request->buttons.push_back({"close", text::Get(T::Close), PULSE_DIALOG_BUTTON_STANDARD});
    children.push_back(FieldBlock("label", T::ArchiveVaultName, T::ArchiveVaultPlaceholder, false));
    children.push_back(FieldBlock("password", T::PasswordLabel, T::PasswordLabel, true));
    children.push_back(ModelNode(PULSE_UI_MODEL_TEXT, "keep-hint").String(&N::role, "caption")
        .String(&N::text, text::Get(T::ArchiveVaultReplacement)).String(&N::visible_binding, "state.editing"));
    children.push_back(FieldBlock("confirm", T::AddConfirm, T::AddConfirm, true));
    if (!list->names.empty())
        children.push_back(ModelNode(PULSE_UI_MODEL_CHECKBOX, "move-first").String(&N::state, "first")
            .String(&N::text, text::Get(T::ArchiveVaultFirst)));
    request->tree.emplace(ModelNode(PULSE_UI_MODEL_STACK, "manager").Int(&N::gap, 12).Children(std::move(children)));
    request->tree->State("saved", std::to_string(selected)).State("label", selected ? list->names[selected - 1] : "")
        .State("password", "").State("confirm", "").State("first", "false").State("editing", selected ? "true" : "false");
    request->on_change = [list](Dialogs& dialogs, uint64_t id, const States& changes, const States&) {
        if (!changes.contains("saved")) return;
        const auto index = Selected(changes);
        if (index > list->names.size()) return;
        const auto label = index ? View(list->names[index - 1]) : View("");
        const PulseUiState values[] = {
            {View("label"), label}, {View("editing"), View(index ? "true" : "false")},
            {View("password"), View("")}, {View("confirm"), View("")}, {View("first"), View("false")}
        };
        dialogs.api_.set_states(dialogs.api_.context, id, values, 5);
    };
    request->on_closed = [this, list](bool ok, const std::string& button, const States& states) {
        if (!ok || (button != "save" && button != "remove")) return;
        const auto index = Selected(states);
        if (index > list->names.size() || (!index && button == "remove")) {
            ShowManager(list, text::Get(T::ArchiveVaultSelect), false, 0);
            return;
        }
        auto action = std::make_shared<PasswordAction>();
        action->selection = index;
        action->snapshot = list;
        if (button == "remove") {
            action->kind = PasswordAction::Delete;
            auto confirm = std::make_shared<Request>();
            confirm->title = text::Get(T::DialogCaption);
            confirm->heading = text::Get(T::ArchiveVaultManager);
            confirm->message = text::Format(T::ArchiveVaultQuestion, list->names[index - 1]);
            confirm->buttons = {{"delete", text::Get(T::ArchiveVaultDelete), PULSE_DIALOG_BUTTON_DANGER},
                                {"cancel", text::Get(T::Cancel), PULSE_DIALOG_BUTTON_STANDARD}};
            confirm->default_button = confirm->cancel_button = 1;
            confirm->on_closed = [this, action](bool accepted, const std::string& key, const States&) {
                if (accepted && key == "delete") ChangePassword(action);
                else ShowManager(action->snapshot, {}, false, action->selection);
            };
            Enqueue(std::move(confirm));
            return;
        }
        if (Field(states, "password") != Field(states, "confirm")) {
            ShowManager(list, text::Get(T::AddMismatch), false, index);
            return;
        }
        action->kind = PasswordAction::Save;
        action->name = Field(states, "label");
        action->password = Field(states, "password");
        action->first = Field(states, "first") == "true";
        ChangePassword(std::move(action));
    };
    Enqueue(std::move(request));
}
