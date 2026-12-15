#include "icon_theme_cache.h"
#include "FluentTokens.h"
#include "store_icons.h"
#include "../app/extensions/package_store.h"

#include <shlwapi.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>

#pragma comment(lib, "shlwapi.lib")

namespace pulse::ui {
namespace {

constexpr size_t kMaxQueuedSvgReads = 256;
constexpr size_t kMaxCachedSvgFiles = 512;
constexpr size_t kMaxParsedSvgDocs = 256;

struct ActiveIconThemeStore {
    std::mutex mutex;
    std::shared_ptr<const ActiveIconTheme> current;
    std::atomic<uint64_t> revision{1};
};

ActiveIconThemeStore& GlobalIconThemeStore() {
    static ActiveIconThemeStore store;
    return store;
}

std::string NormalizeNameKeyUtf8(std::wstring_view name) {
    while (!name.empty() && (name.back() == L'\\' || name.back() == L'/')) {
        name.remove_suffix(1);
    }
    if (name.empty()) return {};
    bool ascii = true;
    for (const wchar_t wc : name) {
        if (wc > 0x7Fu) {
            ascii = false;
            break;
        }
    }
    if (ascii) {
        std::string out;
        out.reserve(name.size());
        for (const wchar_t wc : name) {
            char c = static_cast<char>(wc);
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            out.push_back(c);
        }
        return out;
    }
    std::wstring lowered(name.size(), L'\0');
    const int mapped = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
        name.data(), static_cast<int>(name.size()),
        lowered.data(), static_cast<int>(lowered.size()),
        nullptr, nullptr, 0);
    std::wstring_view src = name;
    if (mapped > 0 && static_cast<size_t>(mapped) <= lowered.size()) {
        lowered.resize(static_cast<size_t>(mapped));
        src = lowered;
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, src.data(), static_cast<int>(src.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string utf8(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, src.data(), static_cast<int>(src.size()),
                        utf8.data(), needed, nullptr, nullptr);
    return utf8;
}

bool HasEmbeddedShellIconExtension(std::string_view lower_name) noexcept {
    const size_t dot = lower_name.rfind('.');
    if (dot == std::string_view::npos || dot == 0) return false;
    const std::string_view ext = lower_name.substr(dot);
    return ext == ".exe" || ext == ".ico" || ext == ".lnk" ||
           ext == ".cur" || ext == ".ani" || ext == ".scr" ||
           ext == ".url" || ext == ".msc";
}

std::string_view QuotedAttr(std::string_view tag, std::string_view name) {
    const std::string needle = std::string(name) + "=";
    const size_t pos = tag.find(needle);
    if (pos == std::string_view::npos) return {};
    size_t i = pos + needle.size();
    while (i < tag.size() && (tag[i] == ' ' || tag[i] == '\t')) ++i;
    if (i >= tag.size()) return {};
    const char quote = tag[i];
    if (quote != '"' && quote != '\'') return {};
    const size_t start = i + 1;
    const size_t end = tag.find(quote, start);
    if (end == std::string_view::npos) return {};
    return tag.substr(start, end - start);
}

std::string FirstStopColor(std::string_view gradient) {
    size_t pos = 0;
    while (pos < gradient.size()) {
        const size_t stop = gradient.find("<stop", pos);
        if (stop == std::string_view::npos) break;
        const size_t close = gradient.find('>', stop);
        if (close == std::string_view::npos) break;
        const std::string_view tag = gradient.substr(stop, close - stop);
        const std::string_view color = QuotedAttr(tag, "stop-color");
        if (!color.empty()) return std::string(color);
        pos = close + 1;
    }
    return "#0094f0";
}

std::unordered_map<std::string, std::string> GradientFills(std::string_view svg) {
    std::unordered_map<std::string, std::string> fills;
    size_t pos = 0;
    while (pos < svg.size()) {
        size_t open = svg.find("<linearGradient", pos);
        const size_t radial = svg.find("<radialGradient", pos);
        if (open == std::string_view::npos) open = radial;
        else if (radial != std::string_view::npos) open = (std::min)(open, radial);
        if (open == std::string_view::npos) break;
        const bool linear = svg.compare(open, 15, "<linearGradient") == 0;
        const char* close_tag = linear ? "</linearGradient>" : "</radialGradient>";
        const size_t close = svg.find(close_tag, open);
        if (close == std::string_view::npos) break;
        const std::string_view block = svg.substr(open, close - open);
        const size_t tag_end = block.find('>');
        const std::string_view open_tag = tag_end == std::string_view::npos ? block : block.substr(0, tag_end);
        const std::string_view id = QuotedAttr(open_tag, "id");
        if (!id.empty()) fills.emplace(std::string(id), FirstStopColor(block));
        pos = close + 1;
    }
    return fills;
}

std::string ResolveSvgFill(std::string_view fill,
                           const std::unordered_map<std::string, std::string>& gradients) {
    if (fill.size() >= 6 && fill.substr(0, 5) == "url(#" && fill.back() == ')') {
        const std::string id(fill.substr(5, fill.size() - 6));
        if (const auto it = gradients.find(id); it != gradients.end()) return it->second;
        return "#0094f0";
    }
    if (!fill.empty() && fill != "none") return std::string(fill);
    return "#0094f0";
}

// Fallback simplification when Direct2D's SVG subset rejects complex gradients/filters.
std::string SimplifySvgForD2d(std::string_view svg) {
    std::string view_box = "0 0 24 24";
    const size_t svg_open = svg.find("<svg");
    if (svg_open != std::string_view::npos) {
        const size_t svg_tag_end = svg.find('>', svg_open);
        if (svg_tag_end != std::string_view::npos) {
            const std::string_view vb = QuotedAttr(svg.substr(svg_open, svg_tag_end - svg_open), "viewBox");
            if (!vb.empty()) view_box.assign(vb);
        }
    }
    const auto gradients = GradientFills(svg);
    std::string out;
    out.reserve(svg.size());
    out += "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"";
    out += view_box;
    out += "\">";
    size_t pos = 0;
    bool any_path = false;
    while (pos < svg.size()) {
        const size_t path_at = svg.find("<path", pos);
        if (path_at == std::string_view::npos) break;
        const size_t tag_end = svg.find('>', path_at);
        if (tag_end == std::string_view::npos) break;
        const std::string_view tag = svg.substr(path_at, tag_end - path_at);
        pos = tag_end + 1;
        if (!QuotedAttr(tag, "fill-opacity").empty()) continue;
        const std::string_view d = QuotedAttr(tag, "d");
        if (d.empty()) continue;
        const std::string fill = ResolveSvgFill(QuotedAttr(tag, "fill"), gradients);
        const std::string_view fill_rule = QuotedAttr(tag, "fill-rule");
        out += "<path fill=\"";
        out += fill;
        out += "\" d=\"";
        out += d;
        out += '"';
        if (!fill_rule.empty()) {
            out += " fill-rule=\"";
            out += fill_rule;
            out += '"';
        }
        out += "/>";
        any_path = true;
    }
    out += "</svg>";
    return any_path ? out : std::string();
}

bool CreateSvgDocFromBytes(ID2D1DeviceContext5* dc5,
                           const void* bytes,
                           DWORD byte_count,
                           ComPtr<ID2D1SvgDocument>& out) {
    out.reset();
    if (!dc5 || !bytes || byte_count == 0) return false;
    ComPtr<IStream> stream;
    stream.p = SHCreateMemStream(static_cast<const BYTE*>(bytes), byte_count);
    if (!stream.get()) return false;
    if (FAILED(dc5->CreateSvgDocument(stream.get(), D2D1::SizeF(24.0f, 24.0f), &out)) || !out.get()) {
        out.reset();
        return false;
    }
    return true;
}

void ResolveSvgViewport(ID2D1SvgDocument* doc, float& out_w, float& out_h) noexcept {
    out_w = 24.0f;
    out_h = 24.0f;
    if (!doc) return;
    ComPtr<ID2D1SvgElement> root;
    doc->GetRoot(&root);
    if (!root.get()) return;

    D2D1_SVG_VIEWBOX vb{};
    if (SUCCEEDED(root->GetAttributeValue(L"viewBox", D2D1_SVG_ATTRIBUTE_POD_TYPE_VIEWBOX, &vb, sizeof(vb))) &&
        std::isfinite(vb.width) && std::isfinite(vb.height) && vb.width > 0.0f && vb.height > 0.0f) {
        out_w = vb.width;
        out_h = vb.height;
        const D2D1_SVG_LENGTH pct{100.0f, D2D1_SVG_LENGTH_UNITS_PERCENTAGE};
        root->SetAttributeValue(L"width", pct);
        root->SetAttributeValue(L"height", pct);
        return;
    }

    D2D1_SVG_LENGTH w_len{};
    D2D1_SVG_LENGTH h_len{};
    if (SUCCEEDED(root->GetAttributeValue(L"width", &w_len)) &&
        SUCCEEDED(root->GetAttributeValue(L"height", &h_len)) &&
        w_len.units == D2D1_SVG_LENGTH_UNITS_NUMBER &&
        h_len.units == D2D1_SVG_LENGTH_UNITS_NUMBER &&
        std::isfinite(w_len.value) && std::isfinite(h_len.value) &&
        w_len.value > 0.0f && h_len.value > 0.0f) {
        out_w = w_len.value;
        out_h = h_len.value;
    }
}

}  // namespace

ActiveIconTheme::Match ActiveIconTheme::Resolve(std::wstring_view name, bool is_dir, bool is_open) const {
    const std::string lower = NormalizeNameKeyUtf8(name);
    if (lower.empty()) return {};

    if (is_dir) {
        if (const auto it = folder_names.find(lower); it != folder_names.end() && it->second.Valid()) {
            return {it->second, true};
        }
        if (is_open && default_folder_open.Valid()) {
            return {default_folder_open, false};
        }
        if (default_folder.Valid()) {
            return {default_folder, false};
        }
        return {};
    }

    if (const auto it = file_names.find(lower); it != file_names.end() && it->second.Valid()) {
        return {it->second, true};
    }

    // Match longest dotted extension suffix first (e.g., ".tar.gz" before ".gz").
    // Skip index 0 so dotfiles like ".gitignore" match fileNames rather than extension.
    if (!file_extensions.empty() && lower.size() >= 2) {
        size_t pos = 1;
        while (pos < lower.size()) {
            const size_t dot = lower.find('.', pos);
            if (dot == std::string::npos || dot + 1 >= lower.size()) break;
            const std::string candidate = lower.substr(dot);
            if (const auto it = file_extensions.find(candidate); it != file_extensions.end() && it->second.Valid()) {
                return {it->second, true};
            }
            pos = dot + 1;
        }
    }

    if (default_file.Valid()) {
        if (base == extensions::ManifestIconThemeBase::Fallback && HasEmbeddedShellIconExtension(lower)) {
            return {};
        }
        return {default_file, false};
    }
    return {};
}

uint64_t ActiveIconThemeRevision() noexcept {
    return GlobalIconThemeStore().revision.load(std::memory_order_acquire);
}

std::shared_ptr<const ActiveIconTheme> ActiveIconThemeSnapshot() {
    auto& store = GlobalIconThemeStore();
    std::lock_guard lock(store.mutex);
    return store.current;
}

void SetActiveIconTheme(std::shared_ptr<const ActiveIconTheme> theme) {
    auto& store = GlobalIconThemeStore();
    {
        std::lock_guard lock(store.mutex);
        store.current = std::move(theme);
    }
    store.revision.fetch_add(1, std::memory_order_release);
}

IconThemeCache::IconThemeCache() = default;

IconThemeCache::~IconThemeCache() {
    StopWorker();
    ClearDeviceResources();
}

void IconThemeCache::SetDeviceContext(ID2D1DeviceContext* dc) {
    if (dc == bound_dc_) return;
    ClearDeviceResources();
    bound_dc_ = dc;
    if (bound_dc_) {
        bound_dc_->QueryInterface(IID_PPV_ARGS(&bound_dc5_));
    }
}

void IconThemeCache::SetNotifyWindow(HWND hwnd) { repaint_.Set(hwnd); }
void IconThemeCache::AddNotifyWindow(HWND hwnd) { repaint_.Add(hwnd); }
void IconThemeCache::RemoveNotifyWindow(HWND hwnd) { repaint_.Remove(hwnd); }

void IconThemeCache::Reset() {
    StopWorker();
    ClearDeviceResources();
    {
        std::lock_guard lock(mutex_);
        ++queue_epoch_;
        queue_.clear();
        queued_keys_.clear();
        svg_bytes_.clear();
    }
    active_theme_.reset();
    observed_theme_rev_ = 0;
    load_revision_.fetch_add(1, std::memory_order_release);
}

uint64_t IconThemeCache::Revision() const noexcept {
    return load_revision_.load(std::memory_order_acquire) + ActiveIconThemeRevision();
}

std::wstring IconThemeCache::MakeAssetKey(const std::wstring& package_dir, std::string_view rel_path) {
    std::wstring key = package_dir;
    key.push_back(L'|');
    const int needed = MultiByteToWideChar(CP_UTF8, 0, rel_path.data(), static_cast<int>(rel_path.size()), nullptr, 0);
    if (needed > 0) {
        const size_t base = key.size();
        key.resize(base + static_cast<size_t>(needed));
        MultiByteToWideChar(CP_UTF8, 0, rel_path.data(), static_cast<int>(rel_path.size()),
                            key.data() + base, needed);
    }
    return key;
}

void IconThemeCache::SyncActiveTheme() {
    const uint64_t current_rev = ActiveIconThemeRevision();
    if (current_rev == observed_theme_rev_) return;
    observed_theme_rev_ = current_rev;
    auto next = ActiveIconThemeSnapshot();
    const bool same_pkg_gen = active_theme_ && next &&
        active_theme_->package_dir == next->package_dir &&
        active_theme_->package_generation == next->package_generation;
    active_theme_ = std::move(next);
    if (!same_pkg_gen) {
        parsed_svgs_.clear();
        std::lock_guard lock(mutex_);
        ++queue_epoch_;
        queue_.clear();
        queued_keys_.clear();
        svg_bytes_.clear();
    }
}

void IconThemeCache::ClearDeviceResources() {
    parsed_svgs_.clear();
    raster_dc_.reset();
    bound_dc5_.reset();
    bound_dc_ = nullptr;
}

void IconThemeCache::StartWorkerLocked() {
    if (worker_started_) return;
    stop_ = false;
    worker_started_ = true;
    worker_ = std::thread([this]() { WorkerLoop(); });
}

void IconThemeCache::StopWorker() {
    std::thread to_join;
    {
        std::lock_guard lock(mutex_);
        if (!worker_started_) return;
        stop_ = true;
        queue_.clear();
        queued_keys_.clear();
        to_join = std::move(worker_);
        worker_started_ = false;
    }
    cv_.notify_all();
    idle_cv_.notify_all();
    if (to_join.joinable()) to_join.join();
}

void IconThemeCache::WorkerLoop() {
    for (;;) {
        PendingJob job;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this]() { return stop_ || !queue_.empty(); });
            if (stop_) return;
            job = std::move(queue_.front());
            queue_.pop_front();
            worker_busy_ = true;
        }

