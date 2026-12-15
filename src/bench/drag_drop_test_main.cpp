// Exercise the production drag implementation with only the native modal loop
// replaced, so no mouse gesture or system clipboard is needed.
#include "../ui/drag_drop.h"
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlguid.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>

HRESULT WINAPI AuditNativeDrag(IDataObject*, IDropSource*, DWORD, DWORD*);
namespace {
bool edge_fixture = false;
bool edge_timer = false;
HWND edge_hwnd = reinterpret_cast<HWND>(1);
UINT_PTR WINAPI EdgeSetTimer(HWND hwnd, UINT_PTR id, UINT interval, TIMERPROC proc) {
    if (!edge_fixture) return ::SetTimer(hwnd, id, interval, proc);
    edge_timer = true;
    return id;
}
BOOL WINAPI EdgeKillTimer(HWND hwnd, UINT_PTR id) {
    if (!edge_fixture) return ::KillTimer(hwnd, id);
    edge_timer = false;
    return TRUE;
}
BOOL WINAPI EdgeGetCursorPos(POINT* pt) {
    if (!edge_fixture) return ::GetCursorPos(pt);
    *pt = POINT{12, 24};
    return TRUE;
}
HWND WINAPI EdgeWindowFromPoint(POINT pt) {
    return edge_fixture ? edge_hwnd : ::WindowFromPoint(pt);
}
BOOL WINAPI EdgeScreenToClient(HWND hwnd, POINT* pt) {
    return edge_fixture ? TRUE : ::ScreenToClient(hwnd, pt);
}
}
#define SetTimer EdgeSetTimer
#define KillTimer EdgeKillTimer
#define GetCursorPos EdgeGetCursorPos
#define WindowFromPoint EdgeWindowFromPoint
#define ScreenToClient EdgeScreenToClient
#define DoDragDrop AuditNativeDrag
#include "../ui/drag_drop.cpp"
#undef DoDragDrop
#undef SetTimer
#undef KillTimer
#undef GetCursorPos
#undef WindowFromPoint
#undef ScreenToClient

namespace {
int failures = 0;
int passed = 0;
int native_calls = 0;
DWORD native_allowed = 0;
DWORD native_preferred = 0;
DWORD native_forced_effect = 0;
bool native_forge_performed_move = false;
bool native_cancel = false;
std::vector<std::wstring> native_paths;
void Check(bool ok, const char* label) {
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
    if (ok) ++passed; else ++failures;
}
std::string ReadBytes(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    return { std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>() };
}
}

// Pulse's own data object with a different Preferred DropEffect, the way
// browser download lists, staged Electron drags and archive tools publish one.
class PreferringDataObject final : public IDataObject {
public:
    PreferringDataObject(IDataObject* inner, DWORD preferred)
        : inner_(inner), preferred_(preferred) { inner_->AddRef(); }
    ~PreferringDataObject() { inner_->Release(); }
    IFACEMETHODIMP QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDataObject) {
            *out = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG left = --ref_;
        if (!left) delete this;
        return left;
    }
    IFACEMETHODIMP GetData(FORMATETC* fmt, STGMEDIUM* out) override {
        if (fmt && out && fmt->cfFormat ==
                (CLIPFORMAT)RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT)) {
            HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
            if (!h) return E_OUTOFMEMORY;
            *static_cast<DWORD*>(GlobalLock(h)) = preferred_;
            GlobalUnlock(h);
            out->tymed = TYMED_HGLOBAL;
            out->hGlobal = h;
            out->pUnkForRelease = nullptr;
            return S_OK;
        }
        return inner_->GetData(fmt, out);
    }
    IFACEMETHODIMP GetDataHere(FORMATETC* f, STGMEDIUM* m) override { return inner_->GetDataHere(f, m); }
    IFACEMETHODIMP QueryGetData(FORMATETC* f) override { return inner_->QueryGetData(f); }
    IFACEMETHODIMP GetCanonicalFormatEtc(FORMATETC* a, FORMATETC* b) override {
        return inner_->GetCanonicalFormatEtc(a, b);
    }
    IFACEMETHODIMP SetData(FORMATETC* f, STGMEDIUM* m, BOOL r) override { return inner_->SetData(f, m, r); }
    IFACEMETHODIMP EnumFormatEtc(DWORD d, IEnumFORMATETC** e) override { return inner_->EnumFormatEtc(d, e); }
    IFACEMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    ULONG ref_ = 1;
    IDataObject* inner_;
    DWORD preferred_;
};

// When set, the native loop drops on this target with these keys instead of
// answering COPY, the way a Pulse window receives Pulse's own drag.
IDropTarget* g_route_target = nullptr;
DWORD g_route_keys = 0;

struct VisualRecord {
    std::vector<std::wstring> feedback;
    bool finished = false;
    bool cancelled = false;
};
std::vector<VisualRecord> g_visual_records;
bool g_audit_visual = false;
bool g_cancel_visual = false;

class RecordingDragVisual final : public pulse::ui::DragVisual {
public:
    RecordingDragVisual() : index_(g_visual_records.size()) { g_visual_records.emplace_back(); }
    void Track() override {}
    void Effect(DWORD) override {}
    void Feedback(const std::wstring& text) override { g_visual_records[index_].feedback.push_back(text); }
    void Finish(DWORD, bool cancelled) override {
        Check(!pulse::ui::DragVisualActive(), "visual detached before finish callback");
        g_visual_records[index_].finished = true;
        g_visual_records[index_].cancelled = cancelled;
        delete this;
    }
private:
    size_t index_;
};

bool g_visual_dark = false;
pulse::ui::DragVisual* CreateRecordingVisual(const std::vector<std::wstring>&, bool dark) {
    g_visual_dark = dark;
    return new RecordingDragVisual();
}

HRESULT WINAPI AuditNativeDrag(IDataObject* data, IDropSource*, DWORD allowed, DWORD* effect) {
    ++native_calls;
    native_allowed = allowed;
    native_preferred = pulse::ui::PreferredDropEffect(data);
    if (native_forge_performed_move) {
        pulse::ui::WriteDwordFormat(data,
            static_cast<CLIPFORMAT>(pulse::ui::PerformedEffectFormat()), DROPEFFECT_MOVE);
        pulse::ui::WriteDwordFormat(data,
            static_cast<CLIPFORMAT>(pulse::ui::LogicalPerformedEffectFormat()), DROPEFFECT_MOVE);
    }
    if (native_cancel || native_forced_effect != 0) {
        *effect = native_forced_effect;
        return native_cancel ? DRAGDROP_S_CANCEL : DRAGDROP_S_DROP;
    }
    pulse::ui::ExtractHDropPaths(data, native_paths);
    if (g_audit_visual) {
        Check(pulse::ui::DragVisualActive() && g_visual_records.back().feedback.empty(),
              "each native drag starts with its own empty visual feedback");
        Check(pulse::ui::SetDragVisualFeedback(L"Move to fixture") &&
              g_visual_records.back().feedback == std::vector<std::wstring>{L"Move to fixture"},
              "native drag forwards target feedback to active visual");
        Check(pulse::ui::SetDragVisualFeedback({}) && g_visual_records.back().feedback.back().empty(),
              "leaving target clears active visual feedback");
        if (g_cancel_visual) {
            *effect = DROPEFFECT_NONE;
            return DRAGDROP_S_CANCEL;
        }
    }
    if (g_route_target) {
        DWORD e = allowed;
        g_route_target->DragEnter(data, g_route_keys, POINTL{}, &e);
        e = allowed;
        g_route_target->Drop(data, g_route_keys, POINTL{}, &e);
        *effect = e;
        return DRAGDROP_S_DROP;
    }
    *effect = allowed & DROPEFFECT_COPY;
    return DRAGDROP_S_DROP;
}

// A shell drag source (Explorer) deletes the originals itself after an
// unoptimized move: DoDragDrop or Performed DropEffect says MOVE.
bool SourceWouldDelete(DWORD returned, DWORD performed) {
    return returned == DROPEFFECT_MOVE || performed == DROPEFFECT_MOVE;
}

int EdgeScrollTest() {
    using namespace pulse::ui;
    edge_fixture = true;
    unsigned ticks = 0, hits = 0;
    bool at_edge = true;
    DropTargetCallbacks callbacks;
    callbacks.drag_scroll = [&](POINT) { ++ticks; return at_edge; };
    callbacks.drag_over = [&](const auto&, POINT, DWORD, DWORD, DWORD) {
        ++hits;
        return DROPEFFECT_COPY;
    };
    callbacks.drop = [&](const auto&, POINT, DWORD, DWORD, DWORD) {
        Check(!edge_timer, "drop stops the timer before executing its operation");
        return DROPEFFECT_COPY;
    };
    auto* target = new WindowDropTarget(edge_hwnd, std::move(callbacks));
    auto* data = FileDataObject::Create({L"C:\\fixture\\source.txt"});
    DWORD effect = DROPEFFECT_COPY;
    target->DragEnter(data, 0, POINTL{}, &effect);
    Check(edge_timer, "supported drag starts the scroll timer");
    target->TickScroll();
    target->TickScroll();
    Check(ticks == 2 && hits == 3, "stationary edge hover keeps ticking and refreshes the drop row");
    at_edge = false;
    target->TickScroll();
    Check(ticks == 3 && hits == 3, "leaving the edge does not refresh or scroll the drop row");
    effect = DROPEFFECT_NONE;
    target->DragOver(0, POINTL{}, &effect);
    target->TickScroll();
    Check(!edge_timer && ticks == 3, "an unsupported effect pauses edge scrolling");
    effect = DROPEFFECT_COPY;
    target->DragOver(0, POINTL{}, &effect);
    Check(edge_timer, "a supported effect resumes the timer");
    target->DragLeave();
    target->TickScroll();
    Check(!edge_timer && ticks == 3, "DragLeave stops scrolling, including a queued timer tick");
    effect = DROPEFFECT_COPY;
    target->DragEnter(data, 0, POINTL{}, &effect);
    target->Drop(data, 0, POINTL{}, &effect);
    target->TickScroll();
    Check(!edge_timer && ticks == 3, "Drop stops subsequent scroll ticks");
    effect = DROPEFFECT_COPY;
    target->DragEnter(data, 0, POINTL{}, &effect);
    target->Release();
    Check(!edge_timer, "target destruction releases its scroll timer");
    data->Release();
    edge_fixture = false;
    printf("Drag edge scroll: %d passed, %d failed\n", passed, failures);
    return failures ? 1 : 0;
}

