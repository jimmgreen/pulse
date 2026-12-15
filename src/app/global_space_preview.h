#pragma once

// System-wide Spacebar Quick Look listener and resolver for Windows File Explorer,
// Desktop icons, Open/Save dialogs, and Everything search results.
//
// Architecture mirrors DoubleCtrlWatcher:
//   - Thread 1 (Hook Thread): installs WH_KEYBOARD_LL and performs fast kernel-only
//     foreground/focus classification; NEVER runs COM, UIA, SendMessage, or file I/O.
//   - Thread 2 (STA Resolver Thread): initialized with COINIT_APARTMENTTHREADED;
//     resolves selected item paths via IShellWindows / IUIAutomation / CF_HDROP and
//     posts WM_GLOBAL_SPACE_PREVIEW to Pulse's message window.

#include <windows.h>
// shlobj.h before exdisp.h: brings in objbase (`interface`) under WIN32_LEAN_AND_MEAN.
#include <shlobj.h>
#include <shobjidl.h>
#include <exdisp.h>
#include <shellapi.h>
#include <uiautomation.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cwctype>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

namespace pulse {

enum class ExternalHostKind : uint8_t {
    None = 0,
    Explorer,
    Desktop,
    FileDialog,
    Everything,
};

struct ExternalHostClassifier {
    static ExternalHostKind ClassifyWindowAndFocus(
        std::wstring_view root_class, std::wstring_view focus_class,
        bool has_shell_defview, bool same_process) noexcept {
        if (same_process || root_class.empty() || focus_class.empty()) {
            return ExternalHostKind::None;
        }
        if (root_class == L"CabinetWClass" || root_class == L"ExploreWClass") {
            return (focus_class == L"DirectUIHWND" || focus_class == L"SysListView32")
                ? ExternalHostKind::Explorer : ExternalHostKind::None;
        }
        if (root_class == L"Progman" || root_class == L"WorkerW") {
            return (has_shell_defview && focus_class == L"SysListView32")
                ? ExternalHostKind::Desktop : ExternalHostKind::None;
        }
        if (root_class == L"#32770") {
            return (has_shell_defview &&
                    (focus_class == L"DirectUIHWND" || focus_class == L"SysListView32"))
                ? ExternalHostKind::FileDialog : ExternalHostKind::None;
        }
        if (root_class.starts_with(L"EVERYTHING")) {
            return (focus_class == L"SysListView32" ||
                    focus_class == L"EVERYTHING_RESULT_LIST_FOCUS")
                ? ExternalHostKind::Everything : ExternalHostKind::None;
        }
        return ExternalHostKind::None;
    }

    static bool ExtractPathFromBreadcrumbTitle(std::wstring_view title, std::wstring& out_dir) {
        out_dir.clear();
        if (title.empty()) return false;
        size_t start = std::wstring_view::npos;
        for (size_t i = 0; i + 2 <= title.size(); ++i) {
            const wchar_t c0 = title[i];
            const wchar_t c1 = title[i + 1];
            if (i + 3 <= title.size() &&
                ((c0 >= L'A' && c0 <= L'Z') || (c0 >= L'a' && c0 <= L'z')) &&
                c1 == L':' && (title[i + 2] == L'\\' || title[i + 2] == L'/')) {
                start = i;
                break;
            }
            if (c0 == L'\\' && c1 == L'\\') {
                start = i;
                break;
            }
        }
        if (start == std::wstring_view::npos) return false;
        std::wstring_view candidate = title.substr(start);
        while (!candidate.empty() && std::iswspace(candidate.back())) {
            candidate.remove_suffix(1);
        }
        if (candidate.empty()) return false;
        out_dir.assign(candidate);
        for (wchar_t& ch : out_dir) {
            if (ch == L'/') ch = L'\\';
        }
        while (out_dir.size() > 3 && out_dir.back() == L'\\') {
            out_dir.pop_back();
        }
        return !out_dir.empty();
    }

