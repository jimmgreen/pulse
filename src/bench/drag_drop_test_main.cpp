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

class BandizipFastDataObject final : public IDataObject {
public:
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
    IFACEMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG left = InterlockedDecrement(&ref_);
        if (!left) delete this;
        return left;
    }
    IFACEMETHODIMP QueryGetData(FORMATETC* format) override {
        return format && format->cfFormat == CF_HDROP && format->lindex == -1 &&
            (format->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_FORMATETC;
    }
    IFACEMETHODIMP GetData(FORMATETC* format, STGMEDIUM* out) override {
        if (!out) return E_POINTER;
        *out = {};
        if (FAILED(QueryGetData(format))) return DV_E_FORMATETC;
        constexpr SIZE_T bytes = sizeof(DROPFILES) + sizeof(wchar_t);
        HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
        if (!memory) return E_OUTOFMEMORY;
        auto* files = static_cast<DROPFILES*>(GlobalLock(memory));
        if (!files) { GlobalFree(memory); return E_OUTOFMEMORY; }
        files->pFiles = sizeof(DROPFILES);
        files->fWide = TRUE;
        GlobalUnlock(memory);
        out->tymed = TYMED_HGLOBAL;
        out->hGlobal = memory;
        return S_OK;
    }
    IFACEMETHODIMP GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (out) out->ptd = nullptr;
        return E_NOTIMPL;
    }
    IFACEMETHODIMP SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    IFACEMETHODIMP EnumFormatEtc(DWORD direction, IEnumFORMATETC** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (direction != DATADIR_GET) return E_NOTIMPL;
        FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        return SHCreateStdEnumFmtEtc(1, &format, out);
    }
    IFACEMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    IFACEMETHODIMP DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    LONG ref_ = 1;
};

