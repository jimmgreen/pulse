#include "file_dialog_wrapper.h"
#include "../common/picker_shell_namespace.h"
#include "picker_shell_results.h"
#include "file_dialog_events.h"
#include "file_dialog_shell_browser.h"
#include "file_dialog_inprocess_session.h"
#include "file_dialog_dynamic_helpers.h"
#include "file_dialog_navigation_root.h"
#include "file_dialog_parameter_shape.h"
#include "file_dialog_client_state.h"
#include "file_dialog_properties.h"
#include "save_as_item_model.h"
#include "../common/picker_navigation.h"
#include "../common/takeover_exclusions.h"
#include "../ipc/picker_client.h"
#include "../ui/file_save_model.h"

#include <shlobj.h>
#include <propsys.h>
#include <propkey.h>
#include <atomic>
#include <cstdio>
#include <algorithm>
#include <new>
#include <map>
#include <wrl/client.h>

namespace pulse::shell_bridge {
namespace {
namespace wire = ipc::picker;
using Microsoft::WRL::ComPtr;
std::string Utf8ForLog(std::u16string_view text, size_t max_chars = 512) {
    if (text.empty()) return {};
    const bool truncated = text.size() > max_chars;
    const std::u16string_view slice = truncated ? text.substr(0, max_chars) : text;
    std::wstring sanitized;
    sanitized.reserve(slice.size());
    for (char16_t ch : slice) {
        if (ch == u'\r') sanitized += L"\\r";
        else if (ch == u'\n') sanitized += L"\\n";
        else if (ch == u'\t') sanitized += L"\\t";
        else if (ch < 32) sanitized += L'?';
        else sanitized.push_back(static_cast<wchar_t>(ch));
    }
    if (truncated) sanitized += L"...";
    const int needed = WideCharToMultiByte(CP_UTF8, 0, sanitized.data(), static_cast<int>(sanitized.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string utf8(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, sanitized.data(), static_cast<int>(sanitized.size()), utf8.data(), needed, nullptr, nullptr);
    return utf8;
}
// The pulse.exe host's pre-UI local-save check (picker_host_mode.cpp), run by
// the caller so a target the host would decline never crosses the pipe.
bool BridgeAcceptsLocalSaveDraft(const wire::Request& body) {
    const auto wide = [](const std::u16string& text) { return std::wstring(text.begin(), text.end()); };
    ui::SaveTargetRequest target;
    target.directory = wide(body.initial_directory);
    target.filename = wide(body.filename);
    for (const auto& filter : body.filters) target.filters.push_back({wide(filter.label), wide(filter.pattern)});
    target.filter_index = body.filter_index;
    target.default_extension = wide(body.default_extension);
    target.native_save_defaults = (body.options & wire::SaveNativeDefaults) != 0;
    target.no_test_file_create = (body.options & wire::SaveNoTestFileCreate) != 0;
    target.require_existing_save_parent = (body.options & wire::SaveRequireExistingParent) != 0;
    return static_cast<bool>(ui::PrepareLocalSaveDraft(target));
}
bool IsComputerFolderItem(IShellItem* item) {
    if (!item) return false;
    ComPtr<IShellItem> known;
    int order = 1;
    return SHGetKnownFolderItem(FOLDERID_ComputerFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&known)) == S_OK &&
        item->Compare(known.Get(), SICHINT_CANONICAL, &order) == S_OK && order == 0;
}
bool IsImplicitHomeOrQuickAccessFolder(IShellItem* item) {
    if (!item) return false;
    PWSTR parsing = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &parsing)) || !parsing) return false;
    const bool match =
        _wcsicmp(parsing, L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}") == 0 || // Windows 11 Home
        _wcsicmp(parsing, L"::{679F85CB-0220-4080-B29B-5540CC05AAB6}") == 0;   // Quick Access
    CoTaskMemFree(parsing);
    return match;
}
bool ResolveSingleFolderLibrary(IShellItem* item, ComPtr<IShellItem>& resolved) {
    if (!item) return false;
    ComPtr<IShellLibrary> library;
    if (FAILED(SHLoadLibraryFromItem(item, STGM_READ, IID_PPV_ARGS(&library))) || !library) return false;
    ComPtr<IShellItemArray> folders;
    if (FAILED(library->GetFolders(LFF_ALLITEMS, IID_PPV_ARGS(&folders))) || !folders) return false;
    DWORD count = 0;
    if (FAILED(folders->GetCount(&count)) || count != 1) return false;
    ComPtr<IShellItem> candidate;
    if (FAILED(folders->GetItemAt(0, &candidate)) || !candidate) return false;
    SFGAOF attrs = SFGAO_FILESYSTEM | SFGAO_FOLDER;
    if (FAILED(candidate->GetAttributes(attrs, &attrs)) ||
        (attrs & (SFGAO_FILESYSTEM | SFGAO_FOLDER)) != (SFGAO_FILESYSTEM | SFGAO_FOLDER))
        return false;
    resolved = std::move(candidate);
    return true;
}
bool ResolveLibraryPlaceFolder(IShellItem* item, ComPtr<IShellItem>& resolved) {
    if (!item) return false;
    ComPtr<IShellLibrary> library;
    if (SUCCEEDED(SHLoadLibraryFromItem(item, STGM_READ, IID_PPV_ARGS(&library))) && library) {
        ComPtr<IShellItem> candidate;
        if (SUCCEEDED(library->GetDefaultSaveFolder(DSFT_DETECT, IID_PPV_ARGS(&candidate))) && candidate) {
            SFGAOF attrs = SFGAO_FILESYSTEM | SFGAO_FOLDER;
            if (SUCCEEDED(candidate->GetAttributes(attrs, &attrs)) &&
                (attrs & (SFGAO_FILESYSTEM | SFGAO_FOLDER)) == (SFGAO_FILESYSTEM | SFGAO_FOLDER)) {
                resolved = std::move(candidate);
                return true;
            }
        }
    }
    static constexpr std::pair<const KNOWNFOLDERID*, const KNOWNFOLDERID*> kLibraryMap[] = {
        {&FOLDERID_DocumentsLibrary, &FOLDERID_Documents},
        {&FOLDERID_PicturesLibrary, &FOLDERID_Pictures},
        {&FOLDERID_MusicLibrary, &FOLDERID_Music},
        {&FOLDERID_VideosLibrary, &FOLDERID_Videos},
        {&FOLDERID_Libraries, &FOLDERID_Profile},
    };
    for (const auto& [virtual_id, physical_id] : kLibraryMap) {
        ComPtr<IShellItem> known;
        int order = 1;
        if (SHGetKnownFolderItem(*virtual_id, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&known)) == S_OK &&
            item->Compare(known.Get(), SICHINT_CANONICAL, &order) == S_OK && order == 0) {
            ComPtr<IShellItem> target;
            SFGAOF attrs = SFGAO_FILESYSTEM | SFGAO_FOLDER;
            if (SHGetKnownFolderItem(*physical_id, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&target)) == S_OK &&
                target && SUCCEEDED(target->GetAttributes(attrs, &attrs)) &&
                (attrs & (SFGAO_FILESYSTEM | SFGAO_FOLDER)) == (SFGAO_FILESYSTEM | SFGAO_FOLDER)) {
                resolved = std::move(target);
                return true;
            }
            return false;
        }
    }
    return false;
}
bool IsStaleLocalDirectory(const wchar_t* path) noexcept {
    if (!path || !path[0] || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) return false;
    wchar_t root[4]{path[0], L':', L'\\', L'\0'};
    const UINT drive_type = GetDriveTypeW(root);
    if (drive_type == DRIVE_REMOTE) return false;
    if (drive_type == DRIVE_NO_ROOT_DIR || drive_type == DRIVE_UNKNOWN) return true;
    const DWORD attrs = GetFileAttributesW(path);
    return attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}
