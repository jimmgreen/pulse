#include "../common/git_pack_commands_abi.h"
#include "git_pack_localization.h"
#include "../app/git_branches.h"
#include "../app/git_changes.h"
#include "../app/git_history.h"
#include "../app/git_terms.h"
#include "../ui/confirm_dialog.h"

namespace pulse::git_pack {
extern "C" __declspec(dllexport) BOOL WINAPI PulseGitCommandV1(
        const CommandRequestV1* request, const CommandSinkV1* sink) noexcept {
    try {
        if (!request || request->size != sizeof(CommandRequestV1) || !request->root || !*request->root ||
            !sink || sink->size != sizeof(CommandSinkV1) || !sink->reply) return FALSE;
        SelectLanguage(request->language);
        const std::wstring root(request->root), arg1(request->arg1 ? request->arg1 : L""),
            arg2(request->arg2 ? request->arg2 : L"");
        const bool flag = request->flag != FALSE;
        app::GitOpResult op;
        app::GitRemoteOpResult remote;
        app::GitFileSummary file;
        bool is_remote = false, has_head = true;
        switch (request->command) {
        case Command::Pull: remote = app::GitPull(root); is_remote = true; break;
        case Command::Push: remote = app::GitPush(root, flag, arg1); is_remote = true; break;
        case Command::Sync: remote = app::GitSync(root, arg1, flag); is_remote = true; break;
        case Command::Fetch: remote = app::GitFetch(root); is_remote = true; break;
        case Command::SwitchBranch: op = app::GitSwitchBranch(root, arg1, flag); break;
        case Command::CheckoutRemote: op = app::GitCheckoutRemoteBranch(root, arg1); break;
        case Command::CreateBranch: op = app::GitCreateBranch(root, arg1, arg2); break;
        case Command::MergeBranch: remote = app::GitMergeBranch(root, arg1); is_remote = true; break;
        case Command::StashApply: remote = app::GitStashApply(root, arg1); is_remote = true; break;
        case Command::StashDrop: op = app::GitStashDrop(root, arg1); break;
        case Command::FileSummary:
            if (!sink->diff || !sink->history) return FALSE;
            file = app::GitReadFileSummary(root, arg1);
            has_head = !app::GitHeadId(root).empty();
            for (const auto& d : file.preview_lines)
                if (!sink->diff(sink->context, d.sign, d.line_no, d.text.c_str())) return FALSE;
            for (const auto& e : file.history)
                if (!sink->history(sink->context, e.hash.c_str(), e.subject.c_str(), e.author.c_str(),
                                   e.time_text.c_str())) return FALSE;
            break;
        case Command::QuickStage: op = app::GitStagePaths(root, {arg1}); break;
        case Command::QuickUnstage: op = app::GitUnstagePaths(root, {arg1}, flag); break;
        case Command::QuickDiscard:
            op = flag ? app::GitRecycleUntracked(root, {arg1}) : app::GitDiscardPaths(root, {arg1});
            break;
        case Command::QuickRestore: op = app::GitRestoreFileFromCommit(root, arg1, arg2, true); break;
        default: return FALSE;
        }
        CommandReplyV1 response{};
        response.size = sizeof(response);
        response.ok = is_remote ? remote.ok : op.ok;
        response.git_missing = is_remote ? remote.git_missing : op.git_missing;
        response.conflicts = remote.has_conflicts;
        response.rejected = remote.push_rejected_non_ff;
        response.divergent = remote.pull_divergent;
        response.summary_valid = file.valid;
        response.staged = file.staged;
        response.unstaged = file.unstaged;
        response.untracked = file.untracked;
        response.binary = file.is_binary;
        response.has_head = has_head;
        response.added = file.added;
        response.deleted = file.deleted;
        response.first_hunk_line = file.first_hunk_line;
        response.message = is_remote ? remote.message.c_str() : op.message.c_str();
        response.summary = remote.summary.c_str();
        return sink->reply(sink->context, &response);
    } catch (...) {
        return FALSE;
    }
}
extern "C" __declspec(dllexport) BOOL WINAPI PulseGitConfirmV1(const ConfirmRequestV1* r) noexcept {
    using I = l10n::StringId;
    try {
        if (!r || r->size != sizeof(*r) || !r->relative || !*r->relative || !r->owner ||
            !IsWindow(r->owner)) return FALSE;
        SelectLanguage(r->language);
        const auto plain = r->plain != FALSE, untracked = r->untracked != FALSE;
        const std::wstring path(r->relative);
        const auto slash = path.rfind(L'/');
        const auto name = slash == std::wstring::npos ? path : path.substr(slash + 1);
        ui::ConfirmDialogSpec spec;
        spec.cancel_text = l10n::Get(I::Cancel);
        spec.default_choice = ui::ConfirmChoice::Cancel;
        if (r->kind == ConfirmKind::Discard) {
            spec.title = app::GitFmt(l10n::Get(I::GitScDiscardTitleOne), L"{name}", name);
            spec.message = l10n::Get(untracked ? I::GitScDiscardUntracked : I::GitScDiscardMsg);
            spec.confirm_text = app::GitStr(plain, untracked ? I::GitDeleteUntrackedPlain : I::GitDiscardPlain,
                                             untracked ? I::GitDeleteUntrackedGit : I::GitScDiscard);
            spec.danger = true;
            spec.tone = ui::ConfirmTone::Danger;
            spec.note = app::GitFmt(l10n::Get(I::GitScDiscardCmd), L"{cmd}",
                untracked ? l10n::Get(I::GitScRecycleCmd) : (L"git checkout -- " + path));
        } else if (r->kind == ConfirmKind::Restore && r->revision && *r->revision) {
            const auto id = std::wstring(r->revision).substr(0, 7);
            spec.title = app::GitFmt(app::GitFmt(l10n::Get(I::GitHistRestoreConfirmTitle), L"{name}", name),
                                      L"{hash}", id);
            spec.message = l10n::Get(I::GitHistRestoreConfirmMsg);
            spec.confirm_text = app::GitStr(plain, I::GitHistRestoreFilePlain, I::GitHistRestoreFileGit);
            spec.tone = ui::ConfirmTone::Info;
            spec.note = app::GitFmt(l10n::Get(I::GitCmdDetailsSummary), L"{cmd}",
                L"git checkout " + id + L" -- " + path);
        } else return FALSE;
        const D2D1_COLOR_F accent{r->r, r->g, r->b, r->a};
        return ui::ShowConfirmDialogEx(r->owner, spec, r->dark != FALSE, accent) == ui::ConfirmChoice::Confirm;
    } catch (...) { return FALSE; }
}


} // namespace pulse::git_pack
