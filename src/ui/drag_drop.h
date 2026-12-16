// drag_drop.h — OLE drag & drop for the file list.
//
// Drag-out: a Shell IDataObject (CF_HDROP + CFSTR_SHELLIDLIST + FileNameW)
// with FileDataObject as fallback, plus ListDropSource, so drags land in
// Explorer, AutoCAD, and other OLE targets.
// Drop-in: WindowDropTarget registered on the main window; all hit
// decisions (folder row / breadcrumb segment / sidebar item / tray) are
// delegated to the app through DropTargetCallbacks.
//
// The effect helpers are pure functions so the console self-test can cover
// the Explorer-compatible modifier semantics (same volume => move,
// cross volume => copy, Ctrl => copy, Shift => move) without a GUI.
#pragma once
#include "bandizip_fast_drop.h"
#include "seven_zip_target_drop.h"
#include "../common/virtual_drop_item.h"
#include <windows.h>
#include <objidl.h>
#include <shlobj.h>
#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace pulse::ui {

// ---------------------------------------------------------------------------
// Pure helpers (unit-testable, no OLE).
// ---------------------------------------------------------------------------

// "C:\" for drive paths, "\\server\share" for UNC, "" when undetermined.
std::wstring VolumeRoot(const std::wstring& path);

// Explorer modifier semantics. allowed is the DoDragDrop dwOKEffects mask and
// preferred_effect the source's Preferred DropEffect (0 when it sets none).
// Modifiers win. With no modifier, a source that asks for exactly COPY or
// exactly MOVE gets it; COPY|MOVE ("either is fine", which Pulse's own drags
// publish) keeps the same-volume default.
DWORD ComputeDropEffect(DWORD key_state, const std::wstring& source_sample,
                        const std::wstring& dest_dir, DWORD allowed,
                        DWORD preferred_effect = 0);

// First source that is a real directory (not a file or broken path).
// Used when dropping onto a pane header to navigate instead of copy/move.
std::wstring FirstDroppableFolder(const std::vector<std::wstring>& sources);

// True when path looks like a .lnk, so a header drop can try to open the target.
bool LooksLikeFolderShortcut(const std::wstring& path);

// True when dest_dir is one of the sources or lies inside one, e.g. a folder
// dropped back onto its own row. Path text only: safe during DragOver.
bool DropIntoOwnFolder(const std::vector<std::wstring>& sources, const std::wstring& dest_dir);

// Programs that take dropped items as arguments, as Explorer's drop handlers
// for .exe, .com, .bat and .cmd do. Extension only: safe during DragOver.
bool IsDropLaunchProgram(const std::wstring& path);

// Command line for items handed to such a program: one argument per item,
// without the \\?\ prefix, quoted only when it contains blanks (as Explorer).
std::wstring DropLaunchArguments(const std::vector<std::wstring>& sources);

// ---------------------------------------------------------------------------
// IDataObject inspection (drop-in side).
// ---------------------------------------------------------------------------
bool ExtractHDropPaths(IDataObject* obj, std::vector<std::wstring>& out);
// provider_lease must be empty. Release it only after staging the returned paths.
bool ExtractHDropPaths(IDataObject* obj, std::vector<std::wstring>& out, STGMEDIUM& provider_lease);
// Items with no filesystem path (a phone's files): their "::{CLSID}\..."
// parsing names, only when every item is one. False for anything else.
bool ExtractShellItemIds(IDataObject* obj, std::vector<std::wstring>& out);
// A "::{CLSID}\..." parsing name: a shell item with no filesystem path.
bool IsShellItemId(const std::wstring& path);
DWORD PreferredDropEffect(IDataObject* obj); // 0 when absent
// Pure QueryGetData probe (strict == S_OK, never calls GetData) for
// CFSTR_FILEDESCRIPTORW or CFSTR_FILEDESCRIPTORA.
bool HasVirtualFileDropFormat(IDataObject* obj);
// Reads CFSTR_FILEDESCRIPTORW (falling back to CFSTR_FILEDESCRIPTORA),
// validates relative paths/tree invariants/browser-bookmark guard, and probes
// CFSTR_FILECONTENTS on up to 8 non-directory items.
// Compares the complete selection with the roots of an already validated descriptor tree.
bool VirtualDropMatchesPaths(const std::vector<std::wstring>& paths, const std::vector<VirtualDropItem>& items);
bool ReadVirtualFileDrop(IDataObject* obj, std::vector<VirtualDropItem>& items);

// ---------------------------------------------------------------------------
// Drag-out objects.
// ---------------------------------------------------------------------------
class FileDataObject final : public IDataObject {
public:
    // ref-counted; initial ref = 1. paths must be plain (no \\?\ prefix).
    static FileDataObject* Create(const std::vector<std::wstring>& paths,
                                  DWORD preferred_effect = DROPEFFECT_COPY | DROPEFFECT_MOVE);

