#include "git_pack_ui_bridge.h"
#include "git_pack.h"

#include <bit>
#include <filesystem>
#include <utility>

namespace pulse::app {
struct GitFeatureModule {
    std::shared_ptr<void> lease;
    HMODULE handle = nullptr;
    ~GitFeatureModule() {
        if (handle) FreeLibrary(handle);
    }
};

namespace {
std::shared_ptr<GitFeatureModule> OpenModule() {
    auto module = std::make_shared<GitFeatureModule>();
    const auto path = LocateGitPackLibrary(&module->lease);
    if (!module->lease || path.empty() || !std::filesystem::path(path).is_absolute()) return {};
    module->handle = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return module->handle ? module : nullptr;
}
} // namespace

GitFeatureUi::GitFeatureUi(std::shared_ptr<GitFeatureModule> module, const git_pack::UiV1* api, void* session)
    : module_(std::move(module)), api_(api), session_(session) {}

GitFeatureUi::~GitFeatureUi() { api_->destroy(session_); }

std::shared_ptr<GitFeatureUi> GitFeatureUi::Create(git_pack::UiNotify notify, void* context) {
    auto module = OpenModule();
    if (!module) return {};
    const auto get = std::bit_cast<git_pack::GetUiV1>(GetProcAddress(module->handle, git_pack::kUiEntryPoint));
    const auto* api = get ? get() : nullptr;
    if (!api || api->size != sizeof(*api) || !api->create || !api->destroy || !api->show ||
        !api->branches || !api->refresh || !api->busy) return {};
    void* session = api->create(notify, context);
    if (!session) return {};
    try {
        // Create a unique owner first; shared_ptr will manage both normal
        // teardown and allocation failure without crossing CRT heaps.
        auto owned = std::unique_ptr<GitFeatureUi>(new GitFeatureUi(module, api, session));
        session = nullptr;
        return std::shared_ptr<GitFeatureUi>(std::move(owned));
    } catch (...) {
        if (session) api->destroy(session);
        throw;
    }
}

bool GitFeatureUi::Show(const git_pack::UiShowV1& request, bool branches) const {
    return (branches ? api_->branches(session_, &request) : api_->show(session_, &request)) != FALSE;
}
void GitFeatureUi::Refresh(const wchar_t* root) const { api_->refresh(session_, root); }
bool GitFeatureUi::Busy() const { return api_->busy(session_) != FALSE; }

bool InvokeGitFeatureCommand(const git_pack::CommandRequestV1& request,
                             const git_pack::CommandSinkV1& sink) {
    const auto module = OpenModule();
    if (!module) return false;
    const auto invoke = std::bit_cast<git_pack::InvokeCommandV1>(
        GetProcAddress(module->handle, git_pack::kCommandEntryPoint));
    return invoke && invoke(&request, &sink);
}
bool ConfirmGitFeatureCommand(const git_pack::ConfirmRequestV1& request) {
    const auto module = OpenModule();
    if (!module) return false;
    const auto confirm = std::bit_cast<git_pack::ConfirmV1>(
        GetProcAddress(module->handle, git_pack::kConfirmEntryPoint));
    return confirm && confirm(&request);
}


} // namespace pulse::app
