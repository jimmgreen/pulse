#include "native_preview_view.h"
#include "extension_panel.h"
#include "../app/extensions/native/previews_adapter.h"
#include "../app/extensions/native/session.h"
#include "../app/extensions/runtime.h"
#include "../app/app_runtime.h"
#include <algorithm>
#include <atomic>

namespace pulse::ui {
namespace {
std::atomic<uint64_t> next_surface{1};
void EnsurePreviewPackagesStarted(AppState& state, const std::wstring& path) {
    extensions::native::PrepareCommandPackages(state);
    const auto dot = path.find_last_of(L'.');
    const auto slash = path.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) return;
    std::string ext;
    ext.reserve(path.size() - dot);
    for (size_t i = dot; i < path.size(); ++i) {
        const wchar_t wc = path[i];
        if (wc <= 0 || wc > 0x7f) return;
        char c = static_cast<char>(wc);
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        ext.push_back(c);
    }
    // Providers register in OnStart: activate, loading alone registers nothing.
    extensions::native::ActivatePreviewPackages(state, ext);
}
}
NativePreviewView::NativePreviewView() : surface_(next_surface.fetch_add(1)) {}
NativePreviewView::~NativePreviewView() { Reset(); }
void NativePreviewView::Reset() {
    if (owner_) {
        extensions::native::PreviewsAdapter::DetachSurface(owner_, surface_);
        extensions::native::PreviewsAdapter::Cancel(owner_, surface_);
    }
    owner_ = nullptr;
    if (model_) model_->Close();
    result_.reset();
    source_bytes_ = 0;
    bitmap_.reset();
    device_ = nullptr;
    bitmap_path_.clear();
}
bool NativePreviewView::Available(HWND owner, const std::wstring& path) {
    if (auto* state = GetAppState(owner)) EnsurePreviewPackagesStarted(*state, path);
    const bool available = extensions::native::PreviewsAdapter::Available(owner, path);
    if (!available) Reset();
    return available;
}
bool NativePreviewView::CaptureModel(const wchar_t* path) { return model_ && model_->SaveCurrentFrame(path); }
std::optional<PreviewDrawResult> NativePreviewView::Draw(HWND owner, HWND notify,
    ID2D1DeviceContext* dc, const D2D1_RECT_F& bounds, const std::wstring& path,
    uint64_t modified, uint64_t size, uint32_t pixels,
    std::shared_ptr<const std::wstring>& text, bool& truncated,
    preview::Integrity& integrity, uint32_t& width, uint32_t& height,
    bool dark, D2D1_COLOR_F accent, float scale) {
    using namespace extensions::native;
    if (owner_ && owner_ != owner) Reset();
    owner_ = owner;
    const auto response = PreviewsAdapter::Request(owner, path, modified, size, pixels, surface_, notify);
    if (response.status == PreviewStatus::Unavailable) { Reset(); return std::nullopt; }
    text.reset(); truncated = false; width = height = 0;
    integrity = {}; integrity.state = preview::IntegrityState::Loading;
    auto draw_bitmap = [&] {
        const auto px = bitmap_->GetPixelSize();
        width = px.width; height = px.height;
        const float fit = (std::min)((bounds.right - bounds.left) / width, (bounds.bottom - bounds.top) / height);
        const float x = (bounds.left + bounds.right - width * fit) * .5f;
        const float y = (bounds.top + bounds.bottom - height * fit) * .5f;
        const auto fitted = D2D1::RectF(x, y, x + width * fit, y + height * fit);
        dc->DrawBitmap(bitmap_.get(), fitted, 1.f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        return PreviewDrawResult::Bitmap;
    };
    if (response.status == PreviewStatus::Pending) {
        // A same-file refinement can reuse the last GPU bitmap, never another
        // selection, file version, or device. Request() already queued the new size.
        if (dc && bitmap_.get() && device_ == dc && bitmap_path_ == path &&
            bitmap_modified_ == modified && bitmap_file_size_ == size)
            return draw_bitmap();
        PreviewsAdapter::DetachSurface(owner, surface_);
        if (model_) model_->Close();
        result_.reset(); source_bytes_ = 0; bitmap_.reset(); return PreviewDrawResult::Pending;
    }
    if (response.status != PreviewStatus::Ready || !response.result) {
        PreviewsAdapter::DetachSurface(owner, surface_);
        if (model_) model_->Close();
        result_.reset(); source_bytes_ = 0; bitmap_.reset(); integrity.state = preview::IntegrityState::Failed;
        return PreviewDrawResult::Failed;
    }
    const auto& result = *response.result;
    truncated = result.incomplete;
    integrity.state = result.incomplete ? preview::IntegrityState::Partial : preview::IntegrityState::Complete;
    if (result.kind == PULSE_PREVIEW_UI_MODEL) {
        const RECT rect{static_cast<LONG>(bounds.left), static_cast<LONG>(bounds.top),
            static_cast<LONG>(bounds.right), static_cast<LONG>(bounds.bottom)};
        if (!model_) model_ = std::make_shared<ExtensionPanel>();
        if (result_ != response.result || !model_->IsOpen()) {
            PreviewsAdapter::DetachSurface(owner, surface_);
            model_->Close();
            ExtensionPanelSpec spec;
            spec.tree = *result.model;
            spec.content_only = true;
            const uint64_t surface_id = surface_;
            spec.tree_callbacks.command_enabled = [owner, surface_id](const std::string& command) {
                return PreviewsAdapter::CommandEnabled(owner, surface_id, command);
            };
            spec.tree_callbacks.on_command = [owner, surface_id](const std::string& command) {
                PreviewsAdapter::DispatchCommand(owner, surface_id, command);
            };
            spec.on_closed = [owner, surface_id]() {
                PreviewsAdapter::DetachSurface(owner, surface_id);
            };
            if (!model_->ShowDocked(notify, rect, std::move(spec), dark, accent, scale)) {
                PreviewsAdapter::DetachSurface(owner, surface_);
                return PreviewDrawResult::Failed;
            }
            std::weak_ptr<ExtensionPanel> weak_panel = model_;
            PreviewSurfaceCallbacks callbacks;
            callbacks.is_open = [weak_panel]() {
                const auto panel = weak_panel.lock();
                return panel && panel->IsOpen();
            };
            callbacks.set_states = [weak_panel, notify](const std::vector<extensions::UiStateEntry>& changes) {
                const auto panel = weak_panel.lock();
                if (!panel || !panel->IsOpen()) return false;
                const bool ok = panel->SetTreeStates(changes);
                if (ok && notify && IsWindow(notify)) InvalidateRect(notify, nullptr, FALSE);
                return ok;
            };
            callbacks.update_model = [weak_panel, notify](const extensions::UiTree& tree) {
                const auto panel = weak_panel.lock();
                if (!panel || !panel->IsOpen()) return false;
                const bool ok = panel->UpdateTree(tree);
                if (ok && notify && IsWindow(notify)) InvalidateRect(notify, nullptr, FALSE);
                return ok;
            };
            callbacks.refresh_enabled = [weak_panel]() {
                if (const auto panel = weak_panel.lock(); panel && panel->IsOpen()) panel->RefreshEnabled();
            };
            PreviewsAdapter::AttachSurface(owner, surface_, std::move(callbacks));
            result_ = response.result;
        } else {
            model_->UpdateDocked(rect, dark, accent, scale);
        }
        source_bytes_ = 0;
        bitmap_.reset();
        return PreviewDrawResult::Custom;
    }
    if (model_) {
        PreviewsAdapter::DetachSurface(owner, surface_);
        model_->Close();
    }
    source_bytes_ = result.source_bytes;
    if (result.kind == PULSE_PREVIEW_ARCHIVE) {
        result_ = response.result; bitmap_.reset();
        text = result.archive_text;
        return PreviewDrawResult::Archive;
    }
    if (result.kind == PULSE_PREVIEW_TEXT) {
        result_ = response.result; bitmap_.reset();
        text = result.payload_text;
        return PreviewDrawResult::Text;
    }
    if (result.kind == PULSE_PREVIEW_HEX) {
        result_ = response.result; bitmap_.reset();
        text = result.payload_text;
        return PreviewDrawResult::Hex;
    }
    if (result.kind == PULSE_PREVIEW_MARKDOWN) {
        result_ = response.result; bitmap_.reset();
        text = result.payload_text;
        return PreviewDrawResult::Markdown;
    }
    if (result.kind == PULSE_PREVIEW_TABLE) {
        result_ = response.result; bitmap_.reset();
        text = result.payload_text;
        return PreviewDrawResult::Table;
    }
    if (result.kind == PULSE_PREVIEW_TREE) {
        result_ = response.result; bitmap_.reset();
        text = result.payload_text;
        return PreviewDrawResult::Tree;
    }
    if (result.kind != PULSE_PREVIEW_BITMAP) {
        result_.reset(); bitmap_.reset();
        integrity.state = preview::IntegrityState::Failed;
        return PreviewDrawResult::Failed;
    }
    if (result_ != response.result || device_ != dc) {
        bitmap_.reset(); result_ = response.result; device_ = dc;
    }
    if (!bitmap_.get()) {
        const auto properties = D2D1::BitmapProperties(D2D1::PixelFormat(
            DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (!dc || FAILED(dc->CreateBitmap(D2D1::SizeU(result.width, result.height),
                result.pixels.data(), result.stride, &properties, &bitmap_))) return PreviewDrawResult::Failed;
    }
    bitmap_path_ = path;
    bitmap_modified_ = modified;
    bitmap_file_size_ = size;
    return draw_bitmap();
}
}