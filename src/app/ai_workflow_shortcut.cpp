#include "ai_workflow_shortcut.h"
#include "ai_workflow_store.h"
#include "app_state.h"
#include "../ui/edit_choice_navigation.h"
#include "../common/json_value.h"
#include "../common/localization.h"

#include <algorithm>
#include <future>

namespace pulse {

struct AiWorkflowChoices {
    std::wstring draft;
    std::future<std::vector<app::ai::WorkflowRule>> loading;
    std::vector<app::ai::WorkflowRule> rules;
    std::vector<size_t> matches;
    int selected = 0;
};

namespace workflow_shortcut {
namespace {

void Filter(AiWorkflowChoices& state) {
    state.matches.clear();
    state.selected = 0;
    const auto query = state.draft.substr(1);
    for (size_t i = 0; i < state.rules.size(); ++i) {
        const auto name = json::Wide(state.rules[i].name);
        if (query.empty() || FindNLSStringEx(LOCALE_NAME_INVARIANT, FIND_FROMSTART | NORM_IGNORECASE,
                name.c_str(), -1, query.c_str(), -1, nullptr, nullptr, nullptr, 0) >= 0) {
            if (CompareStringOrdinal(name.c_str(), -1, query.c_str(), -1, TRUE) == CSTR_EQUAL)
                state.matches.insert(state.matches.begin(), i);
            else
                state.matches.push_back(i);
        }
    }
}

void Repaint(AppState& s) {
    if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
}
} // namespace

void Dismiss(AppState& s) {
    if (s.aiAssistant.workflow_choices) {
        ui::SetEditChoiceNavigation(s.aiAssistant.edit, false);
        s.aiAssistant.workflow_choices.reset();
        Repaint(s);
    }
}

void Update(AppState& s, const std::wstring& text) {
    auto& a = s.aiAssistant;
    if (!a.open || a.workflow_inserting || text.empty() || text.front() != L'/' ||
        text.find_first_of(L"/\\\r\n", 1) != std::wstring::npos) {
        Dismiss(s);
        return;
    }
    auto& state = a.workflow_choices;
    if (!state) {
        // Read once per invocation, not per character. No AppState or owning pointer in the posted message.
        auto result = std::make_shared<std::promise<std::vector<app::ai::WorkflowRule>>>();
        state = std::make_shared<AiWorkflowChoices>();
        state->loading = result->get_future();
        if (!s.worker.EnqueueIo([result, edit = a.edit] {
                result->set_value(app::ai::LoadWorkflows());
                PostMessageW(edit, kLoaded, 0, 0);
            })) {
            Dismiss(s);
            return;
        }
    }
    if (text != state->draft) {
        state->draft = text;
        Filter(*state);
        Repaint(s);
    }
    ui::SetEditChoiceNavigation(a.edit, !a.workflow_composing && !state->matches.empty());
}

void Loaded(AppState& s) {
    auto& state = s.aiAssistant.workflow_choices;
    if (!state || !state->loading.valid() ||
        state->loading.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    state->rules = state->loading.get();
    Filter(*state);
    ui::SetEditChoiceNavigation(s.aiAssistant.edit, !s.aiAssistant.workflow_composing && !state->matches.empty());
    Repaint(s);
}

bool Choose(AppState& s, int index) {
    auto& a = s.aiAssistant;
    const auto state = a.workflow_choices;
    if (!a.edit || !state || index < 0 || index >= static_cast<int>(state->matches.size())) return false;
    std::wstring current(static_cast<size_t>(GetWindowTextLengthW(a.edit)) + 1, L'\0');
    current.resize(GetWindowTextW(a.edit, current.data(), static_cast<int>(current.size())));
    if (current != state->draft) {
        Update(s, current);
        return true; // input changed between painting the list and accepting the row
    }
    const auto steps = json::Wide(state->rules[state->matches[index]].steps);
    std::wstring draft;
    for (const auto ch : steps) {
        if (ch == L'\n' && (draft.empty() || draft.back() != L'\r')) draft += L'\r';
        draft += ch;
    }
    Dismiss(s);
    a.workflow_inserting = true;
    SetWindowTextW(a.edit, draft.c_str());
    SendMessageW(a.edit, EM_SETSEL, draft.size(), draft.size());
    SendMessageW(a.edit, EM_SCROLLCARET, 0, 0);
    a.workflow_inserting = false;
    a.focus_pending = true;
    return true;
}

bool Key(AppState& s, WPARAM vk) {
    const auto& state = s.aiAssistant.workflow_choices;
    if (!state) return false;
    if (vk == VK_ESCAPE) { Dismiss(s); return true; }
    if (state->loading.valid()) return vk == VK_RETURN || vk == VK_TAB;
    if (state->matches.empty()) return vk == VK_RETURN && state->draft == L"/";
    if (vk == VK_RETURN || vk == VK_TAB) return Choose(s, state->selected);
    if (vk != VK_UP && vk != VK_DOWN) return false;
    const int count = static_cast<int>(state->matches.size());
    state->selected = (state->selected + (vk == VK_DOWN ? 1 : count - 1)) % count;
    Repaint(s);
    return true;
}

void Fill(const AppState& s, ui::AiPanelViewModel& vm) {
    const auto& state = s.aiAssistant.workflow_choices;
    if (!state || !vm.composer_focused || state->loading.valid() || s.aiAssistant.workflow_composing) return;
    for (size_t i : state->matches) vm.workflow_names.push_back(json::Wide(state->rules[i].name));
    vm.workflow_selected = state->selected;
    if (state->matches.empty()) {
        if (state->draft == L"/") vm.workflow_hint = l10n::Get(l10n::StringId::AiWorkflowEmpty).c_str();
    }
}
} // namespace workflow_shortcut
} // namespace pulse
