#include "../ui/native_preview_view.h"
#include "../ui/native_viewport_view.h"
#include <atomic>

// The in-process picker runs inside third-party processes and never hosts the
// extension runtime. Quick Look falls back to its built-in preview paths.
namespace pulse::ui {
namespace {
std::atomic<uint64_t> next_surface{1};
const std::wstring kEmptyViewportText;
}
NativePreviewView::NativePreviewView() : surface_(next_surface.fetch_add(1)) {}
NativePreviewView::~NativePreviewView() = default;
void NativePreviewView::Reset() {
    owner_ = nullptr;
    result_.reset(); bitmap_.reset(); device_ = nullptr;
}
bool NativePreviewView::Available(HWND, const std::wstring&) { Reset(); return false; }
bool NativePreviewView::CaptureModel(const wchar_t*) { return false; }
std::optional<PreviewDrawResult> NativePreviewView::Draw(HWND, HWND, ID2D1DeviceContext*,
    const D2D1_RECT_F&, const std::wstring&, uint64_t, uint64_t, uint32_t,
    std::shared_ptr<const std::wstring>&, bool&, preview::Integrity&, uint32_t&, uint32_t&,
    bool, D2D1_COLOR_F, float) {
    return std::nullopt;
}

struct NativeViewportView::State {};
NativeViewportView::NativeViewportView() = default;
NativeViewportView::~NativeViewportView() = default;
bool NativeViewportView::Available(HWND, const std::wstring&) { return false; }
bool NativeViewportView::CanReuseFor(HWND, const std::wstring&) const noexcept { return false; }
bool NativeViewportView::Sync(HWND, HWND, Compositor&, const D2D1_RECT_F&, const std::wstring&,
    uint64_t, uint64_t, uint64_t, float, bool, bool, bool) { return false; }
void NativeViewportView::SetVisible(Compositor&, bool) {}
void NativeViewportView::Reset(Compositor*) {}
bool NativeViewportView::IsActive() const noexcept { return false; }
bool NativeViewportView::SurfaceReady() const noexcept { return false; }
bool NativeViewportView::IsFailed() const noexcept { return true; }
bool NativeViewportView::IsCaptured() const noexcept { return false; }
uint32_t NativeViewportView::StatusState() const noexcept { return 0u; }
const std::wstring& NativeViewportView::StatusMessage() const noexcept { return kEmptyViewportText; }
const std::wstring& NativeViewportView::FooterStatus() const noexcept { return kEmptyViewportText; }
const std::wstring& NativeViewportView::FooterHint() const noexcept { return kEmptyViewportText; }
HCURSOR NativeViewportView::Cursor() const noexcept { return LoadCursorW(nullptr, IDC_ARROW); }
bool NativeViewportView::HandlePointer(HWND, const D2D1_RECT_F&, UINT, WPARAM, LPARAM, bool& suppress) {
    suppress = false; return false;
}
bool NativeViewportView::HandleKey(UINT, WPARAM, LPARAM) { return false; }
void NativeViewportView::CancelPointer(HWND) {}
}