int WheelRoutingTest() {
    using namespace pulse::ui;
    OleInitialize(nullptr);
    struct Probe { int vertical=0, horizontal=0; WPARAM keys=0; LPARAM position=0; } probe;
    WNDCLASSW cls{}; cls.hInstance=GetModuleHandleW(nullptr); cls.lpszClassName=L"PulseDragWheelFixture";
    cls.lpfnWndProc=[](HWND hwnd,UINT msg,WPARAM wp,LPARAM lp)->LRESULT {
        auto* p=reinterpret_cast<Probe*>(GetWindowLongPtrW(hwnd,GWLP_USERDATA));
        if(p&&(msg==WM_MOUSEWHEEL||msg==WM_MOUSEHWHEEL)){if(msg==WM_MOUSEWHEEL)++p->vertical;else ++p->horizontal;p->keys=wp;p->position=lp;return 0;}
        return DefWindowProcW(hwnd,msg,wp,lp);
    };
    RegisterClassW(&cls);
    HWND window=CreateWindowExW(WS_EX_TOPMOST,cls.lpszClassName,L"",WS_POPUP|WS_VISIBLE,60,60,240,180,nullptr,nullptr,cls.hInstance,nullptr);
    HWND foreign=CreateWindowExW(WS_EX_TOPMOST,cls.lpszClassName,L"",WS_POPUP|WS_VISIBLE,340,60,100,100,nullptr,nullptr,cls.hInstance,nullptr);
    SetWindowLongPtrW(window,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(&probe));
    auto* data=FileDataObject::Create({L"C:\\fixture\\source.txt"});
    int refresh=0;
    DropTargetCallbacks cb;
    cb.drag_over=[&](const auto&,POINT,DWORD,DWORD,DWORD){++refresh;return DROPEFFECT_COPY;};
    cb.drag_scroll=[](POINT){return false;};
    auto* target=new WindowDropTarget(window,cb);
    DWORD effect=DROPEFFECT_COPY;target->DragEnter(data,MK_LBUTTON,POINTL{100,100},&effect);
    MSG msg{}; while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){TranslateMessage(&msg);DispatchMessageW(&msg);}
    const WPARAM keys=MAKEWPARAM(MK_LBUTTON|MK_CONTROL,static_cast<WORD>(-WHEEL_DELTA));
    const LPARAM anchor=MAKELPARAM(100,100);
    PostMessageW(window,WM_MOUSEWHEEL,keys,anchor);
    PeekMessageW(&msg,window,WM_MOUSEWHEEL,WM_MOUSEWHEEL,PM_NOREMOVE);
    Check(probe.vertical==0,"PM_NOREMOVE never forwards wheel");
    PeekMessageW(&msg,window,WM_MOUSEWHEEL,WM_MOUSEWHEEL,PM_REMOVE);
    Check(probe.vertical==1&&msg.message==WM_NULL&&probe.keys==keys&&probe.position==anchor,"active OLE target receives exactly one wheel with unchanged modifiers and screen point");
    DispatchMessageW(&msg);Check(probe.vertical==1,"consumed OLE wheel does not double-dispatch");
    PostMessageW(window,WM_MOUSEHWHEEL,keys,anchor);
    PeekMessageW(&msg,window,WM_MOUSEHWHEEL,WM_MOUSEHWHEEL,PM_REMOVE);
    Check(probe.horizontal==1&&msg.message==WM_NULL,"horizontal wheel uses same active-target bridge");
    const int before_refresh=refresh;
    edge_fixture=true;edge_hwnd=window;target->TickScroll();edge_fixture=false;
    Check(refresh==before_refresh+1,"wheel refreshes drop hit on existing timer even away from edge");
    PostMessageW(window,WM_MOUSEWHEEL,keys,MAKELPARAM(360,100));
    PeekMessageW(&msg,window,WM_MOUSEWHEEL,WM_MOUSEWHEEL,PM_REMOVE);
    Check(probe.vertical==1&&msg.message==WM_MOUSEWHEEL,"pointer over foreign window is untouched");
    target->DragLeave();
    PostMessageW(window,WM_MOUSEWHEEL,keys,anchor);PeekMessageW(&msg,window,WM_MOUSEWHEEL,WM_MOUSEWHEEL,PM_REMOVE);
    Check(probe.vertical==1&&msg.message==WM_MOUSEWHEEL,"DragLeave unhooks wheel routing");
    effect=DROPEFFECT_COPY;target->DragEnter(data,MK_LBUTTON,POINTL{100,100},&effect);
    effect=DROPEFFECT_COPY;target->Drop(data,MK_LBUTTON,POINTL{100,100},&effect);
    PostMessageW(window,WM_MOUSEWHEEL,keys,anchor);PeekMessageW(&msg,window,WM_MOUSEWHEEL,WM_MOUSEWHEEL,PM_REMOVE);
    Check(probe.vertical==1&&msg.message==WM_MOUSEWHEEL,"Drop removes hook before final operation callback");
    effect=DROPEFFECT_COPY;target->DragEnter(data,MK_LBUTTON,POINTL{100,100},&effect);
    target->Release();
    PostMessageW(window,WM_MOUSEWHEEL,keys,anchor);PeekMessageW(&msg,window,WM_MOUSEWHEEL,WM_MOUSEWHEEL,PM_REMOVE);
    Check(probe.vertical==1&&msg.message==WM_MOUSEWHEEL,"destruction removes hook while drag active");
    data->Release();DestroyWindow(foreign);DestroyWindow(window);OleUninitialize();
    printf("Drag wheel routing: %d passed, %d failed\n",passed,failures);return failures?1:0;
}

namespace {

class BandizipStubDataObject final : public IDataObject {
public:
    BandizipStubDataObject(std::vector<std::wstring> paths, CLIPFORMAT extra_format = 0)
        : paths_(std::move(paths)), extra_format_(extra_format) {}

    unsigned GetDataCalls() const { return get_data_calls_; }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDataObject) {
            *out = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG left = --ref_;
        if (!left) delete this;
        return left;
    }
    IFACEMETHODIMP QueryGetData(FORMATETC* fmt) override {
        if (!fmt || fmt->dwAspect != DVASPECT_CONTENT || (fmt->tymed & TYMED_HGLOBAL) == 0)
            return DV_E_FORMATETC;
        if (fmt->cfFormat == CF_HDROP || (extra_format_ && fmt->cfFormat == extra_format_))
            return S_OK;
        return DV_E_FORMATETC;
    }
    IFACEMETHODIMP GetData(FORMATETC* fmt, STGMEDIUM* out) override {
        ++get_data_calls_;
        if (!out) return E_POINTER;
        *out = {};
        if (!fmt || fmt->cfFormat != CF_HDROP || fmt->dwAspect != DVASPECT_CONTENT ||
            (fmt->tymed & TYMED_HGLOBAL) == 0)
            return DV_E_FORMATETC;
        size_t chars = 1;
        for (const auto& p : paths_) chars += p.size() + 1;
        const size_t bytes = sizeof(DROPFILES) + chars * sizeof(wchar_t);
        HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
        if (!h) return E_OUTOFMEMORY;
        auto* df = static_cast<DROPFILES*>(GlobalLock(h));
        if (!df) { GlobalFree(h); return E_OUTOFMEMORY; }
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        wchar_t* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<uint8_t*>(df) + sizeof(DROPFILES));
        for (const auto& p : paths_) {
            std::memcpy(dst, p.c_str(), p.size() * sizeof(wchar_t));
            dst += p.size() + 1;
        }
        GlobalUnlock(h);
        out->tymed = TYMED_HGLOBAL;
        out->hGlobal = h;
        return S_OK;
    }
    IFACEMETHODIMP GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (out) out->ptd = nullptr;
        return E_NOTIMPL;
    }
    IFACEMETHODIMP SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    IFACEMETHODIMP EnumFormatEtc(DWORD, IEnumFORMATETC**) override { return E_NOTIMPL; }
    IFACEMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    ULONG ref_ = 1;
    std::vector<std::wstring> paths_;
    CLIPFORMAT extra_format_ = 0;
    unsigned get_data_calls_ = 0;
};

class VirtualStubDataObject final : public IDataObject {
public:
    explicit VirtualStubDataObject(std::wstring filename) : filename_(std::move(filename)) {}

    IFACEMETHODIMP QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDataObject) {
            *out = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG left = --ref_;
        if (!left) delete this;
        return left;
    }
    IFACEMETHODIMP QueryGetData(FORMATETC* fmt) override {
        if (!fmt || fmt->dwAspect != DVASPECT_CONTENT) return DV_E_FORMATETC;
        const auto desc = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
        const auto contents = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILECONTENTS));
        if (fmt->cfFormat == desc && (fmt->tymed & TYMED_HGLOBAL)) return S_OK;
        if (fmt->cfFormat == contents && fmt->lindex == 0 && (fmt->tymed & (TYMED_ISTREAM | TYMED_HGLOBAL)))
            return S_OK;
        return DV_E_FORMATETC;
    }
    IFACEMETHODIMP GetData(FORMATETC* fmt, STGMEDIUM* out) override {
        if (!out) return E_POINTER;
        *out = {};
        const auto desc = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
        if (!fmt || fmt->cfFormat != desc || (fmt->tymed & TYMED_HGLOBAL) == 0) return DV_E_FORMATETC;
        constexpr size_t bytes = offsetof(FILEGROUPDESCRIPTORW, fgd) + sizeof(FILEDESCRIPTORW);
        HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
        if (!h) return E_OUTOFMEMORY;
        auto* group = static_cast<FILEGROUPDESCRIPTORW*>(GlobalLock(h));
        if (!group) { GlobalFree(h); return E_OUTOFMEMORY; }
        group->cItems = 1;
        group->fgd[0].dwFlags = FD_ATTRIBUTES | static_cast<DWORD>(FD_UNICODE);
        group->fgd[0].dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
        std::copy_n(filename_.c_str(), filename_.size() + 1, group->fgd[0].cFileName);
        GlobalUnlock(h);
        out->tymed = TYMED_HGLOBAL;
        out->hGlobal = h;
        return S_OK;
    }
    IFACEMETHODIMP GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (out) out->ptd = nullptr;
        return E_NOTIMPL;
    }
    IFACEMETHODIMP SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    IFACEMETHODIMP EnumFormatEtc(DWORD, IEnumFORMATETC**) override { return E_NOTIMPL; }
    IFACEMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    ULONG ref_ = 1;
    std::wstring filename_;
};