        std::string bytes;
        std::string error;
        const bool ok = extensions::ReadSafePackageAssetBytes(
            job.package_dir, job.rel_path,
            extensions::kIconAssetExtensions,
            extensions::kMaxIconAssetBytes,
            bytes, &error);

        bool published = false;
        {
            std::lock_guard lock(mutex_);
            queued_keys_.erase(job.cache_key);
            if (!stop_ && job.epoch == queue_epoch_) {
                if (svg_bytes_.size() >= kMaxCachedSvgFiles) {
                    svg_bytes_.clear();
                }
                LoadedSvg result;
                result.state = ok ? AssetLoadState::Ready : AssetLoadState::Failed;
                if (ok) result.bytes = std::move(bytes);
                svg_bytes_.insert_or_assign(job.cache_key, std::move(result));
                published = true;
            }
            worker_busy_ = false;
            if (queue_.empty()) idle_cv_.notify_all();
        }

        if (published) {
            load_revision_.fetch_add(1, std::memory_order_release);
            repaint_.InvalidateAll();
        }
    }
}

bool IconThemeCache::RequestSvgAsync(const std::wstring& package_dir, std::string_view svg_rel_path) {
    if (package_dir.empty() || svg_rel_path.empty()) return false;
    const std::wstring key = MakeAssetKey(package_dir, svg_rel_path);
    std::lock_guard lock(mutex_);
    if (const auto it = svg_bytes_.find(key); it != svg_bytes_.end()) {
        return it->second.state == AssetLoadState::Ready;
    }
    if (queued_keys_.contains(key)) return false;
    if (queue_.size() >= kMaxQueuedSvgReads) return false;
    StartWorkerLocked();
    queued_keys_.insert(key);
    svg_bytes_[key] = LoadedSvg{AssetLoadState::Pending, {}};
    queue_.push_back(PendingJob{key, package_dir, std::string(svg_rel_path), queue_epoch_});
    cv_.notify_one();
    return false;
}

