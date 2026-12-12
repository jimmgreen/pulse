#pragma once
#include "../common/git_pack_commands_abi.h"
#include "../common/git_pack_ui_abi.h"
#include <memory>

namespace pulse::app {
struct GitFeatureModule;

class GitFeatureUi {
public:
    ~GitFeatureUi();
    GitFeatureUi(const GitFeatureUi&) = delete;
    GitFeatureUi& operator=(const GitFeatureUi&) = delete;

    static std::shared_ptr<GitFeatureUi> Create(git_pack::UiNotify notify, void* context);
    bool Show(const git_pack::UiShowV1& request, bool branches) const;
    void Refresh(const wchar_t* root) const;
    bool Busy() const;

private:
    GitFeatureUi(std::shared_ptr<GitFeatureModule> module, const git_pack::UiV1* api, void* session);
    std::shared_ptr<GitFeatureModule> module_;
    const git_pack::UiV1* api_;
    void* session_;
};

bool InvokeGitFeatureCommand(const git_pack::CommandRequestV1& request,
                             const git_pack::CommandSinkV1& sink);
bool ConfirmGitFeatureCommand(const git_pack::ConfirmRequestV1& request);
} // namespace pulse::app