void RunBandizipFastDropTests() {
    using namespace pulse::ui;

    const std::wstring max_ok = L"C:\\" + std::wstring(kBandizipFastDropMaxPathChars - 3, L'a');
    const std::wstring too_long = L"C:\\" + std::wstring(kBandizipFastDropMaxPathChars - 2, L'a');
    Check(NormalizeBandizipDropPath(L"C:\\") == L"C:\\" &&
          NormalizeBandizipDropPath(L"C:/") == L"C:\\" &&
          NormalizeBandizipDropPath(L"C:\\\\\\") == L"C:\\" &&
          NormalizeBandizipDropPath(L"D:\\work\\out\\") == L"D:\\work\\out" &&
          NormalizeBandizipDropPath(L"D:/work/out/") == L"D:\\work\\out" &&
          NormalizeBandizipDropPath(L"\\\\?\\C:\\dir\\sub\\") == L"C:\\dir\\sub" &&
          NormalizeBandizipDropPath(L"\\\\?\\UNC\\srv\\share\\sub\\") == L"\\\\srv\\share\\sub" &&
          NormalizeBandizipDropPath(L"\\\\srv\\share\\") == L"\\\\srv\\share" &&
          NormalizeBandizipDropPath(L"\\\\srv\\share\\dir") == L"\\\\srv\\share\\dir" &&
          NormalizeBandizipDropPath(max_ok) == max_ok,
          "bandizip fast-drop normalizes drive roots, subdirectories, extended prefixes, UNC, and 259-char boundary");
    Check(NormalizeBandizipDropPath(L"").empty() &&
          NormalizeBandizipDropPath(L"C:").empty() &&
          NormalizeBandizipDropPath(L"relative\\dir").empty() &&
          NormalizeBandizipDropPath(L"\\\\srv").empty() &&
          NormalizeBandizipDropPath(L"\\\\srv\\").empty() &&
          NormalizeBandizipDropPath(L"\\\\.\\pipe\\x").empty() &&
          NormalizeBandizipDropPath(L"pulse:thispc").empty() &&
          NormalizeBandizipDropPath(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}").empty() &&
          NormalizeBandizipDropPath(L"C:\\bad:stream").empty() &&
          NormalizeBandizipDropPath(too_long).empty(),
          "bandizip fast-drop rejects bare servers, virtual/relative/device paths, and >=260-char paths");

    Check(IsBandizipTempPath(L"C:\\Users\\me\\AppData\\Local\\Temp\\BNZ.1a2b3c4d\\file.txt") &&
          IsBandizipTempPath(L"D:\\CustomTemp\\bnz.deadbeef\\sub\\dir\\") &&
          IsBandizipTempPath(L"\\\\?\\D:\\Tmp\\BNZ.00ff\\item") &&
          !IsBandizipTempPath(L"C:\\Work\\BNZ.1234") &&
          !IsBandizipTempPath(L"C:\\Temp\\BNZ.123\\a.txt") &&
          !IsBandizipTempPath(L"C:\\Temp\\BNZ.zzzz\\a.txt") &&
          !IsBandizipTempPath(L"C:\\Temp\\7zE44D7D628\\a.txt"),
          "IsBandizipTempPath matches only BNZ.<>=4 hex> parent directory segments");

    const std::wstring suffix = std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64());
    const std::wstring mutex_name = L"PulseTestBdzMutex_" + suffix;
    const std::wstring mapping_name = L"PulseTestBdzMap_" + suffix;
    const BandizipFastDropNames names{mutex_name.c_str(), mapping_name.c_str()};

    auto* zero_obj = new BandizipStubDataObject({});
    auto* nonempty_obj = new BandizipStubDataObject({L"C:\\fixture\\source.txt"});
    auto* shell_extra_obj = new BandizipStubDataObject({}, static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_SHELLIDLIST)));
    auto* desc_extra_obj = new BandizipStubDataObject({}, static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW)));
    auto* pref_extra_obj = new BandizipStubDataObject({}, static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT)));
    auto* virtual_obj = new VirtualStubDataObject(L"note.txt");

    Check(!IsBandizipFastDropAvailable(names) &&
          !IsBandizipFastDropObject(zero_obj, names) &&
          zero_obj->GetDataCalls() == 0 &&
          !PublishBandizipFastDropPath(L"C:\\Target", names),
          "inactive bandizip mapping returns false without calling GetData");

    {
        unsigned fast_over = 0, fast_drop = 0;
        DropTargetCallbacks cb;
        cb.bandizip_names = names;
        cb.bandizip_fast_drag_over = [&](POINT, DWORD, DWORD) { ++fast_over; return DROPEFFECT_COPY; };
        cb.bandizip_fast_drop = [&](POINT, DWORD, DWORD) { ++fast_drop; return std::wstring(L"C:\\Target"); };
        auto* target = new WindowDropTarget(nullptr, std::move(cb));
        DWORD effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->DragEnter(zero_obj, 0, POINTL{}, &effect);
        const DWORD entered = effect;
        effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->DragOver(0, POINTL{}, &effect);
        const DWORD hovered = effect;
        effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->Drop(zero_obj, 0, POINTL{}, &effect);
        Check(entered == DROPEFFECT_NONE && hovered == DROPEFFECT_NONE && effect == DROPEFFECT_NONE &&
              fast_over == 0 && fast_drop == 0,
              "WindowDropTarget rejects 0-file CF_HDROP when bandizip mapping does not exist");
        target->Release();
    }

    HANDLE mutex = CreateMutexW(nullptr, FALSE, mutex_name.c_str());
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        static_cast<DWORD>(kBandizipFastDropMappingBytes), mapping_name.c_str());
    auto* view = mapping ? static_cast<uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                                                               kBandizipFastDropMappingBytes)) : nullptr;
    Check(mutex != nullptr && mapping != nullptr && view != nullptr,
          "create isolated synthetic Bandizip mutex and 0x20d mapping");
    if (mutex && mapping && view) {
        auto reset_mmf = [&](uint8_t version, uint8_t state) {
            std::memset(view, 0, kBandizipFastDropMappingBytes);
            view[0] = version;
            view[1] = state;
            view[0x20c] = 0xAA;
        };

        reset_mmf(1, 1);
        Check(IsBandizipFastDropAvailable(names), "available when version==1 and state==1");
        view[1] = 2;
        Check(IsBandizipFastDropAvailable(names), "available when version==1 and state==2");
        view[1] = 0;
        Check(!IsBandizipFastDropAvailable(names), "unavailable when state==0");
        reset_mmf(2, 1);
        Check(!IsBandizipFastDropAvailable(names), "unavailable when version!=1");

        reset_mmf(1, 1);
        Check(IsBandizipFastDropObject(zero_obj, names) &&
              !IsBandizipFastDropObject(nonempty_obj, names) &&
              !IsBandizipFastDropObject(shell_extra_obj, names) && shell_extra_obj->GetDataCalls() == 0 &&
              !IsBandizipFastDropObject(desc_extra_obj, names) && desc_extra_obj->GetDataCalls() == 0 &&
              !IsBandizipFastDropObject(pref_extra_obj, names) && pref_extra_obj->GetDataCalls() == 0,
              "IsBandizipFastDropObject matches only 0-file CF_HDROP without ShellIDList/FileDescriptorW/PreferredEffect");

        reset_mmf(1, 1);
        const bool published = PublishBandizipFastDropPath(L"\\\\?\\D:\\Out\\Dir\\", names);
        const std::wstring written(reinterpret_cast<const wchar_t*>(view + 2));
        Check(published && view[0] == 1 && view[1] == 2 && written == L"D:\\Out\\Dir" && view[0x20c] == 0,
              "PublishBandizipFastDropPath writes version==1, state==2, UTF-16LE path+NUL at +2, and 0 at 0x20c");

        reset_mmf(1, 1);
        Check(!PublishBandizipFastDropPath(too_long, names) && view[1] == 1,
              "overlong path is rejected without changing MMF state");
        reset_mmf(2, 1);
        Check(!PublishBandizipFastDropPath(L"C:\\Target", names) && view[1] == 1,
              "invalid MMF version is rejected without changing MMF state");

        reset_mmf(1, 1);
        edge_fixture = true;
        unsigned fast_over = 0, fast_drop = 0, normal_over = 0, normal_drop = 0, virtual_over = 0, virtual_drop = 0,
                 scroll_ticks = 0, leave_calls = 0;
        DropTargetCallbacks cb;
        cb.bandizip_names = names;
        cb.drag_scroll = [&](POINT) { ++scroll_ticks; return true; };
        cb.drag_leave = [&] { ++leave_calls; };
        cb.drag_over = [&](const auto&, POINT, DWORD, DWORD, DWORD) { ++normal_over; return DROPEFFECT_COPY; };
        cb.drop = [&](const auto&, POINT, DWORD, DWORD, DWORD) { ++normal_drop; return DROPEFFECT_COPY; };
        cb.virtual_drag_over = [&](const auto&, POINT, DWORD, DWORD) { ++virtual_over; return DROPEFFECT_COPY; };
        cb.virtual_drop = [&](const auto&, auto, IDataObject*, POINT, DWORD, DWORD) { ++virtual_drop; return DROPEFFECT_COPY; };
        cb.bandizip_fast_drag_over = [&](POINT, DWORD, DWORD) { ++fast_over; return DROPEFFECT_COPY; };
        cb.bandizip_fast_drop = [&](POINT, DWORD, DWORD) { ++fast_drop; return std::wstring(L"\\\\?\\C:\\Target\\"); };
        auto* target = new WindowDropTarget(edge_hwnd, std::move(cb));
        DWORD effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->DragEnter(zero_obj, 0, POINTL{}, &effect);
        const DWORD entered = effect;
        effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->DragOver(0, POINTL{}, &effect);
        const DWORD hovered = effect;
        target->TickScroll();
        effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->Drop(zero_obj, 0, POINTL{}, &effect);
        const std::wstring dropped_path(reinterpret_cast<const wchar_t*>(view + 2));
        Check(entered == DROPEFFECT_COPY && hovered == DROPEFFECT_COPY && effect == DROPEFFECT_COPY &&
              fast_over == 3 && scroll_ticks == 1 && fast_drop == 1 && leave_calls == 1 &&
              normal_over == 0 && normal_drop == 0 && virtual_over == 0 && virtual_drop == 0 &&
              view[0] == 1 && view[1] == 2 && dropped_path == L"C:\\Target" && view[0x20c] == 0,
              "WindowDropTarget drives DragEnter/DragOver/TickScroll/Drop and publishes MMF path");

        reset_mmf(1, 1);
        effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->DragEnter(nonempty_obj, 0, POINTL{}, &effect);
        effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->Drop(nonempty_obj, 0, POINTL{}, &effect);
        Check(effect == DROPEFFECT_COPY && normal_over == 1 && normal_drop == 1 && fast_drop == 1 && view[1] == 1,
              "non-empty CF_HDROP is unaffected by active Bandizip MMF");

        reset_mmf(1, 1);
        effect = DROPEFFECT_COPY;
        target->DragEnter(virtual_obj, 0, POINTL{}, &effect);
        effect = DROPEFFECT_COPY;
        target->Drop(virtual_obj, 0, POINTL{}, &effect);
        Check(effect == DROPEFFECT_COPY && virtual_over == 1 && virtual_drop == 1 && fast_drop == 1 && view[1] == 1,
              "virtual file drop is unaffected by active Bandizip MMF");
        target->Release();
        edge_fixture = false;

        reset_mmf(1, 1);
        DropTargetCallbacks reject_cb;
        reject_cb.bandizip_names = names;
        reject_cb.bandizip_fast_drag_over = [](POINT, DWORD, DWORD) { return DROPEFFECT_COPY; };
        reject_cb.bandizip_fast_drop = [](POINT, DWORD, DWORD) { return std::wstring{}; };
        auto* reject_target = new WindowDropTarget(nullptr, std::move(reject_cb));
        effect = DROPEFFECT_COPY;
        reject_target->DragEnter(zero_obj, 0, POINTL{}, &effect);
        effect = DROPEFFECT_COPY;
        reject_target->Drop(zero_obj, 0, POINTL{}, &effect);
        Check(effect == DROPEFFECT_NONE && view[1] == 1,
              "rejected bandizip fast drop leaves MMF untouched and returns DROPEFFECT_NONE");
        reject_target->Release();
    }

    if (view) UnmapViewOfFile(view);
    if (mapping) CloseHandle(mapping);
    if (mutex) CloseHandle(mutex);
    zero_obj->Release();
    nonempty_obj->Release();
    shell_extra_obj->Release();
    desc_extra_obj->Release();
    pref_extra_obj->Release();
    virtual_obj->Release();
}