IconThemeCache::AssetLoadState IconThemeCache::InspectSvgState(
    const std::wstring& package_dir,
    std::string_view svg_rel_path,
    size_t* out_bytes) const {
    if (out_bytes) *out_bytes = 0;
    if (package_dir.empty() || svg_rel_path.empty()) return AssetLoadState::Missing;
    const std::wstring key = MakeAssetKey(package_dir, svg_rel_path);
    std::lock_guard lock(mutex_);
    const auto it = svg_bytes_.find(key);
    if (it == svg_bytes_.end()) return AssetLoadState::Missing;
    if (out_bytes && it->second.state == AssetLoadState::Ready) {
        *out_bytes = it->second.bytes.size();
    }
    return it->second.state;
}

bool IconThemeCache::WaitIdle(uint32_t timeout_ms) {
    std::unique_lock lock(mutex_);
    return idle_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this]() {
        return stop_ || (queue_.empty() && !worker_busy_);
    });
}

ID2D1DeviceContext5* IconThemeCache::EnsureRasterContext(ID2D1DeviceContext* dc) {
    if (raster_dc_.get()) return raster_dc_.get();
    if (!dc) return nullptr;
    ComPtr<ID2D1Device> device;
    ComPtr<ID2D1DeviceContext> ctx;
    dc->GetDevice(&device);
    if (!device.get() || FAILED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &ctx))) {
        return nullptr;
    }
    if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&raster_dc_)))) {
        raster_dc_.reset();
        return nullptr;
    }
    return raster_dc_.get();
}

