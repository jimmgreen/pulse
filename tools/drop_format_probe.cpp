// Diagnostic tool only. Build with /std:c++20 /EHsc and ole32 shell32 user32 uuid.
#define NOMINMAX
#include <windows.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <string>
#include <cstdio>

using Microsoft::WRL::ComPtr;

static std::wstring FormatName(CLIPFORMAT cf) {
    if (cf == CF_HDROP) return L"CF_HDROP";
    if (cf == CF_UNICODETEXT) return L"CF_UNICODETEXT";
    if (cf == CF_TEXT) return L"CF_TEXT";
    wchar_t name[128]{};
    if (GetClipboardFormatNameW(cf, name, ARRAYSIZE(name))) {
        // Filter names that look like URIs or paths; never inspect payloads.
        for (const auto c : std::wstring(name))
            if (c < 32 || c == L':' || c == L'/' || c == L'\\') return L"(private)";
        return name;
    }
    return L"(unnamed)";
}

static std::wstring Describe(IDataObject* data, DWORD allowed) {
    std::wstring out = L"Offered effects: " + std::to_wstring(allowed) + L"\r\n";
    ComPtr<IEnumFORMATETC> list;
    if (!data || FAILED(data->EnumFormatEtc(DATADIR_GET, &list)) || !list)
        return out + L"Format enumeration unavailable.\r\n";
    for (unsigned i = 0; i < 96; ++i) {
        FORMATETC f{};
        if (list->Next(1, &f, nullptr) != S_OK) return out;
        CoTaskMemFree(f.ptd);
        out += FormatName(f.cfFormat) + L"   medium=" + std::to_wstring(f.tymed) +
               L"   index=" + std::to_wstring(f.lindex) + L"\r\n";
    }
    return out + L"(format limit reached)\r\n";
}

class Observer final : public IDropTarget {
public:
    explicit Observer(HWND view) : view_(view) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != IID_IDropTarget && id != IID_IUnknown) return E_NOINTERFACE;
        *out = static_cast<IDropTarget*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG refs = --refs_;
        if (!refs) delete this;
        return refs;
    }
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* obj, DWORD, POINTL, DWORD* effect) override {
        if (!effect) return E_POINTER;
        const DWORD offered = *effect;
        *effect = DROPEFFECT_NONE;
        try { SetWindowTextW(view_, Describe(obj, offered).c_str()); }
        catch (...) { return E_OUTOFMEMORY; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD* effect) override {
        if (!effect) return E_POINTER;
        *effect = DROPEFFECT_NONE; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject*, DWORD, POINTL, DWORD* effect) override {
        return DragOver(0, {}, effect);
    }
private:
    HWND view_;
    ULONG refs_ = 1;
};

static LRESULT CALLBACK Proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_SIZE) {
        if (auto child = GetDlgItem(w, 1)) MoveWindow(child, 0, 0, LOWORD(lp), HIWORD(lp), TRUE);
    } else if (m == WM_CLOSE) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(w, m, wp, lp);
}

int wmain(int argc, wchar_t** argv) {
    if (FAILED(OleInitialize(nullptr))) return 1;
    struct Ole { ~Ole() { OleUninitialize(); } } ole;
    auto instance = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};wc.lpfnWndProc=Proc;wc.hInstance=instance;wc.lpszClassName=L"PulseOleFormatProbe";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassW(&wc)) return 1;
    HWND window = CreateWindowW(wc.lpszClassName, L"Pulse - OLE format probe", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 680, 460, nullptr, nullptr, instance, nullptr);
    if (!window) return 1;
    HWND edit = CreateWindowW(L"EDIT", L"Hover a file here. No data will be opened, copied or downloaded.",
        WS_CHILD|WS_VISIBLE|ES_MULTILINE|ES_READONLY|WS_VSCROLL, 0,0,640,390,window,
        reinterpret_cast<HMENU>(1),instance,nullptr);
    if (!edit) return 1;
    ComPtr<IDropTarget> target;
    target.Attach(new Observer(edit));
    if (FAILED(RegisterDragDrop(edit, target.Get()))) return 1;
    int status = 0;
    if (argc == 3 && wcscmp(argv[1],L"--check-shell-item")==0) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        PCUITEMID_CHILD child = nullptr;
        ComPtr<IShellFolder> folder;
        ComPtr<IDataObject> source;
        DWORD effect = DROPEFFECT_COPY;
        status = 1;
        if (SUCCEEDED(SHParseDisplayName(argv[2],nullptr,&pidl,0,nullptr)) &&
            SUCCEEDED(SHBindToParent(pidl,IID_PPV_ARGS(&folder),&child)) &&
            SUCCEEDED(folder->GetUIObjectOf(nullptr,1,&child,IID_IDataObject,nullptr,
                                           reinterpret_cast<void**>(source.GetAddressOf()))) &&
            SUCCEEDED(target->DragEnter(source.Get(),0,{},&effect))) {
            wchar_t result[8192]{};GetWindowTextW(edit,result,ARRAYSIZE(result));
            std::wprintf(L"%ls",result);
            status = effect!=DROPEFFECT_NONE ||
                (!wcsstr(result,L"CF_HDROP") && !wcsstr(result,L"FileGroupDescriptor"));
        }
        CoTaskMemFree(pidl);
    } else if (argc == 1) {
        ShowWindow(window, SW_SHOWNORMAL);
        MSG msg{};while (GetMessageW(&msg,nullptr,0,0)>0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    } else status = 2;
    if (IsWindow(edit)) RevokeDragDrop(edit);
    if (IsWindow(window)) DestroyWindow(window);
    return status;
}