    DWORD PerformedEffect() const { return performed_effect_; }
    // CFSTR_LOGICALPERFORMEDDROPEFFECT: what happened from the user's view,
    // e.g. MOVE after an optimized move that reports NONE as performed.
    DWORD LogicalEffect() const { return logical_effect_; }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** out) override;
    IFACEMETHODIMP_(ULONG) AddRef() override;
    IFACEMETHODIMP_(ULONG) Release() override;
    IFACEMETHODIMP GetData(FORMATETC* fmt, STGMEDIUM* out) override;
    IFACEMETHODIMP GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    IFACEMETHODIMP QueryGetData(FORMATETC* fmt) override;
    IFACEMETHODIMP GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (out) out->ptd = nullptr;
        return E_NOTIMPL;
    }
    IFACEMETHODIMP SetData(FORMATETC* fmt, STGMEDIUM* medium, BOOL release) override;
    IFACEMETHODIMP EnumFormatEtc(DWORD dir, IEnumFORMATETC** out) override;
    IFACEMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    IFACEMETHODIMP DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    IFACEMETHODIMP EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    explicit FileDataObject(const std::vector<std::wstring>& paths, DWORD preferred_effect);

    HGLOBAL RenderHDrop() const;
    HGLOBAL RenderDword(DWORD v) const;
    HGLOBAL RenderFileNameW() const;
    HGLOBAL RenderFileNameA() const;
    HGLOBAL RenderShellIdList() const;
    bool IsSupportedFormat(const FORMATETC* fmt) const;

    LONG ref_ = 1;
    std::vector<std::wstring> paths_;
    DWORD preferred_effect_ = DROPEFFECT_COPY | DROPEFFECT_MOVE;
    DWORD performed_effect_ = 0;
    DWORD logical_effect_ = 0;
};

// Optional visual that follows the pointer during a file drag (the card stack
// in drag_stack.cpp). Pulse.exe registers a factory at start-up; builds that
// compile drag_drop.cpp alone (the console drag test) run without one.
class DragVisual {
public:
    virtual ~DragVisual() = default;
    // Called from the modal loop on every input change, pointer moves included.
    virtual void Track() = 0;
    // The effect the current target answered (DROPEFFECT_*).
    virtual void Effect(DWORD effect) = 0;
    virtual void Feedback(const std::wstring& text) { (void)text; }
    // The drag ended. The visual animates out and frees itself; the caller
    // must not touch it afterwards.
    virtual void Finish(DWORD effect, bool cancelled) = 0;
};
using DragVisualFactory = DragVisual* (*)(const std::vector<std::wstring>& paths, bool dark);
void SetDragVisualFactory(DragVisualFactory factory);
// Liquid glass: the card stack and its capsules draw as glass. The app sets it
// whenever it applies its window effect; a visual reads it when it starts.
inline std::atomic<bool>& DragVisualGlassFlag() noexcept {
    static std::atomic<bool> glass{false};
    return glass;
}
inline void SetDragVisualGlass(bool glass) noexcept { DragVisualGlassFlag().store(glass, std::memory_order_relaxed); }
inline bool DragVisualGlass() noexcept { return DragVisualGlassFlag().load(std::memory_order_relaxed); }
// Returns false for foreign drags or when the optional visual is unavailable.
bool SetDragVisualFeedback(const std::wstring& text);
bool DragVisualActive();

// Landing in the real slots (pulse_motion_v2, rolando-sound-cards): a drop
// into a folder that a Pulse list shows asks the card stack to wait at the
// drop point instead of gulping; once the new rows are on screen their
// rects (screen px: icon left, row top/right/bottom) land the cards there.
// Without an answer the stack gulps on its own after a short wait.
void ExpectDragLanding();                 // the drop target, before Drop returns
bool TakeDragLandingExpectation();        // the visual, in Finish
void SetDragLandingWindow(HWND hwnd);     // the visual waiting (nullptr: none)
bool DragLandingAwaiting();
bool LandDragStack(const std::vector<RECT>& screen_rects);  // posts to the visual
std::vector<RECT> TakeDragLandingRects(); // the visual, on that message
inline constexpr UINT kDragLandMessage = WM_APP + 0x4C;

class ListDropSource final : public IDropSource {
public:
    // When set and returning true, Esc is consumed by the drop target
    // (spring-loaded "go back") instead of cancelling the drag.
    void SetEscHook(std::function<bool()> hook) { esc_hook_ = std::move(hook); }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** out) override;
    IFACEMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    IFACEMETHODIMP_(ULONG) Release() override;
    IFACEMETHODIMP QueryContinueDrag(BOOL escape_pressed, DWORD key_state) override;
    IFACEMETHODIMP GiveFeedback(DWORD effect) override {
        if (visual_) visual_->Effect(effect);
        return DRAGDROP_S_USEDEFAULTCURSORS;
    }

    void SetVisual(DragVisual* visual) { visual_ = visual; }
    bool Cancelled() const { return cancelled_; }

private:
    LONG ref_ = 1;
    std::function<bool()> esc_hook_;
    DragVisual* visual_ = nullptr; // not owned
    bool cancelled_ = false;
};