bool ResolveExistingFallbackDirectory(std::u16string& output) {
    static constexpr const KNOWNFOLDERID* kFallbacks[] = {
        &FOLDERID_Desktop, &FOLDERID_Documents, &FOLDERID_Profile
    };
    for (const KNOWNFOLDERID* id : kFallbacks) {
        PWSTR known = nullptr;
        if (SHGetKnownFolderPath(*id, KF_FLAG_DEFAULT, nullptr, &known) != S_OK || !known) {
            CoTaskMemFree(known);
            continue;
        }
        const DWORD attrs = GetFileAttributesW(known);
        const bool ok = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (ok) {
            std::u16string copied;
            const size_t len = wcslen(known);
            if (len > 0 && len <= wire::kMaxStringUnits) {
                copied.assign(known, known + len);
                CoTaskMemFree(known);
                output = std::move(copied);
                return true;
            }
        }
        CoTaskMemFree(known);
    }
    return false;
}
bool ResolveExistingAncestorOrFallback(const wchar_t* path, std::u16string& output) {
    if (path && path[0] && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/')) {
        std::wstring candidate(path);
        while (candidate.size() > 3 && (candidate.back() == L'\\' || candidate.back() == L'/')) {
            candidate.pop_back();
        }
        while (candidate.size() >= 3) {
            const DWORD attrs = GetFileAttributesW(candidate.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                candidate.size() <= wire::kMaxStringUnits) {
                output.assign(candidate.begin(), candidate.end());
                return true;
            }
            if (candidate.size() <= 3) break;
            const auto slash = candidate.find_last_of(L"\\/");
            if (slash == std::wstring::npos || slash < 2) break;
            candidate.resize(slash == 2 ? 3 : slash);
        }
    }
    return ResolveExistingFallbackDirectory(output);
}
class FileDialog final : public IFileOpenDialog, public IFileSaveDialog, public IFileDialogCustomize, public IFileDialog2, public IOleWindow, public IObjectWithSite, public IServiceProvider, public IFolderView {
public:
    FileDialog(DialogFactory factory, ComPtr<IFileDialog> native, ComPtr<IFileDialog2> native2, FileDialogBridgeServices services)
        : factory_(factory), native_(std::move(native)), native2_(std::move(native2)), services_(std::move(services)), thread_(GetCurrentThreadId()),
          event_owner_(std::make_shared<detail::FileDialogEventOwner>()) { event_owner_->dialog = Identity(); if (services_.resolve_on_show) ObserveNativeReason("early-wrapper-created"); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** output) override {
        if (!output) return E_POINTER;
        *output = nullptr;
        if (iid == IID_IUnknown || iid == IID_IModalWindow || iid == IID_IFileDialog)
            *output = Identity();
        else if (iid == IID_IFileOpenDialog && factory_ == DialogFactory::Open) *output = static_cast<IFileOpenDialog*>(this);
        else if (iid == IID_IFileSaveDialog && factory_ == DialogFactory::Save) *output = static_cast<IFileSaveDialog*>(this);
        else if (iid == IID_IFileDialog2 && native2_) *output = static_cast<IFileDialog2*>(this);
        else if (iid == IID_IObjectWithSite) {
            ComPtr<IObjectWithSite> site;
            const HRESULT hr = native_.As(&site);
            if (FAILED(hr)) return hr;
            *output = static_cast<IObjectWithSite*>(this);
        }
        else if (iid == IID_IServiceProvider) *output = static_cast<IServiceProvider*>(this);
        else if (iid == IID_IFolderView && (inprocess_ || bridge_result_)) *output = static_cast<IFolderView*>(this);
        else if (iid == IID_IOleWindow) {
            *output = static_cast<IOleWindow*>(this);
        }
        else if (iid == IID_IFileDialogCustomize) {
            ObserveNativeReason("query-interface-customize-only", &iid);
            *output = static_cast<IFileDialogCustomize*>(this);
        }
        else if (iid == kFileDialogPrivateIid) {
            // Refusing this private contract leaves the caller with no dialog at all.
            // Only the known broker keeps Pulse; elsewhere keep the native dialog.
            if (services_.private_interface_passthrough) ObserveNativeReason("query-interface-private-passthrough", &iid);
            else MarkNativeOnly("query-interface-private-native", &iid);
            return native_->QueryInterface(iid, output);
        }
        else { ObserveNativeReason("query-interface-not-supported", &iid); return E_NOINTERFACE; }
        AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE QueryService(REFGUID service, REFIID iid, void** output) override {
        if (!output) return E_POINTER;
        *output = nullptr;
        if (FAILED(Thread())) return RPC_E_WRONG_THREAD;
        ObserveNativeReason("picker-query-service-id", &service);
        ObserveNativeReason("picker-query-service-interface", &iid);
        if (!inprocess_ && !bridge_result_) {
            ComPtr<IServiceProvider> provider;
            HRESULT hr = native_.As(&provider);
            return FAILED(hr) ? hr : provider->QueryService(service, iid, output);
        }
        // The hidden native dialog has no live selection while Pulse owns the UI.
        // Open dialogs must answer this too: QQ 9.9 reads a Send File selection
        // through SID_STopLevelBrowser -> IShellBrowser -> active view -> Items,
        // never through GetResults, so a refused browser leaves it with nothing.
        if (service == SID_STopLevelBrowser && (iid == IID_IShellBrowser || iid == IID_IUnknown) &&
            factory_ == DialogFactory::Open) {
            auto* browser = new (std::nothrow) detail::FileDialogShellBrowser(
                event_owner_, show_sequence_,
                [](IFileDialog* owner, uint64_t sequence) noexcept {
                    auto* self = static_cast<FileDialog*>(static_cast<IFileOpenDialog*>(owner));
                    const bool live = self->inprocess_ && !self->inprocess_->Closed();
                    const bool valid = sequence == self->show_sequence_ && (live || self->bridge_result_);
                    return valid ? S_OK : CO_E_OBJNOTCONNECTED;
                },
                [](IFileDialog* owner, BOOL fallback, IShellItemArray** items) noexcept {
                    auto* self = static_cast<FileDialog*>(static_cast<IFileOpenDialog*>(owner));
                    return self->ReadBrowserSelection(fallback, items);
                },
                [](IFileDialog* owner, const char* line, const IID* iid) noexcept {
                    auto* self = static_cast<FileDialog*>(static_cast<IFileOpenDialog*>(owner));
                    self->ObserveNativeReason(line, iid);
                });
            if (!browser) return E_OUTOFMEMORY;
            const HRESULT hr = browser->QueryInterface(iid, output);
            browser->Release();
            return DiagnosticResult("picker-shell-browser-service", hr);
        }
        if (service != SID_SFolderView || (iid != IID_IFolderView && iid != IID_IUnknown))
            return E_NOINTERFACE;
        return QueryInterface(iid, output);
    }
    HRESULT STDMETHODCALLTYPE GetFolder(REFIID iid, void** output) override {
        if (!output) return E_POINTER;
        *output = nullptr;
        ComPtr<IShellItem> folder;
        HRESULT hr = GetFolder(&folder);
        if (FAILED(hr)) return hr;
        hr = folder->QueryInterface(iid, output);
        return hr == E_NOINTERFACE ? folder->BindToHandler(nullptr, BHID_SFObject, iid, output) : hr;
    }
    HRESULT STDMETHODCALLTYPE Items(UINT flags, REFIID iid, void** output) override {
        if (!output) return E_POINTER;
        *output = nullptr;
        if (flags != SVGIO_SELECTION) return E_NOTIMPL;
        ComPtr<IShellItemArray> items;
        HRESULT hr = GetSelectedItems(&items);
        if (FAILED(hr)) return hr;
        return iid == IID_IDataObject ? items->BindToHandler(nullptr, BHID_DataObject, iid, output)
                                     : items->QueryInterface(iid, output);
    }
    HRESULT STDMETHODCALLTYPE ItemCount(UINT flags, int* count) override {
        if (!count) return E_POINTER;
        *count = 0;
        ComPtr<IShellItemArray> items;
        HRESULT hr = Items(flags, IID_PPV_ARGS(&items));
        DWORD n = 0;
        if (SUCCEEDED(hr)) hr = items->GetCount(&n);
        if (SUCCEEDED(hr)) *count = static_cast<int>(n);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentViewMode(UINT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetCurrentViewMode(UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Item(int, PITEMID_CHILD*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetSelectionMarkedItem(int*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFocusedItem(int*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetItemPosition(PCUITEMID_CHILD, POINT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetSpacing(POINT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDefaultSpacing(POINT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetAutoArrange() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SelectItem(int, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SelectAndPositionItems(UINT, PCUITEMID_CHILD_ARRAY, POINT*, DWORD) override { return E_NOTIMPL; }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG count;
        {
            std::lock_guard lock(event_owner_->mutex);
            count = --references_;
            if (!count) event_owner_->dialog = nullptr;
        }

        if (!count) delete this;
        return count;
    }
    HRESULT STDMETHODCALLTYPE SetSite(IUnknown* site) override {
        if (FAILED(Thread())) return RPC_E_WRONG_THREAD;
        ComPtr<IObjectWithSite> target;
        const HRESULT hr = native_.As(&target);
        return SUCCEEDED(hr) ? target->SetSite(site) : hr;
    }
    HRESULT STDMETHODCALLTYPE GetSite(REFIID iid, void** output) override {
        if (!output) return E_POINTER;
        *output = nullptr;
        if (FAILED(Thread())) return RPC_E_WRONG_THREAD;
        ComPtr<IObjectWithSite> target;
        const HRESULT hr = native_.As(&target);
        return SUCCEEDED(hr) ? target->GetSite(iid, output) : hr;
    }
    HRESULT STDMETHODCALLTYPE Show(HWND owner) override {
        if (FAILED(Thread())) return RPC_E_WRONG_THREAD;
        if (showing_ || inspecting_metadata_) return HRESULT_FROM_WIN32(ERROR_BUSY);
        if (custom_desynchronized_) return E_UNEXPECTED;
        AddRef();
        struct Hold { FileDialog* self; ~Hold() { self->DestroyBrowseProxy(); self->inprocess_.reset(); self->pending_folders_.clear(); self->showing_ = false; self->Release(); } } hold{this};
        showing_ = true;
        show_observation_ = {};
        show_observation_.sequence = ++show_sequence_;
        show_observation_.factory = factory_;
        ObserveShow(true);
        const HRESULT result = ShowCore(owner);
        show_observation_.result = result;
        show_observation_.accepted_result = result == S_OK && bridge_result_ && item_ && result_count_ != 0;
        if (factory_ == DialogFactory::Open && ResultOperation() == wire::Operation::PickFolder) {
            char detail[144]{};
            std::snprintf(detail, sizeof(detail), "picker-folder-return hr=0x%08lX show=%llu bridge=%d count=%zu",
                          static_cast<unsigned long>(result), static_cast<unsigned long long>(show_sequence_),
                          bridge_result_, result_count_);
            ObserveNativeReason(detail);
        }
        ObserveShow(false);
        return result;
    }
    HRESULT ShowNative(HWND owner, FileDialogShowFallback fallback = FileDialogShowFallback::Contract) {
        show_observation_.native_fallback = true;
        show_observation_.fallback = fallback;
        return services_.show_native ? services_.show_native(native_.Get(), owner) : native_->Show(owner);
    }
    void ObserveShow(bool begin) noexcept {
        if (services_.observe_show) {
            try { services_.observe_show(begin, show_observation_); } catch (...) {}
        }
    }
    HRESULT ShowCore(HWND owner) {
        // Clear the previous result before any fallible preparation of this Show.
        item_.Reset(); items_.Reset(); returned_name_.clear(); browsed_folder_.clear(); result_count_ = 0; result_index_ = 0; bridge_result_ = false;
        cancel_.Reset();
        readonly_properties_result_ = false;
        properties_accepted_ = false;
        if (properties_owned_) { const HRESULT reset = properties_.ResetEdits(); if (FAILED(reset)) return reset; }
        close_result_ = S_OK; close_requested_ = false; inprocess_used_ = false; allow_missing_result_ = false; result_native_options_ = 0;
        try {
            if (services_.resolve_on_show) {
                auto resolve = std::move(services_.resolve_on_show);
                services_.resolve_on_show = {};
                FileDialogBridgeServices resolved;
                bool ready = false;
                try { ready = resolve(resolved); } catch (...) {}
                if (!ready) {
                    // A temporary registration/provider failure must not consume
                    // this dialog's deferred binding. The next Show rechecks it.
                    services_.resolve_on_show = std::move(resolve);
                    ObserveNativeReason("resolve-not-ready-native");
                    shown_ = true;
                    return ShowNative(owner, FileDialogShowFallback::ResolveNotReady);
                }
                resolved.resolve_on_show = {};
                resolved.observe_show = std::move(services_.observe_show);
                resolved.private_interface_passthrough = services_.private_interface_passthrough;
                resolved.legacy_adapter = services_.legacy_adapter;
                services_ = std::move(resolved);
                // Deferred capture is not authorization. IPC cannot represent
                // the retained event/custom-control contract.
                if (!services_.inprocess_provider && !services_.load_inprocess_provider && (!subscriptions_.empty() || !custom_controls_.empty()))
                    MarkNativeOnly("deferred-contract-needs-inprocess");
                ObserveNativeReason("deferred-services-bound-at-show");
            }
            // AutoCAD (#955): event sinks and custom controls belong to plug-in
            // flows that expect the native dialog; plain dialogs are taken over.
            // The legacy adapter's own sinks are not a caller customization; its
            // hook/template dialogs were already kept native at the entry point.
            if (!services_.legacy_adapter &&
                (!subscriptions_.empty() || !custom_controls_.empty() || custom_group_) &&
                ::pulse::takeover_exclusions::CurrentProcessKeepsCustomizedDialogsNative())
                MarkNativeOnly("host-customized-dialog-native");
            GUID guid{};
            HRESULT hr = CoCreateGuid(&guid);
            if (FAILED(hr)) return hr;
            wire::RequestId id{};
            for (size_t i = 0; i < 4; ++i) id[i] = static_cast<uint8_t>(guid.Data1 >> (i * 8));
            for (size_t i = 0; i < 2; ++i) { id[4 + i] = static_cast<uint8_t>(guid.Data2 >> (i * 8)); id[6 + i] = static_cast<uint8_t>(guid.Data3 >> (i * 8)); }
            for (size_t i = 0; i < 8; ++i) id[8 + i] = guid.Data4[i];
            const auto policy = factory_ == DialogFactory::Save ? services_.save_access_policy : services_.access_policy;
            const auto provided = [&](uint32_t feature) {
                return services_.inprocess_provider && (services_.inprocess_provider->api.implemented_features & feature);
            };
            // pulse.exe route: basic dialogs only; everything retained for
            // events, custom controls, properties, places or foreign enabled
            // owners (which require RemoteProvider ForeignLease) stays on provider.
            DWORD bridge_owner_pid = 0;
            const bool foreign_enabled_owner = owner && IsWindow(owner) &&
                GetWindowThreadProcessId(owner, &bridge_owner_pid) &&
                bridge_owner_pid != GetCurrentProcessId() && IsWindowEnabled(owner);
            // Neither pipe protocol carries a navigation root. Only the in-process
            // provider can apply it before Show, with native fallback if unsupported.
            const bool bridge_route = navigation_root_.empty() && !services_.legacy_browse_policy && services_.prefer_bridge &&
                !foreign_enabled_owner && (services_.run_bridge || !services_.executable.empty()) &&
                subscriptions_.empty() && custom_controls_.empty() && !custom_group_ && !properties_owned_ && places_.empty() && !shell_filter_;
            // The pulse.exe host carries local-save access and caller-validated
            // Open/Save over the pipe; native extended options, places,
            // properties and missing-file Open remain provider features.
            const auto make_context = [&](bool bridge) {
                PreparationContext c;
                c.shell_item_filter_supported = !bridge && provided(PULSE_PICKER_UI_V2_FEATURE_SHELL_ITEM_FILTER);
                c.native_options_supported = !bridge && provided(PULSE_PICKER_UI_V2_FEATURE_NATIVE_OPTIONS);
                c.save_properties_owned = !bridge && properties_owned_ && provided(PULSE_PICKER_UI_V2_FEATURE_PROPERTIES);
                c.client_state_owned = (bridge || services_.inprocess_provider) && static_cast<bool>(client_state_);
                c.filesystem_places_owned = !bridge && provided(PULSE_PICKER_UI_V2_FEATURE_FILESYSTEM_PLACES);
                c.native_save_defaults_supported = bridge || provided(PULSE_PICKER_UI_V2_FEATURE_SAVE_NATIVE_DEFAULTS);
                c.save_no_test_create_supported = bridge || provided(PULSE_PICKER_UI_V2_FEATURE_SAVE_NO_TEST_CREATE);
                c.save_no_overwrite_supported = !bridge && provided(PULSE_PICKER_UI_V2_FEATURE_SAVE_NO_OVERWRITE);
                c.save_caller_validation_supported = bridge || provided(PULSE_PICKER_UI_V2_FEATURE_SAVE_SKIP_ACCESS);
                c.save_caller_readonly_supported = !bridge && provided(PULSE_PICKER_UI_V2_FEATURE_SAVE_SKIP_ACCESS);
                c.computer_initial_folder_supported = bridge || provided(PULSE_PICKER_UI_V2_FEATURE_COMPUTER_PLACE);
                c.open_missing_supported = !bridge && provided(PULSE_PICKER_UI_V2_FEATURE_OPEN_MISSING);
                c.open_missing_validated_supported = !bridge && provided(PULSE_PICKER_UI_V2_FEATURE_OPEN_MISSING_VALIDATED);
                c.caller_validation_supported = bridge || provided(PULSE_PICKER_UI_V2_FEATURE_OPEN_SKIP_ACCESS);
                return c;
            };
            const auto restore_client_folder = [&] {
                if (!client_state_ || !client_guid_ || explicit_folder_) return;
                if (auto remembered = client_state_->Read(*client_guid_)) {
                    ComPtr<IShellItem> folder;
                    if (SHCreateItemFromParsingName(remembered->c_str(), nullptr, IID_PPV_ARGS(&folder)) == S_OK)
                        native_->SetFolder(folder.Get());
                }
            };
            if (bridge_route) restore_client_folder();
            // Only the new explicit policy resolves the mirrored native starting folder.
            // GetFolder is documented before Show; it does not display a dialog.
            // False: the folder cannot be represented for this route.
            const auto resolve_initial = [&](PreparationContext& c) {
                if (!(((policy == AccessPolicy::LocalOpenV1 && factory_ == DialogFactory::Open) ||
                    (policy == AccessPolicy::LocalSaveV1 && factory_ == DialogFactory::Save)) && !native_only_)) return true;
                if (std::any_of(calls_.begin(), calls_.end(), [](const SetterCall& call) {
                        return call.setting == Setting::FileName;
                    })) {
                    PWSTR name = nullptr;
                    const HRESULT name_hr = native_->GetFileName(&name);
                    if (name_hr == S_OK && name) {
                        try {
                            std::u16string copied;
                            if (CopyText(name, copied)) c.resolved_filename = std::move(copied);
                        } catch (...) { CoTaskMemFree(name); throw; }
                    }
                    CoTaskMemFree(name);
                }
                if (factory_ == DialogFactory::Save && save_as_item_.HasCall()) {
                    const HRESULT refreshed = save_as_item_.RefreshAfterSetter(native_.Get(), S_OK);
                    SaveAsItemSeed seed;
                    ComPtr<IPropertyStore> metadata;
                    if (save_metadata_requested_ && (!c.save_properties_owned || properties_.Snapshot(&metadata) != S_OK)) return false;
                    if (refreshed != S_OK || save_as_item_.BuildFilesystemSeed(save_metadata_requested_, &seed, metadata.Get()) != S_OK)
                        return false;
                    if (!CopyText(seed.directory.c_str(), c.resolved_initial_directory.emplace()) ||
                        !CopyText(seed.filename.c_str(), c.resolved_save_as_filename.emplace())) return false;
                    c.filesystem_save_as_item_owned = true;
                    return true;
                }
                ComPtr<IShellItem> folder;
                PWSTR path = nullptr;
                SFGAOF attributes = SFGAO_FILESYSTEM | SFGAO_FOLDER;
                const HRESULT folder_hr = native_->GetFolder(&folder);
                HRESULT attrs_hr = E_FAIL;
                HRESULT display_hr = E_FAIL;
                if (SUCCEEDED(folder_hr) && folder) {
                    attrs_hr = folder->GetAttributes(attributes, &attributes);
                }
                if (SUCCEEDED(folder_hr) && folder && SUCCEEDED(attrs_hr) && (attributes & SFGAO_FOLDER)) {
                    if (!(attributes & SFGAO_FILESYSTEM)) {
                        ComPtr<IShellItem> library_folder;
                        if (ResolveSingleFolderLibrary(folder.Get(), library_folder) ||
                            ResolveLibraryPlaceFolder(folder.Get(), library_folder)) {
                            folder = std::move(library_folder);
                            attributes |= SFGAO_FILESYSTEM;
                        }
                    }
                    const bool computer_ok = factory_ == DialogFactory::Open && c.computer_initial_folder_supported &&
                        !(attributes & SFGAO_FILESYSTEM) && IsComputerFolderItem(folder.Get());
                    if (!(attributes & SFGAO_FILESYSTEM) && !explicit_folder_ &&
                        !computer_ok && !c.native_options_supported) {
                        const bool is_home = IsImplicitHomeOrQuickAccessFolder(folder.Get());
                        std::u16string resolved;
                        if (ResolveExistingFallbackDirectory(resolved)) {
                            ObserveNativeReason(is_home ? "initial-folder-implicit-home-fallback"
                                                        : "initial-folder-implicit-virtual-fallback");
                            c.resolved_initial_directory = std::move(resolved);
                            return true;
                        }
                    }
                    if ((attributes & SFGAO_FILESYSTEM) || c.native_options_supported || computer_ok) {
                        display_hr = folder->GetDisplayName(
                            (attributes & SFGAO_FILESYSTEM) ? SIGDN_FILESYSPATH : SIGDN_DESKTOPABSOLUTEPARSING, &path);
                        if (SUCCEEDED(display_hr) && path) {
                            std::u16string resolved;
                            bool copied = false;
                            const bool stale_local = (attributes & SFGAO_FILESYSTEM) && IsStaleLocalDirectory(path);
                            std::wstring original_path;
                            try {
                                copied = CopyText(path, resolved);
                                if (stale_local && explicit_folder_) original_path.assign(path);
                            } catch (...) { CoTaskMemFree(path); throw; }
                            CoTaskMemFree(path);
                            if (!copied) return false;
                            if (stale_local) {
                                if (explicit_folder_) {
                                    if (!ResolveExistingAncestorOrFallback(original_path.c_str(), resolved)) return false;
                                    ObserveNativeReason("initial-folder-stale-explicit-fallback");
                                } else {
                                    if (!ResolveExistingFallbackDirectory(resolved)) return false;
                                    ObserveNativeReason("initial-folder-stale-mru-fallback");
                                }
                            }
                            c.resolved_initial_directory = std::move(resolved);
                            return true;
                        }
                    }
                }
                CoTaskMemFree(path);
                const bool valid_non_fs_virtual = SUCCEEDED(folder_hr) && folder &&
                    SUCCEEDED(attrs_hr) && (attributes & SFGAO_FOLDER) && !(attributes & SFGAO_FILESYSTEM);
                if (!valid_non_fs_virtual) {
                    std::wstring explicit_hint;
                    for (auto it = calls_.rbegin(); it != calls_.rend(); ++it) {
                        if (it->setting == Setting::Folder && it->filesystem_folder && !it->text.empty()) {
                            explicit_hint.assign(it->text.begin(), it->text.end());
                            break;
                        }
                    }
                    std::u16string recovered;
                    if (ResolveExistingAncestorOrFallback(explicit_hint.empty() ? nullptr : explicit_hint.c_str(), recovered)) {
                        char detail[192]{};
                        std::snprintf(detail, sizeof(detail),
                            "initial-folder-recovered-fallback folder_hr=0x%08lX attrs_hr=0x%08lX attrs=0x%08lX display_hr=0x%08lX explicit=%u",
                            static_cast<unsigned long>(folder_hr), static_cast<unsigned long>(attrs_hr),
                            static_cast<unsigned long>(attributes), static_cast<unsigned long>(display_hr),
                            explicit_folder_ ? 1u : 0u);
                        ObserveNativeReason(detail);
                        c.resolved_initial_directory = std::move(recovered);
                        return true;
                    }
                }
                {
                    char detail[192]{};
                    std::snprintf(detail, sizeof(detail),
                        "initial-folder-unavailable folder_hr=0x%08lX attrs_hr=0x%08lX attrs=0x%08lX display_hr=0x%08lX explicit=%u",
                        static_cast<unsigned long>(folder_hr), static_cast<unsigned long>(attrs_hr),
                        static_cast<unsigned long>(attributes), static_cast<unsigned long>(display_hr),
                        explicit_folder_ ? 1u : 0u);
                    ObserveNativeReason(detail);
                }
                return false;
            };
            std::optional<wire::Message> bridge_request;
            ContractDecision decision;
            if (bridge_route) {
                auto c = make_context(true);
                if (resolve_initial(c)) {
                    auto candidate = PrepareFileDialogContract(factory_, calls_, id, policy, c);
                    if (!native_only_ && candidate.disposition == Disposition::Prepared && candidate.request &&
                        services_.validation_verified && services_.validation_verified(candidate)) {
                        bridge_request = BridgeRequestFor(candidate);
                        // A host answer after the pipe is crossed is terminal, so
                        // run the host's local-save target check here first: a
                        // target it would decline keeps the in-process route.
                        if (bridge_request && candidate.supported_access_policy == AccessPolicy::LocalSaveV1 &&
                            !BridgeAcceptsLocalSaveDraft(std::get<wire::Request>(bridge_request->body))) bridge_request.reset();
                        if (bridge_request) decision = std::move(candidate);
                    }
                }
                ObserveNativeReason(bridge_request ? "bridge-route-selected" : "bridge-route-declined");
            }
            if (!bridge_request) {
                if (!services_.inprocess_provider && services_.load_inprocess_provider && !native_only_) {
                    // Deferred provider: only a Show that leaves the pulse.exe
                    // route loads the in-process UI; failure keeps it native.
                    std::shared_ptr<const FileDialogInprocessProvider> loaded;
                    try { loaded = services_.load_inprocess_provider(); } catch (...) {}
                    ObserveNativeReason(loaded ? "provider-loaded-on-demand" : "provider-load-on-demand-failed");
                    if (!loaded) {
                        shown_ = true;
                        return ShowNative(owner, FileDialogShowFallback::ProviderUnavailable);
                    }
                    services_.inprocess_provider = std::move(loaded);
                }
                // Event/custom-control dialogs load their provider only here.
                // Restore history before resolving that route's initial folder.
                if (!bridge_route && services_.inprocess_provider) restore_client_folder();
                auto context = make_context(false);
                if (!resolve_initial(context)) {
                    shown_ = true;
                    return ShowNative(owner, FileDialogShowFallback::InitialFolderUnavailable);
                }
                try {
                    std::string resolved_detail = "resolved-initial folder=" +
                        (context.resolved_initial_directory ? Utf8ForLog(*context.resolved_initial_directory, 512) : std::string{}) +
                        " filename=" +
                        (context.resolved_filename ? Utf8ForLog(*context.resolved_filename, 512) : std::string{}) +
                        " save_as_filename=" +
                        (context.resolved_save_as_filename ? Utf8ForLog(*context.resolved_save_as_filename, 512) : std::string{});
                    ObserveNativeReason(resolved_detail.c_str());
                } catch (...) {}
                decision = PrepareFileDialogContract(factory_, calls_, id, policy, context);
            }
            show_observation_.contract_reason = decision.reason;
            if ((decision.reason == NativeReason::UnsupportedFilename ||
                 decision.reason == NativeReason::UnsupportedExtension) && decision.call_index < calls_.size()) {
                const auto& call = calls_[decision.call_index];
                char detail[192]{};
                std::snprintf(detail, sizeof(detail),
                    "contract-input-shape setting=%u call=%zu length=%zu shape=0x%08X",
                    static_cast<unsigned>(call.setting), decision.call_index, call.text.size(),
                    FileDialogParameterShape(call.text));
                ObserveNativeReason(detail);
            }
            if (decision.disposition != Disposition::Prepared) {
                try {
                    std::string reject_detail = "contract-reject-detail reason=" +
                        std::to_string(static_cast<unsigned>(decision.reason)) +
                        " call=" + std::to_string(decision.call_index);
                    if (decision.call_index < calls_.size()) {
                        const auto& call = calls_[decision.call_index];
                        reject_detail += " method=";
                        reject_detail += SettingName(call.setting);
                        reject_detail += " text=";
                        reject_detail += Utf8ForLog(call.text, 512);
                    }
                    ObserveNativeReason(reject_detail.c_str());
                } catch (...) {}
            }
            if (services_.observe_contract) {
                try { services_.observe_contract(decision, native_only_, shown_, subscriptions_.size()); }
                catch (...) {} // A diagnostic failure must not change dialog behavior.
            }
            // StartVisualGroup is an insertion cursor, not an unfinished control.
            // V2 already owns the parent links for every captured Save control.
            // Do not close the native group here: the caller may end it after Show.
            const auto* group = custom_group_ ? FindCustom(custom_group_id_) : nullptr;
            const bool captured_save_group = factory_ == DialogFactory::Save &&
                decision.supported_access_policy == AccessPolicy::LocalSaveV1 && services_.inprocess_provider &&
                !bridge_request && group && group->kind == PULSE_PICKER_UI_V2_CONTROL_GROUP && !group->has_parent;
            if (custom_group_ && !native_only_)
                ObserveNativeReason(captured_save_group ? "save-visual-group-captured" : "visual-group-not-representable");
            const bool eligible = !native_only_ && (navigation_root_.empty() || services_.inprocess_provider) &&
                (!custom_group_ || captured_save_group) &&
                decision.disposition == Disposition::Prepared && decision.request &&
                services_.validation_verified && services_.validation_verified(decision);
            shown_ = true;
            const bool local_save = decision.supported_access_policy == AccessPolicy::LocalSaveV1;
            // The v1 pipe without bridge_request cannot carry local save or labels.
            if (local_save && !services_.inprocess_provider && !bridge_request)
                return ShowNative(owner);
            if ((decision.title || decision.ok_button_label || decision.file_name_label || decision.open_default_extension || decision.require_unencrypted_save) &&
                !services_.inprocess_provider && !bridge_request)
                return ShowNative(owner);
            if (!eligible) return ShowNative(owner);
            if (services_.inprocess_provider && !bridge_request) {
                if (factory_ != DialogFactory::Open && !local_save)
                    return ShowNative(owner);
                DWORD owner_pid = 0;
                const DWORD owner_thread = owner ? GetWindowThreadProcessId(owner, &owner_pid) : 0;
                char diagnostic[224]{};
                std::snprintf(diagnostic, sizeof(diagnostic), "inprocess-owner provided=%u valid=%u samepid=%u samethread=%u enabled=%u",
                    owner ? 1u : 0u, owner && IsWindow(owner) ? 1u : 0u,
                    owner && owner_pid == GetCurrentProcessId() ? 1u : 0u,
                    owner && owner_thread == GetCurrentThreadId() ? 1u : 0u, owner && IsWindowEnabled(owner) ? 1u : 0u);
                ObserveNativeReason(diagnostic);
                auto session = std::make_unique<FileDialogInprocessSession>(services_.inprocess_provider,
                    [this](const char* reason) { ObserveNativeReason(reason); });
                ObserveNativeReason("inprocess-prepare-enter");
                HRESULT prepared = E_FAIL;
                try {
                    std::vector<FileDialogPropertyView> property_views;
                    if (properties_owned_) {
                        for (const auto& field : properties_.Fields()) {
                            FileDialogPropertyView view;
                            view.index = static_cast<uint32_t>(property_views.size());
                            const bool list = field.type == (VT_VECTOR | VT_LPWSTR);
                            view.kind = field.group ? PULSE_PICKER_UI_V2_PROPERTY_GROUP : field.read_only ?
                                (list ? PULSE_PICKER_UI_V2_PROPERTY_READONLY_LIST : PULSE_PICKER_UI_V2_PROPERTY_READONLY_SCALAR) :
                                (list ? PULSE_PICKER_UI_V2_PROPERTY_LIST : PULSE_PICKER_UI_V2_PROPERTY_SCALAR);
                            view.label = field.label; view.values = field.values;
                            property_views.push_back(std::move(view));
                        }
                    }
                    prepared = session->Prepare(decision, owner, custom_controls_, places_, property_views,
                        !explicit_set_folder_ && !explicit_folder_, navigation_root_, services_.legacy_browse_policy);
                }
                catch (...) { ObserveNativeReason("inprocess-prepare-exception"); throw; }
                std::snprintf(diagnostic, sizeof(diagnostic), "inprocess-prepare-return hr=0x%08lX", static_cast<unsigned long>(prepared));
                ObserveNativeReason(diagnostic);
                if (prepared != S_OK) {
                    session.reset();
                    return ShowNative(owner, FileDialogShowFallback::ProviderPrepareFailed);
                }
                result_native_options_ = decision.effective_options.value_or(0);
                inprocess_ = std::move(session); inprocess_used_ = true; bridge_result_ = true;
                allow_missing_result_ = decision.allow_missing_open || decision.no_test_file_create;
                PulsePickerUiV2Callbacks callbacks{}; callbacks.size = sizeof(callbacks);
                callbacks.context = this; callbacks.callback = InprocessEvent;
                if (local_save) callbacks.overwrite = InprocessOverwrite;
                if (result_native_options_ & FOS_SHAREAWARE) callbacks.share_violation = InprocessShareViolation;
                PulsePickerUiV2Result result{}; std::wstring path;
                inprocess_callback_seen_ = false;
                inprocess_caller_callback_seen_ = false;
                inprocess_malformed_callback_ = false;
                show_observation_.provider_started = true;
                const HRESULT shown = inprocess_->Show(callbacks, result, path);
                show_observation_.ui_shown = (result.flags & PULSE_PICKER_UI_V2_UI_SHOWN) != 0;
                if (inprocess_->Closed()) {
                    const HRESULT close_hr = inprocess_->CloseResult();
                    if (FAILED(close_hr)) show_observation_.failure_phase = FileDialogShowFailurePhase::CloseRequested;
                    return close_hr;
                }
                // Show clears output buffer pointers only after validating the provider's
                // terminal result. Any malformed callback or caller-observed callback
                // excludes startup retry; valid pre-UI internal setup events with no
                // caller sinks may safely fall back to native when UI never appeared.
                const bool pre_ui_unobserved =
                    (!result.show_id && !inprocess_callback_seen_) ||
                    (inprocess_callback_seen_ && !inprocess_malformed_callback_ && !inprocess_caller_callback_seen_);
                if (FAILED(shown) && shown != HRESULT_FROM_WIN32(ERROR_CANCELLED) &&
                    result.status == PULSE_PICKER_UI_V2_FAILED && result.terminal_hr == shown &&
                    pre_ui_unobserved && !result.flags &&
                    !result.path.data && !result.paths.data && !result.path.units && !result.paths.units && !result.path_count) {
                    inprocess_.reset(); inprocess_used_ = false; bridge_result_ = false;
                    ObserveNativeReason("inprocess-startup-native-fallback");
                    return ShowNative(owner, FileDialogShowFallback::ProviderFailedBeforeUi);
                }
                // Cancelling Save discards the target, not the selected file type.
                // Only trust an index from a shown, validated cancellation.
                if (local_save && shown == HRESULT_FROM_WIN32(ERROR_CANCELLED) &&
                    result.status == PULSE_PICKER_UI_V2_CANCELLED && (result.flags & PULSE_PICKER_UI_V2_UI_SHOWN)) {
                    const auto& request = std::get<wire::Request>(decision.request->body);
                    if (result.filter_index < request.filters.size()) result_index_ = result.filter_index + 1;
                }
                if (FAILED(shown) || result.status != PULSE_PICKER_UI_V2_ACCEPTED) {
                    if (FAILED(shown) && shown != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
                        show_observation_.failure_phase = FileDialogShowFailurePhase::ProviderShowFailed;
                    }
                    return shown;
                }
                const HRESULT materialized = CreatePickerShellItemArray(ResultOperation(), inprocess_->AcceptedPaths(), &items_, allow_missing_result_, result_native_options_);
                if (FAILED(materialized)) {
                    show_observation_.failure_phase = FileDialogShowFailurePhase::ShellItemMaterializeFailed;
                    return materialized;
                }
                const HRESULT first = items_->GetItemAt(0, &item_);
                if (FAILED(first)) {
                    items_.Reset();
                    show_observation_.failure_phase = FileDialogShowFailurePhase::ShellItemMaterializeFailed;
                    return first;
                }
                readonly_properties_result_ = decision.require_unencrypted_save;
                properties_accepted_ = properties_owned_;
                result_count_ = inprocess_->AcceptedPaths().size(); result_index_ = result.filter_index + 1;
                {
                    char detail[192]{}; std::snprintf(detail, sizeof(detail), "show-result count=%zu index=%lu options=0x%08lX item=%d items=%d", result_count_, static_cast<unsigned long>(result_index_), static_cast<unsigned long>(result_native_options_), item_ ? 1 : 0, items_ ? 1 : 0);
                    ObserveNativeReason(detail);
                }
                if (result_native_options_ & FOS_PICKFOLDERS) browsed_folder_ = inprocess_->AcceptedFolder();
                const auto slash = path.find_last_of(L"\\/");
                if (result_count_ == 1) returned_name_ = path.substr(slash == std::wstring::npos ? 0 : slash + 1);
                if (decision.effective_options && !(*decision.effective_options & FOS_DONTADDTORECENT)) {
                    for (DWORD i = 0; i < result_count_; ++i) { ComPtr<IShellItem> recent; if (SUCCEEDED(items_->GetItemAt(i, &recent))) SHAddToRecentDocs(SHARD_SHELLITEM, recent.Get()); }
                }
                if (client_state_ && client_guid_) {
                    ComPtr<IShellItem> parent;
                    PWSTR folder = nullptr;
                    if (item_->GetParent(&parent) == S_OK && parent->GetDisplayName(SIGDN_FILESYSPATH, &folder) == S_OK) {
                        const bool saved = client_state_->Write(*client_guid_, folder);
                        if (!saved) ObserveNativeReason("client-state-write-failed");
                    }
                    CoTaskMemFree(folder);
                }
                return S_OK;
            }
            // Once the request is delivered over the pipe, every failure is
            // terminal. Startup failures before delivery may fall back cleanly.
            bridge_result_ = true;
            cancel_.Reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (!cancel_) {
                show_observation_.failure_phase = FileDialogShowFailurePhase::ProviderShowFailed;
                return HRESULT_FROM_WIN32(GetLastError());
            }
            const auto& request = bridge_request ? *bridge_request : *decision.request;
            {
                DWORD bridge_diag_pid = 0;
                const DWORD bridge_diag_thread = owner ? GetWindowThreadProcessId(owner, &bridge_diag_pid) : 0;
                const HWND bridge_diag_root = owner && IsWindow(owner) ? GetAncestor(owner, GA_ROOT) : nullptr;
                char bridge_diag[256]{};
                std::snprintf(bridge_diag, sizeof(bridge_diag),
                    "bridge-owner provided=%u valid=%u samepid=%u samethread=%u enabled=%u visible=%u child=%u",
                    owner ? 1u : 0u, owner && IsWindow(owner) ? 1u : 0u,
                    owner && bridge_diag_pid == GetCurrentProcessId() ? 1u : 0u,
                    owner && bridge_diag_thread == GetCurrentThreadId() ? 1u : 0u,
                    owner && IsWindowEnabled(owner) ? 1u : 0u,
                    bridge_diag_root && IsWindowVisible(bridge_diag_root) ? 1u : 0u,
                    bridge_diag_root && bridge_diag_root != owner ? 1u : 0u);
                ObserveNativeReason(bridge_diag);
            }
            show_observation_.provider_started = true;
            wire::PickerClientOutcome outcome;
            if (services_.run_bridge) {
                outcome.response = services_.run_bridge(request, owner, cancel_.Get());
                outcome.request_delivered = true;
            } else {
                outcome = wire::RunPickerClientDetailed(services_.executable, request, owner, cancel_.Get());
            }
            cancel_.Reset();
            if (close_requested_) {
                if (FAILED(close_result_)) show_observation_.failure_phase = FileDialogShowFailurePhase::CloseRequested;
                return close_result_;
            }
            const bool valid_response = wire::ValidateResponse(request, outcome.response);
            if (!valid_response) {
                if (outcome.CanRetryNative()) {
                    bridge_result_ = false;
                    ObserveNativeReason("bridge-invalid-pre-ui-native-fallback");
                    return ShowNative(owner, FileDialogShowFallback::ProviderFailedBeforeUi);
                }
                if (outcome.ui_shown) show_observation_.ui_shown = true;
                show_observation_.failure_phase = FileDialogShowFailurePhase::BridgeResponseInvalid;
                return E_UNEXPECTED;
            }
            const auto& result = std::get<wire::Response>(outcome.response.body);
            if (outcome.ui_shown) show_observation_.ui_shown = true;
            if (result.status == wire::Status::Cancelled) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
            // Unsupported is an explicit pre-UI decline. A failed exchange
            // after dispatch has an unknown outcome and must never be replayed.
            if ((!outcome.ui_shown && result.status == wire::Status::Unsupported) ||
                (outcome.CanRetryNative() && result.status == wire::Status::Failed)) {
                bridge_result_ = false;
                ObserveNativeReason(result.status == wire::Status::Unsupported
                    ? "bridge-unsupported-native-fallback"
                    : "bridge-startup-native-fallback");
                return ShowNative(owner, FileDialogShowFallback::ProviderFailedBeforeUi);
            }
            if (result.status == wire::Status::Failed) {
                show_observation_.failure_phase = FileDialogShowFailurePhase::BridgeResultFailed;
                if (result.error_source == wire::ErrorSource::HResult)
                    return FAILED(static_cast<HRESULT>(result.error_code)) ? static_cast<HRESULT>(result.error_code) : E_FAIL;
                return HRESULT_FROM_WIN32(result.error_source == wire::ErrorSource::Protocol ? ERROR_INVALID_DATA : result.error_code);
            }
            std::vector<std::wstring> paths;
            for (const auto& path : result.paths) paths.emplace_back(path.begin(), path.end());
            ComPtr<IShellItemArray> items;
            ComPtr<IShellItem> item;
            allow_missing_result_ = decision.allow_missing_open || decision.no_test_file_create;
            const uint32_t bridge_native_options = decision.effective_options.value_or(0);
            hr = CreatePickerShellItemArray(result.operation, paths, &items, allow_missing_result_, bridge_native_options);
            if (FAILED(hr)) {
                show_observation_.failure_phase = FileDialogShowFailurePhase::ShellItemMaterializeFailed;
                return hr;
            }
            hr = items->GetItemAt(0, &item);
            if (FAILED(hr)) {
                show_observation_.failure_phase = FileDialogShowFailurePhase::ShellItemMaterializeFailed;
                return hr;
            }
            if (paths.size() == 1) {
                const auto slash = paths.front().find_last_of(L"\\/");
                returned_name_ = paths.front().substr(slash == std::wstring::npos ? 0 : slash + 1);
            }
            result_index_ = result.filter_index + 1;
            result_count_ = paths.size();
            items_ = std::move(items); item_ = std::move(item);
            if (bridge_request) {
                // As the in-process route after acceptance: every result goes
                // to Recent unless excluded, and the client folder is remembered.
                result_native_options_ = bridge_native_options;
                readonly_properties_result_ = decision.require_unencrypted_save;
                if (decision.effective_options && !(*decision.effective_options & FOS_DONTADDTORECENT)) {
                    for (DWORD i = 0; i < result_count_; ++i) { ComPtr<IShellItem> recent; if (SUCCEEDED(items_->GetItemAt(i, &recent))) SHAddToRecentDocs(SHARD_SHELLITEM, recent.Get()); }
                }
                if (client_state_ && client_guid_) {
                    ComPtr<IShellItem> parent;
                    PWSTR folder = nullptr;
                    if (item_->GetParent(&parent) == S_OK && parent->GetDisplayName(SIGDN_FILESYSPATH, &folder) == S_OK &&
                        !client_state_->Write(*client_guid_, folder)) ObserveNativeReason("client-state-write-failed");
                    CoTaskMemFree(folder);
                }
                return S_OK;
            }
            if (decision.supported_access_policy == AccessPolicy::LocalOpenV1 && decision.effective_options &&
                !(*decision.effective_options & FOS_DONTADDTORECENT)) {
                // Caller-side attribution. This void public API has no HRESULT;
                // do not claim to reproduce private dialog folder persistence.
                SHAddToRecentDocs(SHARD_SHELLITEM, item_.Get());
            }
            return S_OK;
        } catch (const std::bad_alloc&) {
            cancel_.Reset();
            show_observation_.failure_phase = FileDialogShowFailurePhase::UnhandledException;
            return E_OUTOFMEMORY;
        } catch (...) {
            cancel_.Reset();
            show_observation_.failure_phase = FileDialogShowFailurePhase::UnhandledException;
            return E_FAIL;
        }
    }
    HRESULT STDMETHODCALLTYPE SetFileTypes(UINT count, const COMDLG_FILTERSPEC* filters) override {
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        const HRESULT hr = native_->SetFileTypes(count, filters);
        SetterCall call; call.setting = Setting::FileTypes; call.native_result = hr;
        try {
            if (SUCCEEDED(hr) && filters && count <= wire::kMaxFilters) {
                for (UINT i = 0; i < count; ++i) {
                    wire::Filter filter;
                    if (!CopyText(filters[i].pszName, filter.label) || !CopyText(filters[i].pszSpec, filter.pattern)) { MarkNativeOnly("filter-snapshot-invalid"); break; }
                    call.filters.push_back(std::move(filter));
                }
            } else if (SUCCEEDED(hr)) MarkNativeOnly("filter-snapshot-unavailable");
            return Track(std::move(call));
        } catch (...) { MarkNativeOnly("filter-snapshot-allocation"); return E_OUTOFMEMORY; }
    }
    HRESULT STDMETHODCALLTYPE SetFileTypeIndex(UINT index) override {
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        SetterCall call; call.setting = Setting::FileTypeIndex; call.value = index; call.native_result = native_->SetFileTypeIndex(index);
        const HRESULT setter_result = call.native_result;
        if (setter_result == S_OK || setter_result == E_FAIL) {
            UINT observed = 0;
            if (native_->GetFileTypeIndex(&observed) == S_OK) call.observed_filter_index = observed;
        }
        // Getter/trace failure cannot change the caller's native setter result.
        // Track failure already marks this wrapper native-only.
        Track(std::move(call));
        return setter_result;
    }
    HRESULT STDMETHODCALLTYPE GetFileTypeIndex(UINT* index) override {
        if (!index) return DiagnosticResult("getter-GetFileTypeIndex-null", E_POINTER);
        if (FAILED(Thread())) return DiagnosticResult("getter-GetFileTypeIndex-wrong-thread", RPC_E_WRONG_THREAD);
        if (inprocess_) {
            FileDialogInprocessSnapshot snapshot; const HRESULT hr = inprocess_->Read(snapshot);
            if (FAILED(hr)) { *index = 0; return DiagnosticResult("getter-GetFileTypeIndex-snapshot", hr); }
            *index = snapshot.filter_index + 1; return DiagnosticResult("getter-GetFileTypeIndex", S_OK);
        }
        if (!bridge_result_) {
            const HRESULT hr = native_->GetFileTypeIndex(index);
            char detail[160]{}; std::snprintf(detail, sizeof(detail), "getter-GetFileTypeIndex-native hr=0x%08lX idx=%lu show=%d used=%d", static_cast<unsigned long>(hr), hr == S_OK ? static_cast<unsigned long>(*index) : 0UL, showing_ ? 1 : 0, inprocess_used_ ? 1 : 0);
            ObserveNativeReason(detail); return hr;
        }
        if (!result_index_) { *index = 0; return DiagnosticResult("getter-GetFileTypeIndex-final-empty", E_UNEXPECTED); }
        *index = result_index_; return DiagnosticResult("getter-GetFileTypeIndex-final", S_OK);
    }
    HRESULT STDMETHODCALLTYPE Advise(IFileDialogEvents* sink, DWORD* cookie) override {
        if (const auto hr = inprocess_ ? Thread() : Mutable(); FAILED(hr)) return hr;
        if (!CanCaptureInprocess()) MarkNativeOnly("advise-without-inprocess");
        AddRef();
        struct Hold { FileDialog* self; ~Hold() { self->Release(); } } hold{this};
        if (!sink) return native_->Advise(nullptr, cookie);
        ComPtr<IFileDialogEvents> proxy;
        HRESULT hr = detail::CreateFileDialogEventProxy(event_owner_, sink, &proxy);
        if (FAILED(hr)) return hr;
        hr = native_->Advise(proxy.Get(), cookie);
        if (FAILED(hr)) return hr;
        if (!cookie) return E_UNEXPECTED;
        try {
            if (subscriptions_.emplace(*cookie, Subscription{proxy, ++subscription_order_}).second) return hr;
        } catch (...) {
            native_->Unadvise(*cookie); *cookie = 0; return E_OUTOFMEMORY;
        }
        native_->Unadvise(*cookie); *cookie = 0; return E_UNEXPECTED;
    }
    HRESULT STDMETHODCALLTYPE Unadvise(DWORD cookie) override {
        if (const auto hr = inprocess_ ? Thread() : Mutable(); FAILED(hr)) return hr;
        // The documented input is a cookie returned by Advise. Do not pass
        // arbitrary/stale values to native code: this wrapper defines those as
        // E_INVALIDARG, rather than claiming an undocumented native HRESULT.
        if (!subscriptions_.contains(cookie)) return E_INVALIDARG;
        if (!CanCaptureInprocess()) MarkNativeOnly("unadvise-without-inprocess");
        AddRef();
        struct Hold { FileDialog* self; ~Hold() { self->Release(); } } hold{this};
        // Remove before entering native code, so a callback cannot recursively
        // unregister the same cookie. The node retains the proxy/sink throughout.
        auto subscription = subscriptions_.extract(cookie);
        const HRESULT hr = native_->Unadvise(cookie);
        if (FAILED(hr)) subscriptions_.insert(std::move(subscription));
        return hr;
    }
    HRESULT STDMETHODCALLTYPE SetOptions(FILEOPENDIALOGOPTIONS options) override {
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        SetterCall call; call.setting = Setting::Options; call.value = options; call.native_result = native_->SetOptions(options);
        return Track(std::move(call));
    }
    HRESULT STDMETHODCALLTYPE GetOptions(FILEOPENDIALOGOPTIONS* options) override {
        if (FAILED(Thread())) return RPC_E_WRONG_THREAD;
        return native_->GetOptions(options);
    }
    HRESULT STDMETHODCALLTYPE SetDefaultFolder(IShellItem* folder) override {
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        SetterCall call; call.setting = Setting::DefaultFolder; call.native_result = native_->SetDefaultFolder(folder);
        RefreshSaveAsItem(call.native_result);
        // Do not turn a default into an explicit folder: native GetFolder and
        // the owned client history resolve precedence when Show prepares.
        return Track(std::move(call));
    }
    HRESULT STDMETHODCALLTYPE SetFolder(IShellItem* folder) override {
        if (const auto hr = Thread(); FAILED(hr)) return hr;
        if (inprocess_) {
            if (!folder) return E_INVALIDARG;
            std::wstring path;
            if (!picker_shell::Enabled(result_native_options_) && factory_ == DialogFactory::Open && IsComputerFolderItem(folder)) {
                path = picker_navigation::kComputerPath;
            } else {
                PWSTR text = nullptr;
                const HRESULT extracted = folder->GetDisplayName(picker_shell::Enabled(result_native_options_) ? SIGDN_DESKTOPABSOLUTEPARSING : SIGDN_FILESYSPATH, &text);
                if (FAILED(extracted)) return extracted;
                try { path = text ? text : L""; } catch (...) { CoTaskMemFree(text); return E_OUTOFMEMORY; }
                CoTaskMemFree(text);
            }
            if (pending_folders_.size() >= 64) return HRESULT_FROM_WIN32(ERROR_BUSY);
            const auto request = ++navigation_request_;
            try { pending_folders_.push_back({request, path, folder}); } catch (...) { return E_OUTOFMEMORY; }
            const HRESULT navigated = inprocess_->Navigate(path);
            if (navigated == E_PENDING) return S_OK;
            std::erase_if(pending_folders_, [request](const auto& value) { return value.id == request; });
            if (navigated != S_OK) return navigated;
        } else if (const auto hr = Mutable(); FAILED(hr)) return hr;
        SetterCall call; call.setting = Setting::Folder; call.native_result = native_->SetFolder(folder);
        RefreshSaveAsItem(call.native_result);
        if (call.native_result == S_OK) explicit_folder_ = explicit_set_folder_ = true;
        PWSTR path = nullptr;
        SFGAOF attributes = SFGAO_FILESYSTEM | SFGAO_FOLDER;
        if (SUCCEEDED(call.native_result) && folder) {
            if (SUCCEEDED(folder->GetAttributes(attributes, &attributes)) && (attributes & SFGAO_FOLDER)) {
                ComPtr<IShellItem> snapshot_folder = folder;
                if (!(attributes & SFGAO_FILESYSTEM)) {
                    ComPtr<IShellItem> library_folder;
                    if (ResolveSingleFolderLibrary(folder, library_folder) ||
                        ResolveLibraryPlaceFolder(folder, library_folder)) {
                        snapshot_folder = std::move(library_folder);
                        attributes |= SFGAO_FILESYSTEM;
                    }
                }
                if (SUCCEEDED(snapshot_folder->GetDisplayName((attributes & SFGAO_FILESYSTEM) ? SIGDN_FILESYSPATH : SIGDN_DESKTOPABSOLUTEPARSING, &path))) {
                    try { const bool copied = CopyText(path, call.text); call.filesystem_folder = copied && (attributes & SFGAO_FILESYSTEM); }
                    catch (...) { CoTaskMemFree(path); MarkNativeOnly("folder-snapshot-allocation"); return E_OUTOFMEMORY; }
                }
            } else if (SUCCEEDED(folder->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path &&
                       path[0] && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/')) {
                // Deleted/simple-PIDL filesystem folder where GetAttributes fails: retain its
                // path as a filesystem folder so Show can safely resolve its existing ancestor.
                try { call.filesystem_folder = CopyText(path, call.text); }
                catch (...) { CoTaskMemFree(path); MarkNativeOnly("folder-snapshot-allocation"); return E_OUTOFMEMORY; }
            }
        }
        CoTaskMemFree(path);
        return Track(std::move(call));
    }
    HRESULT STDMETHODCALLTYPE GetFolder(IShellItem** folder) override {
        if (!folder) return DiagnosticResult("getter-GetFolder-null", E_POINTER);
        *folder = nullptr;
        if (FAILED(Thread())) return DiagnosticResult("getter-GetFolder-wrong-thread", RPC_E_WRONG_THREAD);
        if (inprocess_) return DiagnosticResult("getter-GetFolder", SnapshotItem(SnapshotPart::Folder, folder));
        if (!bridge_result_) {
            const HRESULT hr = native_->GetFolder(folder);
            char detail[160]{}; std::snprintf(detail, sizeof(detail), "getter-GetFolder-native hr=0x%08lX show=%d used=%d", static_cast<unsigned long>(hr), showing_ ? 1 : 0, inprocess_used_ ? 1 : 0);
            ObserveNativeReason(detail); return hr;
        }
        // When accepting the current directory, its parent is not the folder displayed by the picker.
        if (!browsed_folder_.empty()) {
            const HRESULT hr = picker_navigation::IsComputerPath(browsed_folder_)
                ? SHGetKnownFolderItem(FOLDERID_ComputerFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(folder))
                : CreatePickerShellItem(wire::Operation::PickFolder, browsed_folder_, folder, false, result_native_options_);
            return DiagnosticResult("getter-GetFolder-final", hr);
        }
        return DiagnosticResult("getter-GetFolder-final", item_ ? item_->GetParent(folder) : E_UNEXPECTED);
    }
    HRESULT STDMETHODCALLTYPE GetCurrentSelection(IShellItem** item) override {
        if (!item) return DiagnosticResult("getter-GetCurrentSelection-null", E_POINTER);
        *item = nullptr;
        if (FAILED(Thread())) return DiagnosticResult("getter-GetCurrentSelection-wrong-thread", RPC_E_WRONG_THREAD);
        if (inprocess_) return DiagnosticResult("getter-GetCurrentSelection", SnapshotItem(SnapshotPart::Selection, item));
        if (!bridge_result_) {
            if (!CanCaptureInprocess()) MarkNativeOnly("current-selection-without-inprocess");
            const HRESULT hr = native_->GetCurrentSelection(item);
            char detail[160]{}; std::snprintf(detail, sizeof(detail), "getter-GetCurrentSelection-native hr=0x%08lX show=%d used=%d", static_cast<unsigned long>(hr), showing_ ? 1 : 0, inprocess_used_ ? 1 : 0);
            ObserveNativeReason(detail); return hr;
        }
        return DiagnosticResult("getter-GetCurrentSelection-final", item_ ? item_.CopyTo(item) : E_UNEXPECTED);
    }
    HRESULT STDMETHODCALLTYPE SetFileName(LPCWSTR text) override { return Text(Setting::FileName, text, &IFileDialog::SetFileName); }
    HRESULT STDMETHODCALLTYPE GetFileName(LPWSTR* text) override {
        if (!text) return DiagnosticResult("getter-GetFileName-null", E_POINTER);
        *text = nullptr;
        if (FAILED(Thread())) return DiagnosticResult("getter-GetFileName-wrong-thread", RPC_E_WRONG_THREAD);
        if (inprocess_) {
            FileDialogInprocessSnapshot snapshot; const HRESULT hr = inprocess_->Read(snapshot);
            return DiagnosticResult("getter-GetFileName", FAILED(hr) ? hr : CopyResultText(snapshot.filename, text));
        }
        if (!bridge_result_) {
            const HRESULT hr = native_->GetFileName(text);
            char detail[160]{}; std::snprintf(detail, sizeof(detail), "getter-GetFileName-native hr=0x%08lX show=%d used=%d", static_cast<unsigned long>(hr), showing_ ? 1 : 0, inprocess_used_ ? 1 : 0);
            ObserveNativeReason(detail); return hr;
        }
        if (!item_ || returned_name_.empty()) return DiagnosticResult("getter-GetFileName-final", E_UNEXPECTED);
        const auto bytes = (returned_name_.size() + 1) * sizeof(wchar_t);
        auto copy = static_cast<wchar_t*>(CoTaskMemAlloc(bytes));
        if (!copy) return DiagnosticResult("getter-GetFileName-final", E_OUTOFMEMORY);
        std::copy(returned_name_.begin(), returned_name_.end(), copy); copy[returned_name_.size()] = 0;
        *text = copy; return DiagnosticResult("getter-GetFileName-final", S_OK);
    }
    HRESULT STDMETHODCALLTYPE SetTitle(LPCWSTR text) override { return Text(Setting::Title, text, &IFileDialog::SetTitle); }
    HRESULT STDMETHODCALLTYPE SetOkButtonLabel(LPCWSTR text) override { return Text(Setting::OkButtonLabel, text, &IFileDialog::SetOkButtonLabel); }
    HRESULT STDMETHODCALLTYPE SetFileNameLabel(LPCWSTR text) override { return Text(Setting::FileNameLabel, text, &IFileDialog::SetFileNameLabel); }
    HRESULT STDMETHODCALLTYPE GetResult(IShellItem** item) override {
        if (!item) return DiagnosticResult("getter-GetResult-null", E_POINTER);
        *item = nullptr;
        if (FAILED(Thread())) return DiagnosticResult("getter-GetResult-wrong-thread", RPC_E_WRONG_THREAD);
        if (inprocess_) {
            const bool in_fileok = inprocess_->InFileOk();
            const bool closed = inprocess_->Closed();
            char detail[160]{}; std::snprintf(detail, sizeof(detail), "getter-GetResult-state in_fileok=%d closed=%d bridge=%d count=%zu", in_fileok ? 1 : 0, closed ? 1 : 0, bridge_result_ ? 1 : 0, result_count_);
            ObserveNativeReason(detail);
            return DiagnosticResult("getter-GetResult", in_fileok && !closed ? SnapshotItem(SnapshotPart::Candidate, item) : E_UNEXPECTED);
        }
        if (bridge_result_) {
            char detail[160]{}; std::snprintf(detail, sizeof(detail), "getter-GetResult-final-state count=%zu item=%d show=%d", result_count_, item_ ? 1 : 0, showing_ ? 1 : 0);
            ObserveNativeReason(detail);
            return DiagnosticResult("getter-GetResult-final",
                item_ && result_count_ == 1 ? item_.CopyTo(item) : E_UNEXPECTED);
        }
        {
            const HRESULT hr = native_->GetResult(item);
            char detail[160]{}; std::snprintf(detail, sizeof(detail), "getter-GetResult-native hr=0x%08lX show=%d used=%d count=%zu", static_cast<unsigned long>(hr), showing_ ? 1 : 0, inprocess_used_ ? 1 : 0, result_count_);
            ObserveNativeReason(detail); return hr;
        }
    }
    HRESULT STDMETHODCALLTYPE AddPlace(IShellItem* item, FDAP location) override {
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        const HRESULT hr = native_->AddPlace(item, location);
        if (!CanCaptureInprocess() || hr != S_OK) return Unsupported(Setting::Place, hr);
        try {
            SFGAOF attributes = SFGAO_FILESYSTEM | SFGAO_FOLDER;
            struct Text { PWSTR value = nullptr; ~Text() { CoTaskMemFree(value); } } path, label;
            FileDialogPlace place;
            ComPtr<IShellItem2> item2;
            if (item && item->QueryInterface(IID_PPV_ARGS(&item2)) == S_OK)
                item2->GetString(PKEY_ItemNameDisplay, &label.value);
            if ((!label.value || !*label.value) && item) {
                CoTaskMemFree(label.value); label.value = nullptr;
                item->GetDisplayName(SIGDN_NORMALDISPLAY, &label.value);
            }
            const HRESULT attributes_hr = item ? item->GetAttributes(attributes, &attributes) : E_POINTER;
            const HRESULT path_hr = item ? item->GetDisplayName(SIGDN_FILESYSPATH, &path.value) : E_POINTER;
            const bool label_ok = CustomLabel(label.value, place.label);
            char detail[224]{};
            std::snprintf(detail, sizeof(detail), "place seq=%zu attrhr=%08lX attrs=%08lX pathhr=%08lX path=%u label=%u position=%u",
                calls_.size(), static_cast<unsigned long>(attributes_hr), static_cast<unsigned long>(attributes),
                static_cast<unsigned long>(path_hr), path.value ? 1u : 0u, label_ok ? 1u : 0u, static_cast<unsigned>(location));
            ObserveNativeReason(detail);
            bool computer = false;
            if (item && (attributes & SFGAO_FOLDER) && !(attributes & SFGAO_FILESYSTEM)) {
                ComPtr<IShellItem> known; int order = 1;
                computer = SHGetKnownFolderItem(FOLDERID_ComputerFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&known)) == S_OK &&
                    item->Compare(known.Get(), SICHINT_CANONICAL, &order) == S_OK && order == 0;
            }
            if (computer && places_.size() < 32 && (location == FDAP_TOP || location == FDAP_BOTTOM) && label_ok) {
                place.path = picker_navigation::kComputerPath; place.location = static_cast<uint32_t>(location);
                places_.push_back(std::move(place));
                ObserveNativeReason("place-computer-captured");
                SetterCall call; call.setting = Setting::Place; call.native_result = hr;
                return Track(std::move(call));
            }
            if (item && (attributes & SFGAO_FOLDER) && !(attributes & SFGAO_FILESYSTEM) &&
                places_.size() < 32 && (location == FDAP_TOP || location == FDAP_BOTTOM) && label_ok) {
                ComPtr<IShellItem> library_target;
                Text library_path;
                if (ResolveLibraryPlaceFolder(item, library_target) &&
                    library_target->GetDisplayName(SIGDN_FILESYSPATH, &library_path.value) == S_OK && library_path.value) {
                    std::u16string copied;
                    if (CopyText(library_path.value, copied)) {
                        place.path.assign(copied.begin(), copied.end());
                        place.location = static_cast<uint32_t>(location);
                        places_.push_back(std::move(place));
                        ObserveNativeReason("place-library-captured");
                        SetterCall call; call.setting = Setting::Place; call.native_result = hr;
                        return Track(std::move(call));
                    }
                }
            }
            if (!item || places_.size() >= 32 || (location != FDAP_TOP && location != FDAP_BOTTOM) ||
                attributes_hr != S_OK ||
                (attributes & (SFGAO_FILESYSTEM | SFGAO_FOLDER)) != (SFGAO_FILESYSTEM | SFGAO_FOLDER) ||
                path_hr != S_OK || !path.value || !label_ok) {
                // Only log a namespace GUID, never a caller path or display name.
                Text parsing;
                if (item && item->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &parsing.value) == S_OK && parsing.value &&
                    wcsncmp(parsing.value, L"::{", 3) == 0 && wcslen(parsing.value) >= 40 && parsing.value[39] == L'}') {
                    bool guid_only = true;
                    for (size_t i = 3; i < 39; ++i) { const auto c = parsing.value[i]; if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F') || c == L'-')) guid_only = false; }
                    if (guid_only) { char namespace_id[39]{}; for (size_t i = 0; i < 38; ++i) namespace_id[i] = static_cast<char>(parsing.value[i + 2]);
                        std::snprintf(detail, sizeof(detail), "place-namespace=%s", namespace_id); ObserveNativeReason(detail); }
                }
                return Unsupported(Setting::Place, hr);
            }
            std::u16string copied;
            if (!CopyText(path.value, copied)) return Unsupported(Setting::Place, hr);
            place.path.assign(copied.begin(), copied.end()); place.location = static_cast<uint32_t>(location);
            places_.push_back(std::move(place));
            SetterCall call; call.setting = Setting::Place; call.native_result = hr;
            return Track(std::move(call));
        } catch (...) { MarkNativeOnly("place-snapshot-failed"); return hr; }
    }
    HRESULT STDMETHODCALLTYPE SetDefaultExtension(LPCWSTR text) override { return Text(Setting::DefaultExtension, text, &IFileDialog::SetDefaultExtension); }
    HRESULT STDMETHODCALLTYPE Close(HRESULT result) override {
        if (FAILED(Thread())) return RPC_E_WRONG_THREAD;
        if (inprocess_) return inprocess_->Close(result);
        if (showing_ && bridge_result_ && cancel_) {
            close_requested_ = true; close_result_ = result;
            return SetEvent(cancel_.Get()) ? S_OK : HRESULT_FROM_WIN32(GetLastError());
        }
        return native_->Close(result);
    }
    HRESULT STDMETHODCALLTYPE SetClientGuid(REFGUID guid) override {
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        const HRESULT hr = native_->SetClientGuid(guid);
        if (!CanCaptureInprocess() || hr != S_OK) return Unsupported(Setting::ClientGuid, hr);
        try {
            if (!client_state_) client_state_ = services_.client_state ? services_.client_state : std::make_shared<FileDialogClientState>();
            client_guid_ = guid;
            SetterCall call; call.setting = Setting::ClientGuid; call.native_result = hr;
            return Track(std::move(call));
        } catch (...) { MarkNativeOnly("client-state-initialize-failed"); return hr; }
    }
    HRESULT STDMETHODCALLTYPE ClearClientData() override {
        {
            char detail[192]{}; std::snprintf(detail, sizeof(detail), "clear-client-data-enter show=%d bridge=%d inproc=%d used=%d state=%d guid=%d count=%zu", showing_ ? 1 : 0, bridge_result_ ? 1 : 0, inprocess_ ? 1 : 0, inprocess_used_ ? 1 : 0, client_state_ ? 1 : 0, client_guid_ ? 1 : 0, result_count_);
            ObserveNativeReason(detail);
        }
        if (const auto hr = Mutable(); FAILED(hr)) return DiagnosticResult("clear-client-data-mutable", hr);
        if (!showing_ && bridge_result_ && client_state_ && client_guid_) {
            // Pulse displayed this dialog (files, folders or Save; accepted or
            // cancelled) and owns its history. The native mirror never ran Show,
            // so its ClearClientData can fail (E_FAIL); callers that check it
            // abort before reading the accepted result (QQ's multi-file Open then
            // never sent the files). Native is still cleared, best effort only.
            const HRESULT native_cleared = native_->ClearClientData();
            char detail[80]{};
            std::snprintf(detail, sizeof(detail), "clear-client-data-native hr=0x%08lX", static_cast<unsigned long>(native_cleared));
            ObserveNativeReason(detail);
            const HRESULT cleared = client_state_->Clear(*client_guid_) ? S_OK : E_FAIL;
            return DiagnosticResult("clear-client-data-bridge", cleared);
        }
        const HRESULT hr = native_->ClearClientData();
        if (!CanCaptureInprocess() || hr != S_OK || !client_state_ || !client_guid_)
            return Unsupported(Setting::ClearClientData, hr);
        if (!client_state_->Clear(*client_guid_)) return Unsupported(Setting::ClearClientData, hr);
        SetterCall call; call.setting = Setting::ClearClientData; call.native_result = hr;
        return Track(std::move(call));
    }
    HRESULT STDMETHODCALLTYPE SetFilter(IShellItemFilter* filter) override {
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        const HRESULT result = native_->SetFilter(filter);
        // The mirrored native object owns exactly the native one reference.
        // Borrow it only while native_ lives; take a strong callback snapshot.
        if (result == S_OK) shell_filter_ = filter;
        SetterCall call; call.setting = Setting::ShellFilter; call.native_result = result; call.value = filter ? 1u : 0u;
        if (inprocess_) {
            // A running provider cannot replace the visible enumeration atomically.
            // End this Show rather than silently retaining a stale filter or replaying native UI.
            inprocess_->Close(HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED));
        }
        return Track(std::move(call));
    }
    HRESULT STDMETHODCALLTYPE GetResults(IShellItemArray** items) override {
        if (!items) return DiagnosticResult("getter-GetResults-null", E_POINTER);
        *items = nullptr;
        if (FAILED(Thread())) return DiagnosticResult("getter-GetResults-wrong-thread", RPC_E_WRONG_THREAD);
        if (factory_ != DialogFactory::Open) return DiagnosticResult("getter-GetResults-factory", E_NOINTERFACE);
        if (inprocess_) {
            char detail[160]{}; std::snprintf(detail, sizeof(detail), "getter-GetResults-state in_fileok=%d closed=%d bridge=%d count=%zu", inprocess_->InFileOk() ? 1 : 0, inprocess_->Closed() ? 1 : 0, bridge_result_ ? 1 : 0, result_count_);
            ObserveNativeReason(detail);
            return DiagnosticResult("getter-GetResults", SnapshotArray(true, items));
        }
        if (bridge_result_) {
            char detail[160]{}; std::snprintf(detail, sizeof(detail), "getter-GetResults-final-state count=%zu items=%d show=%d", result_count_, items_ ? 1 : 0, showing_ ? 1 : 0);
            ObserveNativeReason(detail);
            return DiagnosticResult("getter-GetResults-final", items_ ? items_.CopyTo(items) : E_UNEXPECTED);
        }
        {
            ComPtr<IFileOpenDialog> open; const auto hr = native_.As(&open);
            const HRESULT result = FAILED(hr) ? hr : open->GetResults(items);
            char detail[160]{}; std::snprintf(detail, sizeof(detail), "getter-GetResults-native hr=0x%08lX show=%d used=%d count=%zu", static_cast<unsigned long>(result), showing_ ? 1 : 0, inprocess_used_ ? 1 : 0, result_count_);
            ObserveNativeReason(detail); return result;
        }
    }
    HRESULT STDMETHODCALLTYPE GetSelectedItems(IShellItemArray** items) override {
        if (!items) return DiagnosticResult("getter-GetSelectedItems-null", E_POINTER);
        *items = nullptr;
        if (FAILED(Thread())) return DiagnosticResult("getter-GetSelectedItems-wrong-thread", RPC_E_WRONG_THREAD);
        if (factory_ != DialogFactory::Open) return DiagnosticResult("getter-GetSelectedItems-factory", E_NOINTERFACE);
        if (inprocess_) {
            char detail[160]{}; std::snprintf(detail, sizeof(detail), "getter-GetSelectedItems-state in_fileok=%d closed=%d bridge=%d count=%zu op=%d", inprocess_->InFileOk() ? 1 : 0, inprocess_->Closed() ? 1 : 0, bridge_result_ ? 1 : 0, result_count_, static_cast<int>(ResultOperation()));
            ObserveNativeReason(detail);
            // The native folder picker reports the pending result via this API
            // during FileOk, even when the view has no highlighted rows.
            if (inprocess_->InFileOk() && ResultOperation() == wire::Operation::PickFolder)
                return DiagnosticResult("getter-GetSelectedItems-fileok", SnapshotArray(true, items));
            return DiagnosticResult("getter-GetSelectedItems", SnapshotArray(false, items));
        }
        if (bridge_result_) {
            char detail[160]{}; std::snprintf(detail, sizeof(detail), "getter-GetSelectedItems-final-state count=%zu items=%d show=%d op=%d", result_count_, items_ ? 1 : 0, showing_ ? 1 : 0, static_cast<int>(ResultOperation()));
            ObserveNativeReason(detail);
            return DiagnosticResult("getter-GetSelectedItems-final", items_ ? items_.CopyTo(items) : E_UNEXPECTED);
        }
        if (!CanCaptureInprocess()) MarkNativeOnly("selected-items-without-inprocess");
        {
            ComPtr<IFileOpenDialog> open; const auto hr = native_.As(&open);
            const HRESULT result = FAILED(hr) ? hr : open->GetSelectedItems(items);
            char detail[160]{}; std::snprintf(detail, sizeof(detail), "getter-GetSelectedItems-native hr=0x%08lX show=%d used=%d count=%zu", static_cast<unsigned long>(result), showing_ ? 1 : 0, inprocess_used_ ? 1 : 0, result_count_);
            ObserveNativeReason(detail); return result;
        }
    }
    HRESULT STDMETHODCALLTYPE SetSaveAsItem(IShellItem* item) override {
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        if (factory_ != DialogFactory::Save) return E_NOINTERFACE;
        if (inspecting_metadata_) return HRESULT_FROM_WIN32(ERROR_BUSY);
        AddRef();
        struct Hold { FileDialog* self; ~Hold() { self->inspecting_metadata_ = false; self->Release(); } } hold{this};
        inspecting_metadata_ = true;
        ++metadata_epoch_; metadata_seen_ = true; readonly_collection_ = false;
        ComPtr<IFileSaveDialog> save; const HRESULT queried = native_.As(&save); if (FAILED(queried)) return queried;
        SetterCall call; call.setting = Setting::SaveAsItem; call.value = item ? 1u : 0u;
        call.native_result = save->SetSaveAsItem(item);
        const HRESULT captured = save_as_item_.ObserveSetSaveAsItem(item, native_.Get(), call.native_result);
        DiagnosticResult("save-as-item-capture", captured);
        if (call.native_result == S_OK) explicit_folder_ = item != nullptr;
        if (captured != S_OK) MarkNativeOnly("save-as-item-outside-filesystem-subset");
        return Track(std::move(call));
    }
    HRESULT STDMETHODCALLTYPE SetProperties(IPropertyStore* properties) override {
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        if (factory_ != DialogFactory::Save) return E_NOINTERFACE;
        if (inspecting_metadata_) return HRESULT_FROM_WIN32(ERROR_BUSY);
        save_metadata_requested_ = true;
        AddRef();
        struct Hold { FileDialog* self; ~Hold() { self->inspecting_metadata_ = false; self->Release(); } } hold{this};
        inspecting_metadata_ = true;
        ComPtr<IFileSaveDialog> save;
        const HRESULT queried = native_.As(&save); if (FAILED(queried)) return queried;
        const HRESULT result = save->SetProperties(properties);
        if (result != S_OK) return Unsupported(Setting::SaveProperties, result);
        metadata_seen_ = true; readonly_collection_ = false;
        const HRESULT captured = properties_.SetStore(properties);
        DiagnosticResult("properties-capture", captured);
        if (FAILED(captured)) {
            const auto& status = properties_.LastCaptureStatus();
            char diagnostic[144]{};
            std::snprintf(diagnostic, sizeof(diagnostic), "property-store-failure count=%lu index=%lu type=%u hr=0x%08lX",
                static_cast<unsigned long>(status.count), static_cast<unsigned long>(status.index),
                static_cast<unsigned>(status.type), static_cast<unsigned long>(captured));
            ObserveNativeReason(diagnostic);
        }
        if (captured != S_OK) { properties_owned_ = false; return Unsupported(Setting::SaveProperties, result); }
        properties_owned_ = true;
        SetterCall call; call.setting = Setting::SaveProperties; call.native_result = result;
        return Track(std::move(call));
    }
    HRESULT STDMETHODCALLTYPE SetCollectedProperties(IPropertyDescriptionList* properties, BOOL append) override {
        if (const auto hr = Thread(); FAILED(hr)) return hr;
        if (factory_ != DialogFactory::Save) return E_NOINTERFACE;
        if (inspecting_metadata_) return HRESULT_FROM_WIN32(ERROR_BUSY);
        if (inprocess_) {
            // Applications like CorelDRAW invoke SetCollectedProperties(nullptr, TRUE)
            // inside OnTypeChange during Show and then read GetProperties/ApplyProperties.
            save_metadata_requested_ = true;
            AddRef();
            struct Hold { FileDialog* self; ~Hold() { self->inspecting_metadata_ = false; self->Release(); } } hold{this};
            inspecting_metadata_ = true;
            ComPtr<IFileSaveDialog> save;
            const HRESULT queried = native_.As(&save); if (FAILED(queried)) return queried;
            const HRESULT result = save->SetCollectedProperties(properties, append);
            if (result != S_OK) return result;
            if (!properties && properties_owned_) {
                properties_collected_ = true;
                return result;
            }
            const HRESULT captured = properties_.SetCollected(properties);
            DiagnosticResult("live-properties-collection-capture", captured);
            if (captured == S_OK) {
                properties_owned_ = true;
                properties_collected_ = true;
            }
            return result;
        }
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        save_metadata_requested_ = true;
        AddRef();
        struct Hold { FileDialog* self; ~Hold() { self->inspecting_metadata_ = false; self->Release(); } } hold{this};
        inspecting_metadata_ = true;
        const uint64_t epoch = ++metadata_epoch_;
        readonly_collection_ = false;
        HRESULT result = E_FAIL; bool invoked = false;
        try {
            ComPtr<IFileSaveDialog> save; const HRESULT queried = native_.As(&save); if (FAILED(queried)) return queried;
            ComPtr<IPropertyDescriptionList> list = properties;
            result = save->SetCollectedProperties(properties, append); invoked = true;
            UINT count = 0; const HRESULT counted = result == S_OK ? (list ? list->GetCount(&count) : S_OK) : E_PENDING;
            char detail[128]{};
            std::snprintf(detail, sizeof(detail), "collected hr=0x%08lX append=%u list=%u count_hr=0x%08lX count=%u",
                static_cast<unsigned long>(result), append ? 1u : 0u, properties ? 1u : 0u, static_cast<unsigned long>(counted), count);
            ObserveNativeReason(detail);
            if (result == S_OK && counted == S_OK && list) ReportCollectedSchema(list.Get(), count);
            bool supported = result == S_OK && counted == S_OK && count == 1 && append == FALSE && !metadata_seen_;
            ComPtr<IPropertyDescription> description;
            if (supported) supported = list && list->GetAt(0, IID_PPV_ARGS(&description)) == S_OK && description;
            if (supported) {
                constexpr GUID ownership = {0x5F5AFF6A, 0x37E5, 0x4780, {0x97, 0xEA, 0x80, 0xC7, 0x56, 0x5C, 0xF5, 0x35}};
                PROPERTYKEY key{}; VARTYPE type{}; PROPDESC_TYPE_FLAGS flags{};
                supported = description->GetPropertyKey(&key) == S_OK && key.fmtid == ownership && key.pid == 34 &&
                    description->GetPropertyType(&type) == S_OK && type == (VT_VECTOR | VT_LPWSTR) &&
                    description->GetTypeFlags(PDTF_MASK_ALL, &flags) == S_OK && static_cast<uint32_t>(flags) == 0x8000001Bu;
                struct Name { PWSTR value = nullptr; ~Name() { CoTaskMemFree(value); } } name;
                supported = supported && description->GetCanonicalName(&name.value) == S_OK && name.value &&
                    wcscmp(name.value, L"System.Security.EncryptionOwners") == 0;
            }
            supported = supported && epoch == metadata_epoch_ && !metadata_seen_;
            if (supported) {
                readonly_collection_ = true;
                SetterCall call; call.setting = Setting::ReadonlyOwnershipCollection; call.native_result = result;
                return Track(std::move(call));
            }
            metadata_seen_ = true;
            const HRESULT captured = result == S_OK && epoch == metadata_epoch_ ? properties_.SetCollected(list.Get()) : E_NOTIMPL;
            DiagnosticResult("properties-collection-capture", captured);
            if (FAILED(captured) && list) {
                ComPtr<IPropertyStore> snapshot;
                if (properties_.Snapshot(&snapshot) == S_OK) {
                    for (UINT i = 0; i < std::min<UINT>(count, 16); ++i) {
                        ComPtr<IPropertyDescription> field; PROPERTYKEY key{}; VARTYPE expected = VT_EMPTY; PROPVARIANT value{};
                        HRESULT value_hr = list->GetAt(i, IID_PPV_ARGS(&field));
                        if (value_hr == S_OK && field) value_hr = field->GetPropertyKey(&key);
                        if (value_hr == S_OK) value_hr = field->GetPropertyType(&expected);
                        if (value_hr == S_OK) value_hr = snapshot->GetValue(key, &value);
                        char schema[144]{};
                        std::snprintf(schema, sizeof(schema), "property-value-schema index=%u expected=%u actual=%u hr=0x%08lX",
                            i, static_cast<unsigned>(expected), static_cast<unsigned>(value.vt), static_cast<unsigned long>(value_hr));
                        ObserveNativeReason(schema); PropVariantClear(&value);
                    }
                }
            }
            if (captured == S_OK) {
                properties_owned_ = true; properties_collected_ = true;
                SetterCall call; call.setting = Setting::SaveProperties; call.native_result = result;
                return Track(std::move(call));
            }
            properties_owned_ = false;
            return Unsupported(Setting::SaveProperties, result);
        } catch (...) {
            metadata_seen_ = true; MarkNativeOnly("collected-inspection-exception");
            return invoked ? Unsupported(Setting::SaveProperties, result) : E_FAIL;
        }
    }
    HRESULT STDMETHODCALLTYPE GetProperties(IPropertyStore** properties) override {
        if (!properties) return E_POINTER;
        *properties = nullptr;
        if (const auto hr = Thread(); FAILED(hr)) return hr;
        if (properties_owned_ && bridge_result_) {
            if (properties_collected_ && ((inprocess_ && inprocess_->InFileOk() && !inprocess_->Closed()) || properties_accepted_))
                return properties_.Snapshot(properties);
            return E_UNEXPECTED;
        }
        if (properties_owned_) {
            ComPtr<IFileSaveDialog> save; const HRESULT queried = native_.As(&save);
            return FAILED(queried) ? queried : save->GetProperties(properties);
        }
        if (readonly_collection_ && !metadata_seen_) {
            if (inprocess_) {
                if (!inprocess_->InFileOk() || inprocess_->Closed()) return E_UNEXPECTED;
                return PSCreateMemoryPropertyStore(IID_PPV_ARGS(properties));
            }
            if (readonly_properties_result_) return PSCreateMemoryPropertyStore(IID_PPV_ARGS(properties));
            if (bridge_result_) return E_UNEXPECTED; // Cancel/Close/failure is not a saved result.
            ComPtr<IFileSaveDialog> save; const HRESULT queried = native_.As(&save);
            return FAILED(queried) ? queried : save->GetProperties(properties);
        }
        if (save_as_item_.HasCall() && !save_metadata_requested_) {
            // No collection was requested: native GetProperties fails before,
            // during and after an accepted SaveAsItem Show. Keep that getter
            // contract instead of inventing metadata from the source filename.
            ComPtr<IFileSaveDialog> save; const HRESULT queried = native_.As(&save);
            return FAILED(queried) ? queried : save->GetProperties(properties);
        }
        if (bridge_result_) return E_NOTIMPL;
        return SaveCall("GetProperties", Setting::SaveProperties, properties != nullptr, 0, [&](IFileSaveDialog* save) { return save->GetProperties(properties); });
    }
    HRESULT STDMETHODCALLTYPE ApplyProperties(IShellItem* item, IPropertyStore* properties, HWND owner, IFileOperationProgressSink* sink) override {
        if (bridge_result_ && save_as_item_.HasCall() && !save_metadata_requested_) {
            if (const auto hr = Thread(); FAILED(hr)) return hr;
            if (!item || !properties) return E_POINTER;
            // The documented Shell copy helper acts on the supplied existing
            // item/store, not the dialog's initial or accepted source identity.
            ComPtr<IFileSaveDialog> save; const HRESULT queried = native_.As(&save);
            return FAILED(queried) ? queried : save->ApplyProperties(item, properties, owner, sink);
        }
        if (properties_owned_ && bridge_result_) {
            if (const auto hr = Thread(); FAILED(hr)) return hr;
            if (!properties_accepted_ && !(inprocess_ && inprocess_->InFileOk() && !inprocess_->Closed())) return E_UNEXPECTED;
            ComPtr<IFileSaveDialog> save; const HRESULT queried = native_.As(&save);
            return FAILED(queried) ? queried : save->ApplyProperties(item, properties, owner, sink);
        }
        if (bridge_result_) return E_NOTIMPL;
        return SaveCall("ApplyProperties", Setting::SaveProperties, properties != nullptr, 0, [&](IFileSaveDialog* save) { return save->ApplyProperties(item, properties, owner, sink); });
    }
    HRESULT STDMETHODCALLTYPE SetCancelButtonLabel(LPCWSTR text) override {
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        if (!native2_) return E_NOINTERFACE;
        const HRESULT hr = native2_->SetCancelButtonLabel(text);
        try {
            SetterCall call; call.setting = Setting::CancelButtonLabel; call.native_result = hr;
            if (SUCCEEDED(hr) && !CopyText(text, call.text)) MarkNativeOnly("cancel-label-snapshot-invalid");
            Track(std::move(call));
        } catch (...) { MarkNativeOnly("cancel-label-snapshot-allocation"); }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE SetNavigationRoot(IShellItem* root) override {
        if (const auto hr = Thread(); FAILED(hr)) return hr;
        if (!native2_) return E_NOINTERFACE;
        if (showing_ && bridge_result_ && !inprocess_) return E_UNEXPECTED;
        std::wstring path;
        const HRESULT captured = CaptureNavigationRoot(root, path);
        if (inprocess_ && (captured != S_OK || !inprocess_->SupportsNavigationRoot())) return E_NOTIMPL;
        const HRESULT hr = native2_->SetNavigationRoot(root);
        if (hr == E_INVALIDARG) return hr;
        if (hr != S_OK || captured != S_OK) { MarkNativeOnly("navigation-root-outside-filesystem-subset", &IID_IFileDialog2); return hr; }
        if (inprocess_) {
            const HRESULT updated = inprocess_->SetNavigationRoot(path);
            if (updated != S_OK) { inprocess_->Close(updated); return updated; }
        }
        navigation_root_ = std::move(path); navigation_root_item_ = root;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE EnableOpenDropDown(DWORD id) override {
        return AddContainer(PULSE_PICKER_UI_V2_CONTROL_OPEN_DROPDOWN, id, nullptr);
    }
    HRESULT STDMETHODCALLTYPE AddMenu(DWORD id, LPCWSTR text) override {
        return AddContainer(PULSE_PICKER_UI_V2_CONTROL_MENU, id, text);
    }
    HRESULT STDMETHODCALLTYPE AddPushButton(DWORD id, LPCWSTR text) override {
        return AddCustom(false, id, text);
    }
    HRESULT STDMETHODCALLTYPE AddComboBox(DWORD id) override {
        return AddCombo(id);
    }
    HRESULT STDMETHODCALLTYPE AddRadioButtonList(DWORD id) override {
        return AddValueControl(6,id,nullptr,FALSE);
    }
    HRESULT STDMETHODCALLTYPE AddCheckButton(DWORD id, LPCWSTR text, BOOL checked) override {
        return AddValueControl(7,id,text,checked);
    }
    HRESULT STDMETHODCALLTYPE AddEditBox(DWORD id, LPCWSTR text) override {
        return AddValueControl(8,id,text,FALSE);
    }
    HRESULT STDMETHODCALLTYPE AddSeparator(DWORD id) override {
        if (!CanCaptureInprocess())
            return CustomizeCall("AddSeparator", false, id, 0, 0, [&](IFileDialogCustomize* c) { return c->AddSeparator(id); });
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        ComPtr<IFileDialogCustomize> native;
        HRESULT hr = native_.As(&native); if (FAILED(hr)) return hr;
        hr = native->AddSeparator(id);
        if (hr != S_OK) { MarkNativeOnly("separator-native-failure"); return hr; }
        try {
            FileDialogCustomControl control;
            control.kind = PULSE_PICKER_UI_V2_CONTROL_SEPARATOR;
            control.id = id; control.has_parent = custom_group_;
            control.parent = control.has_parent ? custom_group_id_ : 0;
            if (FindCustom(id) || custom_controls_.size() >= PULSE_PICKER_UI_V2_MAX_CONTROLS) {
                MarkNativeOnly("separator-unrepresentable"); return hr;
            }
            custom_controls_.push_back(std::move(control));
        } catch (...) { MarkNativeOnly("separator-allocation"); }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE AddText(DWORD id, LPCWSTR text) override {
        if (!CanCaptureInprocess())
            return CustomizeCall("AddText", false, id, 0, 0, [&](IFileDialogCustomize* c) { return c->AddText(id, text); });
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        ComPtr<IFileDialogCustomize> native;
        HRESULT hr = native_.As(&native); if (FAILED(hr)) return hr;
        hr = native->AddText(id, text);
        if (hr != S_OK) { MarkNativeOnly("text-control-native-failure", &IID_IFileDialogCustomize); return hr; }
        try {
            FileDialogCustomControl control;
            control.kind = PULSE_PICKER_UI_V2_CONTROL_TEXT;
            control.id = id;
            control.has_parent = custom_group_;
            control.parent = control.has_parent ? custom_group_id_ : 0;
            if (FindCustom(id) || custom_controls_.size() >= PULSE_PICKER_UI_V2_MAX_CONTROLS || !CustomLabel(text, control.label)) {
                MarkNativeOnly("text-control-unrepresentable", &IID_IFileDialogCustomize);
                return hr;
            }
            custom_controls_.push_back(std::move(control));
        } catch (...) { MarkNativeOnly("text-control-allocation", &IID_IFileDialogCustomize); }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE SetControlLabel(DWORD id, LPCWSTR text) override {
        return ChangeCustom(id, text, 0, true);
    }
    HRESULT STDMETHODCALLTYPE GetControlState(DWORD id, CDCONTROLSTATEF* state) override {
        if (FAILED(Thread())) return RPC_E_WRONG_THREAD;
        if (inprocess_ || inprocess_used_) {
            if (!state) return E_POINTER;
            const auto* control = FindCustom(id);
            if (!control) return E_INVALIDARG;
            *state = static_cast<CDCONTROLSTATEF>(control->state & 3u);
            return S_OK;
        }
        if (CanCaptureInprocess()) {
            if (FindCustom(id)) {
                ComPtr<IFileDialogCustomize> native;
                const auto hr = native_.As(&native);
                return FAILED(hr) ? hr : native->GetControlState(id, state);
            }
            return ProbeUncapturedCustomize("GetControlState", true, id, 0, 0,
                [&](IFileDialogCustomize* customize) { return customize->GetControlState(id, state); });
        }
        return CustomizeCall("GetControlState", true, id, 0, 0, [&](IFileDialogCustomize* customize) { return customize->GetControlState(id, state); });
    }
    HRESULT STDMETHODCALLTYPE SetControlState(DWORD id, CDCONTROLSTATEF state) override {
        return ChangeCustom(id, nullptr, static_cast<DWORD>(state), false);
    }
    HRESULT STDMETHODCALLTYPE GetEditBoxText(DWORD id, WCHAR** text) override {
        if (FAILED(Thread())) return RPC_E_WRONG_THREAD;
        if (inprocess_ || inprocess_used_) {
            if (!text) return E_POINTER;
            *text = nullptr;
            const auto* control = FindCustom(id);
            if (!control || control->kind != 8) return E_INVALIDARG;
            return CopyResultText(control->text, text);
        }
        if (CanCaptureInprocess()) {
            if (const auto* control = FindCustom(id); control && control->kind == 8) {
                ComPtr<IFileDialogCustomize> native;
                const auto hr = native_.As(&native);
                return FAILED(hr) ? hr : native->GetEditBoxText(id, text);
            }
            return ProbeUncapturedCustomize("GetEditBoxText", true, id, 0, 0,
                [&](IFileDialogCustomize* customize) { return customize->GetEditBoxText(id, text); });
        }
        return CustomizeCall("GetEditBoxText", true, id, 0, 0, [&](IFileDialogCustomize* customize) { return customize->GetEditBoxText(id, text); });
    }
    HRESULT STDMETHODCALLTYPE SetEditBoxText(DWORD id, LPCWSTR text) override {
        return ChangeValueControl(id,text,FALSE,true);
    }
    HRESULT STDMETHODCALLTYPE GetCheckButtonState(DWORD id, BOOL* checked) override {
        if (FAILED(Thread())) return RPC_E_WRONG_THREAD;
        if (inprocess_ || inprocess_used_) {
            if (!checked) return E_POINTER;
            const auto* control = FindCustom(id);
            if (!control || control->kind != 7) return E_INVALIDARG;
            *checked = control->checked ? TRUE : FALSE;
            return S_OK;
        }
        if (CanCaptureInprocess()) {
            if (const auto* control = FindCustom(id); control && control->kind == 7) {
                ComPtr<IFileDialogCustomize> native;
                const auto hr = native_.As(&native);
                return FAILED(hr) ? hr : native->GetCheckButtonState(id, checked);
            }
            return ProbeUncapturedCustomize("GetCheckButtonState", true, id, 0, 0,
                [&](IFileDialogCustomize* customize) { return customize->GetCheckButtonState(id, checked); });
        }
        return CustomizeCall("GetCheckButtonState", true, id, 0, 0, [&](IFileDialogCustomize* customize) { return customize->GetCheckButtonState(id, checked); });
    }
    HRESULT STDMETHODCALLTYPE SetCheckButtonState(DWORD id, BOOL checked) override {
        return ChangeValueControl(id,nullptr,checked,false);
    }
    HRESULT STDMETHODCALLTYPE AddControlItem(DWORD id, DWORD item, LPCWSTR text) override {
        return ChangeItem(ItemMutation::Add, id, item, text, 0);
    }
    HRESULT STDMETHODCALLTYPE RemoveControlItem(DWORD id, DWORD item) override {
        return ChangeItem(ItemMutation::Remove, id, item, nullptr, 0);
    }
    HRESULT STDMETHODCALLTYPE RemoveAllControlItems(DWORD id) override {
        return ChangeItem(ItemMutation::Clear, id, 0, nullptr, 0);
    }
    HRESULT STDMETHODCALLTYPE GetControlItemState(DWORD id, DWORD item, CDCONTROLSTATEF* state) override {
        if (FAILED(Thread())) return RPC_E_WRONG_THREAD;
        if (inprocess_ || inprocess_used_) {
            if (!state) return E_POINTER;
            auto* control = FindCustom(id);
            if (!control || control->kind < PULSE_PICKER_UI_V2_CONTROL_COMBO || control->kind > 6) return E_INVALIDARG;
            const auto* found = FindItem(*control, item);
            if (!found) return E_INVALIDARG;
            *state = static_cast<CDCONTROLSTATEF>(found->state & 3u);
            return S_OK;
        }
        if (CanCaptureInprocess()) {
            if (auto* control = FindCustom(id); control && control->kind >= PULSE_PICKER_UI_V2_CONTROL_COMBO && control->kind <= 6) {
                ComPtr<IFileDialogCustomize> native;
                const HRESULT hr = native_.As(&native);
                return FAILED(hr) ? hr : native->GetControlItemState(id, item, state);
            }
            return ProbeUncapturedCustomize("GetControlItemState", true, id, item, 0,
                [&](IFileDialogCustomize* customize) { return customize->GetControlItemState(id, item, state); });
        }
        return CustomizeCall("GetControlItemState", true, id, item, 0, [&](IFileDialogCustomize* customize) { return customize->GetControlItemState(id, item, state); });
    }
    HRESULT STDMETHODCALLTYPE SetControlItemState(DWORD id, DWORD item, CDCONTROLSTATEF state) override {
        return ChangeItem(ItemMutation::State, id, item, nullptr, static_cast<DWORD>(state));
    }
    HRESULT STDMETHODCALLTYPE GetSelectedControlItem(DWORD id, DWORD* item) override {
        if (FAILED(Thread())) return RPC_E_WRONG_THREAD;
        if (inprocess_ || inprocess_used_) { if(!item) return E_POINTER; const auto* control=FindCustom(id); if(!control || !control->has_selected || control->kind==4) return E_INVALIDARG; *item=control->selected_item_id; return S_OK; }
        if (CanCaptureInprocess()) {
            if (auto* control = FindCustom(id); control && control->kind >= PULSE_PICKER_UI_V2_CONTROL_COMBO && control->kind <= 6) {
                ComPtr<IFileDialogCustomize> native;
                const HRESULT hr = native_.As(&native);
                return FAILED(hr) ? hr : native->GetSelectedControlItem(id, item);
            }
            return ProbeUncapturedCustomize("GetSelectedControlItem", true, id, 0, 0,
                [&](IFileDialogCustomize* customize) { return customize->GetSelectedControlItem(id, item); });
        }
        return CustomizeCall("GetSelectedControlItem", true, id, 0, 0, [&](IFileDialogCustomize* customize) { return customize->GetSelectedControlItem(id, item); });
    }
    HRESULT STDMETHODCALLTYPE SetSelectedControlItem(DWORD id, DWORD item) override {
        return ChangeItem(ItemMutation::Select, id, item, nullptr, 0);
    }
    HRESULT STDMETHODCALLTYPE StartVisualGroup(DWORD id, LPCWSTR text) override {
        return AddCustom(true, id, text);
    }
    HRESULT STDMETHODCALLTYPE EndVisualGroup() override {
        return EndCustom();
    }
    HRESULT STDMETHODCALLTYPE MakeProminent(DWORD id) override {
        const auto report = [&](HRESULT hr) {
            const auto* control=FindCustom(id);
            const uint32_t kind=control?control->kind:0;
            const auto feature=kind==PULSE_PICKER_UI_V2_CONTROL_GROUP?PULSE_PICKER_UI_V2_FEATURE_CUSTOM_PROMINENT_GROUP:PULSE_PICKER_UI_V2_FEATURE_CUSTOM_PROMINENT_CONTROL;
            char detail[192]{};
            std::snprintf(detail,sizeof(detail),"prominent id=%lu kind=%u parent=%lu nested=%u capture=%u feature=%u hr=%lu",
                id,kind,static_cast<unsigned long>(control?control->parent:0),control&&control->has_parent?1u:0u,CanCaptureInprocess()?1u:0u,
                services_.inprocess_provider&&(services_.inprocess_provider->api.implemented_features&feature)?1u:0u,static_cast<unsigned long>(hr));
            ObserveNativeReason(detail);
            return hr;
        };
        const auto* control=FindCustom(id);
        const bool supported=control && (control->kind==PULSE_PICKER_UI_V2_CONTROL_GROUP || control->kind==PULSE_PICKER_UI_V2_CONTROL_BUTTON ||
            control->kind==PULSE_PICKER_UI_V2_CONTROL_COMBO || control->kind==PULSE_PICKER_UI_V2_CONTROL_MENU || control->kind==PULSE_PICKER_UI_V2_CONTROL_CHECK);
        const bool unchanged=control && (control->kind==PULSE_PICKER_UI_V2_CONTROL_RADIO || control->kind==PULSE_PICKER_UI_V2_CONTROL_EDIT || control->kind==PULSE_PICKER_UI_V2_CONTROL_TEXT);
        if (CanCaptureInprocess() && (supported || unchanged)) {
            if (const auto hr=Mutable(); FAILED(hr)) return hr;
            ComPtr<IFileDialogCustomize> native; HRESULT hr=native_.As(&native); if(FAILED(hr)) return hr;
            hr=native->MakeProminent(id);
            if(hr==S_OK && supported) FindCustom(id)->state |= PULSE_PICKER_UI_V2_CONTROL_PROMINENT;
            return report(hr);
        }
        return report(CustomizeCall("MakeProminent", false, id, 0, 0, [&](IFileDialogCustomize* customize) { return customize->MakeProminent(id); }));
    }
    HRESULT STDMETHODCALLTYPE SetControlItemText(DWORD id, DWORD item, LPCWSTR text) override {
        return ChangeItem(ItemMutation::Label, id, item, text, 0);
    }
    HRESULT STDMETHODCALLTYPE GetWindow(HWND* window) override {
        if (!window) return E_POINTER; *window = nullptr;
        if (FAILED(Thread())) return RPC_E_WRONG_THREAD;
        if (inprocess_) return DiagnosticResult("getter-GetWindow", inprocess_->GetWindow(window));
        if (inprocess_used_ || bridge_result_) return E_UNEXPECTED;
        if (!CanCaptureInprocess()) MarkNativeOnly("get-window-without-inprocess", &IID_IOleWindow);
        ComPtr<IOleWindow> ole; const HRESULT hr = native_.As(&ole);
        return FAILED(hr) ? hr : ole->GetWindow(window);
    }
    HRESULT STDMETHODCALLTYPE ContextSensitiveHelp(BOOL enter) override {
        if (FAILED(Thread())) return RPC_E_WRONG_THREAD;
        if (inprocess_ || inprocess_used_) return E_NOTIMPL;
        MarkNativeOnly("context-sensitive-help", &IID_IOleWindow);
        ComPtr<IOleWindow> ole; const HRESULT hr = native_.As(&ole);
        return FAILED(hr) ? hr : ole->ContextSensitiveHelp(enter);
    }
private:
    void ObserveNativeReason(const char* reason, const IID* iid = nullptr) noexcept {
        if (!services_.on_native_reason || notifying_reason_.test_and_set(std::memory_order_acquire)) return;
        try { services_.on_native_reason(reason, iid); } catch (...) {} // Diagnostics cannot affect COM semantics.
        notifying_reason_.clear(std::memory_order_release);
    }
    HRESULT DiagnosticResult(const char* stage, HRESULT hr) noexcept {
        char detail[160]{};
        std::snprintf(detail, sizeof(detail), "%s hr=0x%08lX", stage, static_cast<unsigned long>(hr));
        ObserveNativeReason(detail); return hr;
    }
    void MarkNativeOnly(const char* reason, const IID* iid = nullptr) noexcept {
        native_only_ = true;
        ObserveNativeReason(reason, iid);
    }
    wire::Operation ResultOperation() const {
        if (factory_ == DialogFactory::Save) return wire::Operation::SaveFile;
        FILEOPENDIALOGOPTIONS options{};
        if (native_->GetOptions(&options) == S_OK && (options & FOS_PICKFOLDERS)) return wire::Operation::PickFolder;
        return wire::Operation::OpenFiles;
    }
    enum class SnapshotPart { Folder, Selection, Candidate };
    static HRESULT CopyResultText(const std::wstring& value, LPWSTR* text) {
        const size_t bytes = (value.size() + 1) * sizeof(wchar_t);
        auto* copy = static_cast<wchar_t*>(CoTaskMemAlloc(bytes));
        if (!copy) return E_OUTOFMEMORY;
        std::copy(value.begin(), value.end(), copy); copy[value.size()] = 0; *text = copy; return S_OK;
    }
    HRESULT SnapshotItem(SnapshotPart part, IShellItem** item) {
        try {
            FileDialogInprocessSnapshot snapshot; const HRESULT hr = inprocess_->Read(snapshot);
            if (FAILED(hr)) return DiagnosticResult("getter-ShellItem-snapshot", hr);
            const std::wstring& path = part == SnapshotPart::Folder ? snapshot.folder :
                (part == SnapshotPart::Candidate ? snapshot.candidate : snapshot.selection);
            if (part == SnapshotPart::Folder && picker_navigation::IsComputerPath(path))
                return SHGetKnownFolderItem(FOLDERID_ComputerFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(item));
            if (path.empty()) return DiagnosticResult("getter-ShellItem-empty", E_FAIL);
            if (part == SnapshotPart::Candidate && (!(snapshot.flags & PULSE_PICKER_UI_V2_STATE_CANDIDATE_READY) || snapshot.candidates.size() != 1)) return E_UNEXPECTED;
            return CreatePickerShellItem(part == SnapshotPart::Folder ? wire::Operation::PickFolder : ResultOperation(), path, item, part != SnapshotPart::Folder && allow_missing_result_, result_native_options_);
        } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; } catch (...) { return E_FAIL; }
    }
    HRESULT ReadBrowserSelection(BOOL none_implies_folder, IShellItemArray** items) noexcept {
        const wire::Operation operation = ResultOperation();
        if (!inprocess_) return items_ ? items_.CopyTo(items) : CO_E_OBJNOTCONNECTED;
        FileDialogInprocessSnapshot snapshot;
        HRESULT hr = inprocess_->Read(snapshot);
        if (FAILED(hr)) return hr;
        if (!snapshot.selections.empty())
            return CreatePickerShellItemArray(operation, snapshot.selections,
                                              items, allow_missing_result_, result_native_options_);
        // At confirmation, Pulse has a concrete folder even without a selected row.
        // Give the caller's retained shell view the same candidate as GetSelectedItems.
        if (inprocess_->InFileOk() && !inprocess_->Closed() &&
            (snapshot.flags & PULSE_PICKER_UI_V2_STATE_CANDIDATE_READY) && !snapshot.candidates.empty()) {
            return DiagnosticResult("picker-browser-selection-confirmed-current",
                CreatePickerShellItemArray(operation, snapshot.candidates,
                                           items, allow_missing_result_, result_native_options_));
        }
        // Only a folder dialog falls back to the browsed directory; an empty file
        // selection stays empty.
        if (operation != wire::Operation::PickFolder) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        // Outside confirmation, a missing row is still an empty selection.
        if (!none_implies_folder || snapshot.folder.empty()) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        ComPtr<IShellItem> folder;
        hr = picker_navigation::IsComputerPath(snapshot.folder)
            ? SHGetKnownFolderItem(FOLDERID_ComputerFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&folder))
            : CreatePickerShellItem(wire::Operation::PickFolder, snapshot.folder,
                                    &folder, false, result_native_options_);
        return FAILED(hr) ? hr : SHCreateShellItemArrayFromShellItem(folder.Get(), IID_PPV_ARGS(items));
    }
    HRESULT SnapshotArray(bool result, IShellItemArray** items) {
        if (result && (!inprocess_->InFileOk() || inprocess_->Closed())) return E_UNEXPECTED;
        try {
            FileDialogInprocessSnapshot snapshot; const HRESULT hr = inprocess_->Read(snapshot);
            if (FAILED(hr)) return hr;
            if (result && !(snapshot.flags & PULSE_PICKER_UI_V2_STATE_CANDIDATE_READY)) return E_UNEXPECTED;
            const auto& paths = result ? snapshot.candidates : snapshot.selections;
            if (ResultOperation() == wire::Operation::PickFolder) {
                char detail[144]{};
                std::snprintf(detail, sizeof(detail), "picker-folder-snapshot source=%s flags=0x%08X selections=%zu candidates=%zu",
                              result ? "candidate" : "selection", snapshot.flags,
                              snapshot.selections.size(), snapshot.candidates.size());
                ObserveNativeReason(detail);
            }
            if (paths.empty()) return E_FAIL;
            return CreatePickerShellItemArray(ResultOperation(), paths, items, allow_missing_result_, result_native_options_);
        } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; } catch (...) { return E_FAIL; }
    }
    static HRESULT WINAPI InprocessOverwrite(void* context, const PulsePickerUiV2OverwriteEvent* event, uint32_t* response) noexcept {
        auto* self = static_cast<FileDialog*>(context);
        self->inprocess_callback_seen_ = true;
        self->inprocess_caller_callback_seen_ = true;
        if (!response) { self->inprocess_malformed_callback_ = true; return E_POINTER; }
        *response = PULSE_PICKER_UI_V2_OVERWRITE_DEFAULT;
        if (!event) { self->inprocess_malformed_callback_ = true; return E_INVALIDARG; }
        try { return self->DispatchOverwrite(*event, response); }
        catch (const std::bad_alloc&) { return E_OUTOFMEMORY; } catch (...) { return E_FAIL; }
    }
    HRESULT DispatchOverwrite(const PulsePickerUiV2OverwriteEvent& event, uint32_t* response) {
        if (FAILED(Thread()) || !inprocess_) return RPC_E_WRONG_THREAD;
        if (factory_ != DialogFactory::Save) return E_NOTIMPL;
        const HRESULT observed = inprocess_->ObserveOverwrite(event);
        DiagnosticResult("inprocess-overwrite-observe", observed);
        if (FAILED(observed)) return observed;
        struct Exit { FileDialogInprocessSession* session; ~Exit() { session->LeaveEvent(); } } exit{inprocess_.get()};
        if (subscriptions_.empty()) return S_OK;
        struct Entry { DWORD cookie; ComPtr<IFileDialogEvents> proxy; uint64_t order; };
        std::vector<Entry> subscriptions;
        for (const auto& [cookie, value] : subscriptions_) subscriptions.push_back({cookie, value.proxy, value.order});
        std::sort(subscriptions.begin(), subscriptions.end(), [](const Entry& a, const Entry& b) { return a.order < b.order; });
        const std::wstring target(event.target.data, event.target.units);
        FileDialogInprocessSnapshot snapshot;
        const HRESULT queried = inprocess_->Read(snapshot);
        if (FAILED(queried)) return queried;
        if (snapshot.candidate != target) return E_UNEXPECTED;
        ComPtr<IShellItem> item;
        const HRESULT materialized = CreatePickerShellItem(wire::Operation::SaveFile, target, &item);
        if (FAILED(materialized)) return materialized;
        for (const auto& subscription : subscriptions) {
            const auto current = subscriptions_.find(subscription.cookie);
            if (current == subscriptions_.end() || current->second.order != subscription.order) continue;
            FDE_OVERWRITE_RESPONSE native_response = FDEOR_DEFAULT;
            const HRESULT hr = subscription.proxy->OnOverwrite(Identity(), item.Get(), &native_response);
            char diagnostic[160]{};
            std::snprintf(diagnostic, sizeof(diagnostic), "inprocess-overwrite-sink order=%llu rawhr=0x%08lX response=%u",
                subscription.order, static_cast<unsigned long>(hr), static_cast<unsigned>(native_response));
            ObserveNativeReason(diagnostic);
            if (inprocess_->Closed()) { *response = PULSE_PICKER_UI_V2_OVERWRITE_REFUSE; return S_OK; }
            if (hr == E_NOTIMPL) continue;
            if (hr != S_OK) return hr;
            if (native_response == FDEOR_DEFAULT) *response = PULSE_PICKER_UI_V2_OVERWRITE_DEFAULT;
            else if (native_response == FDEOR_ACCEPT) *response = PULSE_PICKER_UI_V2_OVERWRITE_ACCEPT;
            else if (native_response == FDEOR_REFUSE) *response = PULSE_PICKER_UI_V2_OVERWRITE_REFUSE;
            else return E_UNEXPECTED;
            return S_OK; // First handled response wins, including DEFAULT.
        }
        return S_OK; // All E_NOTIMPL leaves the initialized DEFAULT response.

    }
    static HRESULT WINAPI InprocessShareViolation(void* context, const PulsePickerUiV2OverwriteEvent* event, uint32_t* response) noexcept {
        auto* self = static_cast<FileDialog*>(context);
        self->inprocess_callback_seen_ = true;
        self->inprocess_caller_callback_seen_ = true;
        if (!response) { self->inprocess_malformed_callback_ = true; return E_POINTER; }
        *response = PULSE_PICKER_UI_V2_OVERWRITE_DEFAULT;
        if (!event) { self->inprocess_malformed_callback_ = true; return E_INVALIDARG; }
        try { return self->DispatchShareViolation(*event, response); }
        catch (const std::bad_alloc&) { return E_OUTOFMEMORY; } catch (...) { return E_FAIL; }
    }
    HRESULT DispatchShareViolation(const PulsePickerUiV2OverwriteEvent& event, uint32_t* response) {
        if (FAILED(Thread()) || !inprocess_) return RPC_E_WRONG_THREAD;
        if (!(result_native_options_ & FOS_SHAREAWARE)) return E_NOTIMPL;
        const HRESULT observed = inprocess_->ObserveShareViolation(event);
        DiagnosticResult("inprocess-share-violation-observe", observed);
        if (FAILED(observed)) return observed;
        struct Exit { FileDialogInprocessSession* session; ~Exit() { session->LeaveEvent(); } } exit{inprocess_.get()};
        if (subscriptions_.empty()) return S_OK;
        struct Entry { DWORD cookie; ComPtr<IFileDialogEvents> proxy; uint64_t order; };
        std::vector<Entry> subscriptions;
        for (const auto& [cookie, value] : subscriptions_) subscriptions.push_back({cookie, value.proxy, value.order});
        std::sort(subscriptions.begin(), subscriptions.end(), [](const Entry& a, const Entry& b) { return a.order < b.order; });
        const std::wstring target(event.target.data, event.target.units);
        FileDialogInprocessSnapshot snapshot;
        const HRESULT queried = inprocess_->Read(snapshot);
        if (FAILED(queried)) return queried;
        if (std::find(snapshot.candidates.begin(), snapshot.candidates.end(), target) == snapshot.candidates.end()) return E_UNEXPECTED;
        ComPtr<IShellItem> item;
        // The target already exists but is locked. Re-running Save validation
        // here would reject it before the caller receives OnShareViolation.
        const HRESULT materialized = CreatePickerShellItem(wire::Operation::OpenFiles, target, &item, false, result_native_options_);
        if (FAILED(materialized)) return materialized;
        for (const auto& subscription : subscriptions) {
            const auto current = subscriptions_.find(subscription.cookie);
            if (current == subscriptions_.end() || current->second.order != subscription.order) continue;
            FDE_SHAREVIOLATION_RESPONSE native_response = FDESVR_DEFAULT;
            const HRESULT hr = subscription.proxy->OnShareViolation(Identity(), item.Get(), &native_response);
            char diagnostic[160]{};
            std::snprintf(diagnostic, sizeof(diagnostic), "inprocess-share-violation-sink order=%llu rawhr=0x%08lX response=%u",
                subscription.order, static_cast<unsigned long>(hr), static_cast<unsigned>(native_response));
            ObserveNativeReason(diagnostic);
            if (inprocess_->Closed()) { *response = PULSE_PICKER_UI_V2_OVERWRITE_REFUSE; return S_OK; }
            if (hr == E_NOTIMPL) continue;
            if (hr != S_OK) return hr;
            if (native_response == FDESVR_DEFAULT) *response = PULSE_PICKER_UI_V2_OVERWRITE_DEFAULT;
            else if (native_response == FDESVR_ACCEPT) *response = PULSE_PICKER_UI_V2_OVERWRITE_ACCEPT;
            else if (native_response == FDESVR_REFUSE) *response = PULSE_PICKER_UI_V2_OVERWRITE_REFUSE;
            else return E_UNEXPECTED;
            return S_OK; // First handled response wins, including DEFAULT.
        }
        return S_OK; // All E_NOTIMPL leaves the initialized DEFAULT response.

    }
    static HRESULT WINAPI InprocessEvent(void* context, const PulsePickerUiV2Event* event) noexcept {
        auto* self = static_cast<FileDialog*>(context);
        self->inprocess_callback_seen_ = true;
        char diagnostic[128]{};
        const unsigned kind = event ? event->kind : 0;
        std::snprintf(diagnostic, sizeof(diagnostic), "inprocess-event-enter kind=%u", kind);
        self->ObserveNativeReason(diagnostic);
        HRESULT hr = E_FAIL;
        if (!event) self->inprocess_malformed_callback_ = true;
        try { hr = event ? self->DispatchInprocess(*event) : E_INVALIDARG; }
        catch (const std::bad_alloc&) { hr = E_OUTOFMEMORY; } catch (...) { hr = E_FAIL; }
        std::snprintf(diagnostic, sizeof(diagnostic), "inprocess-event-return kind=%u hr=0x%08lX", kind, static_cast<unsigned long>(hr));
        self->ObserveNativeReason(diagnostic);
        return hr;
    }
    HRESULT DispatchInprocess(const PulsePickerUiV2Event& event) {
        if (FAILED(Thread()) || !inprocess_) return RPC_E_WRONG_THREAD;
        HRESULT hr = inprocess_->Observe(event);
        DiagnosticResult("inprocess-observe-return", hr);
        if (FAILED(hr)) { inprocess_malformed_callback_ = true; if (event.kind == PULSE_PICKER_UI_V2_EVENT_INCLUDE_ITEM) inprocess_->Close(hr); return hr; }
        struct Exit { FileDialogInprocessSession* session; ~Exit() { session->LeaveEvent(); } } exit{inprocess_.get()};
        if (event.kind == PULSE_PICKER_UI_V2_EVENT_NAVIGATION_COMPLETE) {
            if (!event.proposed_folder.data || !event.proposed_folder.units || event.proposed_folder.units > PULSE_PICKER_UI_V2_MAX_UNITS) return E_INVALIDARG;
            const std::wstring path(event.proposed_folder.data, event.proposed_folder.units);
            const auto pending = std::find_if(pending_folders_.begin(), pending_folders_.end(), [&](const auto& item) { return item.path == path; });
            if (pending == pending_folders_.end()) return E_UNEXPECTED;
            auto folder = pending->folder;
            pending_folders_.erase(pending);
            if (event.navigation_result != S_OK) return S_OK;
            FileDialogInprocessSnapshot state;
            if (inprocess_->Read(state) != S_OK || _wcsicmp(state.folder.c_str(), path.c_str())) return E_UNEXPECTED;
            SetterCall call; call.setting = Setting::Folder; call.native_result = native_->SetFolder(folder.Get());
            if (call.native_result != S_OK) return call.native_result;
            explicit_folder_ = explicit_set_folder_ = true; call.filesystem_folder = true;
            call.text.assign(path.begin(), path.end());
            return Track(std::move(call));
        }
        if (event.kind == PULSE_PICKER_UI_V2_EVENT_INCLUDE_ITEM) {
            if (!shell_filter_ || !event.proposed_folder.data || !event.proposed_folder.units ||
                event.proposed_folder.units > PULSE_PICKER_UI_V2_MAX_UNITS) return E_INVALIDARG;
            const std::wstring path(event.proposed_folder.data, event.proposed_folder.units);
            ComPtr<IShellItem> item;
            const wchar_t* parsing = picker_navigation::IsComputerPath(path) ? L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}" : path.c_str();
            const HRESULT created = SHCreateItemFromParsingName(parsing, nullptr, IID_PPV_ARGS(&item));
            if (created != S_OK || !item) {
                const HRESULT failure = FAILED(created) ? created : E_UNEXPECTED;
                inprocess_->Close(failure); return failure;
            }
            ComPtr<IShellItemFilter> filter = shell_filter_;
            inprocess_caller_callback_seen_ = true;
            // Native IFileDialog does not call GetEnumFlagsForItem. IncludeItem
            // filters views, not typed navigation or the final typed result.
            return filter->IncludeItem(item.Get());
        }
        // Strong snapshot in Advise order. A callback can remove itself/another
        // sink or register a replacement using a recycled native cookie.
        struct Entry { DWORD cookie; ComPtr<IFileDialogEvents> proxy; uint64_t order; };
        std::vector<Entry> snapshot;
        for (const auto& [cookie, subscription] : subscriptions_) snapshot.push_back({cookie, subscription.proxy, subscription.order});
        std::sort(snapshot.begin(), snapshot.end(), [](const Entry& a, const Entry& b) { return a.order < b.order; });
        if (services_.legacy_browse_callback) {
            HWND browse_window = ResolveBrowseCallbackWindow(event.window);
            if (event.kind == PULSE_PICKER_UI_V2_EVENT_READY) {
                inprocess_caller_callback_seen_ = true;
                services_.legacy_browse_callback(browse_window, BFFM_INITIALIZED, 0);
            } else if (event.kind == PULSE_PICKER_UI_V2_EVENT_SELECTION_CHANGED || event.kind == PULSE_PICKER_UI_V2_EVENT_FOLDER_CHANGED) {
                ComPtr<IShellItem> selected;
                HRESULT got = event.kind == PULSE_PICKER_UI_V2_EVENT_SELECTION_CHANGED ? GetCurrentSelection(&selected) : GetFolder(&selected);
                PIDLIST_ABSOLUTE id = nullptr;
                if (got == S_OK && selected && SHGetIDListFromObject(selected.Get(), &id) == S_OK && id) {
                    inprocess_caller_callback_seen_ = true;
                    try { services_.legacy_browse_callback(browse_window, BFFM_SELCHANGED, reinterpret_cast<LPARAM>(id)); }
                    catch (...) { CoTaskMemFree(id); throw; }
                    CoTaskMemFree(id);
                }
            }
        }
        if (event.kind == PULSE_PICKER_UI_V2_EVENT_READY) return S_OK;
        if (event.kind == PULSE_PICKER_UI_V2_EVENT_PROPERTY_CHANGED) {
            if (!properties_owned_ || event.control_id >= properties_.Fields().size() ||
                event.property_value_count > 16 || (event.property_value_count && !event.property_values)) return E_INVALIDARG;
            std::vector<std::wstring> values;
            for (uint32_t i = 0; i < event.property_value_count; ++i) {
                const auto& value = event.property_values[i];
                if (value.units > PULSE_PICKER_UI_V2_MAX_UNITS || (value.units && !value.data)) return E_INVALIDARG;
                values.emplace_back(value.units ? std::wstring(value.data, value.units) : std::wstring());
            }
            const PROPERTYKEY key = properties_.Fields()[event.control_id].key;
            return properties_.EditDraft(key, values);
        }
        if (event.kind == PULSE_PICKER_UI_V2_EVENT_FILE_OK && properties_owned_ && properties_.HasInvalidEdits()) return S_FALSE;
        const auto interactive = [&](const FileDialogCustomControl* control) {
            if (!control || (control->state & 3u) != 3u) return false;
            if (!control->has_parent || (control->state & PULSE_PICKER_UI_V2_CONTROL_PROMINENT)) return true;
            const auto* parent=FindCustom(control->parent);
            return parent && (parent->state & 3u)==3u;
        };
        if (event.kind == PULSE_PICKER_UI_V2_EVENT_BUTTON_CLICKED) {
            const auto* button = FindCustom(event.control_id);
            if (!interactive(button) || button->kind != PULSE_PICKER_UI_V2_CONTROL_BUTTON) return E_INVALIDARG;
        }
        if(event.kind==PULSE_PICKER_UI_V2_EVENT_CONTROL_ACTIVATING) {
            const auto* control=FindCustom(event.control_id);
            if(!interactive(control) || (control->kind!=4 && control->kind!=5)) return E_INVALIDARG;
        }
        if (event.kind == PULSE_PICKER_UI_V2_EVENT_ITEM_SELECTED || event.kind == PULSE_PICKER_UI_V2_EVENT_OPEN_DROPDOWN_SELECTED) {
            auto* control = FindCustom(event.control_id);
            auto* item = control ? FindItem(*control, event.item_id) : nullptr;
            if (!interactive(control) || (event.kind==PULSE_PICKER_UI_V2_EVENT_OPEN_DROPDOWN_SELECTED ? control->kind!=5 : (control->kind!=3 && control->kind!=4 && control->kind!=6)) || !item || item->state != 3) return E_INVALIDARG;
            ComPtr<IFileDialogCustomize> native; hr = native_.As(&native);
            if (SUCCEEDED(hr) && (control->kind == PULSE_PICKER_UI_V2_CONTROL_COMBO || control->kind==6)) hr = native->SetSelectedControlItem(event.control_id, event.item_id);
            if (hr != S_OK) { inprocess_->Close(FAILED(hr) ? hr : E_UNEXPECTED); return hr; }
            if(control->kind!=PULSE_PICKER_UI_V2_CONTROL_MENU) { control->has_selected = true; control->selected_item_id = event.item_id; }
            if(event.kind==PULSE_PICKER_UI_V2_EVENT_OPEN_DROPDOWN_SELECTED) return S_OK;
        }
        if(event.kind==PULSE_PICKER_UI_V2_EVENT_CHECK_TOGGLED || event.kind==PULSE_PICKER_UI_V2_EVENT_EDIT_CHANGED) {
            auto* control=FindCustom(event.control_id);
            const bool text_event=event.kind==PULSE_PICKER_UI_V2_EVENT_EDIT_CHANGED;
            if(!interactive(control) || control->kind!=(text_event?8u:7u) || (!text_event && event.item_id>1))return E_INVALIDARG;
            std::wstring value;
            if(text_event) {
                if(event.control_text.units>PULSE_PICKER_UI_V2_MAX_UNITS || (event.control_text.units && !event.control_text.data))return E_INVALIDARG;
                if(event.control_text.units)value.assign(event.control_text.data,event.control_text.units);
                if(value.find(L'\0')!=value.npos)return E_INVALIDARG;
            }
            ComPtr<IFileDialogCustomize> native;hr=native_.As(&native);
            if(SUCCEEDED(hr))hr=text_event?native->SetEditBoxText(control->id,value.c_str()):native->SetCheckButtonState(control->id,event.item_id?TRUE:FALSE);
            if(hr!=S_OK){inprocess_->Close(FAILED(hr)?hr:E_UNEXPECTED);return hr;}
            if(text_event){control->text=std::move(value);return S_OK;}
            control->checked=event.item_id!=0;
        }
        ComPtr<IShellItem> proposed;
        if (event.kind == PULSE_PICKER_UI_V2_EVENT_FOLDER_CHANGING) {
            if (!event.proposed_folder.data || !event.proposed_folder.units || event.proposed_folder.units > PULSE_PICKER_UI_V2_MAX_UNITS) return E_INVALIDARG;
            if (!snapshot.empty()) {
                const std::wstring path(event.proposed_folder.data, event.proposed_folder.units);
                hr = picker_navigation::IsComputerPath(path) ?
                    SHGetKnownFolderItem(FOLDERID_ComputerFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&proposed)) :
                    CreatePickerShellItem(wire::Operation::PickFolder, path, &proposed, false, result_native_options_);
                if (FAILED(hr)) return hr;
            }
        }
        for (const auto& entry : snapshot) {
            const auto current = subscriptions_.find(entry.cookie);
            if (current == subscriptions_.end() || current->second.order != entry.order) continue;
            inprocess_caller_callback_seen_ = true;
            char sink_diagnostic[160]{};
            std::snprintf(sink_diagnostic, sizeof(sink_diagnostic), "inprocess-sink-enter kind=%lu order=%llu", static_cast<unsigned long>(event.kind), entry.order);
            ObserveNativeReason(sink_diagnostic);
            RECT before_rect{};
            const BOOL before_valid = GetWindowRect(event.window, &before_rect);
            const BOOL before_visible = IsWindowVisible(event.window);
            const LONG_PTR before_style = GetWindowLongPtrW(event.window, GWL_EXSTYLE);
            switch (event.kind) {
            case PULSE_PICKER_UI_V2_EVENT_FOLDER_CHANGING:
                hr = entry.proxy->OnFolderChanging(Identity(), proposed.Get());
                break;
            case PULSE_PICKER_UI_V2_EVENT_FOLDER_CHANGED: hr = entry.proxy->OnFolderChange(Identity()); break;
            case PULSE_PICKER_UI_V2_EVENT_SELECTION_CHANGED: hr = entry.proxy->OnSelectionChange(Identity()); break;
            case PULSE_PICKER_UI_V2_EVENT_TYPE_CHANGED: hr = entry.proxy->OnTypeChange(Identity()); break;
            case PULSE_PICKER_UI_V2_EVENT_FILE_OK: hr = entry.proxy->OnFileOk(Identity()); break;
            case PULSE_PICKER_UI_V2_EVENT_CHECK_TOGGLED:
            case PULSE_PICKER_UI_V2_EVENT_CONTROL_ACTIVATING:
            case PULSE_PICKER_UI_V2_EVENT_ITEM_SELECTED:
            case PULSE_PICKER_UI_V2_EVENT_BUTTON_CLICKED: {
                ComPtr<IFileDialogControlEvents> controls;
                hr = entry.proxy.As(&controls);
                if (SUCCEEDED(hr)) hr = event.kind == PULSE_PICKER_UI_V2_EVENT_CHECK_TOGGLED ? controls->OnCheckButtonToggled(static_cast<IFileDialogCustomize*>(this),event.control_id,event.item_id?TRUE:FALSE) : event.kind == PULSE_PICKER_UI_V2_EVENT_CONTROL_ACTIVATING ? controls->OnControlActivating(static_cast<IFileDialogCustomize*>(this),event.control_id) : event.kind == PULSE_PICKER_UI_V2_EVENT_ITEM_SELECTED ?
                    controls->OnItemSelected(static_cast<IFileDialogCustomize*>(this), event.control_id, event.item_id) :
                    controls->OnButtonClicked(static_cast<IFileDialogCustomize*>(this), event.control_id);
                break;
            }
            default: return E_INVALIDARG;
            }
            RECT after_rect{};
            const BOOL after_valid = GetWindowRect(event.window, &after_rect);
            const BOOL after_visible = IsWindowVisible(event.window);
            const LONG_PTR after_style = GetWindowLongPtrW(event.window, GWL_EXSTYLE);
            char window_diagnostic[320]{};
            std::snprintf(window_diagnostic, sizeof(window_diagnostic),
                "inprocess-sink-window kind=%lu order=%llu valid=%u/%u visible=%u/%u rect=%ld,%ld,%ld,%ld/%ld,%ld,%ld,%ld exstyle=%llX/%llX",
                static_cast<unsigned long>(event.kind), entry.order, before_valid ? 1u : 0u, after_valid ? 1u : 0u,
                before_visible ? 1u : 0u, after_visible ? 1u : 0u,
                before_rect.left, before_rect.top, before_rect.right, before_rect.bottom,
                after_rect.left, after_rect.top, after_rect.right, after_rect.bottom,
                static_cast<unsigned long long>(before_style), static_cast<unsigned long long>(after_style));
            ObserveNativeReason(window_diagnostic);
            std::snprintf(sink_diagnostic, sizeof(sink_diagnostic), "inprocess-sink-return kind=%lu order=%llu rawhr=0x%08lX",
                static_cast<unsigned long>(event.kind), entry.order, static_cast<unsigned long>(hr));
            ObserveNativeReason(sink_diagnostic);
            if (event.kind == PULSE_PICKER_UI_V2_EVENT_BUTTON_CLICKED || event.kind == PULSE_PICKER_UI_V2_EVENT_ITEM_SELECTED || event.kind == PULSE_PICKER_UI_V2_EVENT_CONTROL_ACTIVATING || event.kind == PULSE_PICKER_UI_V2_EVENT_CHECK_TOGGLED) hr = S_OK; // Native ignores all control-event HRESULTs.
            // Native oracle (both Advise orders): E_NOTIMPL is unhandled,
            // not a veto, for these standard events. Preserve every other HR.
            if (hr == E_NOTIMPL && (event.kind == PULSE_PICKER_UI_V2_EVENT_FOLDER_CHANGING || event.kind == PULSE_PICKER_UI_V2_EVENT_TYPE_CHANGED ||
                event.kind == PULSE_PICKER_UI_V2_EVENT_FOLDER_CHANGED || event.kind == PULSE_PICKER_UI_V2_EVENT_SELECTION_CHANGED ||
                event.kind == PULSE_PICKER_UI_V2_EVENT_FILE_OK)) hr = S_OK;
            if (inprocess_->Closed()) return S_OK;
            // Native FileOk oracle: Advise order, first non-S_OK stops this round.
            // Other notification aggregation remains experimental, not certified.
            if (hr != S_OK) return event.kind == PULSE_PICKER_UI_V2_EVENT_FILE_OK ? inprocess_->CompleteFileOk(hr) : hr;
        }
        return event.kind == PULSE_PICKER_UI_V2_EVENT_FILE_OK ? inprocess_->CompleteFileOk(S_OK) : S_OK;
    }
    ~FileDialog() {
        DestroyBrowseProxy();
        // Final Release already disconnected weak owner access. Releasing a
        // native subscription can destroy an arbitrary caller-provided sink.
        for (const auto& entry : subscriptions_) native_->Unadvise(entry.first);
        subscriptions_.clear();
    }
    IFileDialog* Identity() { return factory_ == DialogFactory::Open ? static_cast<IFileDialog*>(static_cast<IFileOpenDialog*>(this)) : static_cast<IFileDialog*>(static_cast<IFileSaveDialog*>(this)); }
    HRESULT Thread() const { return GetCurrentThreadId() == thread_ ? S_OK : RPC_E_WRONG_THREAD; }
    HRESULT Mutable() const {
        if (FAILED(Thread())) return RPC_E_WRONG_THREAD;
        return showing_ && bridge_result_ ? E_UNEXPECTED : S_OK;
    }
    static bool CopyText(LPCWSTR text, std::u16string& copy, size_t* observed_units = nullptr) {
        if (!text) return false;
        size_t size = 0;
        while (size <= wire::kMaxStringUnits && text[size]) ++size;
        if (observed_units) *observed_units = size;
        if (size > wire::kMaxStringUnits) return false;
        copy.assign(text, text + size); return true;
    }
    static const char* SettingName(Setting setting) noexcept {
        switch (setting) {
        case Setting::Options: return "SetOptions";
        case Setting::FileTypes: return "SetFileTypes";
        case Setting::FileTypeIndex: return "SetFileTypeIndex";
        case Setting::Folder: return "SetFolder";
        case Setting::DefaultFolder: return "SetDefaultFolder";
        case Setting::FileName: return "SetFileName";
        case Setting::DefaultExtension: return "SetDefaultExtension";
        case Setting::Title: return "SetTitle";
        case Setting::OkButtonLabel: return "SetOkButtonLabel";
        case Setting::CancelButtonLabel: return "SetCancelButtonLabel";
        case Setting::FileNameLabel: return "SetFileNameLabel";
        case Setting::Place: return "AddPlace";
        case Setting::ClientGuid: return "SetClientGuid";
        case Setting::ClearClientData: return "ClearClientData";
        case Setting::Events: return "Events";
        case Setting::Customize: return "Customize";
        case Setting::SaveProperties: return "SaveProperties";
        case Setting::ReadonlyOwnershipCollection: return "ReadonlyOwnershipCollection";
        case Setting::SaveAsItem: return "SetSaveAsItem";
        case Setting::ShellFilter: return "SetFilter";
        default: return "Unknown";
        }
    }
    void ReportSetter(const SetterCall& call) noexcept {
        // Runtime's entire record is bounded to 256 bytes. Emit the sequence
        // independently; extension chunks stay below 120 bytes including metadata.
        if (calls_.size() >= 256) return;
        char detail[128]{};
        std::snprintf(detail, sizeof(detail), "setter seq=%zu method=%s hr=0x%08lX value=%lu",
            calls_.size(), SettingName(call.setting), static_cast<unsigned long>(call.native_result), static_cast<unsigned long>(call.value));
        ObserveNativeReason(detail);
        try {
            if (call.setting == Setting::FileName || call.setting == Setting::Title ||
                call.setting == Setting::DefaultExtension || call.setting == Setting::OkButtonLabel ||
                call.setting == Setting::FileNameLabel || call.setting == Setting::CancelButtonLabel ||
                call.setting == Setting::Folder) {
                std::string text_detail = "setter-text seq=" + std::to_string(calls_.size()) +
                    " method=" + SettingName(call.setting) +
                    " value=" + Utf8ForLog(call.text, 512);
                ObserveNativeReason(text_detail.c_str());
            }
        } catch (...) {}
        if (call.setting == Setting::FileTypes) {
            for (size_t i = 0; i < call.filters.size(); ++i) {
                const auto& pattern = call.filters[i].pattern;
                // Classify syntax only: never log caller filenames or labels.
                std::snprintf(detail, sizeof(detail), "filter seq=%zu index=%zu units=%zu star=%u all=%u semicolon=%u",
                    calls_.size(), i, pattern.size(), pattern == u"*" ? 1u : 0u,
                    pattern == u"*.*" ? 1u : 0u, pattern.find(u';') != pattern.npos ? 1u : 0u);
                ObserveNativeReason(detail);
                unsigned extension_stars = 0, questions = 0, invalid = 0;
                bool extension = false;
                for (size_t offset = 0; offset < pattern.size(); ++offset) {
                    const auto ch = pattern[offset];
                    if (ch == u';') { extension = false; continue; }
                    if (ch == u'.') extension = true;
                    if (ch == u'*' && extension) ++extension_stars;
                    if (ch == u'?') ++questions;
                    if (ch < 32 || std::u16string_view(u"<>:\"/\\| ").find(ch) != std::u16string_view::npos) ++invalid;
                }
                std::snprintf(detail, sizeof(detail), "filter-shape seq=%zu index=%zu extension_stars=%u questions=%u forbidden=%u",
                    calls_.size(), i, extension_stars, questions, invalid);
                ObserveNativeReason(detail);
                try {
                    std::string filter_detail = "filter-text seq=" + std::to_string(calls_.size()) +
                        " index=" + std::to_string(i) +
                        " label=" + Utf8ForLog(call.filters[i].label, 256) +
                        " pattern=" + Utf8ForLog(pattern, 256);
                    ObserveNativeReason(filter_detail.c_str());
                } catch (...) {}
            }
        }
        if (call.setting != Setting::DefaultExtension) return;
        const bool available = SUCCEEDED(call.native_result);
        const bool path_like = call.text.find_first_of(u"\\/:") != call.text.npos;
        std::snprintf(detail, sizeof(detail), "extension seq=%zu available=%u units=%zu redacted=%u truncated=%u",
            calls_.size(), available ? 1u : 0u, call.text.size(), path_like ? 1u : 0u, call.text.size() > 128 ? 1u : 0u);
        ObserveNativeReason(detail);
        if (!available || path_like) return;
        for (size_t offset = 0; offset < call.text.size() && offset < 128; offset += 8) {
            const int header = std::snprintf(detail, sizeof(detail), "extension seq=%zu offset=%zu utf16=", calls_.size(), offset);
            if (header <= 0 || static_cast<size_t>(header) >= sizeof(detail)) return;
            size_t used = static_cast<size_t>(header);
            for (size_t i = offset; i < call.text.size() && i < offset + 8; ++i) {
                const int written = std::snprintf(detail + used, sizeof(detail) - used, "\\u%04X", static_cast<unsigned>(call.text[i]));
                if (written != 6) return;
                used += 6;
            }
            ObserveNativeReason(detail);
        }
    }
    HRESULT Track(SetterCall call) noexcept {
        const HRESULT hr = call.native_result;
        ReportSetter(call);
        try { calls_.push_back(std::move(call)); return hr; }
        catch (...) { MarkNativeOnly("setter-trace-allocation"); return E_OUTOFMEMORY; }
    }
    HRESULT Unsupported(Setting setting, HRESULT hr) noexcept {
        MarkNativeOnly("unsupported-setting");
        SetterCall call; call.setting = setting; call.native_result = hr;
        return Track(std::move(call));
    }
    HRESULT Text(Setting setting, LPCWSTR text, HRESULT (STDMETHODCALLTYPE IFileDialog::*method)(LPCWSTR)) {
        if (inprocess_) {
            if (const auto hr = Thread(); FAILED(hr)) return hr;
            const auto kind = DynamicTextKind(setting);
            if (!kind) return E_NOTIMPL;
            std::u16string captured;
            if (!(setting == Setting::DefaultExtension && !text) && !CopyText(text, captured)) return E_INVALIDARG;
            std::wstring owned(captured.begin(), captured.end());
            const HRESULT updated = inprocess_->UpdateText(kind, owned);
            if (updated != S_OK) return updated;
            const HRESULT native_result = (native_.Get()->*method)(text);
            if (FAILED(native_result)) { inprocess_->Close(native_result); return native_result; }
            if (setting == Setting::FileName && native_result == S_FALSE) {
                PWSTR current = nullptr;
                const HRESULT queried = native_->GetFileName(&current);
                const bool unchanged = queried == S_OK && current && owned == current;
                CoTaskMemFree(current);
                // Native reports an unchanged filename as S_FALSE. Do not turn
                // that verified no-op into an unrecognized-success replay call.
                if (unchanged) return S_FALSE;
            }
            SetterCall call; call.setting = setting; call.native_result = native_result; call.text = std::move(captured);
            return Track(std::move(call));
        }
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        const HRESULT hr = (native_.Get()->*method)(text);
        if (setting == Setting::FileName) RefreshSaveAsItem(hr);
        SetterCall call; call.setting = setting; call.native_result = hr;
        try {
            // The system dialog accepts null here and clears a previous default.
            // Other text setters retain their own native validation and bounds.
            const bool cleared_extension = setting == Setting::DefaultExtension && text == nullptr;
            size_t units = 0;
            const bool captured = SUCCEEDED(hr) && (cleared_extension || CopyText(text, call.text, &units));
            if (SUCCEEDED(hr) && !captured) MarkNativeOnly("text-snapshot-invalid");
            char diagnostic[160]{};
            std::snprintf(diagnostic, sizeof(diagnostic), "text-snapshot setting=%u null=%u units=%zu captured=%u hr=0x%08lX",
                static_cast<unsigned>(setting), text ? 0u : 1u, units, captured ? 1u : 0u, static_cast<unsigned long>(hr));
            ObserveNativeReason(diagnostic);
            return Track(std::move(call));
        } catch (...) { MarkNativeOnly("text-snapshot-allocation"); return E_OUTOFMEMORY; }
    }
    template<class F> HRESULT Dialog2Call(F&& call) {
        if (const auto hr = Thread(); FAILED(hr)) return hr;
        if (bridge_result_) return E_UNEXPECTED;
        if (!native2_) return E_NOINTERFACE;
        AddRef();
        struct Hold { FileDialog* self; ~Hold() { self->Release(); } } hold{this};
        try {
            const HRESULT hr = call(native2_.Get());
            // Native rejects null/file roots without changing its navigation state.
            // Do not make a failed capability probe disable otherwise supported UI.
            if (hr != E_INVALIDARG) MarkNativeOnly("navigation-root", &IID_IFileDialog2);
            return hr;
        } catch (const std::bad_alloc&) {
            MarkNativeOnly("navigation-root-native-exception", &IID_IFileDialog2);
            return E_OUTOFMEMORY;
        } catch (...) {
            MarkNativeOnly("navigation-root-native-exception", &IID_IFileDialog2);
            return E_FAIL;
        }
    }
    bool CanCaptureInprocess() const noexcept {
        return services_.inprocess_provider || static_cast<bool>(services_.resolve_on_show) ||
            static_cast<bool>(services_.load_inprocess_provider);
    }
    FileDialogCustomControl* FindCustom(DWORD id) {
        for (auto& control : custom_controls_) if (control.id == id) return &control;
        return nullptr;
    }
    static bool CustomLabel(LPCWSTR text, std::wstring& label) {
        if (!text) return false;
        size_t n = 0; while (n <= 256 && text[n]) { if (text[n] == L'\r' || text[n] == L'\n' || text[n] == L'\t') return false; ++n; }
        if (n > 256) return false; label.assign(text, n); return true;
    }
    enum class ItemMutation { Add, Remove, Clear, State, Select, Label };
    static FileDialogCustomItem* FindItem(FileDialogCustomControl& control, DWORD id) {
        for (auto& item : control.items) if (item.id == id) return &item;
        return nullptr;
    }
    static bool EditText(LPCWSTR text,std::wstring& value) {
        if(!text)return false;
        size_t n=0;while(n<=PULSE_PICKER_UI_V2_MAX_UNITS && text[n])++n;
        if(n>PULSE_PICKER_UI_V2_MAX_UNITS)return false;
        value.assign(text,n);return value.find_first_of(L"\r\n") == value.npos;
    }
    HRESULT AddValueControl(uint32_t kind,DWORD id,LPCWSTR text,BOOL checked) {
        const auto call=[&](IFileDialogCustomize* c){return kind==6?c->AddRadioButtonList(id):kind==7?c->AddCheckButton(id,text,checked):c->AddEditBox(id,text);};
        const char* name=kind==6?"AddRadioButtonList":kind==7?"AddCheckButton":"AddEditBox";
        if(!CanCaptureInprocess())return CustomizeCall(name,false,id,0,checked,call);
        if(const auto hr=Mutable();FAILED(hr))return hr;
        ComPtr<IFileDialogCustomize> native;HRESULT hr=native_.As(&native);if(FAILED(hr))return hr;
        hr=call(native.Get());if(hr!=S_OK)return hr;
        try {
            FileDialogCustomControl control;control.kind=kind;control.id=id;control.checked=checked!=FALSE;
            if(FindCustom(id) || custom_controls_.size()>=PULSE_PICKER_UI_V2_MAX_CONTROLS || (kind==7 && !CustomLabel(text,control.label)) || (kind==8 && !EditText(text,control.text))) {MarkNativeOnly("value-control-unrepresentable");return hr;}
            control.has_parent=custom_group_;control.parent=custom_group_?custom_group_id_:0;
            custom_controls_.push_back(std::move(control));
        }catch(...){MarkNativeOnly("value-control-allocation");}
        return hr;
    }
    HRESULT ChangeValueControl(DWORD id,LPCWSTR text,BOOL checked,bool text_value) {
        if(FAILED(Thread()))return RPC_E_WRONG_THREAD;
        const char* method = text_value ? "SetEditBoxText" : "SetCheckButtonState";
        const auto call=[&](IFileDialogCustomize* c){return text_value?c->SetEditBoxText(id,text):c->SetCheckButtonState(id,checked);};
        if(!CanCaptureInprocess())return CustomizeCall(method,false,id,0,checked,call);
        auto* control=FindCustom(id);
        if(!control || control->kind!=(text_value?8u:7u))
            return ProbeUncapturedCustomize(method,false,id,0,checked,call);
        if(!inprocess_){if(const auto hr=Mutable();FAILED(hr))return hr;}
        try {
            auto next=*control;const bool valid=!text_value || EditText(text,next.text);if(!text_value)next.checked=checked!=FALSE;
            if(inprocess_ && !valid)return E_INVALIDARG;
            ComPtr<IFileDialogCustomize> native;HRESULT hr=native_.As(&native);if(FAILED(hr))return hr;
            hr=call(native.Get());
            if(hr!=S_OK || !valid){
                // If native itself rejected the value with E_INVALIDARG without changing
                // state, preserve the mirror and avoid poisoning in-process routing.
                if(!inprocess_ && !(hr==E_INVALIDARG))MarkNativeOnly("value-control-unrepresentable");
                return hr;
            }
            if(!inprocess_){*control=std::move(next);return hr;}
            hr=inprocess_->UpdateControl(next);
            if(hr==S_OK){*control=std::move(next);return S_OK;}
            const HRESULT restored=text_value?native->SetEditBoxText(id,control->text.c_str()):native->SetCheckButtonState(id,control->checked?TRUE:FALSE);
            const HRESULT ui_restored=inprocess_->UpdateControl(*control);
            if(restored!=S_OK || ui_restored!=S_OK){custom_desynchronized_=true;inprocess_->Close(E_UNEXPECTED);}
            return FAILED(hr)?hr:E_UNEXPECTED;
        }catch(...){if(inprocess_)inprocess_->Close(E_OUTOFMEMORY);else MarkNativeOnly("value-control-allocation");return E_OUTOFMEMORY;}
    }
    HRESULT AddContainer(uint32_t kind, DWORD id, LPCWSTR text) {
        const auto call = [&](IFileDialogCustomize* c) { return kind == PULSE_PICKER_UI_V2_CONTROL_MENU ? c->AddMenu(id,text) : c->EnableOpenDropDown(id); };
        if (!CanCaptureInprocess()) return CustomizeCall(kind==4 ? "AddMenu" : "EnableOpenDropDown",false,id,0,0,call);
        if (const auto hr=Mutable(); FAILED(hr)) return hr;
        ComPtr<IFileDialogCustomize> native; HRESULT hr=native_.As(&native); if(FAILED(hr)) return hr;
        hr=call(native.Get()); if(hr!=S_OK) return hr;
        try {
            FileDialogCustomControl control; control.kind=kind;control.id=id;
            if(FindCustom(id) || custom_controls_.size()>=PULSE_PICKER_UI_V2_MAX_CONTROLS || (kind==4 && !CustomLabel(text,control.label))) { MarkNativeOnly("container-unrepresentable"); return hr; }
            control.has_parent=kind==4 && custom_group_;control.parent=control.has_parent ? custom_group_id_ : 0;
            custom_controls_.push_back(std::move(control));
        } catch(...) { MarkNativeOnly("container-allocation"); }
        return hr;
    }
    HRESULT AddCombo(DWORD id) {
        if (!CanCaptureInprocess()) return CustomizeCall("AddComboBox", false, id, 0, 0, [&](IFileDialogCustomize* c) { return c->AddComboBox(id); });
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        ComPtr<IFileDialogCustomize> c; HRESULT hr = native_.As(&c); if (FAILED(hr)) return hr;
        hr = c->AddComboBox(id);
        if (hr != S_OK) { MarkNativeOnly("combo-native-failure"); return hr; }
        try {
            if (FindCustom(id) || custom_controls_.size() >= PULSE_PICKER_UI_V2_MAX_CONTROLS) { MarkNativeOnly("combo-unrepresentable"); return hr; }
            FileDialogCustomControl control; control.kind = PULSE_PICKER_UI_V2_CONTROL_COMBO; control.id = id;
            control.has_parent = custom_group_; control.parent = control.has_parent ? custom_group_id_ : 0;
            custom_controls_.push_back(std::move(control));
        } catch (...) { MarkNativeOnly("combo-allocation"); }
        return hr;
    }
    HRESULT ChangeItem(ItemMutation operation, DWORD id, DWORD item, LPCWSTR text, DWORD state) {
        if (FAILED(Thread())) return RPC_E_WRONG_THREAD;
        const auto call = [&](IFileDialogCustomize* c) -> HRESULT {
            switch (operation) {
            case ItemMutation::Add: return c->AddControlItem(id, item, text);
            case ItemMutation::Remove: return c->RemoveControlItem(id, item);
            case ItemMutation::Clear: return c->RemoveAllControlItems(id);
            case ItemMutation::State: return c->SetControlItemState(id, item, static_cast<CDCONTROLSTATEF>(state));
            case ItemMutation::Select: return c->SetSelectedControlItem(id, item);
            case ItemMutation::Label: return c->SetControlItemText(id, item, text);
            }
            return E_UNEXPECTED;
        };
        const char* method = operation == ItemMutation::Add ? "AddControlItem" : operation == ItemMutation::Remove ? "RemoveControlItem" :
            operation == ItemMutation::Clear ? "RemoveAllControlItems" : operation == ItemMutation::State ? "SetControlItemState" :
            operation == ItemMutation::Select ? "SetSelectedControlItem" : "SetControlItemText";
        auto* control = FindCustom(id);
        if (!CanCaptureInprocess())
            return CustomizeCall(method, false, id, item, state, call, operation == ItemMutation::Clear);
        if (!control || control->kind < PULSE_PICKER_UI_V2_CONTROL_COMBO || control->kind > 6)
            return ProbeUncapturedCustomize(method, false, id, item, state, call, operation == ItemMutation::Clear);
        const bool structural = operation == ItemMutation::Add || operation == ItemMutation::Remove || operation == ItemMutation::Clear;
        if (inprocess_ && operation == ItemMutation::Clear) {
            ComPtr<IFileDialogCustomize> native; HRESULT hr = native_.As(&native); if (FAILED(hr)) return hr;
            // Windows RemoveAllControlItems returns E_NOTIMPL; preserve that no-op even if dynamic items are off.
            hr = native->RemoveAllControlItems(id);
            if (hr == E_NOTIMPL) return hr;
            if (FAILED(hr)) return hr;
            if (!inprocess_->SupportsDynamicItems()) {
                custom_desynchronized_ = true; inprocess_->Close(E_NOTIMPL); return E_NOTIMPL;
            }
            auto next = *control; next.items.clear(); next.has_selected = false; next.selected_item_id = 0;
            try { hr = inprocess_->UpdateControl(next); } catch (...) { hr = E_FAIL; }
            if (hr == S_OK) { *control = std::move(next); return S_OK; }
            const HRESULT restored = RestoreControlItems(native.Get(), *control, next);
            HRESULT ui_restored = E_FAIL; try { ui_restored = inprocess_->UpdateControl(*control); } catch (...) {}
            if (restored != S_OK || ui_restored != S_OK) { custom_desynchronized_ = true; MarkNativeOnly("combo-rollback-failed"); inprocess_->Close(E_UNEXPECTED); return E_UNEXPECTED; }
            return hr;
        }
        if (inprocess_ && structural && !inprocess_->SupportsDynamicItems()) return E_NOTIMPL;
        if (!inprocess_) { if (const auto hr = Mutable(); FAILED(hr)) return hr; }
        try {
            auto next = *control;
            auto* changed = FindItem(next, item);
            bool valid = true;
            if (operation == ItemMutation::Add) {
                FileDialogCustomItem addition; addition.id = item;
                valid = !changed && next.items.size() < PULSE_PICKER_UI_V2_MAX_CONTROL_ITEMS && CustomLabel(text, addition.label);
                if (valid && inprocess_ && !inprocess_->SupportsControlItemCount(next.items.size() + 1)) return E_NOTIMPL;
                if (valid) next.items.push_back(std::move(addition));
            } else if (operation == ItemMutation::Clear) { next.items.clear(); next.has_selected = false; next.selected_item_id = 0; }
            else if (!changed) valid = false;
            else if (operation == ItemMutation::Remove) {
                std::erase_if(next.items, [&](const auto& value) { return value.id == item; });
                if (next.has_selected && next.selected_item_id == item) { next.has_selected = false; next.selected_item_id = 0; }
            } else if (operation == ItemMutation::Select) { next.has_selected = true; next.selected_item_id = item; }
            else if (operation == ItemMutation::State) { valid = !(state & ~3u); changed->state = state; }
            else valid = CustomLabel(text, changed->label);
            if (inprocess_ && !valid) return E_INVALIDARG;
            ComPtr<IFileDialogCustomize> native; HRESULT hr = native_.As(&native); if (FAILED(hr)) return hr;
            hr = call(native.Get());
            if (hr != S_OK || !valid) {
                // Applications (e.g. CorelDRAW) call RemoveAllControlItems (native E_NOTIMPL)
                // and then loop RemoveControlItem over hundreds of IDs (native E_INVALIDARG).
                // Native did not mutate any state, so preserve the mirror and throttle logs.
                const bool benign_native_reject =
                    hr == E_INVALIDARG || (operation == ItemMutation::Clear && hr == E_NOTIMPL);
                if (!benign_native_reject || ShouldLogCustomizeProbe()) {
                    char diagnostic[160]{};
                    std::snprintf(diagnostic, sizeof(diagnostic), "control-item-rejected method=%s id=%lu item=%lu valid=%u hr=0x%08lX live=%u",
                        method, static_cast<unsigned long>(id), static_cast<unsigned long>(item), valid ? 1u : 0u,
                        static_cast<unsigned long>(hr), inprocess_ ? 1u : 0u);
                    ObserveNativeReason(diagnostic);
                }
                if (!inprocess_ && !benign_native_reject) MarkNativeOnly("combo-item-unrepresentable");
                return hr;
            }
            // Native may choose a selection when adding/removing an item; mirror
            // the observed getter, never assume item zero means no selection.
            DWORD selected = 0; const HRESULT selected_hr = native->GetSelectedControlItem(id, &selected);
            next.has_selected = selected_hr == S_OK; next.selected_item_id = next.has_selected ? selected : 0;
            if (next.has_selected && !FindItem(next, selected)) { MarkNativeOnly("combo-selection-unrepresentable"); if (inprocess_) inprocess_->Close(E_UNEXPECTED); return E_UNEXPECTED; }
            if (!inprocess_) { *control = std::move(next); return hr; }
            try { hr = inprocess_->UpdateControl(next); } catch (...) { hr = E_FAIL; }
            if (hr == S_OK) { *control = std::move(next); return S_OK; }
            const auto* old_item = FindItem(*control, item);
            HRESULT restored = E_UNEXPECTED;
            if (structural) restored = RestoreControlItems(native.Get(), *control, next);
            else if (operation == ItemMutation::State && old_item) restored = native->SetControlItemState(id, item, static_cast<CDCONTROLSTATEF>(old_item->state));
            else if (operation == ItemMutation::Label && old_item) restored = native->SetControlItemText(id, item, old_item->label.c_str());
            else if (operation == ItemMutation::Select && control->has_selected) restored = native->SetSelectedControlItem(id, control->selected_item_id);
            HRESULT ui_restored = E_FAIL; try { ui_restored = inprocess_->UpdateControl(*control); } catch (...) {}
            if (restored != S_OK || ui_restored != S_OK) { custom_desynchronized_ = true; MarkNativeOnly("combo-rollback-failed"); inprocess_->Close(E_UNEXPECTED); return E_UNEXPECTED; }
            return hr;
        } catch (...) { MarkNativeOnly("combo-allocation"); if (inprocess_) inprocess_->Close(E_OUTOFMEMORY); return E_OUTOFMEMORY; }
    }
    HRESULT AddCustom(bool group, DWORD id, LPCWSTR text) {
        if (!CanCaptureInprocess()) return CustomizeCall(group ? "StartVisualGroup" : "AddPushButton", false, id, 0, 0,
            [&](IFileDialogCustomize* c) { return group ? c->StartVisualGroup(id, text) : c->AddPushButton(id, text); });
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        ComPtr<IFileDialogCustomize> c; HRESULT hr = native_.As(&c); if (FAILED(hr)) return hr;
        hr = group ? c->StartVisualGroup(id, text) : c->AddPushButton(id, text);
        if (hr != S_OK) { MarkNativeOnly("custom-model-native-failure"); return hr; }
        try {
            FileDialogCustomControl control; control.kind = group ? PULSE_PICKER_UI_V2_CONTROL_GROUP : PULSE_PICKER_UI_V2_CONTROL_BUTTON;
            control.id = id; control.has_parent = !group && custom_group_; control.parent = control.has_parent ? custom_group_id_ : 0;
            if (FindCustom(id) || (group && custom_group_) || custom_controls_.size() >= PULSE_PICKER_UI_V2_MAX_CONTROLS || !CustomLabel(text, control.label)) { MarkNativeOnly("custom-model-unrepresentable"); return hr; }
            custom_controls_.push_back(std::move(control));
            if (group) { custom_group_ = true; custom_group_id_ = id; }
        } catch (...) { MarkNativeOnly("custom-model-allocation"); }
        return hr;
    }
    HRESULT EndCustom() {
        if (!CanCaptureInprocess()) return CustomizeCall("EndVisualGroup", false, 0, 0, 0, [](IFileDialogCustomize* c) { return c->EndVisualGroup(); });
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        ComPtr<IFileDialogCustomize> c; HRESULT hr = native_.As(&c); if (FAILED(hr)) return hr;
        hr = c->EndVisualGroup();
        if (hr != S_OK || !custom_group_) MarkNativeOnly("custom-model-group-end");
        else custom_group_ = false;
        return hr;
    }
    HRESULT ChangeCustom(DWORD id, LPCWSTR text, DWORD state, bool label) {
        if (FAILED(Thread())) return RPC_E_WRONG_THREAD;
        auto* control = FindCustom(id);
        if (!CanCaptureInprocess()) return CustomizeCall(label ? "SetControlLabel" : "SetControlState", false, id, 0, state,
            [&](IFileDialogCustomize* c) { return label ? c->SetControlLabel(id, text) : c->SetControlState(id, static_cast<CDCONTROLSTATEF>(state)); });
        if (!control) {
            return ProbeUncapturedCustomize(label ? "SetControlLabel" : "SetControlState", false, id, 0, state,
                [&](IFileDialogCustomize* c) { return label ? c->SetControlLabel(id, text) : c->SetControlState(id, static_cast<CDCONTROLSTATEF>(state)); });
        }
        try {
            auto next = *control;
            const bool valid = label ? CustomLabel(text, next.label) : !(state & ~3u);
            if (!label) next.state = state | (control->state & PULSE_PICKER_UI_V2_CONTROL_PROMINENT);
            if (inprocess_) {
                if (!valid) return E_INVALIDARG;
                ComPtr<IFileDialogCustomize> native;
                HRESULT hr = native_.As(&native); if (FAILED(hr)) return hr;
                const auto apply = [&](const FileDialogCustomControl& value) {
                    return label ? native->SetControlLabel(id, value.label.c_str()) :
                        native->SetControlState(id, static_cast<CDCONTROLSTATEF>(value.state & 3u));
                };
                // A later Show can use the native dialog. Commit both backends,
                // not just the active UI; failed UI updates restore the mirror.
                hr = apply(next);
                if (hr != S_OK) return hr;
                try { hr = inprocess_->UpdateControl(next); } catch (...) { hr = E_FAIL; }
                if (hr == S_OK) { *control = std::move(next); return S_OK; }
                // A provider can fail after applying an update (for example a
                // snapshot callback failure), so restore both sides explicitly.
                HRESULT ui_restored = E_FAIL;
                try { ui_restored = inprocess_->UpdateControl(*control); } catch (...) {}
                const HRESULT restored = apply(*control);
                if (restored != S_OK || ui_restored != S_OK) {
                    custom_desynchronized_ = true;
                    MarkNativeOnly("custom-model-rollback-failed");
                    inprocess_->Close(E_UNEXPECTED);
                    return E_UNEXPECTED;
                }
                return hr;
            }
            if (const auto hr = Mutable(); FAILED(hr)) return hr;
            ComPtr<IFileDialogCustomize> c; HRESULT hr = native_.As(&c); if (FAILED(hr)) return hr;
            hr = label ? c->SetControlLabel(id, text) : c->SetControlState(id, static_cast<CDCONTROLSTATEF>(state));
            if (hr == S_OK && valid) *control = std::move(next);
            else if (hr != E_INVALIDARG) MarkNativeOnly("custom-model-update-failure");
            return hr;
        } catch (...) { MarkNativeOnly("custom-model-allocation"); return E_OUTOFMEMORY; }
    }
    bool ShouldLogCustomizeProbe() noexcept {
        constexpr uint32_t kMaxProbeLogs = 16;
        if (customize_probe_logs_ < kMaxProbeLogs) {
            ++customize_probe_logs_;
            return true;
        }
        if (customize_probe_logs_ == kMaxProbeLogs) {
            ++customize_probe_logs_;
            ObserveNativeReason("customize-probe-suppressed", &IID_IFileDialogCustomize);
        }
        return false;
    }
    template<class F> HRESULT ProbeUncapturedCustomize(const char* method, bool read_only, DWORD id, DWORD item, DWORD state_arg, F&& call, bool allow_notimpl = false) {
        const bool log_probe = ShouldLogCustomizeProbe();
        const auto report_probe = [&](const char* stage, HRESULT result, bool invoked, bool mark_native) {
            if (!mark_native && !log_probe) return;
            char reason[256]{};
            std::snprintf(reason, sizeof(reason),
                "customize-%s method=%s hr=0x%08lX kind=%s id=%lu item=%lu state_arg=%lu called=%u outcome=%s",
                stage, method, static_cast<unsigned long>(result), read_only ? "read" : "mutation",
                id, item, state_arg, invoked ? 1u : 0u,
                !invoked ? "not-invoked" :
                    FAILED(result) ? "failed" : result == S_OK ? (read_only ? "read-ok" : "mutation-ok") : "other-success");
            if (mark_native) MarkNativeOnly(reason, &IID_IFileDialogCustomize);
            else ObserveNativeReason(reason, &IID_IFileDialogCustomize);
        };
        report_probe("call", E_PENDING, false, false);
        if (inprocess_) {
            // Unknown optional control IDs or unimplemented RemoveAllControlItems
            // are no-ops and must not tear down or poison an active Show.
            const HRESULT hr = allow_notimpl ? E_NOTIMPL : E_INVALIDARG;
            report_probe("result", hr, false, false);
            return hr;
        }
        if (inprocess_used_) {
            const HRESULT hr = read_only ? E_INVALIDARG : (allow_notimpl ? E_NOTIMPL : E_UNEXPECTED);
            report_probe("result", hr, false, false);
            return hr;
        }
        if (showing_ && bridge_result_) {
            report_probe("result", E_UNEXPECTED, false, true);
            return E_UNEXPECTED;
        }
        AddRef();
        struct Hold { FileDialog* self; ~Hold() { self->Release(); } } hold{this};
        ComPtr<IFileDialogCustomize> native;
        const HRESULT queried = native_.As(&native);
        if (FAILED(queried)) { report_probe("result", queried, false, true); return queried; }
        const HRESULT result = call(native.Get());
        // Native rejecting an absent control (E_INVALIDARG) or unimplemented clear
        // (E_NOTIMPL) leaves dialog state untouched; only unexpected successes or
        // other failures require falling back to the native dialog.
        const bool benign = result == E_INVALIDARG || (allow_notimpl && result == E_NOTIMPL);
        report_probe("result", result, true, !benign);
        return result;
    }
    template<class F> HRESULT CustomizeCall(const char* method, bool read_only, DWORD control, DWORD item, DWORD value, F&& call, bool allow_notimpl = false) {
        const bool already_native = native_only_.load(std::memory_order_acquire);
        const bool log_call = !already_native || ShouldLogCustomizeProbe();
        const auto report = [&](const char* stage, HRESULT result, bool invoked, bool mark_native) {
            if (!mark_native && !log_call && already_native) return;
            char reason[256]{};
            std::snprintf(reason, sizeof(reason),
                "customize-%s method=%s hr=0x%08lX kind=%s id=%lu item=%lu state_arg=%lu called=%u outcome=%s",
                stage, method, static_cast<unsigned long>(result), read_only ? "read" : "mutation",
                control, item, value, invoked ? 1u : 0u, !invoked ? "not-invoked" :
                    FAILED(result) ? "failed" : result == S_OK ? (read_only ? "read-ok" : "mutation-ok") : "other-success");
            if (mark_native) MarkNativeOnly(reason, &IID_IFileDialogCustomize);
            else ObserveNativeReason(reason, &IID_IFileDialogCustomize);
        };
        if (const auto hr = Thread(); FAILED(hr)) { report("result", hr, false, false); return hr; }
        if (!already_native || log_call) report("call", E_PENDING, false, false);
        // Diagnostics carry only static method names, numeric IDs and HRESULT.
        if (bridge_result_) { report("result", E_UNEXPECTED, false, true); return E_UNEXPECTED; }
        AddRef();
        struct Hold { FileDialog* self; ~Hold() { self->Release(); } } hold{this};
        ComPtr<IFileDialogCustomize> customize;
        const HRESULT queried = native_.As(&customize);
        if (FAILED(queried)) { report("result", queried, false, true); return queried; }
        const HRESULT result = call(customize.Get());
        // Native rejecting an absent control (E_INVALIDARG) or unimplemented clear
        // (E_NOTIMPL) leaves dialog state untouched; only real mutations or unexpected
        // failures require forcing the native dialog.
        const bool benign = result == E_INVALIDARG || (allow_notimpl && result == E_NOTIMPL);
        report("result", result, true, !benign);
        return result;
    }
    void ReportCollectedSchema(IPropertyDescriptionList* properties, UINT count) noexcept {
        // Property schema only: never call GetValue, enumerate a property store,
        // or read display text/metadata from a file. Keep every reason <128 bytes.
        try {
            ComPtr<IPropertyDescriptionList> list = properties;
            for (UINT i = 0; i < count && i < 8; ++i) {
                ComPtr<IPropertyDescription> description;
                const HRESULT got = list->GetAt(i, IID_PPV_ARGS(&description));
                char detail[128]{};
                std::snprintf(detail, sizeof(detail), "property i=%u get_hr=0x%08lX present=%u", i, static_cast<unsigned long>(got), description ? 1u : 0u);
                ObserveNativeReason(detail);
                if (got != S_OK || !description) continue;
                PROPERTYKEY key{};
                const HRESULT keyed = description->GetPropertyKey(&key);
                wchar_t guid[40]{}; char ascii_guid[40]{};
                if (keyed == S_OK && StringFromGUID2(key.fmtid, guid, 40)) for (size_t n = 0; n < 39 && guid[n]; ++n) ascii_guid[n] = static_cast<char>(guid[n]);
                std::snprintf(detail, sizeof(detail), "property-key i=%u hr=0x%08lX fmtid=%s pid=%lu", i, static_cast<unsigned long>(keyed), ascii_guid, key.pid);
                ObserveNativeReason(detail);
                VARTYPE type = VT_EMPTY; PROPDESC_TYPE_FLAGS flags{};
                const HRESULT typed = description->GetPropertyType(&type);
                const HRESULT flagged = description->GetTypeFlags(PDTF_MASK_ALL, &flags);
                std::snprintf(detail, sizeof(detail), "property-type i=%u hr=0x%08lX vt=%u flags_hr=0x%08lX flags=0x%08lX", i,
                    static_cast<unsigned long>(typed), static_cast<unsigned>(type), static_cast<unsigned long>(flagged), static_cast<unsigned long>(flags));
                ObserveNativeReason(detail);
                struct Name { PWSTR value = nullptr; ~Name() { CoTaskMemFree(value); } } name;
                const HRESULT named = description->GetCanonicalName(&name.value);
                size_t units = 0; if (named == S_OK && name.value) while (units < 128 && name.value[units]) ++units;
                std::snprintf(detail, sizeof(detail), "property-name i=%u hr=0x%08lX present=%u units_bounded=%zu", i,
                    static_cast<unsigned long>(named), name.value ? 1u : 0u, units);
                ObserveNativeReason(detail);
                for (size_t offset = 0; offset < units; offset += 8) {
                    const int header = std::snprintf(detail, sizeof(detail), "property-name i=%u offset=%zu utf16=", i, offset);
                    if (header <= 0 || static_cast<size_t>(header) >= sizeof(detail)) break;
                    size_t used = static_cast<size_t>(header);
                    for (size_t n = offset; n < units && n < offset + 8; ++n) {
                        const int written = std::snprintf(detail + used, sizeof(detail) - used, "\\u%04X", static_cast<unsigned>(name.value[n]));
                        if (written != 6) break;
                        used += 6;
                    }
                    ObserveNativeReason(detail);
                }
            }
            if (count > 8) ObserveNativeReason("property-schema truncated_after=8");
        } catch (...) { ObserveNativeReason("property-schema inspection_exception"); }
    }
    template<class F> HRESULT SaveCall(const char* method, Setting setting, bool input_present, DWORD argument, F&& call) {
        if (const auto hr = Mutable(); FAILED(hr)) return hr;
        if (factory_ != DialogFactory::Save) return E_NOINTERFACE;
        ++metadata_epoch_; metadata_seen_ = true; readonly_collection_ = false;
        save_metadata_requested_ = true;
        AddRef(); struct Hold { FileDialog* self; ~Hold() { self->Release(); } } hold{this};
        ComPtr<IFileSaveDialog> save; const auto hr = native_.As(&save);
        if (FAILED(hr)) return hr;
        const HRESULT result = call(save.Get());
        char detail[192]{};
        std::snprintf(detail, sizeof(detail), "save-method method=%s hr=0x%08lX input_present=%u argument=%lu", method,
            static_cast<unsigned long>(result), input_present ? 1u : 0u, argument);
        ObserveNativeReason(detail);
        return Unsupported(setting, result);
    }
    std::atomic<ULONG> references_{1};
    DialogFactory factory_;
    ComPtr<IFileDialog> native_;
    ComPtr<IFileDialog2> native2_;
    FileDialogBridgeServices services_;
    uint64_t show_sequence_ = 0;
    FileDialogShowObservation show_observation_;
    std::unique_ptr<FileDialogInprocessSession> inprocess_;
    bool inprocess_used_ = false;
    bool inprocess_callback_seen_ = false;
    bool inprocess_caller_callback_seen_ = false;
    bool inprocess_malformed_callback_ = false;
    uint32_t result_native_options_ = 0;
    bool allow_missing_result_ = false;
    std::shared_ptr<FileDialogClientState> client_state_;
    std::optional<GUID> client_guid_;
    bool explicit_folder_ = false;
    bool explicit_set_folder_ = false;
    std::vector<FileDialogPlace> places_;
    void RefreshSaveAsItem(HRESULT result) noexcept {
        if (!save_as_item_.HasCall()) return;
        const HRESULT captured = save_as_item_.RefreshAfterSetter(native_.Get(), result);
        if (captured != S_OK) MarkNativeOnly("save-as-item-refresh-failed");
    }
    SaveAsItemModel save_as_item_;
    bool save_metadata_requested_ = false;
    FileDialogProperties properties_;
    bool properties_owned_ = false, properties_accepted_ = false, properties_collected_ = false;
    bool readonly_collection_ = false, readonly_properties_result_ = false, metadata_seen_ = false, inspecting_metadata_ = false;
    uint64_t metadata_epoch_ = 0;
    std::vector<FileDialogCustomControl> custom_controls_;
    bool custom_group_ = false;
    bool custom_desynchronized_ = false;
    DWORD custom_group_id_ = 0;
    uint32_t customize_probe_logs_ = 0;
    DWORD thread_;
    std::shared_ptr<detail::FileDialogEventOwner> event_owner_;
    struct Subscription { ComPtr<IFileDialogEvents> proxy; uint64_t order; };
    std::map<DWORD, Subscription> subscriptions_;
    uint64_t subscription_order_ = 0;
    std::atomic<bool> native_only_{false};
    std::atomic_flag notifying_reason_ = ATOMIC_FLAG_INIT;
    struct PendingFolder { uint64_t id; std::wstring path; ComPtr<IShellItem> folder; };
    std::vector<PendingFolder> pending_folders_;
    uint64_t navigation_request_ = 0;
    bool showing_ = false, shown_ = false, bridge_result_ = false, close_requested_ = false;
    HRESULT close_result_ = S_OK;
    wire::PipeHandle cancel_;
    std::vector<SetterCall> calls_;
    IShellItemFilter* shell_filter_ = nullptr; // Borrowed from native_ SetFilter ownership; caller STA only.
    ComPtr<IShellItem> item_;
    ComPtr<IShellItemArray> items_;
    std::wstring returned_name_;
    std::wstring browsed_folder_;
    std::wstring navigation_root_;
    ComPtr<IShellItem> navigation_root_item_;
    HWND ResolveBrowseCallbackWindow(HWND remote_window) noexcept {
        DWORD window_pid = 0;
        if (!remote_window || !GetWindowThreadProcessId(remote_window, &window_pid) || window_pid == GetCurrentProcessId()) {
            return remote_window;
        }
        browse_remote_window_ = remote_window;
        if (!browse_proxy_window_) {
            browse_proxy_window_ = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
            if (browse_proxy_window_) {
                SetWindowLongPtrW(browse_proxy_window_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
                browse_proxy_prev_proc_ = reinterpret_cast<WNDPROC>(
                    SetWindowLongPtrW(browse_proxy_window_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&BrowseProxyWndProc)));
            }
        }
        return browse_proxy_window_ ? browse_proxy_window_ : remote_window;
    }
    void DestroyBrowseProxy() noexcept {
        if (browse_proxy_window_) {
            if (browse_proxy_prev_proc_) {
                SetWindowLongPtrW(browse_proxy_window_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(browse_proxy_prev_proc_));
                browse_proxy_prev_proc_ = nullptr;
            }
            SetWindowLongPtrW(browse_proxy_window_, GWLP_USERDATA, 0);
            DestroyWindow(browse_proxy_window_);
            browse_proxy_window_ = nullptr;
        }
        browse_remote_window_ = nullptr;
    }
    static LRESULT CALLBACK BrowseProxyWndProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) noexcept {
        auto* self = reinterpret_cast<FileDialog*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        const WNDPROC previous = self ? self->browse_proxy_prev_proc_ : nullptr;
        if (!self || !self->inprocess_) {
            return previous ? CallWindowProcW(previous, hwnd, message, wparam, lparam) : DefWindowProcW(hwnd, message, wparam, lparam);
        }
        try {
            if (message == BFFM_ENABLEOK) {
                if (self->browse_remote_window_ && IsWindow(self->browse_remote_window_)) {
                    PostMessageW(self->browse_remote_window_, BFFM_ENABLEOK, wparam, lparam ? 1 : 0);
                }
                return 0;
            }
            if (message == BFFM_SETOKTEXT) {
                const auto* text = reinterpret_cast<const wchar_t*>(lparam);
                if (text && wcsnlen_s(text, 1024) < 1024) {
                    (void)self->SetOkButtonLabel(text);
                }
                return 0;
            }
            if (message == BFFM_SETSELECTIONW || message == BFFM_SETSELECTIONA) {
                if (!lparam) return 0;
                std::wstring path;
                if (!wparam) {
                    wchar_t buffer[32768]{};
                    if (SHGetPathFromIDListEx(reinterpret_cast<PCIDLIST_ABSOLUTE>(lparam), buffer, ARRAYSIZE(buffer), GPFIDL_DEFAULT)) {
                        path = buffer;
                    }
                } else if (message == BFFM_SETSELECTIONW) {
                    const auto* text = reinterpret_cast<const wchar_t*>(lparam);
                    const size_t size = wcsnlen_s(text, 32768);
                    if (size < 32768) path.assign(text, size);
                } else {
                    const auto* text = reinterpret_cast<const char*>(lparam);
                    const size_t bytes = strnlen_s(text, 32768);
                    if (bytes && bytes < 32768) {
                        const int units = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, text, static_cast<int>(bytes), nullptr, 0);
                        if (units > 0) {
                            path.resize(static_cast<size_t>(units));
                            if (!MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, text, static_cast<int>(bytes), path.data(), units)) {
                                path.clear();
                            }
                        }
                    }
                }
                if (!path.empty()) {
                    ComPtr<IShellItem> item;
                    if (SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item)) == S_OK && item) {
                        (void)self->SetFolder(item.Get());
                    }
                }
                return 0;
            }
            if (message == BFFM_SETSTATUSTEXTA || message == BFFM_SETSTATUSTEXTW || message == BFFM_SETEXPANDED) {
                return 0;
            }
            if (message == WM_SETTEXT) {
                const auto* text = reinterpret_cast<const wchar_t*>(lparam);
                if (text && wcsnlen_s(text, 1024) < 1024) {
                    (void)self->SetTitle(text);
                }
                return TRUE;
            }
            if (message == WM_CLOSE) {
                (void)self->Close(HRESULT_FROM_WIN32(ERROR_CANCELLED));
                return 0;
            }
        } catch (...) {
            return 0;
        }
        return previous ? CallWindowProcW(previous, hwnd, message, wparam, lparam) : DefWindowProcW(hwnd, message, wparam, lparam);
    }
    UINT result_index_ = 0;
    size_t result_count_ = 0;
    HWND browse_proxy_window_ = nullptr;
    WNDPROC browse_proxy_prev_proc_ = nullptr;
    HWND browse_remote_window_ = nullptr;
};
}

HRESULT WrapNativeFileDialog(DialogFactory factory, IUnknown* native_object,
                            const FileDialogBridgeServices& services, REFIID iid, void** output) noexcept {
    if (!output) return E_POINTER;
    *output = nullptr;
    if (!native_object || (factory != DialogFactory::Open && factory != DialogFactory::Save)) return E_INVALIDARG;
    try {
        APTTYPE apartment{};
        APTTYPEQUALIFIER qualifier{};
        const HRESULT apartment_hr = CoGetApartmentType(&apartment, &qualifier);
        if (FAILED(apartment_hr)) return apartment_hr;
        if (apartment != APTTYPE_STA && apartment != APTTYPE_MAINSTA) return RPC_E_WRONG_THREAD;
        ComPtr<IFileDialog> native;
        // Validate the factory-specific interface before exposing its wrapper.
        if (factory == DialogFactory::Open) {
            ComPtr<IFileOpenDialog> open;
            const HRESULT hr = native_object->QueryInterface(IID_PPV_ARGS(&open));
            if (FAILED(hr)) return hr;
            native = open;
        } else {
            ComPtr<IFileSaveDialog> save;
            const HRESULT hr = native_object->QueryInterface(IID_PPV_ARGS(&save));
            if (FAILED(hr)) return hr;
            native = save;
        }
        ComPtr<IFileDialog2> native2;
        const auto dialog2_hr = native.As(&native2);
        if (dialog2_hr != S_OK && dialog2_hr != E_NOINTERFACE) return FAILED(dialog2_hr) ? dialog2_hr : E_UNEXPECTED;
        if (dialog2_hr == S_OK && !native2) return E_UNEXPECTED;
        auto* wrapper = new FileDialog(factory, std::move(native), std::move(native2), services);
        const HRESULT queried = wrapper->QueryInterface(iid, output);
        wrapper->Release();
        return queried;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }
}

HRESULT CreatePulseFileDialog(DialogFactory factory, const FileDialogBridgeServices& services, REFIID iid, void** output) noexcept {
    if (!output) return E_POINTER;
    *output = nullptr;
    if (factory != DialogFactory::Open && factory != DialogFactory::Save) return E_INVALIDARG;
    APTTYPE apartment{};
    APTTYPEQUALIFIER qualifier{};
    const HRESULT apartment_hr = CoGetApartmentType(&apartment, &qualifier);
    if (FAILED(apartment_hr)) return apartment_hr;
    if (apartment != APTTYPE_STA && apartment != APTTYPE_MAINSTA) return RPC_E_WRONG_THREAD;
    ComPtr<IFileDialog> native;
    const HRESULT hr = CoCreateInstance(factory == DialogFactory::Save ? CLSID_FileSaveDialog : CLSID_FileOpenDialog,
        nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&native));
    return FAILED(hr) ? hr : WrapNativeFileDialog(factory, native.Get(), services, iid, output);
}
}