class SevenZipStubDataObject final : public IDataObject {
public:
    struct SetCall {
        CLIPFORMAT format = 0;
        std::wstring value;
        BOOL release = FALSE;
    };

    SevenZipStubDataObject(std::vector<std::wstring> paths,
                           CLIPFORMAT target_cf,
                           CLIPFORMAT get_transfer_cf,
                           bool has_get_transfer,
                           uint32_t transfer_flags)
        : paths_(std::move(paths)),
          target_cf_(target_cf),
          get_transfer_cf_(get_transfer_cf),
          has_get_transfer_(has_get_transfer),
          transfer_flags_(transfer_flags) {}

    unsigned HDropGetDataCalls() const { return hdrop_get_calls_; }
    const std::vector<SetCall>& SetCalls() const { return set_calls_; }
    const std::wstring& CurrentTarget() const { return current_target_; }
    void SetTransferFlags(uint32_t flags) { transfer_flags_ = flags; }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDataObject) {
            *out = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG left = --ref_;
        if (!left) delete this;
        return left;
    }
    IFACEMETHODIMP QueryGetData(FORMATETC* fmt) override {
        if (!fmt || fmt->dwAspect != DVASPECT_CONTENT || (fmt->tymed & TYMED_HGLOBAL) == 0)
            return DV_E_FORMATETC;
        if (fmt->cfFormat == CF_HDROP) return S_OK;
        if (has_get_transfer_ && get_transfer_cf_ && fmt->cfFormat == get_transfer_cf_) return S_OK;
        return DV_E_FORMATETC;
    }
    IFACEMETHODIMP GetData(FORMATETC* fmt, STGMEDIUM* out) override {
        if (!out) return E_POINTER;
        *out = {};
        if (!fmt || fmt->dwAspect != DVASPECT_CONTENT || (fmt->tymed & TYMED_HGLOBAL) == 0)
            return DV_E_FORMATETC;
        if (fmt->cfFormat == CF_HDROP) {
            ++hdrop_get_calls_;
            size_t chars = 1;
            for (const auto& p : paths_) chars += p.size() + 1;
            const size_t bytes = sizeof(DROPFILES) + chars * sizeof(wchar_t);
            HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
            if (!h) return E_OUTOFMEMORY;
            auto* df = static_cast<DROPFILES*>(GlobalLock(h));
            if (!df) { GlobalFree(h); return E_OUTOFMEMORY; }
            df->pFiles = sizeof(DROPFILES);
            df->fWide = TRUE;
            wchar_t* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<uint8_t*>(df) + sizeof(DROPFILES));
            for (const auto& p : paths_) {
                std::memcpy(dst, p.c_str(), p.size() * sizeof(wchar_t));
                dst += p.size() + 1;
            }
            GlobalUnlock(h);
            out->tymed = TYMED_HGLOBAL;
            out->hGlobal = h;
            return S_OK;
        }
        if (has_get_transfer_ && get_transfer_cf_ && fmt->cfFormat == get_transfer_cf_) {
            constexpr size_t kStructBytes = 72;
            HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, kStructBytes);
            if (!h) return E_OUTOFMEMORY;
            auto* buf = static_cast<uint8_t*>(GlobalLock(h));
            if (!buf) { GlobalFree(h); return E_OUTOFMEMORY; }
            const uint32_t struct_id = pulse::ui::kSevenZipTransferStructId;
            const uint32_t struct_size = static_cast<uint32_t>(kStructBytes);
            std::memcpy(buf, &struct_id, sizeof(struct_id));
            std::memcpy(buf + 4, &struct_size, sizeof(struct_size));
            std::memcpy(buf + pulse::ui::kSevenZipTransferFlagsOffset, &transfer_flags_, sizeof(transfer_flags_));
            GlobalUnlock(h);
            out->tymed = TYMED_HGLOBAL;
            out->hGlobal = h;
            return S_OK;
        }
        return DV_E_FORMATETC;
    }
    IFACEMETHODIMP GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (out) out->ptd = nullptr;
        return E_NOTIMPL;
    }
    IFACEMETHODIMP SetData(FORMATETC* fmt, STGMEDIUM* medium, BOOL release) override {
        if (!fmt || !medium) return E_INVALIDARG;
        if (fmt->cfFormat != target_cf_) {
            // Simulate Explorer/7-Zip v23+ false positive when fRelease == TRUE.
            if (release) {
                ReleaseStgMedium(medium);
                return S_OK;
            }
            return DV_E_FORMATETC;
        }
        if (medium->tymed != TYMED_HGLOBAL || !medium->hGlobal) return DV_E_TYMED;
        const size_t bytes = GlobalSize(medium->hGlobal);
        if ((bytes % sizeof(wchar_t)) != 0 || bytes < sizeof(wchar_t)) return E_INVALIDARG;
        std::wstring val;
        if (const auto* text = static_cast<const wchar_t*>(GlobalLock(medium->hGlobal))) {
            const size_t max_chars = bytes / sizeof(wchar_t);
            const size_t len = wcsnlen_s(text, max_chars);
            val.assign(text, len);
            GlobalUnlock(medium->hGlobal);
        }
        current_target_ = val;
        set_calls_.push_back(SetCall{fmt->cfFormat, std::move(val), release});
        if (release) ReleaseStgMedium(medium);
        return S_OK;
    }
    IFACEMETHODIMP EnumFormatEtc(DWORD, IEnumFORMATETC**) override { return E_NOTIMPL; }
    IFACEMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    ULONG ref_ = 1;
    std::vector<std::wstring> paths_;
    CLIPFORMAT target_cf_ = 0;
    CLIPFORMAT get_transfer_cf_ = 0;
    bool has_get_transfer_ = false;
    uint32_t transfer_flags_ = 0;
    unsigned hdrop_get_calls_ = 0;
    std::wstring current_target_;
    std::vector<SetCall> set_calls_;
};

