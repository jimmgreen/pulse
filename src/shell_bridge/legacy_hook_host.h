#pragma once
#include <windows.h>
#include <commdlg.h>
#include <commctrl.h>
#include <functional>
#include <vector>
#include <span>

namespace pulse::shell_bridge {
// Caller-STA child dialog. No callback or template pointer crosses a process.
class LegacyHookHost {
public:
    explicit LegacyHookHost(OPENFILENAMEW* input) noexcept;
    explicit LegacyHookHost(OPENFILENAMEA* input) noexcept;
    ~LegacyHookHost();
    LegacyHookHost(const LegacyHookHost&) = delete;
    LegacyHookHost& operator=(const LegacyHookHost&) = delete;
    HRESULT Prepare();
    // Before showing a custom picker; never load a host DLL to satisfy this.
    HRESULT PrepareParentMessages() noexcept;
    static bool AppendTemplateSupported(std::span<const BYTE> bytes) noexcept;
    using ParentMessage = std::function<LRESULT(UINT, WPARAM, LPARAM)>;
    HRESULT Create(HWND parent, ParentMessage message = {});
    bool Notify(UINT code);
    bool FileOk();
    void SyncFilterIndex(UINT one_based_index) noexcept;
    void SyncFileName(const wchar_t* text) noexcept;
    bool SyncControlText(int control_id, const wchar_t* text) noexcept;
    bool SyncHideControl(int control_id) noexcept;
    HWND Window() const noexcept { return child_; }
    HWND ParentWindow() const noexcept { return parent_; }
    bool OwnsParent() const noexcept { return owns_parent_; }
    bool IsAnsi() const noexcept { return ansi_; }
private:
    static INT_PTR CALLBACK ProxyParentDialogProc(HWND, UINT, WPARAM, LPARAM);
    static INT_PTR CALLBACK DialogProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK ParentProc(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
    void PopulateProxyControls(HWND host_parent) noexcept;
    ParentMessage parent_message_;
    HMODULE subclass_module_ = nullptr;
    decltype(&::SetWindowSubclass) set_subclass_ = nullptr;
    decltype(&::RemoveWindowSubclass) remove_subclass_ = nullptr;
    decltype(&::DefSubclassProc) default_subclass_ = nullptr;
    bool subclass_attached_ = false;
    std::vector<BYTE> template_;
    bool prepared_ = false;
    void* input_ = nullptr;
    LPOFNHOOKPROC hook_ = nullptr;
    HWND child_ = nullptr;
    HWND parent_ = nullptr;
    bool owns_parent_ = false;
    bool attached_ = false;
    DWORD thread_ = 0;
    bool ansi_ = false;
    UINT_PTR notification_return_ = 0;
    bool notifying_ = false;
};
}