IconThemeCache::ParsedSvg* IconThemeCache::EnsureParsedSvg(
    ID2D1DeviceContext5* dc5,
    const std::wstring& cache_key,
    const std::string& bytes) {
    if (!dc5 || bytes.empty()) return nullptr;
    if (const auto it = parsed_svgs_.find(cache_key); it != parsed_svgs_.end()) {
        return it->second.failed ? nullptr : &it->second;
    }
    if (parsed_svgs_.size() >= kMaxParsedSvgDocs) parsed_svgs_.clear();

    ParsedSvg parsed;
    bool loaded = CreateSvgDocFromBytes(dc5, bytes.data(), static_cast<DWORD>(bytes.size()), parsed.doc);
    if (!loaded) {
        const std::string simplified = SimplifySvgForD2d(bytes);
        if (!simplified.empty()) {
            loaded = CreateSvgDocFromBytes(
                dc5, simplified.data(), static_cast<DWORD>(simplified.size()), parsed.doc);
        }
    }
    if (!loaded || !parsed.doc.get()) {
        parsed.failed = true;
        parsed_svgs_.insert_or_assign(cache_key, std::move(parsed));
        return nullptr;
    }
    ResolveSvgViewport(parsed.doc.get(), parsed.view_width, parsed.view_height);
    auto [it, inserted] = parsed_svgs_.insert_or_assign(cache_key, std::move(parsed));
    (void)inserted;
    return &it->second;
}