    static bool HasParentTraversal(std::wstring_view path) noexcept {
        size_t pos = 0;
        while (pos <= path.size()) {
            size_t next = path.find_first_of(L"\\/", pos);
            if (next == std::wstring_view::npos) next = path.size();
            const std::wstring_view seg = path.substr(pos, next - pos);
            if (seg == L"..") return true;
            if (next >= path.size()) break;
            pos = next + 1;
        }
        return false;
    }

    static bool IsRootedPath(std::wstring_view p) noexcept {
        if (p.size() >= 3 &&
            ((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z')) &&
            p[1] == L':' && (p[2] == L'\\' || p[2] == L'/')) {
            return true;
        }
        return p.size() >= 3 && p[0] == L'\\' && p[1] == L'\\';
    }

    static bool JoinDialogOrEverythingPath(std::wstring_view dir, std::wstring_view name,
                                           std::wstring& out_path) {
        out_path.clear();
        auto trim = [](std::wstring_view s) {
            while (!s.empty() && std::iswspace(s.front())) s.remove_prefix(1);
            while (!s.empty() && std::iswspace(s.back())) s.remove_suffix(1);
            return s;
        };
        dir = trim(dir);
        name = trim(name);
        if (name.empty() || name == L"." || name == L".." || HasParentTraversal(name)) {
            return false;
        }
        if (IsRootedPath(name)) {
            out_path.assign(name);
            for (wchar_t& ch : out_path) {
                if (ch == L'/') ch = L'\\';
            }
            return true;
        }
        if (dir.empty() || HasParentTraversal(dir)) return false;
        out_path.assign(dir);
        for (wchar_t& ch : out_path) {
            if (ch == L'/') ch = L'\\';
        }
        if (out_path.back() != L'\\') out_path.push_back(L'\\');
        while (!name.empty() && (name.front() == L'\\' || name.front() == L'/')) {
            name.remove_prefix(1);
        }
        if (name.empty()) {
            out_path.clear();
            return false;
        }
        for (wchar_t ch : name) {
            out_path.push_back(ch == L'/' ? L'\\' : ch);
        }
        return true;
    }
};

struct GlobalSpaceTrigger {
    std::wstring path;
    RECT origin{};
    HWND foreground = nullptr;
    ULONG_PTR generation = 0;
};

namespace global_space_detail {

inline void DynamicFreeBstr(BSTR bstr) noexcept {
    if (!bstr) return;
    using FreeFn = void(WINAPI*)(BSTR);
    static FreeFn fn = []() -> FreeFn {
        HMODULE mod = LoadLibraryExW(L"oleaut32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return mod ? reinterpret_cast<FreeFn>(GetProcAddress(mod, "SysFreeString")) : nullptr;
    }();
    if (fn) fn(bstr);
}

inline void DynamicVariantClear(VARIANT& v) noexcept {
    using ClearFn = HRESULT(WINAPI*)(VARIANT*);
    static ClearFn fn = []() -> ClearFn {
        HMODULE mod = LoadLibraryExW(L"oleaut32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return mod ? reinterpret_cast<ClearFn>(GetProcAddress(mod, "VariantClear")) : nullptr;
    }();
    if (fn) fn(&v);
    else v.vt = VT_EMPTY;
}

struct BstrGuard {
    BSTR ptr = nullptr;
    ~BstrGuard() { DynamicFreeBstr(ptr); }
};

struct VariantGuard {
    VARIANT v{};
    VariantGuard() { v.vt = VT_EMPTY; }
    ~VariantGuard() { DynamicVariantClear(v); }
};

inline bool IsQuietMoment() noexcept {
    using QunsFn = HRESULT(WINAPI*)(QUERY_USER_NOTIFICATION_STATE*);
    static QunsFn fn = []() -> QunsFn {
        HMODULE mod = LoadLibraryExW(L"shell32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return mod ? reinterpret_cast<QunsFn>(GetProcAddress(mod, "SHQueryUserNotificationState")) : nullptr;
    }();
    if (!fn) return false;
    QUERY_USER_NOTIFICATION_STATE state{};
    if (FAILED(fn(&state))) return false;
    return state == QUNS_BUSY || state == QUNS_RUNNING_D3D_FULL_SCREEN || state == QUNS_PRESENTATION_MODE;
}

inline UINT DynamicDragQueryFile(HDROP hdrop, UINT index, LPWSTR buf, UINT cch) noexcept {
    using DragFn = UINT(WINAPI*)(HDROP, UINT, LPWSTR, UINT);
    static DragFn fn = []() -> DragFn {
        HMODULE mod = LoadLibraryExW(L"shell32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return mod ? reinterpret_cast<DragFn>(GetProcAddress(mod, "DragQueryFileW")) : nullptr;
    }();
    return fn ? fn(hdrop, index, buf, cch) : 0u;
}

inline bool HasShellDefViewChild(HWND parent, int depth, int& budget) noexcept {
    if (!parent || depth > 4 || budget <= 0) return false;
    if (FindWindowExW(parent, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr) return true;
    HWND child = nullptr;
    while ((child = FindWindowExW(parent, child, nullptr, nullptr)) != nullptr) {
        if (--budget <= 0) return false;
        wchar_t cls[64]{};
        const int len = GetClassNameW(child, cls, ARRAYSIZE(cls));
        if (len > 0) {
            const std::wstring_view sv(cls, static_cast<size_t>(len));
            if (sv == L"SHELLDLL_DefView") return true;
            if (sv == L"DUIViewWndClassName" || sv == L"CtrlNotifySink" || sv == L"WorkerW") {
                if (HasShellDefViewChild(child, depth + 1, budget)) return true;
            }
        }
    }
    return false;
}

inline HWND FindBreadcrumbToolbar(HWND parent, int depth, int& budget) noexcept {
    if (!parent || depth > 4 || budget <= 0) return nullptr;
    HWND child = nullptr;
    while ((child = FindWindowExW(parent, child, nullptr, nullptr)) != nullptr) {
        if (--budget <= 0) return nullptr;
        wchar_t cls[64]{};
        const int len = GetClassNameW(child, cls, ARRAYSIZE(cls));
        if (len <= 0) continue;
        const std::wstring_view sv(cls, static_cast<size_t>(len));
        if (sv == L"ToolbarWindow32") {
            wchar_t pcls[64]{};
            const int plen = GetClassNameW(parent, pcls, ARRAYSIZE(pcls));
            if (plen > 0 && std::wstring_view(pcls, static_cast<size_t>(plen)) == L"Breadcrumb Parent") {
                return child;
            }
        }
        if (HWND found = FindBreadcrumbToolbar(child, depth + 1, budget)) return found;
    }
    return nullptr;
}

inline std::wstring ExtractPathFromDataObject(IDataObject* obj) {
    if (!obj) return {};
    FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM med{};
    if (FAILED(obj->GetData(&fmt, &med)) || !med.hGlobal) return {};
    std::wstring path;
    if (const UINT count = DynamicDragQueryFile(reinterpret_cast<HDROP>(med.hGlobal), 0xFFFFFFFFu, nullptr, 0);
        count > 0) {
        const UINT need = DynamicDragQueryFile(reinterpret_cast<HDROP>(med.hGlobal), 0, nullptr, 0);
        if (need > 0 && need < 32768) {
            path.resize(need + 1);
            const UINT got = DynamicDragQueryFile(reinterpret_cast<HDROP>(med.hGlobal), 0, path.data(), need + 1);
            path.resize(got);
        }
    }
    ReleaseStgMedium(&med);
    return path;
}

inline std::wstring ExtractSelectionFromBrowser(IWebBrowserApp* browser) {
    if (!browser) return {};
    static constexpr GUID kSidTopLevelBrowser = {
        0x4C96BE40L, 0x915C, 0x11CF, {0x99, 0xD3, 0x00, 0xAA, 0x00, 0x4A, 0xE8, 0x37}
    };
    Microsoft::WRL::ComPtr<IServiceProvider> sp;
    if (FAILED(browser->QueryInterface(IID_PPV_ARGS(&sp))) || !sp) return {};
    Microsoft::WRL::ComPtr<IShellBrowser> sb;
    if (FAILED(sp->QueryService(kSidTopLevelBrowser, IID_PPV_ARGS(&sb))) || !sb) return {};
    Microsoft::WRL::ComPtr<IShellView> sv;
    if (FAILED(sb->QueryActiveShellView(&sv)) || !sv) return {};
    Microsoft::WRL::ComPtr<IShellItemArray> items;
    if (SUCCEEDED(sv->GetItemObject(SVGIO_SELECTION, IID_PPV_ARGS(&items))) && items) {
        DWORD count = 0;
        if (SUCCEEDED(items->GetCount(&count)) && count > 0) {
            Microsoft::WRL::ComPtr<IShellItem> item;
            if (SUCCEEDED(items->GetItemAt(0, &item)) && item) {
                LPWSTR fs_path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &fs_path)) && fs_path) {
                    std::wstring out(fs_path);
                    CoTaskMemFree(fs_path);
                    return out;
                }
            }
        }
    }
    Microsoft::WRL::ComPtr<IDataObject> dobj;
    if (SUCCEEDED(sv->GetItemObject(SVGIO_SELECTION, IID_PPV_ARGS(&dobj))) && dobj) {
        return ExtractPathFromDataObject(dobj.Get());
    }
    return {};
}

inline bool TryResolveExplorerOrDesktop(ExternalHostKind kind, HWND fg, std::wstring& out_path) {
    out_path.clear();
    static constexpr CLSID kClsidShellWindows = __uuidof(ShellWindows);
    Microsoft::WRL::ComPtr<IShellWindows> sw;
    if (FAILED(CoCreateInstance(kClsidShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&sw))) || !sw) {
        return false;
    }
    if (kind == ExternalHostKind::Desktop) {
        VariantGuard empty;
        long hwnd_desk = 0;
        Microsoft::WRL::ComPtr<IDispatch> disp;
        if (SUCCEEDED(sw->FindWindowSW(&empty.v, &empty.v, SWC_DESKTOP, &hwnd_desk,
                                       SWFO_NEEDDISPATCH, &disp)) && disp) {
            Microsoft::WRL::ComPtr<IWebBrowserApp> wb;
            if (SUCCEEDED(disp.As(&wb)) && wb) {
                out_path = ExtractSelectionFromBrowser(wb.Get());
            }
        }
        return !out_path.empty();
    }

    long count = 0;
    if (FAILED(sw->get_Count(&count)) || count <= 0) return false;
    std::wstring fallback_path;
    static constexpr GUID kSidTopLevelBrowser = {
        0x4C96BE40L, 0x915C, 0x11CF, {0x99, 0xD3, 0x00, 0xAA, 0x00, 0x4A, 0xE8, 0x37}
    };
    for (long i = 0; i < count; ++i) {
        VariantGuard idx;
        idx.v.vt = VT_I4;
        idx.v.lVal = i;
        Microsoft::WRL::ComPtr<IDispatch> disp;
        if (FAILED(sw->Item(idx.v, &disp)) || !disp) continue;
        Microsoft::WRL::ComPtr<IWebBrowserApp> wb;
        if (FAILED(disp.As(&wb)) || !wb) continue;
        SHANDLE_PTR wh = 0;
        if (FAILED(wb->get_HWND(&wh)) || reinterpret_cast<HWND>(wh) != fg) continue;

        bool active_tab = false;
        Microsoft::WRL::ComPtr<IServiceProvider> sp;
        if (SUCCEEDED(wb.As(&sp)) && sp) {
            Microsoft::WRL::ComPtr<IShellBrowser> sb;
            HWND tab_hwnd = nullptr;
            if (SUCCEEDED(sp->QueryService(kSidTopLevelBrowser, IID_PPV_ARGS(&sb))) && sb &&
                SUCCEEDED(sb->GetWindow(&tab_hwnd)) && tab_hwnd && IsWindowVisible(tab_hwnd)) {
                active_tab = true;
            }
        }
        std::wstring candidate = ExtractSelectionFromBrowser(wb.Get());
        if (candidate.empty()) continue;
        if (active_tab) {
            out_path = std::move(candidate);
            return true;
        }
        if (fallback_path.empty()) fallback_path = std::move(candidate);
    }
    if (!fallback_path.empty()) {
        out_path = std::move(fallback_path);
        return true;
    }
    return false;
}

inline bool TryResolveWithUia(ExternalHostKind kind, HWND fg, HWND focus_hwnd,
                              std::wstring& out_path, RECT& out_rect) {
    out_path.clear();
    static constexpr CLSID kClsidUiAutomation = __uuidof(CUIAutomation);
    Microsoft::WRL::ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(kClsidUiAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&uia))) || !uia) {
        return false;
    }
    Microsoft::WRL::ComPtr<IUIAutomationElement> focused;
    if (FAILED(uia->GetFocusedElement(&focused)) || !focused) {
        if (focus_hwnd) (void)uia->ElementFromHandle(focus_hwnd, &focused);
    }
    if (!focused) return false;
    RECT bound{};
    if (SUCCEEDED(focused->get_CurrentBoundingRectangle(&bound)) &&
        bound.right > bound.left && bound.bottom > bound.top) {
        out_rect = bound;
    }
    BstrGuard focused_name;
    if (FAILED(focused->get_CurrentName(&focused_name.ptr)) || !focused_name.ptr) return false;
    const std::wstring item_name(focused_name.ptr);

    if (kind == ExternalHostKind::FileDialog) {
        int budget = 64;
        HWND toolbar = FindBreadcrumbToolbar(fg, 0, budget);
        if (!toolbar) return false;
        wchar_t title[4096]{};
        DWORD_PTR chars = 0;
        if (!SendMessageTimeoutW(toolbar, WM_GETTEXT, ARRAYSIZE(title),
                                 reinterpret_cast<LPARAM>(title),
                                 SMTO_ABORTIFHUNG | SMTO_BLOCK, 150, &chars)) {
            return false;
        }
        std::wstring dir;
        if (!ExternalHostClassifier::ExtractPathFromBreadcrumbTitle(title, dir)) return false;
        return ExternalHostClassifier::JoinDialogOrEverythingPath(dir, item_name, out_path);
    }

    if (kind == ExternalHostKind::Everything) {
        if (ExternalHostClassifier::IsRootedPath(item_name)) {
            return ExternalHostClassifier::JoinDialogOrEverythingPath({}, item_name, out_path);
        }
        Microsoft::WRL::ComPtr<IUIAutomationCondition> cond;
        if (FAILED(uia->CreateTrueCondition(&cond)) || !cond) return false;
        Microsoft::WRL::ComPtr<IUIAutomationElementArray> children;
        if (FAILED(focused->FindAll(TreeScope_Children, cond.Get(), &children)) || !children) {
            return false;
        }
        int len = 0;
        if (FAILED(children->get_Length(&len)) || len <= 0) return false;
        std::wstring dir;
        for (int i = 0; i < len && i < 16; ++i) {
            Microsoft::WRL::ComPtr<IUIAutomationElement> child;
            if (FAILED(children->GetElement(i, &child)) || !child) continue;
            BstrGuard cname;
            if (FAILED(child->get_CurrentName(&cname.ptr)) || !cname.ptr) continue;
            const std::wstring_view cell(cname.ptr);
            if (ExternalHostClassifier::IsRootedPath(cell)) {
                dir.assign(cell);
                break;
            }
        }
        if (dir.empty()) return false;
        return ExternalHostClassifier::JoinDialogOrEverythingPath(dir, item_name, out_path);
    }
    return false;
}

}  // namespace global_space_detail

class GlobalSpacePreviewWatcher {
public:
    GlobalSpacePreviewWatcher() = default;
    ~GlobalSpacePreviewWatcher() { Stop(); }
    GlobalSpacePreviewWatcher(const GlobalSpacePreviewWatcher&) = delete;
    GlobalSpacePreviewWatcher& operator=(const GlobalSpacePreviewWatcher&) = delete;