void RunSevenZipTargetDropTests(const std::filesystem::path& root) {
    using namespace pulse::ui;

    const std::wstring long_dir = L"D:\\" + std::wstring(300, L'x');
    Check(NormalizeSevenZipTargetDir(L"C:\\") == L"C:\\" &&
          NormalizeSevenZipTargetDir(L"C:/") == L"C:\\" &&
          NormalizeSevenZipTargetDir(L"C:\\\\\\") == L"C:\\" &&
          NormalizeSevenZipTargetDir(L"D:\\work\\out") == L"D:\\work\\out\\" &&
          NormalizeSevenZipTargetDir(L"D:/work/out/") == L"D:\\work\\out\\" &&
          NormalizeSevenZipTargetDir(L"\\\\?\\C:\\dir\\sub\\") == L"C:\\dir\\sub\\" &&
          NormalizeSevenZipTargetDir(L"\\\\?\\UNC\\srv\\share\\sub") == L"\\\\srv\\share\\sub\\" &&
          NormalizeSevenZipTargetDir(L"\\\\srv\\share") == L"\\\\srv\\share\\" &&
          NormalizeSevenZipTargetDir(long_dir) == long_dir + L"\\",
          "NormalizeSevenZipTargetDir normalizes drive/UNC paths with trailing backslash and no 259-char limit");
    Check(NormalizeSevenZipTargetDir(L"").empty() &&
          NormalizeSevenZipTargetDir(L"C:").empty() &&
          NormalizeSevenZipTargetDir(L"relative\\dir").empty() &&
          NormalizeSevenZipTargetDir(L"\\\\srv").empty() &&
          NormalizeSevenZipTargetDir(L"\\\\srv\\").empty() &&
          NormalizeSevenZipTargetDir(L"\\\\srv\\\\share").empty() &&
          NormalizeSevenZipTargetDir(L"\\\\.\\pipe\\x").empty() &&
          NormalizeSevenZipTargetDir(L"pulse:thispc").empty() &&
          NormalizeSevenZipTargetDir(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}").empty() &&
          NormalizeSevenZipTargetDir(L"C:\\bad:stream").empty(),
          "NormalizeSevenZipTargetDir rejects bare servers, virtual/relative/device/invalid paths");

    const std::wstring suffix = std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64());
    const std::wstring fmt_7z_name = L"PulseTest7zTarget_" + suffix;
    const std::wstring fmt_nana_name = L"PulseTestNanaTarget_" + suffix;
    const std::wstring fmt_xfer_name = L"PulseTest7zTransfer_" + suffix;
    const SevenZipTargetFormatNames names{fmt_7z_name.c_str(), fmt_nana_name.c_str(), fmt_xfer_name.c_str()};
    const CLIPFORMAT cf_7z = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(fmt_7z_name.c_str()));
    const CLIPFORMAT cf_nana = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(fmt_nana_name.c_str()));
    const CLIPFORMAT cf_xfer = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(fmt_xfer_name.c_str()));

    const auto dest_a = root / L"sz_dest_a";
    const auto dest_b = root / L"sz_dest_b";
    std::filesystem::create_directories(dest_a);
    std::filesystem::create_directories(dest_b);
    const std::wstring norm_a = NormalizeSevenZipTargetDir(dest_a.wstring());
    const std::wstring norm_b = NormalizeSevenZipTargetDir(dest_b.wstring());

    wchar_t temp_buf[MAX_PATH + 1]{};
    const DWORD temp_len = GetTempPathW(ARRAYSIZE(temp_buf), temp_buf);
    std::wstring temp_dir(temp_buf, temp_len);
    while (temp_dir.size() > 3 && temp_dir.back() == L'\\') temp_dir.pop_back();
    const std::wstring sz_placeholder_dir = temp_dir + L"\\7zE1A2B3C4D";
    const std::wstring sz_temp_file = temp_dir + L"\\7zE1A2B3C4D\\archive_item.txt";

    // Case 1: 7-Zip v23+ archive drag commits directly, skips GetData(CF_HDROP) on Drop,
    // never clears target on commit, and strictly passes fRelease == FALSE.
    {
        auto* obj = new SevenZipStubDataObject({sz_placeholder_dir}, cf_7z, cf_xfer, true,
                                               kSevenZipSourceFlagTempFiles);
        unsigned drop_calls = 0, leave_calls = 0;
        std::wstring active_dest = dest_a.wstring();
        DropTargetCallbacks cb;
        cb.seven_zip_formats = names;
        cb.drag_over = [](const auto&, POINT, DWORD, DWORD, DWORD) { return DROPEFFECT_COPY; };
        cb.resolve_direct_drop_folder = [&](POINT, DWORD, DWORD) { return active_dest; };
        cb.drop = [&](const auto&, POINT, DWORD, DWORD, DWORD) { ++drop_calls; return DROPEFFECT_COPY; };
        cb.drag_leave = [&] { ++leave_calls; };
        auto* target = new WindowDropTarget(nullptr, std::move(cb));

        DWORD effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->DragEnter(obj, 0, POINTL{}, &effect);
        const DWORD entered = effect;
        const size_t calls_after_enter = obj->SetCalls().size();

        // Stationary DragOver to same destination must NOT re-send SetData.
        effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->DragOver(0, POINTL{}, &effect);
        const bool deduped = obj->SetCalls().size() == calls_after_enter;

        // Moving to destination B updates target folder.
        active_dest = dest_b.wstring();
        effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->DragOver(0, POINTL{}, &effect);
        const unsigned hdrop_before_drop = obj->HDropGetDataCalls();

        // Simulate 7-Zip v23+ QueryContinueDrag setting DoNotProcessInTarget because target is non-empty.
        obj->SetTransferFlags(kSevenZipSourceFlagTempFiles | kSevenZipSourceFlagDoNotProcessInTarget);
        effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->Drop(obj, 0, POINTL{}, &effect);

        bool all_frelease_false = !obj->SetCalls().empty();
        for (const auto& call : obj->SetCalls()) {
            if (call.release != FALSE) all_frelease_false = false;
        }
        Check(entered == DROPEFFECT_COPY && deduped && effect == DROPEFFECT_COPY &&
              obj->HDropGetDataCalls() == hdrop_before_drop &&
              drop_calls == 0 && leave_calls == 1 &&
              obj->CurrentTarget() == norm_b && all_frelease_false,
              "7-Zip v23+ direct drop updates target during DragOver, skips CF_HDROP on Drop, preserves target, uses fRelease=FALSE");
        target->Release();
        obj->Release();
    }

    // Case 2: 7-Zip v23+ filesystem panel drag (TempFiles == 0) must NEVER be intercepted,
    // even if the dragged file happens to reside under %TEMP%\7zE....
    {
        auto* obj = new SevenZipStubDataObject({sz_temp_file}, cf_7z, cf_xfer, true, 0);
        unsigned drop_calls = 0;
        DropTargetCallbacks cb;
        cb.seven_zip_formats = names;
        cb.drag_over = [](const auto&, POINT, DWORD, DWORD, DWORD) { return DROPEFFECT_COPY; };
        cb.resolve_direct_drop_folder = [&](POINT, DWORD, DWORD) { return dest_a.wstring(); };
        cb.drop = [&](const auto&, POINT, DWORD, DWORD, DWORD) { ++drop_calls; return DROPEFFECT_COPY; };
        auto* target = new WindowDropTarget(nullptr, std::move(cb));

        DWORD effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->DragEnter(obj, 0, POINTL{}, &effect);
        effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->Drop(obj, 0, POINTL{}, &effect);
        Check(obj->SetCalls().empty() && drop_calls == 1 && effect == DROPEFFECT_COPY,
              "7-Zip v23+ filesystem panel drag (TempFiles==0) is never intercepted");
        target->Release();
        obj->Release();
    }

    // Case 3: 7-Zip v23+ without DoNotProcessInTarget on Drop safely falls back to normal CF_HDROP.
    {
        auto* obj = new SevenZipStubDataObject({sz_placeholder_dir}, cf_7z, cf_xfer, true,
                                               kSevenZipSourceFlagTempFiles);
        unsigned drop_calls = 0;
        DropTargetCallbacks cb;
        cb.seven_zip_formats = names;
        cb.drag_over = [](const auto&, POINT, DWORD, DWORD, DWORD) { return DROPEFFECT_COPY; };
        cb.resolve_direct_drop_folder = [&](POINT, DWORD, DWORD) { return dest_a.wstring(); };
        cb.drop = [&](const auto&, POINT, DWORD, DWORD, DWORD) { ++drop_calls; return DROPEFFECT_COPY; };
        auto* target = new WindowDropTarget(nullptr, std::move(cb));

        DWORD effect = DROPEFFECT_COPY;
        target->DragEnter(obj, 0, POINTL{}, &effect);
        // DoNotProcessInTarget intentionally remains 0 on Drop.
        effect = DROPEFFECT_COPY;
        target->Drop(obj, 0, POINTL{}, &effect);
        Check(drop_calls == 1 && effect == DROPEFFECT_COPY && obj->CurrentTarget().empty(),
              "7-Zip v23+ with DoNotProcessInTarget==0 clears target and falls back to normal CF_HDROP drop");
        target->Release();
        obj->Release();
    }

    // Case 4: NanaZip / 7-Zip <=22 archive drag (no GetTransfer, NanaZip::SetTargetFolder) commits directly.
    {
        auto* obj = new SevenZipStubDataObject({sz_temp_file}, cf_nana, 0, false, 0);
        unsigned drop_calls = 0, leave_calls = 0;
        std::wstring active_dest = dest_a.wstring();
        DropTargetCallbacks cb;
        cb.seven_zip_formats = names;
        cb.drag_over = [](const auto&, POINT, DWORD, DWORD, DWORD) { return DROPEFFECT_COPY; };
        cb.resolve_direct_drop_folder = [&](POINT, DWORD, DWORD) { return active_dest; };
        cb.drop = [&](const auto&, POINT, DWORD, DWORD, DWORD) { ++drop_calls; return DROPEFFECT_COPY; };
        cb.drag_leave = [&] { ++leave_calls; };
        auto* target = new WindowDropTarget(nullptr, std::move(cb));

        DWORD effect = DROPEFFECT_COPY;
        target->DragEnter(obj, 0, POINTL{}, &effect);
        active_dest = dest_b.wstring();
        effect = DROPEFFECT_COPY;
        target->DragOver(0, POINTL{}, &effect);
        const unsigned hdrop_before_drop = obj->HDropGetDataCalls();
        effect = DROPEFFECT_COPY;
        target->Drop(obj, 0, POINTL{}, &effect);

        bool all_frelease_false = !obj->SetCalls().empty();
        for (const auto& call : obj->SetCalls()) {
            if (call.release != FALSE || call.format != cf_nana) all_frelease_false = false;
        }
        Check(effect == DROPEFFECT_COPY && obj->HDropGetDataCalls() == hdrop_before_drop &&
              drop_calls == 0 && leave_calls == 1 &&
              obj->CurrentTarget() == norm_b && all_frelease_false,
              "NanaZip direct drop updates target during DragOver, skips CF_HDROP on Drop, uses fRelease=FALSE");
        target->Release();
        obj->Release();
    }

    // Case 5: NanaZip ordinary filesystem drag (outside 7zE/7zO temp) is never intercepted.
    {
        auto* obj = new SevenZipStubDataObject({L"C:\\Users\\demo\\document.txt"}, cf_nana, 0, false, 0);
        unsigned drop_calls = 0;
        DropTargetCallbacks cb;
        cb.seven_zip_formats = names;
        cb.drag_over = [](const auto&, POINT, DWORD, DWORD, DWORD) { return DROPEFFECT_COPY; };
        cb.resolve_direct_drop_folder = [&](POINT, DWORD, DWORD) { return dest_a.wstring(); };
        cb.drop = [&](const auto&, POINT, DWORD, DWORD, DWORD) { ++drop_calls; return DROPEFFECT_COPY; };
        auto* target = new WindowDropTarget(nullptr, std::move(cb));

        DWORD effect = DROPEFFECT_COPY;
        target->DragEnter(obj, 0, POINTL{}, &effect);
        effect = DROPEFFECT_COPY;
        target->Drop(obj, 0, POINTL{}, &effect);
        Check(obj->SetCalls().empty() && drop_calls == 1 && effect == DROPEFFECT_COPY,
              "NanaZip ordinary filesystem panel drag is never intercepted");
        target->Release();
        obj->Release();
    }

    // Case 6 & 7: DragLeave and hovering a non-physical or rejected zone clear target with L"".
    {
        auto* obj = new SevenZipStubDataObject({sz_temp_file}, cf_nana, 0, false, 0);
        unsigned drop_calls = 0;
        DWORD over_effect = DROPEFFECT_COPY;
        std::wstring active_dest = dest_a.wstring();
        DropTargetCallbacks cb;
        cb.seven_zip_formats = names;
        cb.drag_over = [&](const auto&, POINT, DWORD, DWORD, DWORD) { return over_effect; };
        cb.resolve_direct_drop_folder = [&](POINT, DWORD, DWORD) { return active_dest; };
        cb.drop = [&](const auto&, POINT, DWORD, DWORD, DWORD) { ++drop_calls; return DROPEFFECT_COPY; };
        auto* target = new WindowDropTarget(nullptr, std::move(cb));

        DWORD effect = DROPEFFECT_COPY;
        target->DragEnter(obj, 0, POINTL{}, &effect);
        const bool sent_on_enter = obj->CurrentTarget() == norm_a;

        // Hovering a rejected target (DROPEFFECT_NONE) sends L"".
        over_effect = DROPEFFECT_NONE;
        effect = DROPEFFECT_COPY;
        target->DragOver(0, POINTL{}, &effect);
        const bool cleared_on_none = obj->CurrentTarget().empty();

        // Re-entering a physical target sends norm_a again, then DragLeave clears L"".
        over_effect = DROPEFFECT_COPY;
        effect = DROPEFFECT_COPY;
        target->DragOver(0, POINTL{}, &effect);
        const bool resent_physical = obj->CurrentTarget() == norm_a;
        target->DragLeave();
        const bool cleared_on_leave = obj->CurrentTarget().empty();

        // Moving from physical folder onto a non-physical drop zone (e.g. tray shelf)
        // clears L"" and falls through to normal CF_HDROP cb.drop on Drop.
        effect = DROPEFFECT_COPY;
        target->DragEnter(obj, 0, POINTL{}, &effect);
        active_dest.clear();
        effect = DROPEFFECT_COPY;
        target->DragOver(0, POINTL{}, &effect);
        const bool cleared_on_non_physical = obj->CurrentTarget().empty();
        effect = DROPEFFECT_COPY;
        target->Drop(obj, 0, POINTL{}, &effect);
        Check(sent_on_enter && cleared_on_none && resent_physical && cleared_on_leave &&
              cleared_on_non_physical && drop_calls == 1 && effect == DROPEFFECT_COPY,
              "DragLeave, rejected target, and non-physical zone all clear SetTargetFolder with empty string");
        target->Release();
        obj->Release();
    }

    RemoveDirectoryW(dest_a.c_str());
    RemoveDirectoryW(dest_b.c_str());
}