bool IconThemeCache::DrawSvgDocument(ID2D1DeviceContext* dc,
                                     ID2D1DeviceContext5* dc5,
                                     const ParsedSvg& svg,
                                     const D2D1_RECT_F& dest,
                                     float opacity,
                                     ID2D1Effect* color_effect) {
    if (!dc || !dc5 || !svg.doc.get()) return false;
    const float avail_w = (std::max)(0.0f, dest.right - dest.left);
    const float avail_h = (std::max)(0.0f, dest.bottom - dest.top);
    const float art = (std::min)(avail_w, avail_h);
    if (art <= 1.0f || svg.view_width <= 0.0f || svg.view_height <= 0.0f) return false;

    const float clamped_opacity = std::clamp(opacity, 0.0f, 1.0f);
    if (clamped_opacity <= 0.001f) return true;

    const float scale = (std::min)(avail_w / svg.view_width, avail_h / svg.view_height);
    const float draw_w = svg.view_width * scale;
    const float draw_h = svg.view_height * scale;
    const float left = dest.left + (avail_w - draw_w) * 0.5f;
    const float top = dest.top + (avail_h - draw_h) * 0.5f;

    if (color_effect) {
        ID2D1DeviceContext5* raster = EnsureRasterContext(dc);
        if (raster) {
            const UINT32 side = (std::max)(2u, (std::min)(512u, static_cast<UINT32>(std::ceil(art))));
            const auto props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_TARGET,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            ComPtr<ID2D1Bitmap1> bitmap;
            if (SUCCEEDED(raster->CreateBitmap(D2D1::SizeU(side, side), nullptr, 0, props, &bitmap))) {
                const float rscale = (std::min)(static_cast<float>(side) / svg.view_width,
                                                static_cast<float>(side) / svg.view_height);
                const float rx = (static_cast<float>(side) - svg.view_width * rscale) * 0.5f;
                const float ry = (static_cast<float>(side) - svg.view_height * rscale) * 0.5f;
                svg.doc->SetViewportSize(D2D1::SizeF(svg.view_width, svg.view_height));
                raster->SetTarget(bitmap.get());
                raster->BeginDraw();
                raster->Clear(D2D1::ColorF(0, 0.0f));
                raster->SetTransform(D2D1::Matrix3x2F::Scale(rscale, rscale) *
                                     D2D1::Matrix3x2F::Translation(rx, ry));
                raster->DrawSvgDocument(svg.doc.get());
                const HRESULT hr = raster->EndDraw();
                raster->SetTarget(nullptr);
                if (SUCCEEDED(hr)) {
                    D2D1_MATRIX_3X2_F saved{};
                    dc->GetTransform(&saved);
                    dc->SetTransform(D2D1::Matrix3x2F::Scale(art / static_cast<float>(side),
                                                             art / static_cast<float>(side)) *
                                     D2D1::Matrix3x2F::Translation(dest.left + (avail_w - art) * 0.5f,
                                                                   dest.top + (avail_h - art) * 0.5f) *
                                     saved);
                    color_effect->SetInput(0, bitmap.get());
                    dc->DrawImage(color_effect, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    color_effect->SetInput(0, nullptr);
                    dc->SetTransform(saved);
                    return true;
                }
            }
        }
    }

    svg.doc->SetViewportSize(D2D1::SizeF(svg.view_width, svg.view_height));
    const bool use_layer = clamped_opacity < 0.999f;
    if (use_layer) {
        dc->PushLayer(D2D1::LayerParameters1(dest, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                             D2D1::IdentityMatrix(), clamped_opacity),
                      nullptr);
    }
    D2D1_MATRIX_3X2_F saved{};
    dc->GetTransform(&saved);
    dc->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale) *
                     D2D1::Matrix3x2F::Translation(left, top) * saved);
    dc5->DrawSvgDocument(svg.doc.get());
    dc->SetTransform(saved);
    if (use_layer) dc->PopLayer();
    return true;
}