// Runs the modal DoDragDrop loop. Returns the performed DROPEFFECT_*.
// dark is the source window theme; file artwork must never determine card colours.
DWORD DoFileDragDrop(const std::vector<std::wstring>& paths, DWORD allowed_effects,
                     std::function<bool()> esc_consumed,
                     const std::wstring& source_view, bool dark);

// ---------------------------------------------------------------------------
// Drop-in target.
// ---------------------------------------------------------------------------
struct DropTargetCallbacks {
    // pt in client coordinates; sources already extracted from CF_HDROP, or
    // shell item ids (ExtractShellItemIds) when the drag has no CF_HDROP.
    // Return the DROPEFFECT_* to show (badge + cursor follow it). allowed is
    // the source's effect mask, preferred its Preferred DropEffect (0 when
    // absent), so the badge matches what the drop will actually do.
    std::function<DWORD(const std::vector<std::wstring>& sources, POINT pt,
                        DWORD key_state, DWORD allowed, DWORD preferred)> drag_over;
    // Timer-driven scrolling; true asks the target to refresh its row hit test.
    std::function<bool(POINT)> drag_scroll;
    std::function<void()> drag_leave;
    // Same arguments as drag_over. Returns one allowed performed effect, or NONE.
    std::function<DWORD(const std::vector<std::wstring>& sources, POINT pt,
                        DWORD key_state, DWORD allowed, DWORD preferred)> drop;
    // Virtual files & directories (zipfldr, Outlook, etc.) carry validated
    // relative paths and descriptors; the source stays an OLE IDataObject.
    std::function<DWORD(const std::vector<std::wstring>& names, POINT pt,
                        DWORD key_state, DWORD allowed)> virtual_drag_over;
    std::function<DWORD(const std::vector<std::wstring>& names, std::vector<VirtualDropItem> items,
                        IDataObject* data, POINT pt, DWORD key_state, DWORD allowed)> virtual_drop;
    // Bandizip Fast Drag & Drop (0-file CF_HDROP + shared memory): no source
    // paths exist yet; callbacks resolve a physical destination folder (empty =>
    // reject), and WindowDropTarget publishes it to Bandizip's mapping on Drop.
    std::function<DWORD(POINT pt, DWORD key_state, DWORD allowed)> bandizip_fast_drag_over;
    std::function<std::wstring(POINT pt, DWORD key_state, DWORD allowed)> bandizip_fast_drop;
    BandizipFastDropNames bandizip_names;
    // Optional physical target-folder resolver for 7-Zip / NanaZip direct
    // SetTargetFolder extraction (no 259-char limit; empty => fall back to
    // standard CF_HDROP handling for non-physical targets like shelf/VFS/pins).
    std::function<std::wstring(POINT pt, DWORD key_state, DWORD allowed)> resolve_direct_drop_folder;
    SevenZipTargetFormatNames seven_zip_formats;
};

class WindowDropTarget final : public IDropTarget {
public:
    WindowDropTarget(HWND hwnd, DropTargetCallbacks cb);
    ~WindowDropTarget();
    static constexpr UINT_PTR kScrollTimer = 0xD512;
    void TickScroll();

    IFACEMETHODIMP QueryInterface(REFIID riid, void** out) override;
    IFACEMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    IFACEMETHODIMP_(ULONG) Release() override;
    IFACEMETHODIMP DragEnter(IDataObject* obj, DWORD key_state, POINTL pt, DWORD* effect) override;
    IFACEMETHODIMP DragOver(DWORD key_state, POINTL pt, DWORD* effect) override;
    IFACEMETHODIMP DragLeave() override;
    IFACEMETHODIMP Drop(IDataObject* obj, DWORD key_state, POINTL pt, DWORD* effect) override;

private:
    POINT ClientPoint(POINTL pt) const;
    DWORD RouteDragOver(POINT pt, DWORD key_state, DWORD allowed);
    void StopScroll();
    void StartWheelHook();
    void StopWheelHook();
    static LRESULT CALLBACK WheelHook(int code, WPARAM remove, LPARAM message);
    HHOOK wheel_hook_ = nullptr;
    bool wheel_forwarding_ = false;
    ULONGLONG wheel_refresh_until_ = 0;
    DWORD allowed_ = 0;
    DWORD keys_ = 0;
    bool scrolling_ = false;
    bool virtual_files_ = false;
    bool repository_urls_ = false;
    bool bandizip_fast_drop_ = false;
    STGMEDIUM hover_hdrop_{}; // Pins transient provider-owned paths between DragEnter and Drop.
    SevenZipDirectDropSession seven_zip_direct_;

    LONG ref_ = 1;
    HWND hwnd_ = nullptr;
    DropTargetCallbacks cb_;
    std::vector<std::wstring> sources_; // cached from DragEnter
    DWORD preferred_ = 0;               // source's Preferred DropEffect, from DragEnter
};

} // namespace pulse::ui