class EmptyHdropVirtualDataObject final : public IDataObject {
public:
    EmptyHdropVirtualDataObject() {
        descriptor_ = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
        contents_ = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_FILECONTENTS));
    }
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
    IFACEMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG left = InterlockedDecrement(&ref_);
        if (!left) delete this;
        return left;
    }
    IFACEMETHODIMP QueryGetData(FORMATETC* format) override {
        if (!format || format->dwAspect != DVASPECT_CONTENT || format->ptd) return DV_E_FORMATETC;
        if (format->cfFormat == CF_HDROP) return format->lindex == -1 && (format->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED;
        if (format->cfFormat == descriptor_) return format->lindex == -1 && (format->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED;
        if (format->cfFormat == contents_) return format->lindex == 0 && (format->tymed & (TYMED_ISTREAM | TYMED_HGLOBAL)) ? S_OK : DV_E_FORMATETC;
        return DV_E_FORMATETC;
    }
    IFACEMETHODIMP GetData(FORMATETC* format, STGMEDIUM* out) override {
        if (!out) return E_POINTER;
        *out = {};
        if (FAILED(QueryGetData(format))) return DV_E_FORMATETC;
        if (format->cfFormat == CF_HDROP) {
            constexpr SIZE_T bytes = sizeof(DROPFILES) + sizeof(wchar_t);
            HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
            if (!memory) return E_OUTOFMEMORY;
            auto* files = static_cast<DROPFILES*>(GlobalLock(memory));
            if (!files) { GlobalFree(memory); return E_OUTOFMEMORY; }
            files->pFiles = sizeof(DROPFILES);
            files->fWide = TRUE;
            GlobalUnlock(memory);
            out->tymed = TYMED_HGLOBAL;
            out->hGlobal = memory;
            return S_OK;
        }
        if (format->cfFormat == descriptor_) {
            const size_t bytes = offsetof(FILEGROUPDESCRIPTORW, fgd) + sizeof(FILEDESCRIPTORW);
            HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
            if (!memory) return E_OUTOFMEMORY;
            auto* group = static_cast<FILEGROUPDESCRIPTORW*>(GlobalLock(memory));
            if (!group) { GlobalFree(memory); return E_OUTOFMEMORY; }
            group->cItems = 1;
            group->fgd[0].dwFlags = FD_ATTRIBUTES | static_cast<DWORD>(FD_UNICODE) |
                static_cast<DWORD>(FD_FILESIZE);
            group->fgd[0].dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
            group->fgd[0].nFileSizeLow = 1;
            wcscpy_s(group->fgd[0].cFileName, L"virtual.txt");
            GlobalUnlock(memory);
            out->tymed = TYMED_HGLOBAL;
            out->hGlobal = memory;
            return S_OK;
        }
        return E_NOTIMPL;
    }
    IFACEMETHODIMP GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (out) out->ptd = nullptr;
        return E_NOTIMPL;
    }
    IFACEMETHODIMP SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    IFACEMETHODIMP EnumFormatEtc(DWORD, IEnumFORMATETC** out) override {
        if (out) *out = nullptr;
        return E_NOTIMPL;
    }
    IFACEMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    IFACEMETHODIMP DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    LONG ref_ = 1;
    CLIPFORMAT descriptor_ = 0;
    CLIPFORMAT contents_ = 0;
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

int wmain(int argc, wchar_t** argv) {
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
    {
        BandizipFastDataObject data;
        unsigned over = 0, dropped = 0;
        DropTargetCallbacks callbacks;
        callbacks.fast_drop_drag_over = [&](POINT, DWORD, DWORD) {
            ++over;
            return DROPEFFECT_COPY;
        };
        callbacks.fast_drop = [&](IDataObject*, POINT, DWORD, DWORD) {
            ++dropped;
            return DROPEFFECT_COPY;
        };
        auto* target = new WindowDropTarget(nullptr, std::move(callbacks));
        DWORD effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->DragEnter(&data, MK_LBUTTON, POINTL{}, &effect);
        Check(effect == DROPEFFECT_COPY && over == 1,
              "empty Bandizip HDROP is recognized as a fast drop");
        effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->Drop(&data, 0, POINTL{}, &effect);
        Check(effect == DROPEFFECT_COPY && dropped == 1,
              "empty Bandizip HDROP reaches the fast drop callback");
        target->Release();
    }    {
        EmptyHdropVirtualDataObject data;
        unsigned fast_over = 0, fast_dropped = 0;
        unsigned virtual_over = 0, virtual_dropped = 0;
        DropTargetCallbacks callbacks;
        callbacks.fast_drop_drag_over = [&](POINT, DWORD, DWORD) {
            ++fast_over;
            return DROPEFFECT_COPY;
        };
        callbacks.fast_drop = [&](IDataObject*, POINT, DWORD, DWORD) {
            ++fast_dropped;
            return DROPEFFECT_COPY;
        };
        callbacks.virtual_drag_over = [&](const auto&, POINT, DWORD, DWORD) {
            ++virtual_over;
            return DROPEFFECT_COPY;
        };
        callbacks.virtual_drop = [&](const auto&, std::vector<FILEDESCRIPTORW>, IDataObject*, POINT, DWORD, DWORD) {
            ++virtual_dropped;
            return DROPEFFECT_COPY;
        };
        auto* target = new WindowDropTarget(nullptr, std::move(callbacks));
        DWORD effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->DragEnter(&data, MK_LBUTTON, POINTL{}, &effect);
        Check(effect == DROPEFFECT_COPY && virtual_over == 1 && fast_over == 0,
              "virtual files take priority over an empty HDROP");
        effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
        target->Drop(&data, 0, POINTL{}, &effect);
        Check(effect == DROPEFFECT_COPY && virtual_dropped == 1 && fast_dropped == 0,
              "mixed virtual/empty-HDROP data reaches the virtual drop path");
        target->Release();
    }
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
    DeleteFileW(original.c_str());
    DeleteFileW(archived.c_str());
    RemoveDirectoryW(root.c_str());
    if (SUCCEEDED(initialized)) CoUninitialize();
    printf("Drag/drop: %d passed, %d failed\n", passed, failures);
    return failures ? 1 : 0;
}