class FlexibleVirtualDataObject final : public IDataObject {
public:
    struct Entry {
        std::wstring name;
        bool is_dir = false;
        DWORD extra_attrs = 0;
        bool set_attrs = true;
    };

    bool provide_w = true;
    bool provide_a = false;
    HRESULT w_query_hr = S_FALSE;
    HRESULT a_query_hr = S_FALSE;
    DWORD supported_content_tymed = TYMED_ISTREAM;
    bool reject_combined_tymed = false;
    bool expose_browser_url = false;
    bool expose_html = false;
    std::vector<Entry> entries;

    unsigned dir_content_queries = 0;
    unsigned total_content_queries = 0;

    IFACEMETHODIMP QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDataObject) {
            *out = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG left = --ref_;
        if (!left) delete this;
        return left;
    }
    IFACEMETHODIMP QueryGetData(FORMATETC* fmt) override {
        if (!fmt || fmt->dwAspect != DVASPECT_CONTENT) return DV_E_FORMATETC;
        const auto cf_w = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
        const auto cf_a = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORA));
        const auto cf_c = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILECONTENTS));
        const auto cf_url = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"UniformResourceLocatorW"));
        const auto cf_html = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"HTML Format"));
        if (fmt->cfFormat == cf_w && (fmt->tymed & TYMED_HGLOBAL)) return provide_w ? S_OK : w_query_hr;
        if (fmt->cfFormat == cf_a && (fmt->tymed & TYMED_HGLOBAL)) return provide_a ? S_OK : a_query_hr;
        if (fmt->cfFormat == cf_url && (fmt->tymed & TYMED_HGLOBAL)) return expose_browser_url ? S_OK : DV_E_FORMATETC;
        if (fmt->cfFormat == cf_html && (fmt->tymed & TYMED_HGLOBAL)) return expose_html ? S_OK : DV_E_FORMATETC;
        if (fmt->cfFormat == cf_c) {
            ++total_content_queries;
            if (fmt->lindex < 0 || static_cast<size_t>(fmt->lindex) >= entries.size()) return DV_E_LINDEX;
            if (entries[static_cast<size_t>(fmt->lindex)].is_dir) {
                ++dir_content_queries;
                return E_FAIL;
            }
            if (reject_combined_tymed && fmt->tymed != supported_content_tymed) return DV_E_TYMED;
            return (fmt->tymed & supported_content_tymed) ? S_OK : DV_E_TYMED;
        }
        return DV_E_FORMATETC;
    }
    IFACEMETHODIMP GetData(FORMATETC* fmt, STGMEDIUM* out) override {
        if (!out) return E_POINTER;
        *out = {};
        if (!fmt || fmt->dwAspect != DVASPECT_CONTENT || (fmt->tymed & TYMED_HGLOBAL) == 0) return DV_E_FORMATETC;
        const auto cf_w = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
        const auto cf_a = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORA));
        if (fmt->cfFormat == cf_w && provide_w) {
            const size_t bytes = offsetof(FILEGROUPDESCRIPTORW, fgd) + entries.size() * sizeof(FILEDESCRIPTORW);
            HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
            if (!h) return E_OUTOFMEMORY;
            auto* group = static_cast<FILEGROUPDESCRIPTORW*>(GlobalLock(h));
            if (!group) { GlobalFree(h); return E_OUTOFMEMORY; }
            group->cItems = static_cast<UINT>(entries.size());
            for (size_t i = 0; i < entries.size(); ++i) {
                auto& fd = group->fgd[i];
                fd.dwFlags = static_cast<DWORD>(FD_UNICODE);
                if (entries[i].set_attrs) {
                    fd.dwFlags |= FD_ATTRIBUTES;
                    fd.dwFileAttributes = (entries[i].is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL) |
                                          entries[i].extra_attrs;
                }
                const size_t copy_len = (std::min)(entries[i].name.size(), std::size(fd.cFileName) - 1);
                std::copy_n(entries[i].name.c_str(), copy_len, fd.cFileName);
                fd.cFileName[copy_len] = L'\0';
            }
            GlobalUnlock(h);
            out->tymed = TYMED_HGLOBAL;
            out->hGlobal = h;
            return S_OK;
        }
        if (fmt->cfFormat == cf_a && provide_a) {
            const size_t bytes = offsetof(FILEGROUPDESCRIPTORA, fgd) + entries.size() * sizeof(FILEDESCRIPTORA);
            HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
            if (!h) return E_OUTOFMEMORY;
            auto* group = static_cast<FILEGROUPDESCRIPTORA*>(GlobalLock(h));
            if (!group) { GlobalFree(h); return E_OUTOFMEMORY; }
            group->cItems = static_cast<UINT>(entries.size());
            for (size_t i = 0; i < entries.size(); ++i) {
                auto& fd = group->fgd[i];
                if (entries[i].set_attrs) {
                    fd.dwFlags = FD_ATTRIBUTES;
                    fd.dwFileAttributes = (entries[i].is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL) |
                                          entries[i].extra_attrs;
                }
                WideCharToMultiByte(CP_ACP, 0, entries[i].name.c_str(), -1,
                                    fd.cFileName, static_cast<int>(std::size(fd.cFileName)), nullptr, nullptr);
            }
            GlobalUnlock(h);
            out->tymed = TYMED_HGLOBAL;
            out->hGlobal = h;
            return S_OK;
        }
        return DV_E_FORMATETC;
    }
    IFACEMETHODIMP GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (out) out->ptd = nullptr;
        return E_NOTIMPL;
    }
    IFACEMETHODIMP SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    IFACEMETHODIMP EnumFormatEtc(DWORD, IEnumFORMATETC**) override { return E_NOTIMPL; }
    IFACEMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    ULONG ref_ = 1;
};

void RunVirtualDropReaderTests() {
    using namespace pulse;
    using namespace pulse::ui;

    // 1. S_FALSE on QueryGetData must be treated as unsupported (never SUCCEEDED).
    {
        auto* obj = new FlexibleVirtualDataObject();
        obj->provide_w = false;
        obj->provide_a = false;
        obj->w_query_hr = S_FALSE;
        obj->a_query_hr = S_FALSE;
        std::vector<VirtualDropItem> items;
        Check(!HasVirtualFileDropFormat(obj) && !ReadVirtualFileDrop(obj, items),
              "HasVirtualFileDropFormat and ReadVirtualFileDrop reject S_FALSE from QueryGetData");
        obj->Release();
    }

    // 2. W descriptors with directories, nested files, TYMED_ISTORAGE-only single probe,
    // and zero QueryGetData(CFSTR_FILECONTENTS) calls on directory entries.
    {
        auto* obj = new FlexibleVirtualDataObject();
        obj->supported_content_tymed = TYMED_ISTORAGE;
        obj->reject_combined_tymed = true;
        obj->entries = {
            {L"root_dir\\", true},
            {L"root_dir/nested.msg", false},
            {L"empty_dir", true},
        };
        std::vector<VirtualDropItem> items;
        Check(HasVirtualFileDropFormat(obj) && ReadVirtualFileDrop(obj, items) &&
              items.size() == 3 && items[0].is_dir && items[0].relative_path == L"root_dir" &&
              !items[1].is_dir && items[1].relative_path == L"root_dir\\nested.msg" &&
              items[2].is_dir && items[2].relative_path == L"empty_dir" &&
              obj->dir_content_queries == 0,
              "ReadVirtualFileDrop handles W dirs/nested paths, single-TYMED ISTORAGE retry, and skips dir FILECONTENTS");
        obj->Release();
    }

    // 3. ANSI fallback when W returns S_FALSE.
    {
        auto* obj = new FlexibleVirtualDataObject();
        obj->provide_w = false;
        obj->provide_a = true;
        obj->w_query_hr = S_FALSE;
        obj->entries = {{L"ansi_folder/", false, 0, false}, {L"ansi_folder\\doc.txt", false}};
        std::vector<VirtualDropItem> items;
        Check(HasVirtualFileDropFormat(obj) && ReadVirtualFileDrop(obj, items) &&
              items.size() == 2 && items[0].is_dir && items[0].relative_path == L"ansi_folder" &&
              !items[1].is_dir && items[1].relative_path == L"ansi_folder\\doc.txt",
              "ReadVirtualFileDrop falls back to CFSTR_FILEDESCRIPTORA and infers directory from trailing slash");
        obj->Release();
    }

    // 4. All-empty-directory batch succeeds without needing FILECONTENTS.
    {
        auto* obj = new FlexibleVirtualDataObject();
        obj->supported_content_tymed = 0;
        obj->entries = {{L"only_dir", true}, {L"only_dir\\sub_empty", true}};
        std::vector<VirtualDropItem> items;
        Check(ReadVirtualFileDrop(obj, items) && items.size() == 2 && obj->total_content_queries == 0,
              "ReadVirtualFileDrop accepts all-empty-directory batches without FILECONTENTS");
        obj->Release();
    }

    // 5. Security rejections: traversal, drive path, reserved device name, reparse/device attrs,
    // case-insensitive duplicates, and file/ancestor name collision.
    auto expect_rejected = [](std::vector<FlexibleVirtualDataObject::Entry> entries, const char* label) {
        auto* obj = new FlexibleVirtualDataObject();
        obj->entries = std::move(entries);
        std::vector<VirtualDropItem> items;
        Check(!ReadVirtualFileDrop(obj, items), label);
        obj->Release();
    };
    expect_rejected({{L"..\\escape.txt", false}}, "ReadVirtualFileDrop rejects parent traversal '..'");
    expect_rejected({{L"C:\\abs.txt", false}}, "ReadVirtualFileDrop rejects drive-qualified path");
    expect_rejected({{L"sub\\CON.txt", false}}, "ReadVirtualFileDrop rejects reserved Windows device name");
    expect_rejected({{L"link.txt", false, FILE_ATTRIBUTE_REPARSE_POINT}}, "ReadVirtualFileDrop rejects reparse point");
    expect_rejected({{L"dev.txt", false, FILE_ATTRIBUTE_DEVICE}}, "ReadVirtualFileDrop rejects device attribute");
    expect_rejected({{L"Dup.txt", false}, {L"dup.txt", false}}, "ReadVirtualFileDrop rejects case-folded duplicates");
    expect_rejected({{L"clash", false}, {L"clash\\child.txt", false}},
                    "ReadVirtualFileDrop rejects file/ancestor path collision");

    // 6. Browser bookmark guard: reject .url/.lnk/.website when browser URL/HTML format is present,
    // without falling back to ANSI; allow archive .url when no browser format is present.
    {
        auto* browser_url = new FlexibleVirtualDataObject();
        browser_url->provide_w = true;
        browser_url->provide_a = true;
        browser_url->expose_browser_url = true;
        browser_url->entries = {{L"bookmark.url", false}};
        std::vector<VirtualDropItem> items;
        Check(!ReadVirtualFileDrop(browser_url, items),
              "ReadVirtualFileDrop rejects browser .url drop when UniformResourceLocatorW is present");
        browser_url->Release();

        auto* browser_html = new FlexibleVirtualDataObject();
        browser_html->expose_html = true;
        browser_html->entries = {{L"link.website", false}};
        Check(!ReadVirtualFileDrop(browser_html, items),
              "ReadVirtualFileDrop rejects browser .website drop when HTML Format is present");
        browser_html->Release();

        auto* archive_url = new FlexibleVirtualDataObject();
        archive_url->entries = {{L"docs\\reference.url", false}};
        Check(ReadVirtualFileDrop(archive_url, items) && items.size() == 1 &&
              items[0].relative_path == L"docs\\reference.url",
              "ReadVirtualFileDrop allows legitimate .url entry from pure archive without browser URL/HTML format");
        archive_url->Release();
    }

    // 7. Large batch (>128 items, e.g. 200 items) succeeds and samples FILECONTENTS on <= 8 files.
    {
        auto* bulk = new FlexibleVirtualDataObject();
        bulk->entries.reserve(200);
        for (int i = 0; i < 200; ++i) {
            bulk->entries.push_back({L"bulk\\f_" + std::to_wstring(i) + L".txt", false});
        }
        std::vector<VirtualDropItem> items;
        Check(ReadVirtualFileDrop(bulk, items) && items.size() == 200 && bulk->total_content_queries <= 8,
              "ReadVirtualFileDrop supports >128 items and bounds FILECONTENTS probing to 8 files");
        bulk->Release();
    }
}

} // namespace