bool IconThemeCache::DrawExtensionWithOptionalEffect(ID2D1DeviceContext* dc,
                                                     uint32_t icon_id,
                                                     const D2D1_RECT_F& dest,
                                                     D2D1_COLOR_F foreground,
                                                     const Theme& theme,
                                                     float opacity,
                                                     ID2D1Effect* color_effect) {
    if (!dc) return false;
    const float avail_w = (std::max)(0.0f, dest.right - dest.left);
    const float avail_h = (std::max)(0.0f, dest.bottom - dest.top);
    const float art = (std::min)(avail_w, avail_h);
    if (art <= 1.0f) return false;
    const float stroke_dip = std::clamp(art / 12.0f, 1.0f, 2.5f);

    if (color_effect) {
        if (ID2D1DeviceContext5* raster = EnsureRasterContext(dc)) {
            const UINT32 side = (std::max)(2u, (std::min)(512u, static_cast<UINT32>(std::ceil(art))));
            const auto props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_TARGET,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            ComPtr<ID2D1Bitmap1> bitmap;
            if (SUCCEEDED(raster->CreateBitmap(D2D1::SizeU(side, side), nullptr, 0, props, &bitmap))) {
                raster->SetTarget(bitmap.get());
                raster->BeginDraw();
                raster->Clear(D2D1::ColorF(0, 0.0f));
                raster->SetTransform(D2D1::Matrix3x2F::Identity());
                const bool drawn = DrawExtensionIcon(
                    raster, icon_id,
                    D2D1::RectF(0.0f, 0.0f, static_cast<float>(side), static_cast<float>(side)),
                    foreground, &theme, stroke_dip);
                const HRESULT hr = raster->EndDraw();
                raster->SetTarget(nullptr);
                if (drawn && SUCCEEDED(hr)) {
                    D2D1_MATRIX_3X2_F saved{};
                    dc->GetTransform(&saved);
                    dc->SetTransform(D2D1::Matrix3x2F::Scale(art / static_cast<float>(side),
                                                             art / static_cast<float>(side)) *
                                     D2D1::Matrix3x2F::Translation(dest.left + (avail_w - art) * 0.5f,
                                                                   dest.top + (avail_h - art) * 0.5f) *
                                     saved);
                    color_effect->SetInput(0, bitmap.get());
                    dc->DrawImage(color_effect, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    color_effect->SetInput(0, nullptr);
                    dc->SetTransform(saved);
                    return true;
                }
            }
        }
    }

    return DrawExtensionIcon(dc, icon_id, dest, WithAlpha(foreground, foreground.a * std::clamp(opacity, 0.0f, 1.0f)),
                             &theme, stroke_dip);
}

bool IconThemeCache::Covers(std::wstring_view name, bool is_dir) {
    SyncActiveTheme();
    return active_theme_ && active_theme_->Resolve(name, is_dir, false).entry.Valid();
}

bool IconThemeCache::TryDraw(ID2D1DeviceContext* dc,
                             const D2D1_RECT_F& dest,
                             std::wstring_view name,
                             bool is_dir,
                             bool is_open,
                             const Theme& theme,
                             float opacity,
                             ID2D1Effect* color_effect) {
    if (!dc) return false;
    SyncActiveTheme();
    if (!active_theme_) return false;

    const auto match = active_theme_->Resolve(name, is_dir, is_open);
    if (!match.entry.Valid()) return false;

    if (match.entry.kind == ActiveIconTheme::Entry::Kind::ExtensionIcon) {
        const D2D1_COLOR_F fg = is_dir ? theme.icon_folder : theme.icon_file;
        return DrawExtensionWithOptionalEffect(dc, match.entry.extension_icon_id, dest, fg,
                                               theme, opacity, color_effect);
    }

    if (match.entry.kind != ActiveIconTheme::Entry::Kind::SvgAsset || active_theme_->package_dir.empty()) {
        return false;
    }

    SetDeviceContext(dc);
    if (!bound_dc5_.get()) return false;

    const std::wstring asset_key = MakeAssetKey(active_theme_->package_dir, match.entry.svg_rel_path);
    std::string svg_copy;
    {
        std::lock_guard lock(mutex_);
        const auto it = svg_bytes_.find(asset_key);
        if (it == svg_bytes_.end()) {
            // Miss: enqueue async disk read and return false immediately (zero UI stall).
            if (!queued_keys_.contains(asset_key) && queue_.size() < kMaxQueuedSvgReads) {
                StartWorkerLocked();
                queued_keys_.insert(asset_key);
                svg_bytes_[asset_key] = LoadedSvg{AssetLoadState::Pending, {}};
                queue_.push_back(PendingJob{asset_key, active_theme_->package_dir,
                                            match.entry.svg_rel_path, queue_epoch_});
                cv_.notify_one();
            }
            return false;
        }
        if (it->second.state != AssetLoadState::Ready || it->second.bytes.empty()) {
            return false;
        }
        if (!parsed_svgs_.contains(asset_key)) {
            svg_copy = it->second.bytes;
        }
    }

    ParsedSvg* parsed = nullptr;
    if (const auto it = parsed_svgs_.find(asset_key); it != parsed_svgs_.end()) {
        parsed = it->second.failed ? nullptr : &it->second;
    } else {
        parsed = EnsureParsedSvg(bound_dc5_.get(), asset_key, svg_copy);
    }
    if (!parsed) return false;
    return DrawSvgDocument(dc, bound_dc5_.get(), *parsed, dest, opacity, color_effect);
}

}  // namespace pulse::ui