    void Update(HWND target, UINT message, bool enabled) {
        std::lock_guard lock(lifecycle_);
        if (enabled && target && Running() && target_ == target && message_ == message) return;
        StopLocked();
        target_ = target;
        message_ = message;
        if (!enabled || !target) return;
        ready_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        resolve_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ready_event_ || !stop_event_ || !resolve_event_) {
            StopLocked();
            return;
        }
        try {
            resolver_thread_ = std::thread([this] { RunResolver(); });
            hook_thread_ = std::thread([this] { RunHook(); });
        } catch (const std::system_error&) {
            StopLocked();
            return;
        }
        WaitForSingleObject(ready_event_, INFINITE);
        if (!Running()) StopLocked();
    }

    void Stop() {
        std::lock_guard lock(lifecycle_);
        StopLocked();
    }

    bool Running() const noexcept { return running_.load(); }

    bool TakeTrigger(WPARAM generation, GlobalSpaceTrigger& out) {
        if (!Running() || generation == 0 || generation != generation_.load()) return false;
        std::lock_guard lock(pending_mutex_);
        if (!has_ready_ || ready_trigger_.generation != static_cast<ULONG_PTR>(generation)) return false;
        out = std::move(ready_trigger_);
        ready_trigger_ = {};
        has_ready_ = false;
        return !out.path.empty();
    }

private:
    struct PendingProbe {
        HWND fg = nullptr;
        HWND focus = nullptr;
        ExternalHostKind kind = ExternalHostKind::None;
        uint64_t seq = 0;
    };