static int PortableExportTest() {
    using namespace pulse::ui;
    const auto drag = [](const std::vector<std::wstring>& paths, DWORD effects) {
        return DoFileDragDrop(paths, effects, {}, std::wstring{}, false);
    };
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const auto root = std::filesystem::current_path() / std::to_wstring(GetCurrentProcessId());
    std::filesystem::create_directories(root);
    const auto leaf = root / L"portable-export-fixture.txt";
    { std::ofstream f(leaf, std::ios::binary); f << "safe portable data"; }
    IShellItem* item = nullptr;
    const HRESULT made = SHCreateItemFromParsingName(leaf.c_str(), nullptr, IID_PPV_ARGS(&item));
    Check(SUCCEEDED(made) && item, "create real Shell PIDL for synthetic file");
    if (!item) return 1;
    const auto id = pulse::shell_id::FromItem(item);
    item->Release();
    Check(!id.empty(), "encode Shell ID");
    Check(drag({id}, DROPEFFECT_COPY | DROPEFFECT_MOVE) == DROPEFFECT_COPY &&
          native_allowed == DROPEFFECT_COPY && native_preferred == DROPEFFECT_COPY,
          "portable source advertises COPY only to external OLE target");
    const int entered = native_calls;
    Check(drag({id}, DROPEFFECT_MOVE) == DROPEFFECT_NONE && native_calls == entered,
          "portable MOVE-only source does not enter OLE");
    Check(drag({leaf.wstring(), id}, DROPEFFECT_COPY | DROPEFFECT_MOVE) == DROPEFFECT_NONE &&
          native_calls == entered, "mixed local and portable data is not handed over as local file");
    native_forced_effect = DROPEFFECT_MOVE;
    Check(drag({id}, DROPEFFECT_COPY | DROPEFFECT_MOVE) == DROPEFFECT_NONE,
          "unpermitted native move is never reported as success");
    native_forced_effect = 0;
    native_forge_performed_move = true;
    native_cancel = true;
    Check(drag({id}, DROPEFFECT_COPY | DROPEFFECT_MOVE) == DROPEFFECT_NONE,
          "cancelled portable operation ignores forged performed Move effect");
    native_cancel = false;
    native_forced_effect = DROPEFFECT_MOVE;
    native_forge_performed_move = false;
    Check(drag({leaf.wstring()}, DROPEFFECT_COPY | DROPEFFECT_MOVE) == DROPEFFECT_MOVE &&
          (native_allowed & DROPEFFECT_MOVE) != 0, "ordinary local data still supports MOVE");
    Check(ReadBytes(leaf) == "safe portable data", "all cases leave the synthetic source untouched");
    if (SUCCEEDED(co)) CoUninitialize();
    printf("Portable export: %d passed, %d failed\n", passed, failures);
    return failures ? 1 : 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && wcscmp(argv[1], L"--portable-export") == 0) return PortableExportTest();
    if (argc == 2 && wcscmp(argv[1], L"--wheel") == 0) return WheelRoutingTest();
    if (argc == 2 && wcscmp(argv[1], L"--edge-scroll") == 0) return EdgeScrollTest();
    using namespace pulse::ui;
    setvbuf(stdout, nullptr, _IONBF, 0);
    for (DWORD allowed : { DWORD(DROPEFFECT_NONE), DWORD(DROPEFFECT_COPY),
                           DWORD(DROPEFFECT_MOVE), DWORD(DROPEFFECT_COPY | DROPEFFECT_MOVE) }) {
        for (DWORD keys : { DWORD(0), DWORD(MK_CONTROL), DWORD(MK_SHIFT), DWORD(MK_CONTROL | MK_SHIFT) }) {
            for (bool cross_volume : { false, true }) {
                auto* data = FileDataObject::Create({ L"C:\\fixture\\source.txt" });
                unsigned over_calls = 0, drop_calls = 0;
                DWORD observed = 0;
                bool preference_seen = true;
                DropTargetCallbacks callbacks;
                // Pulse's own drags publish COPY|MOVE, which must keep the
                // same-volume move: the expectations below are unchanged.
                const auto compute = [&](const std::vector<std::wstring>& paths, POINT,
                                         DWORD state, DWORD mask, DWORD preferred) {
                    observed = mask;
                    preference_seen = preference_seen &&
                        preferred == (DROPEFFECT_COPY | DROPEFFECT_MOVE);
                    return ComputeDropEffect(state, paths.front(),
                        cross_volume ? L"D:\\target" : L"C:\\target", mask, preferred);
                };
                callbacks.drag_over = [&](const auto& paths, POINT point, DWORD state, DWORD mask,
                                          DWORD preferred) {
                    ++over_calls; return compute(paths, point, state, mask, preferred);
                };
                callbacks.drop = [&](const auto& paths, POINT point, DWORD state, DWORD mask,
                                     DWORD preferred) {
                    ++drop_calls; return compute(paths, point, state, mask, preferred);
                };
                auto* target = new WindowDropTarget(nullptr, std::move(callbacks));
                DWORD expected = allowed;
                if (allowed == (DROPEFFECT_COPY | DROPEFFECT_MOVE)) {
                    expected = keys == MK_SHIFT ? DROPEFFECT_MOVE :
                        (keys != 0 || cross_volume ? DROPEFFECT_COPY : DROPEFFECT_MOVE);
                }
                DWORD effect = allowed;
                target->DragEnter(data, keys, POINTL{}, &effect);
                const bool entered = effect == expected;
                effect = allowed;
                target->DragOver(keys, POINTL{}, &effect);
                const bool hovered = effect == expected;
                effect = allowed;
                target->Drop(data, keys, POINTL{}, &effect);
                const bool callbacks_correct = allowed
                    ? observed == allowed && over_calls == 2 && drop_calls == 1 && preference_seen
                    : over_calls == 0 && drop_calls == 0;
                // A move is Pulse's own (optimized): reported as NONE, logical MOVE.
                const DWORD reported = expected == DROPEFFECT_MOVE ? DROPEFFECT_NONE : expected;
                Check(entered && hovered && effect == reported &&
                      data->PerformedEffect() == reported && data->LogicalEffect() == expected &&
                      callbacks_correct,
                      "source effect mask survives enter/over/drop and modifiers");
                Check(!SourceWouldDelete(effect, data->PerformedEffect()),
                      "a drop never asks the source to delete its originals");
                target->Release();
                data->Release();
            }
        }
    }
    {
        auto* data = FileDataObject::Create({L"C:\\fixture\\source.txt"});
        DWORD observed = 0;
        DropTargetCallbacks callbacks;
        callbacks.drop = [&](const auto&, POINT, DWORD, DWORD mask, DWORD) {
            observed = mask; return DROPEFFECT_MOVE;
        };
        auto* target = new WindowDropTarget(nullptr, std::move(callbacks));
        DWORD effect = DROPEFFECT_COPY;
        target->Drop(data, 0, POINTL{}, &effect);
        Check(observed == DROPEFFECT_COPY && effect == DROPEFFECT_NONE &&
              data->PerformedEffect() == DROPEFFECT_NONE,
              "forbidden callback effect is not reported to source");
        target->Release();
        data->Release();
    }
    {
        auto* data = FileDataObject::Create({L"C:\\fixture\\source.txt"});
        unsigned drop_calls = 0, leave_calls = 0;
        DropTargetCallbacks callbacks;
        callbacks.drop = [&](const auto&, POINT, DWORD, DWORD, DWORD) { ++drop_calls; return DROPEFFECT_COPY; };
        callbacks.drag_leave = [&] { ++leave_calls; };
        auto* target = new WindowDropTarget(nullptr, std::move(callbacks));
        DWORD effect = DROPEFFECT_COPY;
        target->Drop(nullptr, 0, POINTL{}, &effect);
        Check(effect == DROPEFFECT_NONE && drop_calls == 0 && leave_calls == 1,
              "invalid data cannot submit a drop and clears feedback");
        target->Release();
        data->Release();
    }
    // A source's exact preference reaches the callbacks and wins with no
    // modifier; COPY|MOVE and no preference keep the same-volume move, and
    // Ctrl/Shift still override.
    struct PreferenceCase { DWORD preferred; DWORD keys; DWORD expected; const char* label; };
    const PreferenceCase preference_cases[] = {
        { DROPEFFECT_COPY, 0, DROPEFFECT_COPY, "source asking for copy is copied on one volume" },
        { DROPEFFECT_MOVE, 0, DROPEFFECT_MOVE, "source asking for move is moved" },
        { DROPEFFECT_COPY | DROPEFFECT_MOVE, 0, DROPEFFECT_MOVE,
          "COPY|MOVE preference keeps the same-volume move" },
        { 0, 0, DROPEFFECT_MOVE, "no preference keeps the same-volume move" },
        { DROPEFFECT_COPY | DROPEFFECT_LINK, 0, DROPEFFECT_COPY, "COPY|LINK preference is a copy" },
        { DROPEFFECT_COPY, MK_SHIFT, DROPEFFECT_MOVE, "Shift overrides a copy preference" },
        { DROPEFFECT_MOVE, MK_CONTROL, DROPEFFECT_COPY, "Ctrl overrides a move preference" },
    };
    for (const auto& c : preference_cases) {
        auto* inner = FileDataObject::Create({ L"C:\\fixture\\source.txt" });
        auto* data = new PreferringDataObject(inner, c.preferred);
        inner->Release();
        DWORD over_preferred = 0xFFFF, drop_preferred = 0xFFFF;
        DropTargetCallbacks callbacks;
        callbacks.drag_over = [&](const auto& paths, POINT, DWORD state, DWORD mask, DWORD preferred) {
            over_preferred = preferred;
            return ComputeDropEffect(state, paths.front(), L"C:\\target", mask, preferred);
        };
        callbacks.drop = [&](const auto& paths, POINT, DWORD state, DWORD mask, DWORD preferred) {
            drop_preferred = preferred;
            return ComputeDropEffect(state, paths.front(), L"C:\\target", mask, preferred);
        };
        auto* target = new WindowDropTarget(nullptr, std::move(callbacks));
        DWORD effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->DragEnter(data, c.keys, POINTL{}, &effect);
        const bool shown = effect == c.expected;
        effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->Drop(data, c.keys, POINTL{}, &effect);
        const DWORD reported = c.expected == DROPEFFECT_MOVE ? DROPEFFECT_NONE : c.expected;
        Check(shown && effect == reported && over_preferred == c.preferred &&
              drop_preferred == c.preferred, c.label);
        target->Release();
        data->Release();
    }
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const auto root = std::filesystem::current_path() / L"bench_data" / L"drag_drop_test" /
        std::to_wstring(GetCurrentProcessId());
    std::filesystem::create_directories(root);
    const auto original = root / L"original.txt";
    const auto archived = root / L"$Rfixture";
    { std::ofstream out(original, std::ios::binary); out << "new file at original path"; }
    { std::ofstream out(archived, std::ios::binary); out << "old recycled version"; }
    const auto before_original = ReadBytes(original);
    const auto before_archived = ReadBytes(archived);
    Check(!before_original.empty() && !before_archived.empty(), "create isolated recycle identity fixtures");
    const DWORD rejected = DoFileDragDrop({original.wstring()}, DROPEFFECT_COPY | DROPEFFECT_MOVE,
                                         {}, L"pulse:recycle", false);
    Check(rejected == DROPEFFECT_NONE && native_calls == 0 && native_paths.empty(),
          "recycle row cannot expose recreated original to a native drag");
    Check(ReadBytes(original) == before_original && ReadBytes(archived) == before_archived,
          "rejected recycle drag preserves both versions");
    const DWORD ordinary = DoFileDragDrop({original.wstring()}, DROPEFFECT_COPY, {}, root.wstring(), false);
    Check(ordinary == DROPEFFECT_COPY && native_calls == 1 &&
          native_paths == std::vector<std::wstring>{original.wstring()},
          "ordinary drag still reaches native boundary with selected path");
    Check(!DragVisualActive() && !SetDragVisualFeedback(L"External drag"),
          "foreign drag without a visual retains the renderer feedback fallback");
    SetDragVisualFactory(&CreateRecordingVisual);
    g_audit_visual = true;
    for (bool cancel : {false, true}) {
        g_cancel_visual = cancel;
        const DWORD result = DoFileDragDrop({original.wstring()}, DROPEFFECT_COPY, {}, root.wstring(), cancel);
        Check(g_visual_dark == cancel, "drag visual receives explicit light and dark source themes");
        Check(result == static_cast<DWORD>(cancel ? DROPEFFECT_NONE : DROPEFFECT_COPY),
              "visual feedback preserves native completion and cancellation results");
        Check(!DragVisualActive() && !SetDragVisualFeedback(L"Late feedback") &&
              g_visual_records.back().finished && g_visual_records.back().cancelled == cancel &&
              g_visual_records.back().feedback.size() == 2,
              "ended native drag rejects late feedback and finishes its visual exactly once");
    }
    g_audit_visual = false;
    g_cancel_visual = false;
    SetDragVisualFactory(nullptr);
    Check(g_visual_records.size() == 2,
          "consecutive native drags create independent visual lifetimes");
    {
        // Shift+drag onto a Pulse pane that queues the move (a share is slow,
        // so the copy has not even started when Drop returns).
        DropTargetCallbacks callbacks;
        unsigned queued = 0;
        callbacks.drop = [&](const auto& paths, POINT, DWORD state, DWORD mask, DWORD preferred) {
            ++queued;
            return ComputeDropEffect(state, paths.front(), L"\\\\server\\share", mask, preferred);
        };
        auto* target = new WindowDropTarget(nullptr, std::move(callbacks));
        g_route_target = target;
        g_route_keys = MK_SHIFT;
        const DWORD moved = DoFileDragDrop({original.wstring()}, DROPEFFECT_COPY | DROPEFFECT_MOVE,
                                           {}, root.wstring(), false);
        g_route_target = nullptr;
        target->Release();
        Check(queued == 1 && moved == DROPEFFECT_MOVE,
              "Pulse source still learns that a queued Shift+drop moved its items");
        Check(ReadBytes(original) == before_original,
              "queued move to a share leaves the original for the move to read");

        auto* data = FileDataObject::Create({L"C:\\fixture\\source.txt"});
        DropTargetCallbacks explorer_cb;
        explorer_cb.drop = [](const auto&, POINT, DWORD, DWORD, DWORD) { return DROPEFFECT_MOVE; };
        auto* explorer_target = new WindowDropTarget(nullptr, std::move(explorer_cb));
        DWORD effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        explorer_target->Drop(data, MK_SHIFT, POINTL{}, &effect);
        Check(effect == DROPEFFECT_NONE && data->PerformedEffect() == DROPEFFECT_NONE &&
              data->LogicalEffect() == DROPEFFECT_MOVE &&
              !SourceWouldDelete(effect, data->PerformedEffect()),
              "Explorer dragging into Pulse is told about an optimized move, so it keeps the originals");
        explorer_target->Release();
        // Filesystem drags use FileDataObject directly without calling SHParseDisplayName
        // on the UI thread, and publish allowed_effects as Preferred DropEffect.
        {
            const std::wstring unprobed = (root / L"does-not-exist-on-disk.bin").wstring();
            DWORD seen_preferred = 0;
            DropTargetCallbacks pref_cb;
            pref_cb.drop = [&](const auto& paths, POINT, DWORD, DWORD, DWORD preferred) {
                seen_preferred = preferred;
                return paths.size() == 1 && paths.front() == unprobed ? DROPEFFECT_COPY : DROPEFFECT_NONE;
            };
            auto* pref_target = new WindowDropTarget(nullptr, std::move(pref_cb));
            g_route_target = pref_target;
            g_route_keys = 0;
            const DWORD copy_only = DoFileDragDrop({unprobed}, DROPEFFECT_COPY, {}, root.wstring(), false);
            g_route_target = nullptr;
            pref_target->Release();
            Check(copy_only == DROPEFFECT_COPY && seen_preferred == DROPEFFECT_COPY,
                  "filesystem drag uses FileDataObject directly without probing disk and preserves preferred effect");
        }
        data->Release();
    }
    Check(DropIntoOwnFolder({L"E:\\work\\.minecraft"}, L"E:\\work\\.minecraft") &&
          DropIntoOwnFolder({L"E:\\work\\.minecraft"}, L"e:\\WORK\\.minecraft\\") &&
          DropIntoOwnFolder({L"E:\\work\\a.txt", L"E:\\work\\.minecraft"}, L"E:\\work\\.minecraft\\mods") &&
          DropIntoOwnFolder({L"\\\\?\\E:\\work\\pack"}, L"E:/work/pack/sub"),
          "a folder dropped onto itself or into its own subtree is not a target");
    Check(!DropIntoOwnFolder({L"E:\\work\\.minecraft"}, L"E:\\work") &&
          !DropIntoOwnFolder({L"E:\\work\\pack"}, L"E:\\work\\pack2") &&
          !DropIntoOwnFolder({L"E:\\work\\pack"}, L"E:\\work\\other\\pack") &&
          !DropIntoOwnFolder({}, L"E:\\work"),
          "parents, siblings with a shared prefix and other folders remain targets");
    Check(IsDropLaunchProgram(L"C:\\Tools\\App.EXE") && IsDropLaunchProgram(L"D:\\run.bat") &&
          IsDropLaunchProgram(L"D:\\run.cmd") && IsDropLaunchProgram(L"\\\\?\\C:\\old.com") &&
          !IsDropLaunchProgram(L"D:\\notes.txt") && !IsDropLaunchProgram(L"D:\\tool.exe\\readme") &&
          !IsDropLaunchProgram(L"D:\\App.lnk") && !IsDropLaunchProgram(L"D:\\noext"),
          "programs that open dropped items are recognized by extension only");
    Check(DropLaunchArguments({L"\\\\?\\C:\\a.txt", L"D:\\my files\\b c.txt", L"\\\\?\\UNC\\srv\\share\\d.txt",
                               L"E:\\with space\\"}) ==
              L"C:\\a.txt \"D:\\my files\\b c.txt\" \\\\srv\\share\\d.txt \"E:\\with space\\\\\"",
          "dropped items become one argument each, quoted only when they contain blanks");
    RunBandizipFastDropTests();
    RunSevenZipTargetDropTests(root);
    RunVirtualDropReaderTests();
    DeleteFileW(original.c_str());
    DeleteFileW(archived.c_str());
    RemoveDirectoryW(root.c_str());
    if (SUCCEEDED(initialized)) CoUninitialize();
    printf("Drag/drop: %d passed, %d failed\n", passed, failures);
    return failures ? 1 : 0;
}
