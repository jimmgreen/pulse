#include "../shell_bridge/file_dialog_wrapper.h"
#include "../shell_bridge/picker_shell_results.h"
#include <filesystem>
#include <atomic>
#include <fstream>
#include <iostream>
#include <memory>
#include <string_view>
#include <thread>
#include <wrl/client.h>
#include <propsys.h>

using namespace pulse::shell_bridge;
namespace wire = pulse::ipc::picker;
using Microsoft::WRL::ComPtr;
namespace {
int checks = 0, failures = 0;
void Check(bool ok, const char* name, HRESULT hr = S_OK) {
    ++checks; if (!ok) ++failures;
    std::cout << (ok ? "[PASS] " : "[FAIL] ") << name;
    if (!ok) std::cout << " HRESULT=" << std::hex << static_cast<unsigned long>(hr) << std::dec;
    std::cout << '\n';
}
struct Counters {
    int native = 0, bridge = 0;
    wire::Status result = wire::Status::Cancelled;
    std::vector<std::u16string> paths;
    std::optional<wire::Request> last; // the request the host received
};
FileDialogBridgeServices Services(Counters& counters, bool verified) {
    FileDialogBridgeServices services;
    if (verified) services.validation_verified = [](const ContractDecision&) { return true; };
    services.show_native = [&](IFileDialog*, HWND) { ++counters.native; return HRESULT_FROM_WIN32(ERROR_CANCELLED); };
    services.run_bridge = [&](const wire::Message& request, HWND, HANDLE) {
        ++counters.bridge;
        counters.last = std::get<wire::Request>(request.body);
        wire::Response response;
        response.operation = std::get<wire::Request>(request.body).operation;
        response.status = counters.result;
        if (response.status == wire::Status::Accepted) response.paths = counters.paths;
        if (response.status == wire::Status::Unsupported) { response.error_source = wire::ErrorSource::Win32; response.error_code = ERROR_NOT_SUPPORTED; }
        return wire::Message{request.request_id, std::move(response)};
    };
    return services;
}
ComPtr<IFileDialog> Make(const FileDialogBridgeServices& services, DialogFactory factory = DialogFactory::Open) {
    ComPtr<IFileDialog> dialog;
    const auto hr = CreatePulseFileDialog(factory, services, IID_PPV_ARGS(&dialog));
    Check(SUCCEEDED(hr) && dialog, "explicit factory creates real-native-backed wrapper", hr);
    return dialog;
}
bool Configure(IFileDialog* dialog, const std::filesystem::path& folder, DialogFactory factory = DialogFactory::Open, bool multi = false) {
    if (!dialog) return false;
    ComPtr<IShellItem> item;
    if (FAILED(CreatePickerShellItem(wire::Operation::PickFolder, folder.wstring(), &item))) return false;
    const auto options = DefaultDialogOptions(factory) | FOS_FORCEFILESYSTEM | FOS_DONTADDTORECENT | (multi ? FOS_ALLOWMULTISELECT : 0);
    return SUCCEEDED(dialog->SetOptions(options)) && SUCCEEDED(dialog->SetFolder(item.Get()));
}
void NavigationRootFallback(const std::filesystem::path& folder) {
    Counters counts;
    auto dialog = Make(Services(counts, true)); Configure(dialog.Get(), folder);
    ComPtr<IFileDialog2> dialog2, native2; dialog.As(&dialog2);
    CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&native2));
    ComPtr<IShellItem> root; CreatePickerShellItem(wire::Operation::PickFolder, folder.wstring(), &root);
    const auto root_hr = dialog2 ? dialog2->SetNavigationRoot(root.Get()) : E_NOINTERFACE;
    Check(dialog2 && native2 && root && root_hr == native2->SetNavigationRoot(root.Get()), "navigation root preserves native HRESULT and Shell item");
    Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.native == 1 && counts.bridge == 0,
        "restricted navigation root is never silently lost to Pulse bridge");
}
void NavigationRootRejectedProbe(const std::filesystem::path& folder, const std::filesystem::path& file) {
    ComPtr<IShellItem> root, invalid;
    CreatePickerShellItem(wire::Operation::PickFolder, folder.wstring(), &root);
    CreatePickerShellItem(wire::Operation::OpenFiles, file.wstring(), &invalid);
    Check(root && invalid, "root probe fixtures have distinct folder and file Shell items");
    for (const auto factory : {DialogFactory::Open, DialogFactory::Save}) {
        for (const bool file_probe : {false, true}) {
            Counters counts;
            auto dialog = Make(Services(counts, true), factory);
            Check(Configure(dialog.Get(), folder, factory), "configure failed navigation-root probe");
            ComPtr<IFileDialog2> dialog2; dialog.As(&dialog2);
            const auto hr = dialog2 ? dialog2->SetNavigationRoot(file_probe ? invalid.Get() : nullptr) : E_NOINTERFACE;
            Check(hr == E_INVALIDARG, "native rejects null and file navigation roots", hr);
            Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.bridge == 1 && counts.native == 0,
                "rejected root probe does not disable supported dialog routing");
        }
        Counters counts;
        auto dialog = Make(Services(counts, true), factory); Configure(dialog.Get(), folder, factory);
        ComPtr<IFileDialog2> dialog2; dialog.As(&dialog2);
        Check(dialog2 && dialog2->SetNavigationRoot(root.Get()) == S_OK && dialog2->SetNavigationRoot(nullptr) == E_INVALIDARG,
            "failed replacement retains previously successful navigation root");
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.native == 1 && counts.bridge == 0,
            "failed replacement never clears established native-only root");
    }
}
// A real native-backed Open object whose IFileDialog2 capability is absent or
// fails. Keeping its own IUnknown identity tests capability negotiation itself.
class RestrictedOpen final : public IFileOpenDialog {
public:
    RestrictedOpen(ComPtr<IFileOpenDialog> native, HRESULT dialog2_result, HRESULT index_result = S_OK)
        : native_(std::move(native)), dialog2_result_(dialog2_result), index_result_(index_result) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** output) override {
        if (!output) return E_POINTER;
        *output = nullptr;
        if (iid == IID_IFileDialog2) return dialog2_result_;
        if (iid != IID_IUnknown && iid != IID_IModalWindow && iid != IID_IFileDialog && iid != IID_IFileOpenDialog) return E_NOINTERFACE;
        *output = static_cast<IFileOpenDialog*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override { const auto value = --references_; if (!value) delete this; return value; }
    HRESULT STDMETHODCALLTYPE Show(HWND owner) override { return native_->Show(owner); }
    HRESULT STDMETHODCALLTYPE SetFileTypes(UINT count, const COMDLG_FILTERSPEC* filters) override { return native_->SetFileTypes(count, filters); }
    HRESULT STDMETHODCALLTYPE SetFileTypeIndex(UINT index) override { return native_->SetFileTypeIndex(index); }
    HRESULT STDMETHODCALLTYPE GetFileTypeIndex(UINT* index) override {
        if (index_result_ != S_OK) { if (index) *index = 1; return index_result_; }
        return native_->GetFileTypeIndex(index);
    }
    HRESULT STDMETHODCALLTYPE Advise(IFileDialogEvents* sink, DWORD* cookie) override { return native_->Advise(sink, cookie); }
    HRESULT STDMETHODCALLTYPE Unadvise(DWORD cookie) override { return native_->Unadvise(cookie); }
    HRESULT STDMETHODCALLTYPE SetOptions(FILEOPENDIALOGOPTIONS options) override { return native_->SetOptions(options); }
    HRESULT STDMETHODCALLTYPE GetOptions(FILEOPENDIALOGOPTIONS* options) override { return native_->GetOptions(options); }
    HRESULT STDMETHODCALLTYPE SetDefaultFolder(IShellItem* folder) override { return native_->SetDefaultFolder(folder); }
    HRESULT STDMETHODCALLTYPE SetFolder(IShellItem* folder) override { return native_->SetFolder(folder); }
    HRESULT STDMETHODCALLTYPE GetFolder(IShellItem** folder) override { return native_->GetFolder(folder); }
    HRESULT STDMETHODCALLTYPE GetCurrentSelection(IShellItem** item) override { return native_->GetCurrentSelection(item); }
    HRESULT STDMETHODCALLTYPE SetFileName(LPCWSTR text) override { return native_->SetFileName(text); }
    HRESULT STDMETHODCALLTYPE GetFileName(LPWSTR* text) override { return native_->GetFileName(text); }
    HRESULT STDMETHODCALLTYPE SetTitle(LPCWSTR text) override { return native_->SetTitle(text); }
    HRESULT STDMETHODCALLTYPE SetOkButtonLabel(LPCWSTR text) override { return native_->SetOkButtonLabel(text); }
    HRESULT STDMETHODCALLTYPE SetFileNameLabel(LPCWSTR text) override { return native_->SetFileNameLabel(text); }
    HRESULT STDMETHODCALLTYPE GetResult(IShellItem** item) override { return native_->GetResult(item); }
    HRESULT STDMETHODCALLTYPE AddPlace(IShellItem* item, FDAP location) override { return native_->AddPlace(item, location); }
    HRESULT STDMETHODCALLTYPE SetDefaultExtension(LPCWSTR text) override { return native_->SetDefaultExtension(text); }
    HRESULT STDMETHODCALLTYPE Close(HRESULT result) override { return native_->Close(result); }
    HRESULT STDMETHODCALLTYPE SetClientGuid(REFGUID guid) override { return native_->SetClientGuid(guid); }
    HRESULT STDMETHODCALLTYPE ClearClientData() override { return native_->ClearClientData(); }
    HRESULT STDMETHODCALLTYPE SetFilter(IShellItemFilter* filter) override { return native_->SetFilter(filter); }
    HRESULT STDMETHODCALLTYPE GetResults(IShellItemArray** items) override { return native_->GetResults(items); }
    HRESULT STDMETHODCALLTYPE GetSelectedItems(IShellItemArray** items) override { return native_->GetSelectedItems(items); }
private:
    std::atomic<ULONG> references_{1};
    ComPtr<IFileOpenDialog> native_;
    HRESULT dialog2_result_;
    HRESULT index_result_;
};
std::u16string U16(const std::filesystem::path& path) { const auto w = path.wstring(); return {w.begin(), w.end()}; }
void SaveAsItemRouting(const std::filesystem::path& folder, const std::filesystem::path& fixture) {
    const auto other = folder / L"other"; Check(CreateDirectoryW(other.c_str(), nullptr) != FALSE, "create second owned SaveAsItem directory");
    const auto replacement = other / L"replacement.txt"; std::ofstream(replacement) << "replacement fixture";
    ComPtr<IShellItem> source, second, directory, other_directory;
    CreatePickerShellItem(wire::Operation::OpenFiles, fixture.wstring(), &source);
    CreatePickerShellItem(wire::Operation::OpenFiles, replacement.wstring(), &second);
    CreatePickerShellItem(wire::Operation::PickFolder, folder.wstring(), &directory);
    CreatePickerShellItem(wire::Operation::PickFolder, other.wstring(), &other_directory);
    const auto make = [&](const FileDialogBridgeServices& services) {
        using Entry = HRESULT (WINAPI*)(REFCLSID, REFIID, void**);
        static const auto module = LoadLibraryExW(L"comdlg32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto entry = module ? reinterpret_cast<Entry>(GetProcAddress(module, "DllGetClassObject")) : nullptr;
        ComPtr<IClassFactory> factory; ComPtr<IFileDialog> native; ComPtr<IFileSaveDialog> dialog;
        HRESULT hr = entry ? entry(CLSID_FileSaveDialog, IID_PPV_ARGS(&factory)) : E_NOINTERFACE;
        if (hr == S_OK) hr = factory->CreateInstance(nullptr, IID_PPV_ARGS(&native));
        if (hr == S_OK) hr = WrapNativeFileDialog(DialogFactory::Save, native.Get(), services, IID_PPV_ARGS(&dialog));
        Check(hr == S_OK && dialog, "System32 native-backed Save wrapper owns exact initial Shell item");
        if (dialog) Check(dialog->SetOptions(DefaultDialogOptions(DialogFactory::Save) | FOS_FORCEFILESYSTEM | FOS_DONTADDTORECENT) == S_OK,
            "configure certified Save flags for initial-item routing");
        return dialog;
    };
    const auto services = [&](Counters& counts) { auto result = Services(counts, true); result.prefer_bridge = true; result.save_access_policy = AccessPolicy::LocalSaveV1; return result; };
    {
        Counters counts; auto dialog = make(services(counts));
        Check(dialog->SetFolder(other_directory.Get()) == S_OK && dialog->SetSaveAsItem(source.Get()) == S_OK, "SaveAsItem replaces earlier explicit folder with source parent");
        ComPtr<IPropertyStore> properties;
        Check(dialog->GetProperties(&properties) == E_UNEXPECTED && !properties, "plain initial-item metadata getter preserves native failure without poisoning routing");
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.bridge == 1 && counts.native == 0 && counts.last &&
            counts.last->initial_directory == U16(folder) && counts.last->filename == U16(fixture.filename()), "owned plain FS initial item uses bridge with native effective source folder and name");
        counts.result = wire::Status::Accepted; counts.paths = {U16(fixture)};
        Check(dialog->Show(nullptr) == S_OK && counts.bridge == 2 && counts.native == 0, "accepted initial-item Show does not replay native UI");
        ComPtr<IShellItem> result; Check(dialog->GetResult(&result) == S_OK && result, "acceptance materializes a result rather than returning initial item before Show");
        Check(dialog->GetProperties(&properties) == E_UNEXPECTED && !properties, "accepted initial-item metadata getter matches actual no-collection native oracle");
        ComPtr<IPropertyStore> empty; PSCreateMemoryPropertyStore(IID_PPV_ARGS(&empty));
        Check(dialog->ApplyProperties(source.Get(), empty.Get(), nullptr, nullptr) == S_OK, "accepted plain initial-item path retains native Shell property helper");
        counts.result = wire::Status::Cancelled;
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && dialog->GetResult(&result) == E_UNEXPECTED && !result,
            "repeat initial-item cancellation clears prior accepted result");
    }
    {
        Counters counts; auto dialog = make(services(counts));
        Check(dialog->SetSaveAsItem(source.Get()) == S_OK && dialog->SetSaveAsItem(second.Get()) == S_OK && dialog->SetFolder(directory.Get()) == S_OK &&
            dialog->SetFileName(L"after.txt") == S_OK, "replace identity then override destination folder/name");
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.bridge == 1 && counts.native == 0 && counts.last &&
            counts.last->initial_directory == U16(folder) && counts.last->filename == u"after.txt", "provider request reflects later native destination setters, not source identity fields");
    }
    {
        Counters counts; auto dialog = make(services(counts));
        Check(dialog->SetDefaultFolder(directory.Get()) == S_OK && dialog->SetSaveAsItem(second.Get()) == S_OK && dialog->SetFolder(other_directory.Get()) == S_OK &&
            dialog->SetSaveAsItem(nullptr) == S_OK, "nullable initial-item clear removes source and explicit folder while retaining default");
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.bridge == 1 && counts.native == 0 && counts.last &&
            counts.last->initial_directory == U16(folder) && counts.last->filename.empty(), "clear routes only native-resolved default folder and unset filename");
    }
    for (const bool metadata : {false, true}) {
        Counters counts; auto dialog = make(services(counts));
        ComPtr<IPropertyStore> empty; PSCreateMemoryPropertyStore(IID_PPV_ARGS(&empty));
        Check(dialog->SetSaveAsItem(metadata ? source.Get() : directory.Get()) == S_OK, "preserve native setter success outside supported item subset");
        if (metadata) Check(dialog->SetProperties(empty.Get()) == S_OK, "preserve explicit native metadata setter success");
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.bridge == 0 && counts.native == 1,
            metadata ? "explicit metadata with initial item keeps native even when property store capture succeeds" : "native-accepted folder initial item stays outside regular-file subset");
    }
    source.Reset(); second.Reset(); directory.Reset(); other_directory.Reset();
    Check(DeleteFileW(replacement.c_str()) != FALSE && RemoveDirectoryW(other.c_str()) != FALSE, "remove only owned replacement item fixtures");
}
void ResolveRetry(const std::filesystem::path& folder) {
    for (const bool throw_first : {false, true}) {
        Counters counts;
        int resolves = 0, validations = 0, begins = 0, ends = 0;
        bool authorized = false;
        auto services = Services(counts, false);
        services.observe_show = [&](bool begin, const FileDialogShowObservation&) { begin ? ++begins : ++ends; };
        services.resolve_on_show = [&](FileDialogBridgeServices& resolved) {
            ++resolves;
            resolved = Services(counts, true);
            resolved.validation_verified = [&](const ContractDecision&) { ++validations; return authorized; };
            if (resolves == 1) {
                if (throw_first) throw E_FAIL;
                return false;
            }
            return true;
        };
        using Entry = HRESULT (WINAPI*)(REFCLSID, REFIID, void**);
        static const auto module = LoadLibraryExW(L"comdlg32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        static const auto entry = module ? reinterpret_cast<Entry>(GetProcAddress(module, "DllGetClassObject")) : nullptr;
        ComPtr<IClassFactory> factory;
        ComPtr<IFileDialog> native, dialog;
        HRESULT hr = entry ? entry(CLSID_FileOpenDialog, IID_PPV_ARGS(&factory)) : E_FAIL;
        if (SUCCEEDED(hr)) hr = factory->CreateInstance(nullptr, IID_PPV_ARGS(&native));
        if (SUCCEEDED(hr)) hr = WrapNativeFileDialog(DialogFactory::Open, native.Get(), services, IID_PPV_ARGS(&dialog));
        Check(hr == S_OK && dialog, "create isolated retry wrapper without registered override");
        if (!dialog) continue;
        Check(Configure(dialog.Get(), folder), "configure resolve retry fixture");
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && resolves == 1 &&
            counts.native == 1 && counts.bridge == 0 && validations == 0,
            throw_first ? "resolver exception falls back once without using partial services" :
                          "resolver not ready falls back once without using partial services");
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && resolves == 2 &&
            counts.native == 2 && counts.bridge == 0 && validations == 1,
            "same dialog retries resolver but still rejects unverified authorization");
        authorized = true;
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && resolves == 2 &&
            counts.native == 2 && counts.bridge == 1 && validations == 2,
            "recovered dialog bridges only after current validation succeeds");
        authorized = false;
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) &&
            counts.native == 3 && counts.bridge == 1 && validations == 3,
            "successful binding does not bypass later authorization revocation");
        Check(begins == 4 && ends == 4, "retry retains one begin and end observation per Show");
    }
}
void ShowDiagnostics(const std::filesystem::path& folder, const std::filesystem::path& fixture) {
    const auto make_isolated = [](const FileDialogBridgeServices& services) {
        using Entry = HRESULT (WINAPI*)(REFCLSID, REFIID, void**);
        static const auto module = LoadLibraryExW(L"comdlg32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        static const auto entry = module ? reinterpret_cast<Entry>(GetProcAddress(module, "DllGetClassObject")) : nullptr;
        ComPtr<IClassFactory> factory;
        ComPtr<IFileDialog> native, dialog;
        HRESULT hr = entry ? entry(CLSID_FileOpenDialog, IID_PPV_ARGS(&factory)) : HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
        if (SUCCEEDED(hr)) hr = factory->CreateInstance(nullptr, IID_PPV_ARGS(&native));
        if (SUCCEEDED(hr)) hr = WrapNativeFileDialog(DialogFactory::Open, native.Get(), services, IID_PPV_ARGS(&dialog));
        Check(hr == S_OK && dialog, "isolated system factory creates diagnostic wrapper");
        return dialog;
    };
    for (const bool verified : {false, true}) {
        Counters counts;
        auto services = Services(counts, verified);
        std::vector<std::pair<bool, FileDialogShowObservation>> observations;
        IFileDialog* active = nullptr;
        services.observe_show = [&](bool begin, const FileDialogShowObservation& value) {
            observations.emplace_back(begin, value);
            if (begin && active) Check(active->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_BUSY), "diagnostic reentry cannot start another Show");
            throw std::bad_alloc();
        };
        auto dialog = make_isolated(services); active = dialog.Get();
        if (!dialog) continue;
        Check(Configure(dialog.Get(), folder), "configure per-Show diagnostic fixture");
        const HRESULT first = dialog->Show(nullptr), second = dialog->Show(nullptr);
        Check(first == HRESULT_FROM_WIN32(ERROR_CANCELLED) && second == first && observations.size() == 4,
            "throwing lifecycle callbacks preserve exactly two terminal Shows");
        if (observations.size() == 4) {
            Check(observations[0].first && !observations[1].first && observations[2].first && !observations[3].first &&
                observations[0].second.sequence == 1 && observations[1].second.sequence == 1 &&
                observations[2].second.sequence == 2 && observations[3].second.sequence == 2,
                "begin and terminal correlate by non-reused object Show sequence");
            Check(observations[1].second.native_fallback == !verified && observations[1].second.provider_started == verified &&
                !observations[1].second.ui_shown.has_value() && !observations[1].second.accepted_result,
                "native and basic bridge do not invent UI_SHOWN or acceptance");
        }
    }
    {
        Counters counts;
        auto services = Services(counts, true);
        std::vector<FileDialogShowObservation> terminals;
        services.observe_show = [&](bool begin, const FileDialogShowObservation& value) { if (!begin) terminals.push_back(value); };
        counts.result = wire::Status::Accepted; counts.paths = {U16(fixture)};
        auto dialog = make_isolated(services);
        if (!dialog) return;
        Check(Configure(dialog.Get(), folder), "configure accepted then cancelled diagnostic fixture");
        Check(dialog->Show(nullptr) == S_OK, "diagnostic fixture materializes accepted Shell result");
        counts.result = wire::Status::Cancelled;
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED), "diagnostic fixture second Show cancels");
        counts.result = wire::Status::Failed;
        Check(FAILED(dialog->Show(nullptr)), "diagnostic fixture bridge failure stays terminal");
        Check(terminals.size() == 3 && terminals[0].accepted_result && !terminals[1].accepted_result && !terminals[2].accepted_result &&
            terminals[2].provider_started && !terminals[2].native_fallback && counts.native == 0,
            "cancel and failure never inherit prior result or replay native Show");
    }
    {
        Counters counts;
        auto services = Services(counts, false);
        FileDialogShowObservation terminal;
        services.show_native = [&](IFileDialog*, HWND) { ++counts.native; return S_OK; };
        services.observe_show = [&](bool begin, const FileDialogShowObservation& value) { if (!begin) terminal = value; };
        auto dialog = make_isolated(services);
        if (!dialog) return;
        Check(Configure(dialog.Get(), folder) && dialog->Show(nullptr) == S_OK && terminal.native_fallback && !terminal.accepted_result,
            "native S_OK is never Pulse result acceptance");
    }
    {
        Counters counts; unsigned begins = 0, ends = 0;
        FileDialogBridgeServices services;
        services.observe_show = [&](bool begin, const FileDialogShowObservation&) { begin ? ++begins : ++ends; };
        services.resolve_on_show = [&](FileDialogBridgeServices& resolved) { resolved = Services(counts, true); return true; };
        auto dialog = make_isolated(services);
        if (!dialog) return;
        Check(Configure(dialog.Get(), folder) && dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && begins == 1 && ends == 1,
            "deferred binding preserves original per-Show diagnostic observer");
    }
}
void YjkParameters(const std::filesystem::path& folder, const std::filesystem::path& fixture) {
    for (const auto factory : {DialogFactory::Open, DialogFactory::Save}) {
        for (const bool replace_name : {false, true}) {
            Counters counts;
            auto services = Services(counts, true);
            services.prefer_bridge = true;
            services.access_policy = AccessPolicy::LocalOpenV1; services.save_access_policy = AccessPolicy::LocalSaveV1;
            auto dialog = Make(services, factory);
            Check(Configure(dialog.Get(), folder, factory), "configure local-policy native-backed YJK dialog");
            if (replace_name) Check(dialog->SetFileName(L"obsolete?.txt") == S_OK, "native accepts intermediate filename before replacement");
            Check(dialog->SetFileName(fixture.c_str()) == S_OK, "native accepts absolute caller filename");
            const HRESULT hr = dialog->Show(nullptr);
            Check(hr == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.bridge == 1 && counts.native == 0 &&
                counts.last && counts.last->filename == U16(fixture),
                "absolute filename uses final native evidence and reaches provider without splitting caller state", hr);
        }
    }
    for (const auto extension : {L"yjk", L"tar.gz", L".yjk"}) {
        Counters counts;
        auto services = Services(counts, true);
        services.prefer_bridge = true;
        services.save_access_policy = AccessPolicy::LocalSaveV1;
        auto dialog = Make(services, DialogFactory::Save);
        Check(Configure(dialog.Get(), folder, DialogFactory::Save) &&
            dialog->SetDefaultExtension(extension) == S_OK && dialog->SetFileName(L"result") == S_OK,
            "configure native save extension before filename");
        const HRESULT hr = dialog->Show(nullptr);
        Check(hr == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.bridge == 1 && counts.native == 0 &&
            counts.last && counts.last->default_extension == std::u16string(extension, extension + wcslen(extension)),
            "save extension including internal dot reaches native-default-capable provider", hr);
    }
    {
        Counters counts;
        auto services = Services(counts, true);
        services.prefer_bridge = true;
        services.access_policy = AccessPolicy::LocalOpenV1;
        std::string diagnostic;
        services.on_native_reason = [&](const char* text, const IID*) {
            if (std::string_view(text).starts_with("contract-input-shape")) diagnostic = text;
        };
        auto dialog = Make(services);
        Check(Configure(dialog.Get(), folder) && dialog->SetFileName(L"confidential?.txt") == S_OK,
            "configure unsupported wildcard filename");
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.native == 1 && counts.bridge == 0 &&
            diagnostic.find("shape=0x") != std::string::npos && diagnostic.find("confidential") == std::string::npos &&
            diagnostic.find(".txt") == std::string::npos,
            "unsupported input retains native route and reports shape without caller text");
    }
}

}
int main(int argc, char** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    const auto initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized)) return 2;
    const auto folder = std::filesystem::absolute(L"bench_data") / (L"dialog-wrapper-" + std::to_wstring(GetCurrentProcessId()));
    if (!CreateDirectoryW(folder.c_str(), nullptr)) { CoUninitialize(); return 2; }
    const auto fixture = folder / L"selected.txt";
    std::ofstream(fixture) << "wrapper fixture";
    if (argc == 2 && std::string_view(argv[1]) == "--yjk-parameters") {
        std::cout << std::unitbuf; YjkParameters(folder, fixture);
        Check(DeleteFileW(fixture.c_str()) != FALSE && RemoveDirectoryW(folder.c_str()) != FALSE, "YJK parameter fixtures cleaned up");
        CoUninitialize(); std::cout << "YJK_WRAPPER checks=" << checks << " failures=" << failures << '\n'; return failures ? 1 : 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--navigation-root") {
        std::cout << std::unitbuf;
        NavigationRootFallback(folder);
        NavigationRootRejectedProbe(folder, fixture);
        Check(DeleteFileW(fixture.c_str()) != FALSE && RemoveDirectoryW(folder.c_str()) != FALSE, "navigation root fixtures cleaned up");
        CoUninitialize();
        std::cout << "Checks: " << checks << ", failures: " << failures << '\n';
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--save-as-item") {
        std::cout << std::unitbuf; SaveAsItemRouting(folder, fixture);
        Check(DeleteFileW(fixture.c_str()) != FALSE && RemoveDirectoryW(folder.c_str()) != FALSE, "SaveAsItem routing fixtures cleaned up");
        CoUninitialize(); std::cout << "Checks: " << checks << ", failures: " << failures << '\n'; return failures ? 1 : 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--resolve-retry") {
        std::cout << std::unitbuf; ResolveRetry(folder);
        Check(DeleteFileW(fixture.c_str()) != FALSE && RemoveDirectoryW(folder.c_str()) != FALSE, "resolve retry fixtures cleaned up");
        CoUninitialize(); std::cout << "Checks: " << checks << ", failures: " << failures << '\n'; return failures ? 1 : 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--show-diagnostics") {
        std::cout << std::unitbuf;
        ShowDiagnostics(folder, fixture);
        Check(DeleteFileW(fixture.c_str()) != FALSE && RemoveDirectoryW(folder.c_str()) != FALSE, "diagnostic fixtures cleaned up");
        CoUninitialize();
        std::cout << "Checks: " << checks << ", failures: " << failures << '\n';
        return failures ? 1 : 0;
    }
    {
        Counters counts; bool mapped_zero = false;
        auto services = Services(counts, true);
        services.validation_verified = [&](const ContractDecision& decision) {
            mapped_zero = decision.request && std::get<wire::Request>(decision.request->body).filter_index == 0;
            return mapped_zero;
        };
        auto dialog = Make(services);
        const COMDLG_FILTERSPEC all_files{L"All files", L"*.*"};
        Check(Configure(dialog.Get(), folder) && dialog->SetFileTypes(1, &all_files) == S_OK,
            "configure real-native-backed single All files filter");
        const HRESULT set_zero = dialog->SetFileTypeIndex(0);
        UINT observed_index = 0;
        const HRESULT get_index = dialog->GetFileTypeIndex(&observed_index);
        Check(set_zero == S_OK && get_index == S_OK && observed_index == 1,
            "wrapper preserves real native Set0 success and separately observed Get1", set_zero);
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && mapped_zero && counts.bridge == 1 && counts.native == 0,
            "real native normalized index maps to zero-based bridge filter");
    }
    for (const HRESULT getter_result : {E_ACCESSDENIED, S_FALSE}) {
        ComPtr<IFileOpenDialog> native;
        const auto created = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&native));
        Check(created == S_OK && native, "create real native getter-failure fixture", created);
        if (!native) continue;
        ComPtr<IFileOpenDialog> restricted; restricted.Attach(new RestrictedOpen(native, E_NOINTERFACE, getter_result));
        Counters counts; ComPtr<IFileDialog> dialog;
        const auto wrapped = WrapNativeFileDialog(DialogFactory::Open, restricted.Get(), Services(counts, true), IID_PPV_ARGS(&dialog));
        const COMDLG_FILTERSPEC all_files{L"All files", L"*.*"};
        Check(wrapped == S_OK && dialog && Configure(dialog.Get(), folder) && dialog->SetFileTypes(1, &all_files) == S_OK,
            "configure failed-observation wrapper fixture", wrapped);
        if (!dialog) continue;
        Check(dialog->SetFileTypeIndex(0) == S_OK, "failed or non-S_OK getter cannot alter original native setter HRESULT");
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.native == 1 && counts.bridge == 0,
            "getter output written alongside failure is not evidence for normalizing zero");
    }
    for (const bool verified : {false, true}) {
        Counters counts;
        auto services = Services(counts, verified);
        unsigned observed = 0;
        services.observe_contract = [&](const ContractDecision& decision, bool native_only, bool shown, size_t subscriptions) {
            ++observed;
            Check(decision.disposition == Disposition::Prepared && !native_only && !shown && subscriptions == 0,
                "diagnostic observes original eligibility without changing it");
            throw std::bad_alloc();
        };
        auto dialog = Make(services);
        Check(Configure(dialog.Get(), folder), "configure diagnostic exception regression");
        const auto hr = dialog->Show(nullptr);
        Check(observed == 1 && hr == HRESULT_FROM_WIN32(ERROR_CANCELLED) &&
              counts.bridge == (verified ? 1 : 0) && counts.native == (verified ? 0 : 1),
              "diagnostic exception preserves exactly one chosen Show path", hr);
    }
    {
        Counters counts;
        auto dialog = Make(Services(counts, false));
        ComPtr<IFileOpenDialog> open;
        ComPtr<IModalWindow> modal;
        ComPtr<IUnknown> first, second, third;
        const HRESULT open_hr = dialog.As(&open), modal_hr = dialog.As(&modal);
        dialog.As(&first);
        if (open) open.As(&second);
        if (modal) modal.As(&third);
        Check(SUCCEEDED(open_hr) && SUCCEEDED(modal_hr) && first.Get() == second.Get() && first.Get() == third.Get(), "IUnknown identity is stable across Open/Dialog/Modal");
        ComPtr<IFileSaveDialog> save;
        Check(dialog.As(&save) == E_NOINTERFACE && !save, "Open factory does not expose Save identity");
        ComPtr<IFileDialogCustomize> customize;
        ComPtr<IUnknown> custom_identity;
        const auto custom_hr = dialog.As(&customize);
        if (customize) customize.As(&custom_identity);
        Check(SUCCEEDED(custom_hr) && custom_identity.Get() == first.Get(), "Customize preserves wrapper controlling identity");
        Check(dialog->QueryInterface(IID_IUnknown, nullptr) == E_POINTER, "QI null output rejected");
        const ULONG incremented = dialog->AddRef();
        Check(dialog->Release() + 1 == incremented, "explicit AddRef Release balances wrapper references");
    }
    {
        Counters counts;
        auto dialog = Make(Services(counts, false), DialogFactory::Save);
        ComPtr<IFileSaveDialog> save;
        ComPtr<IUnknown> a, b;
        Check(SUCCEEDED(dialog.As(&save)) && save, "Save factory exposes Save interface");
        dialog.As(&a); save.As(&b);
        Check(a.Get() == b.Get(), "Save interface has same controlling unknown");
        ComPtr<IFileDialogCustomize> customize; ComPtr<IUnknown> custom_identity;
        const auto custom_hr = dialog.As(&customize);
        if (customize) customize.As(&custom_identity);
        Check(SUCCEEDED(custom_hr) && custom_identity.Get() == a.Get(), "Save Customize shares controlling unknown");
        ComPtr<IFileOpenDialog> open;
        Check(dialog.As(&open) == E_NOINTERFACE, "Save factory does not expose Open identity");
    }
    {
        auto token = std::make_shared<int>(1);
        std::weak_ptr<int> weak = token;
        Counters counts;
        auto services = Services(counts, false);
        services.validation_verified = [token](const ContractDecision&) { return false; };
        auto dialog = Make(services);
        services.validation_verified = {}; token.reset();
        Check(!weak.expired(), "wrapper retains service lifetime");
        dialog.Reset();
        Check(weak.expired(), "last Release destroys owned services");
    }
    {
        Counters counts;
        auto dialog = Make(Services(counts, false));
        Check(Configure(dialog.Get(), folder), "configure supported request without validation certification");
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.native == 1 && counts.bridge == 0,
            "default validation gate keeps native Show");
    }
    for (const auto factory : {DialogFactory::Open, DialogFactory::Save}) {
        Counters counts;
        auto services = Services(counts, false);
        FILEOPENDIALOGOPTIONS expected_options = 0;
        bool received_contract = false;
        services.validation_verified = [&](const ContractDecision& decision) {
            received_contract = decision.effective_options && *decision.effective_options == expected_options &&
                decision.validation_category == (factory == DialogFactory::Open ? ValidationCategory::DefaultOpen : ValidationCategory::DefaultSave) &&
                decision.required_runtime_checks == (NativeValidationParity | ShellResultContract) &&
                decision.disposition == Disposition::Prepared && decision.request.has_value();
            return false; // Receiving the full context does not certify parity.
        };
        auto dialog = Make(services, factory);
        Check(Configure(dialog.Get(), folder, factory) && SUCCEEDED(dialog->GetOptions(&expected_options)),
            "configure original options for runtime policy context");
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && received_contract && counts.native == 1 && counts.bridge == 0,
            "runtime gate receives native options category and obligations and can retain native Show");
    }
    {
        Counters counts;
        auto dialog = Make(Services(counts, true));
        Configure(dialog.Get(), folder);
        Check(SUCCEEDED(dialog->SetTitle(L"Native custom title")), "unsupported title mirrors native setter");
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.native == 1 && counts.bridge == 0,
            "unsupported settings fall back before bridge starts");
    }
    {
        Counters counts;
        auto dialog = Make(Services(counts, true));
        Configure(dialog.Get(), folder);
        DWORD cookie = 99;
        ComPtr<IFileDialog> native;
        const auto native_created = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&native));
        DWORD native_cookie = 99;
        const auto expected = SUCCEEDED(native_created) ? native->Advise(nullptr, &native_cookie) : native_created;
        const auto advised = dialog->Advise(nullptr, &cookie);
        Check(SUCCEEDED(native_created) && advised == expected && cookie == native_cookie, "invalid event subscription preserves native HRESULT and cookie semantics");
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.native == 1 && counts.bridge == 0,
            "event use prevents custom bridge Show");
    }
    {
        Counters counts;
        auto dialog = Make(Services(counts, true));
        Configure(dialog.Get(), folder);
        const COMDLG_FILTERSPEC filter{L"All", L"*.*"};
        Check(SUCCEEDED(dialog->SetFileTypes(1, &filter)), "first native SetFileTypes succeeds");
        Check(FAILED(dialog->SetFileTypes(1, &filter)), "native duplicate SetFileTypes failure is not hidden");
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.native == 1 && counts.bridge == 0,
            "failed setter trace keeps native path");
    }
    {
        Counters counts;
        auto dialog = Make(Services(counts, true));
        Configure(dialog.Get(), folder);
        const auto hr = dialog->Show(nullptr);
        Check(hr == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.bridge == 1 && counts.native == 0, "bridge cancellation is terminal with no native replay", hr);
        ComPtr<IShellItem> item;
        Check(FAILED(dialog->GetResult(&item)) && !item, "cancel leaves no successful result");
    }
    {
        Counters counts; counts.result = wire::Status::Unsupported;
        auto dialog = Make(Services(counts, true)); Configure(dialog.Get(), folder);
        Check(dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.bridge == 1 && counts.native == 1,
            "pre-UI host Unsupported falls back cleanly to native dialog");
    }
    {
        // Cursor / Electron "Open Folder" shape: FOS_PICKFOLDERS | FOS_ALLOWMULTISELECT + title + ok label + ignored SetFileTypes.
        Counters counts; counts.result = wire::Status::Accepted; counts.paths = {U16(folder)};
        auto services = Services(counts, true); services.prefer_bridge = true;
        services.access_policy = AccessPolicy::LocalOpenV1;
        auto dialog = Make(services, DialogFactory::Open);
        ComPtr<IShellItem> initial;
        SHCreateItemFromParsingName(folder.c_str(), nullptr, IID_PPV_ARGS(&initial));
        dialog->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_ALLOWMULTISELECT | FOS_FILEMUSTEXIST);
        dialog->SetFileName(L"");
        dialog->SetTitle(L"Open Folder");
        dialog->SetOkButtonLabel(L"Select");
        const COMDLG_FILTERSPEC ignored_filter{L"All", L"*.*"};
        (void)dialog->SetFileTypes(1, &ignored_filter);
        dialog->SetFolder(initial.Get());
        const auto hr = dialog->Show(nullptr);
        Check(hr == S_OK && counts.bridge == 1 && counts.native == 0 && counts.last &&
            counts.last->operation == wire::Operation::PickFolder &&
            (counts.last->options & wire::AllowMultiSelect) != 0,
            "Cursor/Electron multiselect folder dialog routes cleanly through pulse.exe bridge", hr);
    }
    {
        // pulse.exe route: a basic local Save with a caller title crosses the
        // pipe with local-save access and labels, with no in-process provider.
        Counters counts; counts.result = wire::Status::Accepted; counts.paths = {U16(folder / L"bridge-save.txt")};
        auto services = Services(counts, true); services.prefer_bridge = true; services.save_access_policy = AccessPolicy::LocalSaveV1;
        auto dialog = Make(services, DialogFactory::Save); Configure(dialog.Get(), folder, DialogFactory::Save);
        dialog->SetFileName(L"bridge-save"); dialog->SetTitle(L"Export");
        const auto hr = dialog->Show(nullptr);
        const bool carried = counts.last && (counts.last->required_capabilities & wire::LocalSaveAccessV1) &&
            (counts.last->options & wire::ValidateLocalSaveAccessV1) && (counts.last->required_capabilities & wire::DialogLabels) &&
            (counts.last->label_flags & wire::LabelTitle) && counts.last->title == u"Export";
        Check(hr == S_OK && counts.bridge == 1 && counts.native == 0 && carried, "basic local save goes to pulse.exe with access and labels", hr);
        PWSTR name = nullptr;
        Check(SUCCEEDED(dialog->GetFileName(&name)) && name && std::wstring(name) == L"bridge-save.txt", "pulse.exe save result is the dialog result");
        CoTaskMemFree(name);
    }
    {
        // A target the host would decline is checked before the pipe, so the
        // terminal host answer is never reached: without a provider, native.
        Counters counts; counts.result = wire::Status::Accepted; counts.paths = {U16(folder / L"x.txt")};
        auto services = Services(counts, true); services.prefer_bridge = true; services.save_access_policy = AccessPolicy::LocalSaveV1;
        auto dialog = Make(services, DialogFactory::Save); Configure(dialog.Get(), folder, DialogFactory::Save);
        dialog->SetFileName(L"CON");
        dialog->Show(nullptr);
        Check(counts.bridge == 0 && counts.native == 1, "unresolvable save target stays off the pipe");
    }
    {
        // Without the preference a local Save keeps its previous route.
        Counters counts; counts.result = wire::Status::Accepted; counts.paths = {U16(folder / L"bridge-save.txt")};
        auto services = Services(counts, true); services.save_access_policy = AccessPolicy::LocalSaveV1;
        auto dialog = Make(services, DialogFactory::Save); Configure(dialog.Get(), folder, DialogFactory::Save);
        dialog->SetFileName(L"bridge-save");
        dialog->Show(nullptr);
        Check(counts.bridge == 0 && counts.native == 1, "local save without pulse.exe preference is unchanged");
    }
    {
        // Deferred provider: a basic pulse.exe Show never loads the in-process UI.
        Counters counts; counts.result = wire::Status::Accepted; counts.paths = {U16(folder / L"bridge-save.txt")};
        int loads = 0;
        auto services = Services(counts, true); services.prefer_bridge = true; services.save_access_policy = AccessPolicy::LocalSaveV1;
        services.load_inprocess_provider = [&loads] { ++loads; return std::shared_ptr<const FileDialogInprocessProvider>{}; };
        auto dialog = Make(services, DialogFactory::Save); Configure(dialog.Get(), folder, DialogFactory::Save);
        dialog->SetFileName(L"bridge-save");
        const auto hr = dialog->Show(nullptr);
        Check(hr == S_OK && counts.bridge == 1 && loads == 0, "basic pulse.exe dialog never loads the in-process provider", hr);
    }
    {
        // A dialog the host cannot carry (a captured place) loads the provider
        // once at Show; an unavailable provider keeps that Show native.
        Counters counts; int loads = 0;
        auto services = Services(counts, true); services.prefer_bridge = true;
        services.load_inprocess_provider = [&loads] { ++loads; return std::shared_ptr<const FileDialogInprocessProvider>{}; };
        auto dialog = Make(services); Configure(dialog.Get(), folder);
        ComPtr<IShellItem> place;
        const bool placed = SUCCEEDED(CreatePickerShellItem(wire::Operation::PickFolder, folder.wstring(), &place)) &&
            SUCCEEDED(dialog->AddPlace(place.Get(), FDAP_TOP));
        dialog->Show(nullptr);
        Check(placed && loads == 1 && counts.bridge == 0 && counts.native == 1, "non-basic dialog loads the provider on demand, native when unavailable");
    }
    {
        // A dialog already bound to native never loads the in-process UI.
        Counters counts; int loads = 0;
        auto services = Services(counts, true); services.prefer_bridge = true;
        services.load_inprocess_provider = [&loads] { ++loads; return std::shared_ptr<const FileDialogInprocessProvider>{}; };
        auto dialog = Make(services);
        dialog->SetOptions(DefaultDialogOptions(DialogFactory::Open) | FOS_FORCEFILESYSTEM | FOS_DONTADDTORECENT | FOS_ALLNONSTORAGEITEMS);
        dialog->Show(nullptr);
        Check(loads <= 1 && counts.native == 1 && counts.bridge == 0, "unsupported native options stay native");
    }
    {
        Counters counts; counts.result = wire::Status::Accepted; counts.paths = {U16(fixture)};
        auto dialog = Make(Services(counts, true)); Configure(dialog.Get(), folder);
        const auto hr = dialog->Show(nullptr);
        Check(SUCCEEDED(hr) && counts.bridge == 1 && counts.native == 0, "accepted bridge returns real Shell result", hr);
        ComPtr<IShellItem> item;
        Check(SUCCEEDED(dialog->GetResult(&item)) && item, "GetResult owns valid Shell item");
        PWSTR name = nullptr;
        Check(SUCCEEDED(dialog->GetFileName(&name)) && name && std::wstring(name) == L"selected.txt", "post-bridge filename comes from accepted result");
        CoTaskMemFree(name);
        ComPtr<IFileOpenDialog> open; dialog.As(&open);
        ComPtr<IShellItemArray> items; DWORD count = 0;
        const auto results_hr = open->GetResults(&items);
        Check(SUCCEEDED(results_hr) && items && SUCCEEDED(items->GetCount(&count)) && count == 1, "Open GetResults owns Shell array");
    }
    {
        Counters counts; counts.result = wire::Status::Accepted; counts.paths = {U16(fixture), U16(fixture)};
        auto dialog = Make(Services(counts, true)); Configure(dialog.Get(), folder, DialogFactory::Open, true);
        Check(SUCCEEDED(dialog->Show(nullptr)), "multi-selection result built");
        ComPtr<IShellItem> item;
        Check(FAILED(dialog->GetResult(&item)) && !item, "multi-selection does not misreport first item as single result");
    }
    {
        Counters counts; counts.result = wire::Status::Accepted; counts.paths = {U16(folder / L"missing.txt")};
        auto dialog = Make(Services(counts, true)); Configure(dialog.Get(), folder);
        const auto hr = dialog->Show(nullptr);
        Check(FAILED(hr) && counts.bridge == 1 && counts.native == 0, "result materialization failure never repeats Show", hr);
        ComPtr<IShellItem> item;
        Check(FAILED(dialog->GetResult(&item)) && !item, "failed result build cannot expose partial success");
    }
    {
        Counters counts; counts.result = wire::Status::Accepted; counts.paths = {U16(folder / L"new-save.txt")};
        auto dialog = Make(Services(counts, true), DialogFactory::Save); Configure(dialog.Get(), folder, DialogFactory::Save);
        dialog->SetFileName(L"new-save.txt");
        const auto hr = dialog->Show(nullptr);
        Check(SUCCEEDED(hr) && !std::filesystem::exists(folder / L"new-save.txt") && counts.native == 0,
            "Save result builds without creating file or native replay", hr);
    }
    {
        Counters counts;
        auto services = Services(counts, true);
        IFileDialog* active = nullptr;
        services.run_bridge = [&](const wire::Message& request, HWND, HANDLE cancel) {
            ++counts.bridge;
            Check(active->SetFileName(L"late.txt") == E_UNEXPECTED, "setter during bridge cannot silently mutate only native state");
            ComPtr<IFileDialog2> active2; active->QueryInterface(IID_PPV_ARGS(&active2));
            Check(active2 && active2->SetCancelButtonLabel(L"Late") == E_UNEXPECTED && active2->SetNavigationRoot(nullptr) == E_UNEXPECTED,
                "IFileDialog2 setters during bridge cannot silently change native-only state");
            Check(active->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_BUSY), "reentrant Show rejected");
            Check(active->Close(E_ABORT) == S_OK && WaitForSingleObject(cancel, 0) == WAIT_OBJECT_0, "Close signals active bridge cancellation");
            wire::Response response; response.status = wire::Status::Cancelled;
            return wire::Message{request.request_id, response};
        };
        auto dialog = Make(services); active = dialog.Get(); Configure(active, folder);
        Check(dialog->Show(nullptr) == E_ABORT && counts.bridge == 1 && counts.native == 0, "Close HRESULT preserved without replay");
        HRESULT wrong_thread = S_OK;
        std::thread worker([&] { wrong_thread = dialog->SetFileName(L"cross-thread.txt"); }); worker.join();
        Check(wrong_thread == RPC_E_WRONG_THREAD, "STA-affine setter rejects cross-thread use");
    }
    for (auto factory : {DialogFactory::Open, DialogFactory::Save}) {
        Counters counts;
        auto dialog = Make(Services(counts, true), factory);
        Check(Configure(dialog.Get(), folder, factory), "configure IFileDialog2 identity fixture");
        ComPtr<IFileDialog2> dialog2, native2; ComPtr<IFileDialog> native;
        CoCreateInstance(factory == DialogFactory::Open ? CLSID_FileOpenDialog : CLSID_FileSaveDialog,
            nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&native));
        const auto native_hr = native.As(&native2), wrapper_hr = dialog.As(&dialog2);
        ComPtr<IUnknown> first, second; dialog.As(&first); if (dialog2) dialog2.As(&second);
        Check(wrapper_hr == native_hr && SUCCEEDED(wrapper_hr) && dialog2 && first.Get() == second.Get(),
            "Open and Save IFileDialog2 capability matches native and preserves controlling identity", wrapper_hr);
        if (!dialog2 || !native2) continue;
        FILEOPENDIALOGOPTIONS base_options = 0;
        Check(SUCCEEDED(dialog2->GetOptions(&base_options)), "IFileDialog2 inherited methods dispatch through wrapper");
        const auto label_hr = dialog2->SetCancelButtonLabel(L"Leave");
        Check(label_hr == native2->SetCancelButtonLabel(L"Leave"), "Cancel label preserves native HRESULT");
        Check(dialog2->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.native == 1 && counts.bridge == 0,
            "Cancel label customization forces native before Show");
        HRESULT thread_hr = S_OK;
        std::thread worker([&] { thread_hr = dialog2->SetCancelButtonLabel(L"Wrong thread"); }); worker.join();
        Check(thread_hr == RPC_E_WRONG_THREAD, "IFileDialog2 setter enforces creating STA");
    }
    NavigationRootFallback(folder);
    {
        Counters counts;
        auto dialog = Make(Services(counts, true)); Configure(dialog.Get(), folder);
        ComPtr<IFileDialog2> dialog2; dialog.As(&dialog2);
        Check(dialog2 && dialog2->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.bridge == 1 && counts.native == 0,
            "querying IFileDialog2 alone preserves verified base dialog bridge behavior");
        Check(dialog2 && dialog2->SetCancelButtonLabel(L"Late") == S_OK && dialog2->SetNavigationRoot(nullptr) == E_UNEXPECTED,
            "cancel label is captured for a later Show while unrepresented navigation remains rejected");
    }
    for (const auto capability_hr : {E_NOINTERFACE, E_OUTOFMEMORY}) {
        ComPtr<IFileOpenDialog> native; CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&native));
        ComPtr<IFileOpenDialog> restricted; restricted.Attach(new RestrictedOpen(native, capability_hr));
        Counters counts; ComPtr<IFileDialog> dialog;
        const auto hr = WrapNativeFileDialog(DialogFactory::Open, restricted.Get(), Services(counts, false), IID_PPV_ARGS(&dialog));
        if (capability_hr == E_NOINTERFACE) {
            ComPtr<IFileDialog2> dialog2;
            Check(hr == S_OK && dialog && dialog.As(&dialog2) == E_NOINTERFACE && !dialog2,
                "wrapper does not invent IFileDialog2 when native object lacks capability");
        } else {
            FILEOPENDIALOGOPTIONS options = 0;
            Check(hr == capability_hr && !dialog && SUCCEEDED(restricted->GetOptions(&options)),
                "native capability query error aborts wrapping and preserves caller native object");
        }
    }
    {
        Counters counts;
        auto services = Services(counts, false);
        services.access_policy = AccessPolicy::LocalOpenV1;
        bool checked = false;
        services.validation_verified = [&](const ContractDecision& decision) {
            checked = decision.request && decision.effective_options == DefaultDialogOptions(DialogFactory::Open) &&
                decision.supported_access_policy == AccessPolicy::LocalOpenV1 &&
                decision.validation_category == ValidationCategory::LocalOpenAccessV1 &&
                decision.required_runtime_checks == (SupportedAccessPolicy | ShellResultContract) &&
                !std::get<wire::Request>(decision.request->body).initial_directory.empty();
            return checked;
        };
        auto dialog = Make(services);
        Check(dialog && dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && checked && counts.bridge == 1 && counts.native == 0,
            "opted-in default Open resolves native starting folder before bridge without SetFolder");
        ComPtr<IShellItem> cancelled_item;
        Check(dialog && FAILED(dialog->GetResult(&cancelled_item)) && !cancelled_item, "default Open cancelled bridge has no result");
    }
    {
        Counters counts;
        auto services = Services(counts, false); services.access_policy = AccessPolicy::LocalOpenV1;
        auto dialog = Make(services);
        Check(dialog && dialog->Show(nullptr) == HRESULT_FROM_WIN32(ERROR_CANCELLED) && counts.native == 1 && counts.bridge == 0,
            "local policy opt-in without verifying provider remains native");
    }
    {
        const auto initial = folder / L"initial";
        const bool created = CreateDirectoryW(initial.c_str(), nullptr) != FALSE;
        Check(created, "create owned initial directory distinct from accepted file parent");
        Counters counts; counts.result = wire::Status::Accepted; counts.paths = {U16(fixture)};
        auto services = Services(counts, false); services.access_policy = AccessPolicy::LocalOpenV1;
        services.validation_verified = [&](const ContractDecision& decision) {
            return decision.request && decision.supported_access_policy == AccessPolicy::LocalOpenV1 &&
                decision.required_runtime_checks == (SupportedAccessPolicy | ShellResultContract) &&
                decision.effective_options == (DefaultDialogOptions(DialogFactory::Open) | FOS_DONTADDTORECENT) &&
                std::get<wire::Request>(decision.request->body).initial_directory == U16(initial);
        };
        auto dialog = Make(services);
        ComPtr<IShellItem> initial_item, accepted_folder;
        Check(created && SUCCEEDED(CreatePickerShellItem(wire::Operation::PickFolder, initial.wstring(), &initial_item)) &&
            SUCCEEDED(dialog->SetFolder(initial_item.Get())) &&
            SUCCEEDED(dialog->SetOptions(DefaultDialogOptions(DialogFactory::Open) | FOS_DONTADDTORECENT)),
            "configure owned initial folder with Recent explicitly suppressed");
        Check(dialog && dialog->Show(nullptr) == S_OK && counts.bridge == 1 && counts.native == 0,
            "local bridge accepts result from a different directory");
        PWSTR returned_folder = nullptr;
        const bool matches = dialog && SUCCEEDED(dialog->GetFolder(&accepted_folder)) && accepted_folder &&
            SUCCEEDED(accepted_folder->GetDisplayName(SIGDN_FILESYSPATH, &returned_folder)) &&
            CompareStringOrdinal(returned_folder, -1, folder.c_str(), -1, TRUE) == CSTR_EQUAL;
        Check(matches, "bridge GetFolder returns accepted file parent rather than native initial folder");
        CoTaskMemFree(returned_folder);
        Check(created && RemoveDirectoryW(initial.c_str()) != FALSE, "owned initial directory cleaned");
    }
    {
        // Phase 0 regression: benign Customize probes (RemoveAllControlItems E_NOTIMPL /
        // RemoveControlItem E_INVALIDARG / absent GetControlState E_INVALIDARG) without an
        // inprocess provider must not force native fallback.
        Counters counts; counts.result = wire::Status::Accepted; counts.paths = {U16(fixture)};
        auto services = Services(counts, true);
        auto dialog = Make(services);
        ComPtr<IFileDialogCustomize> customize;
        Check(dialog && SUCCEEDED(dialog.As(&customize)) && customize, "QI Customize without inprocess provider");
        CDCONTROLSTATEF state{};
        Check(customize && customize->RemoveAllControlItems(26409) == E_NOTIMPL &&
              customize->RemoveControlItem(26409, 1) == E_INVALIDARG &&
              customize->GetControlState(26409, &state) == E_INVALIDARG,
              "benign Customize probes preserve native E_NOTIMPL / E_INVALIDARG");
        Check(Configure(dialog.Get(), folder) && dialog->Show(nullptr) == S_OK && counts.bridge == 1 && counts.native == 0,
              "benign Customize probes do not poison bridge routing");
    }
    {
        // Phase 0 regression: bridge Save route propagates allow_missing (FOS_NOTESTFILECREATE)
        // and records ShellItemMaterializeFailed when materialization fails.
        const auto missing_save = folder / L"nonexistent-subdir-notest" / L"out.txt";
        Counters counts; counts.result = wire::Status::Accepted; counts.paths = {U16(missing_save)};
        auto services = Services(counts, true);
        services.save_access_policy = AccessPolicy::LocalSaveV1;
        services.prefer_bridge = true;
        FileDialogShowObservation terminal;
        services.observe_show = [&](bool begin, const FileDialogShowObservation& obs) { if (!begin) terminal = obs; };
        auto dialog = Make(services, DialogFactory::Save);
        ComPtr<IShellItem> folder_item;
        Check(SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), nullptr, IID_PPV_ARGS(&folder_item))),
              "resolve folder item for bridge Save materialization test");
        Check(dialog &&
              SUCCEEDED(dialog->SetOptions(FOS_OVERWRITEPROMPT | FOS_NOREADONLYRETURN | FOS_FORCEFILESYSTEM |
                                           FOS_NOCHANGEDIR | FOS_DONTADDTORECENT | FOS_NOTESTFILECREATE)) &&
              SUCCEEDED(dialog->SetFolder(folder_item.Get())) &&
              SUCCEEDED(dialog->SetFileName(L"out.txt")),
              "configure bridge Save with FOS_NOTESTFILECREATE");
        const HRESULT show_hr = dialog ? dialog->Show(nullptr) : E_FAIL;
        ComPtr<IShellItem> result_item;
        Check(show_hr == S_OK && counts.bridge == 1 && counts.native == 0 &&
              SUCCEEDED(dialog->GetResult(&result_item)) && result_item &&
              terminal.failure_phase == FileDialogShowFailurePhase::None,
              "bridge Save with FOS_NOTESTFILECREATE materializes nonexistent target");
    }
    {
        // Phase 0 regression: materialization failure after bridge acceptance sets failure_phase.
        Counters counts; counts.result = wire::Status::Accepted;
        counts.paths = {U16(folder / L"does-not-exist-open.txt")};
        auto services = Services(counts, true);
        FileDialogShowObservation terminal;
        services.observe_show = [&](bool begin, const FileDialogShowObservation& obs) { if (!begin) terminal = obs; };
        auto dialog = Make(services, DialogFactory::Open);
        Check(Configure(dialog.Get(), folder), "configure Open for materialization failure phase test");
        const HRESULT show_hr = dialog ? dialog->Show(nullptr) : E_FAIL;
        Check(FAILED(show_hr) && terminal.failure_phase == FileDialogShowFailurePhase::ShellItemMaterializeFailed,
              "bridge Open materialization failure reports ShellItemMaterializeFailed");
    }
    {
        // Qt QWindowsDialogThread regression: creator STA configures Open/Save dialog,
        // a dedicated STA thread calls Show() and reads results, then creator STA reads
        // results and reconfigures, while unrelated threads and setters remain rejected.
        Counters counts; counts.result = wire::Status::Accepted; counts.paths = {U16(fixture)};
        auto services = Services(counts, true);
        services.prefer_bridge = true;
        bool handoff_logged = false;
        services.on_native_reason = [&](const char* reason, const IID*) {
            if (reason && std::string_view(reason).starts_with("show-cross-thread-sta-handoff ")) handoff_logged = true;
        };
        auto dialog = Make(services, DialogFactory::Open);
        Check(Configure(dialog.Get(), folder), "configure Open for cross-STA Show bridge test");
        HRESULT pre_show_result_hr = S_OK;
        HRESULT show_hr = E_FAIL;
        HRESULT show_thread_result_hr = E_FAIL, show_thread_results_hr = E_FAIL, show_thread_folder_hr = E_FAIL;
        HRESULT show_thread_name_hr = E_FAIL, show_thread_type_hr = E_FAIL, show_thread_options_hr = E_FAIL;
        HRESULT show_thread_selection_hr = E_FAIL, show_thread_setter_after_hr = S_OK;
        bool show_thread_path_match = false;
        std::thread show_thread([&] {
            if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return;
            ComPtr<IShellItem> early_item;
            pre_show_result_hr = dialog->GetResult(&early_item);
            show_hr = dialog->Show(nullptr);
            ComPtr<IShellItem> result_item, result_folder, current_sel;
            show_thread_result_hr = dialog->GetResult(&result_item);
            if (result_item) {
                PWSTR path = nullptr;
                if (SUCCEEDED(result_item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                    show_thread_path_match = CompareStringOrdinal(path, -1, fixture.c_str(), -1, TRUE) == CSTR_EQUAL;
                    CoTaskMemFree(path);
                }
            }
            ComPtr<IFileOpenDialog> open;
            if (SUCCEEDED(dialog.As(&open))) {
                ComPtr<IShellItemArray> items;
                show_thread_results_hr = open->GetResults(&items);
            }
            show_thread_folder_hr = dialog->GetFolder(&result_folder);
            PWSTR file_name = nullptr;
            show_thread_name_hr = dialog->GetFileName(&file_name);
            CoTaskMemFree(file_name);
            UINT type_index = 0;
            show_thread_type_hr = dialog->GetFileTypeIndex(&type_index);
            FILEOPENDIALOGOPTIONS options = 0;
            show_thread_options_hr = dialog->GetOptions(&options);
            show_thread_selection_hr = dialog->GetCurrentSelection(&current_sel);
            show_thread_setter_after_hr = dialog->SetFileName(L"after-show.txt");
            CoUninitialize();
        });
        show_thread.join();
        Check(pre_show_result_hr == RPC_E_WRONG_THREAD, "cross-STA GetResult before Show stays rejected");
        Check(show_hr == S_OK && counts.bridge == 1 && counts.native == 0 && handoff_logged,
              "cross-STA Show takes over Open bridge route without native fallback", show_hr);
        Check(show_thread_result_hr == S_OK && show_thread_path_match &&
              show_thread_results_hr == S_OK && show_thread_folder_hr == S_OK &&
              show_thread_name_hr == S_OK && show_thread_type_hr == S_OK &&
              show_thread_options_hr == S_OK && show_thread_selection_hr == S_OK,
              "Show STA thread can read results immediately after cross-STA Show returns");
        Check(show_thread_setter_after_hr == RPC_E_WRONG_THREAD,
              "Show STA thread cannot call setters after Show restores affinity to creator STA");
        ComPtr<IShellItem> creator_item, creator_folder;
        PWSTR creator_path = nullptr;
        const HRESULT creator_result_hr = dialog->GetResult(&creator_item);
        const HRESULT creator_display_hr = (SUCCEEDED(creator_result_hr) && creator_item)
            ? creator_item->GetDisplayName(SIGDN_FILESYSPATH, &creator_path) : E_FAIL;
        const bool creator_path_match = SUCCEEDED(creator_display_hr) && creator_path &&
            CompareStringOrdinal(creator_path, -1, fixture.c_str(), -1, TRUE) == CSTR_EQUAL;
        CoTaskMemFree(creator_path);
        const HRESULT creator_folder_hr = dialog->GetFolder(&creator_folder);
        PWSTR creator_folder_path = nullptr;
        const bool creator_folder_ok = SUCCEEDED(creator_folder_hr) && creator_folder &&
            SUCCEEDED(creator_folder->GetDisplayName(SIGDN_FILESYSPATH, &creator_folder_path)) && creator_folder_path &&
            CompareStringOrdinal(creator_folder_path, -1, folder.c_str(), -1, TRUE) == CSTR_EQUAL;
        CoTaskMemFree(creator_folder_path);
        Check(creator_path_match && creator_folder_ok && dialog->SetFileName(L"creator-reuse.txt") == S_OK,
              "creator STA can read results and reconfigure after cross-STA Show", creator_display_hr);
        HRESULT third_thread_result_hr = S_OK;
        std::thread unrelated([&] {
            if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
                ComPtr<IShellItem> item;
                third_thread_result_hr = dialog->GetResult(&item);
                CoUninitialize();
            }
        });
        unrelated.join();
        Check(third_thread_result_hr == RPC_E_WRONG_THREAD,
              "unrelated STA thread cannot read results after cross-STA Show");
    }
    {
        // Cross-STA Save bridge route: Show on dedicated STA thread, read GetResult on Show and creator STA.
        const auto save_target = folder / L"qt-cross-sta-save.txt";
        Counters counts; counts.result = wire::Status::Accepted; counts.paths = {U16(save_target)};
        auto services = Services(counts, true);
        services.save_access_policy = AccessPolicy::LocalSaveV1;
        services.prefer_bridge = true;
        auto dialog = Make(services, DialogFactory::Save);
        ComPtr<IShellItem> folder_item;
        Check(SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), nullptr, IID_PPV_ARGS(&folder_item))) &&
              SUCCEEDED(dialog->SetOptions(FOS_OVERWRITEPROMPT | FOS_NOREADONLYRETURN | FOS_FORCEFILESYSTEM |
                                           FOS_NOCHANGEDIR | FOS_DONTADDTORECENT | FOS_NOTESTFILECREATE)) &&
              SUCCEEDED(dialog->SetFolder(folder_item.Get())) &&
              SUCCEEDED(dialog->SetFileName(L"qt-cross-sta-save.txt")),
              "configure Save dialog for cross-STA bridge test");
        HRESULT show_hr = E_FAIL, show_get_result_hr = E_FAIL;
        bool show_path_match = false;
        std::thread worker([&] {
            if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return;
            show_hr = dialog->Show(nullptr);
            ComPtr<IShellItem> item;
            show_get_result_hr = dialog->GetResult(&item);
            if (item) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                    show_path_match = CompareStringOrdinal(path, -1, save_target.c_str(), -1, TRUE) == CSTR_EQUAL;
                    CoTaskMemFree(path);
                }
            }
            CoUninitialize();
        });
        worker.join();
        ComPtr<IShellItem> creator_item;
        Check(show_hr == S_OK && counts.bridge == 1 && counts.native == 0 &&
              show_get_result_hr == S_OK && show_path_match &&
              dialog->GetResult(&creator_item) == S_OK && creator_item,
              "cross-STA Save bridge Show succeeds and exposes result to Show and creator STA", show_hr);
    }
    {
        // Non-STA threads (uninitialized COM or MTA) calling Show must still be rejected.
        Counters counts; counts.result = wire::Status::Accepted; counts.paths = {U16(fixture)};
        auto services = Services(counts, true);
        auto dialog = Make(services, DialogFactory::Open);
        Check(Configure(dialog.Get(), folder), "configure Open for non-STA Show rejection test");
        HRESULT uninit_hr = S_OK, mta_hr = S_OK;
        std::thread uninit_worker([&] { uninit_hr = dialog->Show(nullptr); });
        uninit_worker.join();
        std::thread mta_worker([&] {
            if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
                mta_hr = dialog->Show(nullptr);
                CoUninitialize();
            }
        });
        mta_worker.join();
        Check(uninit_hr == RPC_E_WRONG_THREAD && mta_hr == RPC_E_WRONG_THREAD &&
              counts.bridge == 0 && counts.native == 0,
              "uninitialized and MTA threads calling Show return RPC_E_WRONG_THREAD");
    }
    {
        // Concurrent Show protection: while Thread B is inside Show, creator STA and another STA
        // receive ERROR_BUSY on Show and RPC_E_WRONG_THREAD on setters/getters without corrupting session.
        Counters counts; counts.result = wire::Status::Accepted; counts.paths = {U16(fixture)};
        auto services = Services(counts, true);
        HANDLE entered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        services.run_bridge = [&](const wire::Message& request, HWND, HANDLE) {
            ++counts.bridge;
            SetEvent(entered);
            WaitForSingleObject(release, 5000);
            wire::Response response;
            response.operation = std::get<wire::Request>(request.body).operation;
            response.status = wire::Status::Accepted;
            response.paths = counts.paths;
            return wire::Message{request.request_id, std::move(response)};
        };
        auto dialog = Make(services, DialogFactory::Open);
        Check(Configure(dialog.Get(), folder), "configure Open for concurrent cross-STA Show mutex test");
        HRESULT worker_show_hr = E_FAIL;
        std::thread worker([&] {
            if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return;
            worker_show_hr = dialog->Show(nullptr);
            CoUninitialize();
        });
        const bool synced = entered && WaitForSingleObject(entered, 5000) == WAIT_OBJECT_0;
        const HRESULT creator_concurrent_show = dialog->Show(nullptr);
        ComPtr<IShellItem> creator_concurrent_item;
        const HRESULT creator_concurrent_get = dialog->GetResult(&creator_concurrent_item);
        const HRESULT creator_concurrent_set = dialog->SetFileName(L"concurrent.txt");
        HRESULT third_concurrent_show = S_OK;
        std::thread third([&] {
            if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
                third_concurrent_show = dialog->Show(nullptr);
                CoUninitialize();
            }
        });
        third.join();
        if (release) SetEvent(release);
        worker.join();
        if (entered) CloseHandle(entered);
        if (release) CloseHandle(release);
        ComPtr<IShellItem> final_item;
        Check(synced && creator_concurrent_show == HRESULT_FROM_WIN32(ERROR_BUSY) &&
              third_concurrent_show == HRESULT_FROM_WIN32(ERROR_BUSY) &&
              creator_concurrent_get == RPC_E_WRONG_THREAD &&
              creator_concurrent_set == RPC_E_WRONG_THREAD &&
              worker_show_hr == S_OK && counts.bridge == 1 &&
              dialog->GetResult(&final_item) == S_OK && final_item,
              "concurrent cross-STA Show returns ERROR_BUSY and preserves active session");
    }
    Check(DeleteFileW(fixture.c_str()) != FALSE && RemoveDirectoryW(folder.c_str()) != FALSE, "wrapper fixtures cleaned up");
    CoUninitialize();
    std::cout << "Checks: " << checks << ", failures: " << failures << '\n';
    return failures ? 1 : 0;
}