    void StopLocked() {
        running_ = false;
        if (++generation_ == 0) ++generation_;
        if (stop_event_) SetEvent(stop_event_);
        const DWORD hook_tid = hook_thread_id_.load();
        if (hook_tid) PostThreadMessageW(hook_tid, WM_QUIT, 0, 0);
        if (hook_thread_.joinable()) hook_thread_.join();
        if (resolver_thread_.joinable()) resolver_thread_.join();
        hook_thread_id_ = 0;
        if (ready_event_) CloseHandle(ready_event_);
        if (stop_event_) CloseHandle(stop_event_);
        if (resolve_event_) CloseHandle(resolve_event_);
        ready_event_ = stop_event_ = resolve_event_ = nullptr;
        std::lock_guard plock(pending_mutex_);
        has_probe_ = false;
        has_ready_ = false;
        ready_trigger_ = {};
    }

    static LRESULT CALLBACK KeyboardProc(int code, WPARAM wparam, LPARAM lparam) {
        if (code == HC_ACTION && current_) {
            const auto& ev = *reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
            if (ev.vkCode == VK_SPACE) {
                const bool down = wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN;
                const bool up = wparam == WM_KEYUP || wparam == WM_SYSKEYUP;
                if (up) {
                    current_->space_down_ = false;
                } else if (down && !current_->space_down_) {
                    current_->space_down_ = true;
                    // Reject only lower-IL injected synthetic events so trusted accessibility/macro tools and tests work cleanly.
                    const bool injected = (ev.flags & LLKHF_LOWER_IL_INJECTED) != 0;
                    const bool mods =
                        (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 ||
                        (GetAsyncKeyState(VK_MENU) & 0x8000) != 0 ||
                        (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0 ||
                        (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
                        (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
                    if (!injected && !mods) {
                        current_->TryEnqueueForegroundProbe();
                    }
                }
            }
        }
        return CallNextHookEx(nullptr, code, wparam, lparam);
    }

    void TryEnqueueForegroundProbe() noexcept {
        HWND fg = GetForegroundWindow();
        if (!fg) return;
        DWORD pid = 0;
        const DWORD tid = GetWindowThreadProcessId(fg, &pid);
        const bool same_process = (pid == GetCurrentProcessId());
        if (same_process) return;
        wchar_t root_cls[64]{};
        const int rlen = GetClassNameW(fg, root_cls, ARRAYSIZE(root_cls));
        if (rlen <= 0) return;
        const std::wstring_view root_sv(root_cls, static_cast<size_t>(rlen));

        GUITHREADINFO gui{sizeof(gui)};
        if (!GetGUIThreadInfo(tid, &gui) || !gui.hwndFocus) return;
        wchar_t focus_cls[64]{};
        const int flen = GetClassNameW(gui.hwndFocus, focus_cls, ARRAYSIZE(focus_cls));
        if (flen <= 0) return;
        const std::wstring_view focus_sv(focus_cls, static_cast<size_t>(flen));

        bool has_defview = false;
        if (root_sv == L"Progman" || root_sv == L"WorkerW" || root_sv == L"#32770") {
            int budget = 64;
            has_defview = global_space_detail::HasShellDefViewChild(fg, 0, budget);
        }
        const ExternalHostKind kind = ExternalHostClassifier::ClassifyWindowAndFocus(
            root_sv, focus_sv, has_defview, false);
        if (kind == ExternalHostKind::None) return;

        {
            std::lock_guard lock(pending_mutex_);
            pending_probe_ = {fg, gui.hwndFocus, kind, ++probe_seq_};
            has_probe_ = true;
        }
        if (resolve_event_) SetEvent(resolve_event_);
    }

    void RunHook() {
        current_ = this;
        space_down_ = false;
        MSG msg{};
        PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
        hook_thread_id_ = GetCurrentThreadId();
        const HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardProc, GetModuleHandleW(nullptr), 0);
        running_ = (hook != nullptr);
        SetEvent(ready_event_);
        if (hook) {
            while (running_.load() && GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            UnhookWindowsHookEx(hook);
        }
        current_ = nullptr;
        hook_thread_id_ = 0;
    }

    void RunResolver() {
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        HANDLE waits[2] = {stop_event_, resolve_event_};
        for (;;) {
            const DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            if (w != WAIT_OBJECT_0 + 1) break;
            PendingProbe probe{};
            {
                std::lock_guard lock(pending_mutex_);
                if (!has_probe_) continue;
                probe = pending_probe_;
                has_probe_ = false;
            }
            if (!running_.load() || !target_ || !IsWindow(probe.fg)) continue;
            if (global_space_detail::IsQuietMoment()) continue;

            std::wstring path;
            RECT origin{};
            GetWindowRect(probe.fg, &origin);
            bool ok = false;
            if (probe.kind == ExternalHostKind::Explorer || probe.kind == ExternalHostKind::Desktop) {
                ok = global_space_detail::TryResolveExplorerOrDesktop(probe.kind, probe.fg, path);
            } else {
                ok = global_space_detail::TryResolveWithUia(probe.kind, probe.fg, probe.focus, path, origin);
            }
            if (!ok || path.empty()) continue;
            if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) continue;

            const ULONG_PTR gen = generation_.load();
            {
                std::lock_guard lock(pending_mutex_);
                if (probe.seq < probe_seq_) continue;
                ready_trigger_ = {std::move(path), origin, probe.fg, gen};
                has_ready_ = true;
            }
            PostMessageW(target_, message_, static_cast<WPARAM>(gen), 0);
        }
        if (SUCCEEDED(com_hr)) CoUninitialize();
    }

    static inline thread_local GlobalSpacePreviewWatcher* current_ = nullptr;
    std::mutex lifecycle_;
    std::thread hook_thread_;
    std::thread resolver_thread_;
    std::atomic<bool> running_{false};
    std::atomic<DWORD> hook_thread_id_{0};
    std::atomic<ULONG_PTR> generation_{1};
    HWND target_ = nullptr;
    UINT message_ = 0;
    HANDLE ready_event_ = nullptr;
    HANDLE stop_event_ = nullptr;
    HANDLE resolve_event_ = nullptr;
    bool space_down_ = false;

    std::mutex pending_mutex_;
    PendingProbe pending_probe_{};
    bool has_probe_ = false;
    uint64_t probe_seq_ = 0;
    GlobalSpaceTrigger ready_trigger_{};
    bool has_ready_ = false;
};

}  // namespace pulse
