#include "../common/git_pack_ui_abi.h"
#include "git_pack_localization.h"
#include "../ui/git_window.h"
#include "../ui/typography.h"

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <memory>
#include <string>
#include <utility>

namespace pulse::git_pack {
namespace {

struct Session {
    DWORD thread_id = GetCurrentThreadId();
    UiNotify notify;
    void* context;
    ui::GitWindow window;
    ui::GitBranchPopup popup;

    Session(UiNotify callback, void* opaque) : notify(callback), context(opaque) {
        window.SetOnChanged([this](const std::wstring& root) { Send(UiAction::Changed, root); });
        window.SetOnRevealFile([this](const std::wstring& path) { Send(UiAction::Reveal, window.root(), path); });
        window.SetOnTermsChanged([this](bool plain) { Send(UiAction::Terms, window.root(), {}, {}, plain); });
    }

    void Send(UiAction action, const std::wstring& root, const std::wstring& arg1 = {},
              const std::wstring& arg2 = {}, int value = 0) const noexcept {
        UiDispatch dispatch;
        notify(context, action, root.c_str(), arg1.c_str(), arg2.c_str(), value);
    }

    ui::GitBranchPopupCallbacks Callbacks(const UiShowV1& request) {
        const std::wstring root(request.root);
        const ui::GitBranchPrompts prompts{request.owner, request.dark != FALSE, request.accent};
        ui::GitBranchPopupCallbacks cb;
        cb.on_sync = [this, root] { Send(UiAction::Sync, root); };
        cb.on_pull = [this, root] { Send(UiAction::Pull, root); };
        cb.on_push = [this, root] { Send(UiAction::Push, root); };
        cb.on_fetch = [this, root] { Send(UiAction::Fetch, root); };
        cb.on_switch_branch = [this, root, prompts](const std::wstring& branch, int dirty) {
            bool auto_stash = false;
            if (prompts.Switch(branch, dirty, auto_stash))
                Send(UiAction::SwitchBranch, root, branch, {}, auto_stash);
        };
        cb.on_checkout_remote = [this, root](const std::wstring& ref) { Send(UiAction::CheckoutRemote, root, ref); };
        cb.on_create_branch = [this, root](const std::wstring& name) { Send(UiAction::CreateBranch, root, name); };
        cb.on_merge_branch = [this, root, prompts](const std::wstring& branch) {
            if (prompts.Merge(branch)) Send(UiAction::MergeBranch, root, branch);
        };
        cb.on_stash_apply = [this, root](const std::wstring& ref) { Send(UiAction::StashApply, root, ref); };
        cb.on_stash_drop = [this, root, prompts](const std::wstring& ref, const std::wstring& message) {
            if (prompts.Drop(ref, message)) Send(UiAction::StashDrop, root, ref, message);
        };
        cb.on_open_history = [this, root] { Send(UiAction::OpenHistory, root); };
        return cb;
    }
};

Session* Current(void* opaque) noexcept {
    auto* session = static_cast<Session*>(opaque);
    return session && session->thread_id == GetCurrentThreadId() ? session : nullptr;
}

void ApplyLook(const UiShowV1& request) {
    SelectLanguage(request.language);
    ui::typography::SetUiFontScale(request.font_percent ? request.font_percent : 100);
    if (request.text_mode >= 0 && request.text_mode <= 2)
        ui::typography::SetTextRenderMode(static_cast<ui::typography::TextRenderMode>(request.text_mode));

    // Palette snapshots are retained by the renderer. Publish only actual
    // changes, not a new snapshot whenever a branch popup is opened.
    const auto* current = ui::ActiveThemePalette();
    if (request.token_count != ui::kThemeTokenCount || !request.light_set || !request.dark_set ||
        !request.light_colors || !request.dark_colors) {
        if (current) ui::SetActiveThemePalette(nullptr);
        return;
    }
    if (current && std::equal(current->light_set.begin(), current->light_set.end(), request.light_set) &&
        std::equal(current->dark_set.begin(), current->dark_set.end(), request.dark_set) &&
        std::memcmp(current->light.data(), request.light_colors, sizeof(D2D1_COLOR_F) * request.token_count) == 0 &&
        std::memcmp(current->dark.data(), request.dark_colors, sizeof(D2D1_COLOR_F) * request.token_count) == 0)
        return;
    auto next = std::make_unique<ui::ThemePalette>();
    std::copy_n(request.light_set, request.token_count, next->light_set.begin());
    std::copy_n(request.dark_set, request.token_count, next->dark_set.begin());
    std::copy_n(request.light_colors, request.token_count, next->light.begin());
    std::copy_n(request.dark_colors, request.token_count, next->dark.begin());
    ui::SetActiveThemePalette(std::move(next));
}

void* WINAPI Create(UiNotify notify, void* context) noexcept {
    if (!notify) return nullptr;
    try {
        return new Session(notify, context);
    } catch (...) {
        return nullptr;
    }
}

BOOL WINAPI Busy(void* opaque) noexcept {
    const auto* session = Current(opaque);
    return !session || dispatch_depth || session->window.operation_busy();
}

void WINAPI Destroy(void* opaque) noexcept {
    // The original window destructors join diff, history, conflict, branch and
    // op workers and destroy hidden HWNDs before the host can free the DLL.
    UiDispatch dispatch;
    delete Current(opaque);
}

bool Valid(const UiShowV1* request) noexcept {
    return request && request->size == sizeof(UiShowV1) && request->root && *request->root &&
           (!request->owner || IsWindow(request->owner));
}

BOOL WINAPI Show(void* opaque, const UiShowV1* request) noexcept {
    auto* session = Current(opaque);
    if (!session || !Valid(request)) return FALSE;
    try {
        UiDispatch dispatch;
        auto& window = session->window;
        if (window.operation_busy() && _wcsicmp(window.root().c_str(), request->root) != 0) return FALSE;
        ApplyLook(*request);
        const auto tab = request->tab == 1 ? ui::GitViewTab::History : request->tab == 2
            ? ui::GitViewTab::Conflict : ui::GitViewTab::Changes;
        window.Show(request->owner, request->root, request->dark != FALSE, request->accent,
                    request->plain != FALSE, tab, request->focus ? request->focus : L"");
        return window.visible();
    } catch (...) {
        return FALSE;
    }
}

BOOL WINAPI Branches(void* opaque, const UiShowV1* request) noexcept {
    auto* session = Current(opaque);
    if (!session || !Valid(request)) return FALSE;
    try {
        UiDispatch dispatch;
        ApplyLook(*request);
        session->popup.Show(request->owner, request->root, request->anchor, request->above != FALSE,
                            request->dark != FALSE, request->accent, request->plain != FALSE,
                            session->Callbacks(*request));
        return session->popup.IsOpen();
    } catch (...) {
        return FALSE;
    }
}

void WINAPI Refresh(void* opaque, const wchar_t* root) noexcept {
    auto* session = Current(opaque);
    if (!session || !root) return;
    try {
        UiDispatch dispatch;
        auto& window = session->window;
        if (window.visible() && _wcsicmp(window.root().c_str(), root) == 0) window.RefreshAsync();
    } catch (...) {}
}

void WINAPI Hide(void* opaque) noexcept {
    if (auto* session = Current(opaque)) {
        UiDispatch dispatch;
        session->popup.Hide();
        if (session->window.visible()) session->window.Close();
    }
}

constexpr UiV1 kUi{sizeof(UiV1), Create, Destroy, Show, Branches, Refresh, Hide, Busy};

} // namespace

#if defined(_M_IX86)
#pragma comment(linker, "/EXPORT:PulseGitGetUiV1=_PulseGitGetUiV1@0")
#endif
extern "C" __declspec(dllexport) const UiV1* WINAPI PulseGitGetUiV1() noexcept { return &kUi; }

} // namespace pulse::git_pack
