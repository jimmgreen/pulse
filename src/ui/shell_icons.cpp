// shell_icons.cpp
#include "shell_icons.h"
#include "../common/path_utils.h"
#include "../common/shell_id.h"
#include "../fs/cloud_state.h"
#include "../fs/drive_kind.h"

#include <commoncontrols.h>
#include <shellapi.h>
#include <shlobj.h>
#include <commctrl.h>
#include <wincodec.h>
#include <cwctype>
#include <algorithm>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace pulse::ui {

namespace {

// Shell handlers can expose an icon per path (not just per extension). Keep
// those maps bounded because a long scroll through executable/link files
// otherwise retains every path seen during the session.
constexpr size_t kExactIndexLimit = 4096;
constexpr size_t kBitmapCacheLimit = 128;

std::wstring LowerExt(const std::wstring& name) {
    const size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos || dot + 1 >= name.size()) return L"";
    std::wstring ext = name.substr(dot);
    for (auto& c : ext) c = static_cast<wchar_t>(std::towlower(c));
    return ext;
}

// A file type whose icon comes from each file - DefaultIcon "%1" or a
// ShellEx\IconHandler (广联达 .GBQ7 picks its icon from a header inside the
// file) - has no meaningful per-extension icon. Answered from the registry once
// per extension: a few key reads, then a map lookup per draw.
std::mutex g_per_file_icon_mutex;
std::unordered_map<std::wstring, bool> g_per_file_icon_types;

bool ClassHasPerFileIcon(const std::wstring& cls) {
    if (cls.empty()) return false;
    wchar_t value[MAX_PATH]{};
    DWORD bytes = sizeof(value) - sizeof(wchar_t);
    if (RegGetValueW(HKEY_CLASSES_ROOT, (cls + L"\\DefaultIcon").c_str(), nullptr,
                     RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, nullptr, value, &bytes) == ERROR_SUCCESS) {
        const wchar_t* v = value;
        while (*v == L' ' || *v == L'"') ++v;
        if (v[0] == L'%' && v[1] == L'1') return true;
    }
    HKEY handler = nullptr;
    if (RegOpenKeyExW(HKEY_CLASSES_ROOT, (cls + L"\\ShellEx\\IconHandler").c_str(), 0, KEY_QUERY_VALUE,
                      &handler) == ERROR_SUCCESS) {
        RegCloseKey(handler);
        return true;
    }
    return false;
}

std::wstring RegistryDefaultString(HKEY root, const std::wstring& sub, const wchar_t* name) {
    wchar_t value[256]{};
    DWORD bytes = sizeof(value) - sizeof(wchar_t);
    if (RegGetValueW(root, sub.c_str(), name, RRF_RT_REG_SZ, nullptr, value, &bytes) != ERROR_SUCCESS) return {};
    return value;
}

bool HasPerFileIconType(const std::wstring& ext) {
    if (ext.size() < 2) return false;
    {
        std::lock_guard lock(g_per_file_icon_mutex);
        if (const auto found = g_per_file_icon_types.find(ext); found != g_per_file_icon_types.end())
            return found->second;
    }
    // The type the user picked (UserChoice), the registered ProgID, then
    // handlers on the extension itself and on SystemFileAssociations.
    const std::wstring user_choice = RegistryDefaultString(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" + ext + L"\\UserChoice", L"ProgId");
    const std::wstring progid = RegistryDefaultString(HKEY_CLASSES_ROOT, ext, nullptr);
    const bool per_file = ClassHasPerFileIcon(user_choice) ||
        (progid != user_choice && ClassHasPerFileIcon(progid)) || ClassHasPerFileIcon(ext) ||
        ClassHasPerFileIcon(L"SystemFileAssociations\\" + ext);
    std::lock_guard lock(g_per_file_icon_mutex);
    if (g_per_file_icon_types.size() >= 1024) g_per_file_icon_types.clear();
    g_per_file_icon_types[ext] = per_file;
    return per_file;
}

void ForgetPerFileIconTypes() {
    std::lock_guard lock(g_per_file_icon_mutex);
    g_per_file_icon_types.clear();
}

// 网盘 program icons: a CLSID without a registered DefaultIcon would come
// back from the shell as a generic icon, so such a lookup fails instead.
bool HasRegisteredIcon(const std::wstring& clsid) {
    if (clsid.size() != 38 || clsid.front() != L'{' || clsid.back() != L'}') return false;
    const std::wstring sub = L"CLSID\\" + clsid + L"\\DefaultIcon";
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CLASSES_ROOT, sub.c_str(), 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
        return false;
    RegCloseKey(key);
    return true;
}

// "shell:::{CLSID}" = a This PC launcher row: the regitem under This PC.
// "::{CLSID}" = a navigation-pane root: the regitem on the desktop. Empty
// when the program registered no icon (the lookup then fails).
std::wstring ShellPath(const std::wstring& path) {
    if (path.starts_with(L"shell:::")) {
        const std::wstring clsid = path.substr(8);
        return HasRegisteredIcon(clsid)
            ? L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}\\::" + clsid : std::wstring();
    }
    if (path.starts_with(L"::{"))
        return HasRegisteredIcon(path.substr(2)) ? path : std::wstring();
    return pulse::path::StripExtendedPathPrefix(path);
}

constexpr size_t kReadyPixelsLimit = 256;

uint64_t IconKey(int list_id, int index) noexcept {
    return (static_cast<uint64_t>(static_cast<uint32_t>(list_id)) << 32) |
        static_cast<uint32_t>(index);
}

// Worker thread: image-list icon -> 32bpp premultiplied BGRA pixels. The
// thread owns its own image-list pointers and WIC factory.
bool ConvertIconPixels(uint64_t key, std::unordered_map<int, IImageList*>& lists,
                       ComPtr<IWICImagingFactory>& wic, UINT& width, UINT& height,
                       std::vector<uint8_t>& data) {
    const int list_id = static_cast<int>(static_cast<uint32_t>(key >> 32));
    const uint32_t packed = static_cast<uint32_t>(key);
    const int index = static_cast<int>(packed & 0x00ffffffu);
    const UINT overlay = (packed >> 24) & 0x0fu;
    IImageList* list = nullptr;
    if (const auto it = lists.find(list_id); it != lists.end()) {
        list = it->second;
    } else {
        INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_WIN95_CLASSES };
        InitCommonControlsEx(&icc);
        if (FAILED(SHGetImageList(list_id, IID_IImageList, reinterpret_cast<void**>(&list)))) list = nullptr;
        lists.emplace(list_id, list);
    }
    if (!list) return false;
    if (!wic.get() && FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                              IID_PPV_ARGS(&wic)))) return false;
    if (!wic.get()) return false;
    HICON icon = nullptr;
    if (FAILED(list->GetIcon(index, ILD_TRANSPARENT | INDEXTOOVERLAYMASK(overlay), &icon)) || !icon)
        return false;
    ComPtr<IWICBitmap> source;
    const HRESULT hr = wic->CreateBitmapFromHICON(icon, &source);
    DestroyIcon(icon);
    if (FAILED(hr) || !source.get()) return false;
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(&converter)) || !converter.get()) return false;
    if (FAILED(converter->Initialize(source.get(), GUID_WICPixelFormat32bppPBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeMedianCut))) return false;
    if (FAILED(converter->GetSize(&width, &height)) || width == 0 || height == 0 ||
        width > 1024 || height > 1024) return false;
    data.resize(static_cast<size_t>(width) * height * 4u);
    return SUCCEEDED(converter->CopyPixels(nullptr, width * 4u, static_cast<UINT>(data.size()),
                                           data.data()));
}

} // namespace

ShellIconCache::ShellIconCache() = default;

void ShellIconCache::PrewarmSystemImageList() {
    try {
        std::thread([] {
            const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_WIN95_CLASSES };
            InitCommonControlsEx(&icc);
            // The folder and plain-file icons at the list's two usual sizes:
            // the first GetIcon loads the shell's icon cache for the process.
            int indices[2] = {-1, -1};
            const DWORD attrs[2] = {FILE_ATTRIBUTE_DIRECTORY, FILE_ATTRIBUTE_NORMAL};
            for (int i = 0; i < 2; ++i) {
                SHFILEINFOW info{};
                if (SHGetFileInfoW(L"dummy", attrs[i], &info, sizeof(info),
                                   SHGFI_SYSICONINDEX | SHGFI_USEFILEATTRIBUTES))
                    indices[i] = info.iIcon;
            }
            for (const int list_id : {SHIL_SMALL, SHIL_LARGE}) {
                IImageList* list = nullptr;
                if (FAILED(SHGetImageList(list_id, IID_IImageList, reinterpret_cast<void**>(&list))) || !list)
                    continue;
                for (const int index : indices) {
                    HICON icon = nullptr;
                    if (index >= 0 && SUCCEEDED(list->GetIcon(index, ILD_TRANSPARENT, &icon)) && icon)
                        DestroyIcon(icon);
                }
                list->Release();
            }
            if (SUCCEEDED(com_hr)) CoUninitialize();
        }).detach();
    } catch (...) {
        // No thread: the first frame loads the cache itself, as before.
    }
}

ShellIconCache::~ShellIconCache() {
    Reset();
}

void ShellIconCache::SetDeviceContext(ID2D1DeviceContext* dc) {
    // Another window's context on the same device keeps every bitmap.
    if (!device_binding_.Bind(dc)) return;
    dc_ = device_binding_.Dc();
    bitmaps_.clear();
    artwork_bounds_.clear();
}

void ShellIconCache::SetScale(float scale) {
    if (std::abs(scale_ - scale) <= 0.001f) return;
    scale_ = scale;
}

void ShellIconCache::SetNotifyWindow(HWND hwnd) {
    repaint_.Set(nullptr);
    AddNotifyWindow(hwnd);
}

void ShellIconCache::AddNotifyWindow(HWND hwnd) {
    if (!hwnd) return;
    repaint_.Add(hwnd);
    GenericIndex(L"", true, FILE_ATTRIBUTE_DIRECTORY);
    GenericIndex(L"", false, FILE_ATTRIBUTE_NORMAL);
}

void ShellIconCache::RemoveNotifyWindow(HWND hwnd) { repaint_.Remove(hwnd); }

void ShellIconCache::Reset() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    bitmaps_.clear();
    artwork_bounds_.clear();
    generic_index_.clear();
    device_binding_.Bind(nullptr);
    dc_ = nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    exact_index_.clear();
    retry_after_.clear();
    last_used_.clear();
    queued_.clear();
    while (!queue_.empty()) queue_.pop();
    convert_queue_.clear();
    convert_pending_.clear();
    ready_pixels_.clear();
}

void ShellIconCache::InvalidateAssociations() {
    ForgetPerFileIconTypes();
    bitmaps_.clear();
    artwork_bounds_.clear();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++association_generation_;
        generic_index_.clear();
        exact_index_.clear();
        retry_after_.clear();
        last_used_.clear();
        queued_.clear();
        while (!queue_.empty()) queue_.pop();
        convert_queue_.clear();
        convert_pending_.clear();
        ready_pixels_.clear();
    }
    repaint_.InvalidateAll();
}

int ShellIconCache::ImageListId(float desired_pixels) noexcept {
    if (desired_pixels <= 16.0f) return SHIL_SMALL;
    if (desired_pixels <= 32.0f) return SHIL_LARGE;
    if (desired_pixels <= 64.0f) return SHIL_EXTRALARGE;
    return SHIL_JUMBO;
}

bool ShellIconCache::NeedsExactIcon(const std::wstring& name, bool is_dir,
                                    const std::wstring& path, DWORD attrs) {
    // A path-based icon handler can open a cloud placeholder. Its registered
    // type icon is resolved by extension, shared by all files of that type.
    if (path.empty() || fs::IsCloudPlaceholder(attrs)) return false;
    // On spinning HDDs, avoid per-file SHGetFileInfoW + third-party overlay COM
    // handler queries for ordinary files/folders (which contend for the single
    // disk head). Still resolve per-file icon types, drive roots, shell
    // namespace items, and folders with desktop.ini (READONLY/SYSTEM).
    if (!path.starts_with(L"::") && !path.starts_with(L"shell:") &&
        ::pulse::fs::IsKnownSpinningDrive(path)) {
        if (is_dir) {
            if ((attrs & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SYSTEM)) != 0) return true;
            const auto plain = pulse::path::StripExtendedPathPrefix(path);
            return plain.size() >= 2 && plain.size() <= 3 && plain[1] == L':';
        }
        const std::wstring ext = LowerExt(name.empty() ? path : name);
        for (const wchar_t* per_file : {L".exe", L".lnk", L".ico", L".cur", L".ani",
                                        L".url", L".scr", L".msi", L".appref-ms", L".cpl"}) {
            if (ext == per_file) return true;
        }
        // Types whose icon is drawn from the file itself (DefaultIcon "%1", an
        // IconHandler) would otherwise stay on the blank generic icon.
        return HasPerFileIconType(ext);
    }
    // Folder customizations and registered icon handlers are path-dependent.
    return true;
}

int ShellIconCache::GenericIndex(const std::wstring& name, bool is_dir, DWORD attrs) {
    std::wstring key = is_dir ? L"<dir>" : LowerExt(name);
    if (key.empty()) key = L"<file>";
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto cached = generic_index_.find(key); cached != generic_index_.end())
            return cached->second;
    }
    (void)attrs;
    RequestExact(std::wstring(1, L'\x1f') + L"GEN:" + key);
    return -1;
}

void ShellIconCache::RequestExact(const std::wstring& path) {
    if (path.empty()) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (exact_index_.contains(path)) {
            last_used_[path] = ++access_clock_;
            return;
        }
        if (queued_.contains(path)) return;
        if (queue_.size() >= kExactIndexLimit) {
            queued_.erase(queue_.front());
            queue_.pop();
        }
        if (const auto retry = retry_after_.find(path);
            retry != retry_after_.end() && GetTickCount64() < retry->second) return;
        queued_.insert(path);
        queue_.push(path);
        StartWorkerLocked();
    }
    cv_.notify_one();
}

void ShellIconCache::StartWorkerLocked() {
    if (running_) return;
    running_ = true;
    if (worker_.joinable()) worker_.join();
    worker_ = std::thread([this] { WorkerLoop(); });
}

void ShellIconCache::WorkerLoop() {
    const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    // Pulse draws its own link badge. Only suppress this system overlay, not
    // a third-party encryption/status overlay on the same kind of file.
    const int link_overlay = SHGetIconOverlayIndexW(nullptr, IDO_SHGIOI_LINK);
    std::unordered_map<int, IImageList*> worker_lists;
    ComPtr<IWICImagingFactory> worker_wic;
    for (;;) {
        std::wstring path;
        uint64_t convert_key = 0;
        bool convert = false;
        uint64_t generation = 0;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [&] { return !running_ || !queue_.empty() || !convert_queue_.empty(); });
            if (!running_) break;
            generation = association_generation_;
            if (!convert_queue_.empty()) {
                // Publish available artwork before resolving more paths. Shell
                // queries for a directory of program shortcuts are not cheap.
                convert_key = convert_queue_.front();
                convert_queue_.pop_front();
                convert = true;
            } else {
                path = std::move(queue_.front());
                queue_.pop();
            }
        }
        if (convert) {
            IconPixels pixels;
            const bool ok = ConvertIconPixels(convert_key, worker_lists, worker_wic,
                                              pixels.width, pixels.height, pixels.data);
            if (ok) {
                pixels.bounds = MeasureIconArtwork(pixels.data, pixels.width, pixels.height);
                if (static_cast<int>(static_cast<uint32_t>(convert_key >> 32)) == SHIL_JUMBO)
                    CropUndersizedIcon(pixels.data, pixels.width, pixels.height, pixels.bounds);
                pixels.bounds.body_top = MeasureShellBodyTop(pixels.data, pixels.width, pixels.height);
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (generation != association_generation_) continue;
                convert_pending_.erase(convert_key);
                if (ok) {
                    if (ready_pixels_.size() >= kReadyPixelsLimit) ready_pixels_.erase(ready_pixels_.begin());
                    ready_pixels_[convert_key] = std::move(pixels);
                }
            }
            if (ok) repaint_.InvalidateAll();
            continue;
        }
        SHFILEINFOW info{};
        int index = -1;
        const std::wstring prefix = std::wstring(1, L'\x1f') + L"GEN:";
        if (path.starts_with(prefix)) {
            const std::wstring key = path.substr(prefix.size());
            const bool dir = key == L"<dir>";
            const std::wstring query = dir ? L"dummy" : (key == L"<file>" ? L"dummy" : L"dummy" + key);
            DWORD useAttrs = dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
            if (SHGetFileInfoW(query.c_str(), useAttrs, &info, sizeof(info),
                               SHGFI_SYSICONINDEX | SHGFI_USEFILEATTRIBUTES))
                index = info.iIcon;
            std::lock_guard<std::mutex> lock(mutex_);
            if (generation != association_generation_) continue;
            if (index >= 0) {
                if (generic_index_.size() >= 512) {
                    const auto victim = std::find_if(generic_index_.begin(), generic_index_.end(),
                        [](const auto& item) { return item.first != L"<dir>" && item.first != L"<file>"; });
                    if (victim != generic_index_.end()) generic_index_.erase(victim);
                }
                generic_index_[key] = index;
            }
        } else {
            const UINT flags = SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_ICON |
                               SHGFI_OVERLAYINDEX | SHGFI_ADDOVERLAYS;
            const std::wstring query = ShellPath(path);
            bool found = false;
            if (query.starts_with(L"::") || query.starts_with(L"shell:")) {
                // Regitems and shell: monikers (Start menu apps, "shell:AppsFolder\<id>")
                // parse through the shell namespace, not as a path.
                PIDLIST_ABSOLUTE pidl = nullptr;
                if (SUCCEEDED(shell_id::ParseId(query, &pidl)) && pidl) {
                    found = SHGetFileInfoW(reinterpret_cast<LPCWSTR>(pidl), 0, &info, sizeof(info),
                                           flags | SHGFI_PIDL) != 0;
                    CoTaskMemFree(pidl);
                }
            } else if (!query.empty()) {
                found = SHGetFileInfoW(query.c_str(), 0, &info, sizeof(info), flags) != 0;
            }
            if (found) {
                index = info.iIcon;
                if (index >= 0) {
                    const auto packed = static_cast<uint32_t>(index);
                    const auto overlay = packed >> 24;
                    if (overlay == static_cast<uint32_t>(link_overlay) || overlay > 15)
                        index = static_cast<int>(packed & 0x00ffffffu);
                }
                if (info.hIcon) DestroyIcon(info.hIcon);
            }
        }
        bool visual_changed = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (generation != association_generation_) continue;
            queued_.erase(path);
            if (index >= 0) {
                retry_after_.erase(path);
                if (path.starts_with(prefix)) {
                    visual_changed = true;
                } else {
                    if (exact_index_.size() >= kExactIndexLimit) {
                        const auto oldest = std::min_element(last_used_.begin(), last_used_.end(),
                            [](const auto& a, const auto& b) { return a.second < b.second; });
                        if (oldest != last_used_.end()) {
                            exact_index_.erase(oldest->first);
                            last_used_.erase(oldest);
                        }
                    }
                    const auto prev = exact_index_.find(path);
                    const bool changed_from_prev = prev == exact_index_.end() || prev->second != index;
                    exact_index_[path] = index;
                    last_used_[path] = ++access_clock_;
                    // Skip redundant full-window repaints when the exact icon
                    // resolved without an overlay to the exact generic icon
                    // index the UI already painted.
                    if (changed_from_prev) {
                        const bool has_overlay = (static_cast<uint32_t>(index) >> 24) != 0;
                        bool matches_generic = false;
                        if (!has_overlay) {
                            const size_t slash = path.find_last_of(L"\\/");
                            const std::wstring leaf = slash == std::wstring::npos ? path : path.substr(slash + 1);
                            const std::wstring ext = LowerExt(leaf);
                            const auto matches_key = [&](const wchar_t* key) {
                                const auto g = generic_index_.find(key);
                                return g != generic_index_.end() && g->second == index;
                            };
                            if (!ext.empty()) matches_generic = matches_key(ext.c_str());
                            else matches_generic = matches_key(L"<dir>") || matches_key(L"<file>");
                        }
                        visual_changed = !matches_generic;
                    }
                }
            } else {
                if (retry_after_.size() >= kExactIndexLimit) retry_after_.erase(retry_after_.begin());
                retry_after_[path] = GetTickCount64() + 2000;
            }
        }
        if (visual_changed) repaint_.InvalidateAll();
    }
    for (auto& [_, list] : worker_lists)
        if (list) list->Release();
    worker_wic.reset();
    if (SUCCEEDED(com_hr)) CoUninitialize();
}

void ShellIconCache::RequestConversion(uint64_t key) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ready_pixels_.contains(key) || convert_pending_.contains(key)) return;
        convert_pending_.insert(key);
        convert_queue_.push_back(key);
        StartWorkerLocked();
    }
    cv_.notify_one();
}

ID2D1Bitmap* ShellIconCache::BitmapForIndex(int index, int list_id) {
    if (index < 0 || !dc_) return nullptr;
    const uint64_t key = IconKey(list_id, index);
    const auto it = bitmaps_.find(key);
    if (it != bitmaps_.end()) return it->second.get();
    if (ID2D1Bitmap* ready = UploadReady(key)) return ready;
    // Shell extraction and WIC conversion can take several milliseconds per
    // program icon. Ordinary paints use the same worker as animation prefetch.
    RequestConversion(key);
    return nullptr;
}

ID2D1Bitmap* ShellIconCache::StoreBitmap(uint64_t key, ComPtr<ID2D1Bitmap> bitmap,
                                        IconArtworkBounds bounds) {
    if (!bitmap.get()) return nullptr;
    ID2D1Bitmap* raw = bitmap.get();
    if (bitmaps_.size() >= kBitmapCacheLimit) {
        artwork_bounds_.erase(bitmaps_.begin()->first);
        bitmaps_.erase(bitmaps_.begin());
    }
    bitmaps_[key] = std::move(bitmap);
    artwork_bounds_[key] = bounds;
    return raw;
}

ID2D1Bitmap* ShellIconCache::UploadReady(uint64_t key) {
    if (!dc_) return nullptr;
    IconPixels pixels;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = ready_pixels_.find(key);
        if (it == ready_pixels_.end()) return nullptr;
        pixels = std::move(it->second);
        ready_pixels_.erase(it);
    }
    ComPtr<ID2D1Bitmap> bitmap;
    const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (FAILED(dc_->CreateBitmap(D2D1::SizeU(pixels.width, pixels.height), pixels.data.data(),
                                 pixels.width * 4u, props, &bitmap))) return nullptr;
    return StoreBitmap(key, std::move(bitmap), pixels.bounds);
}

void ShellIconCache::Prefetch(const std::wstring& path, const std::wstring& name,
                              bool is_dir, DWORD attrs, float desired_dips) {
    int index = -1;
    const bool exact = NeedsExactIcon(name, is_dir, path, attrs) && !path.empty();
    if (exact) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = exact_index_.find(path); it != exact_index_.end()) index = it->second;
    }
    if (index < 0 && exact) RequestExact(path);  // converted on a later call
    if (index < 0) index = GenericIndex(name, is_dir, attrs);
    if (index < 0) return;
    const uint64_t key = IconKey(ImageListId(desired_dips), index);
    if (bitmaps_.contains(key)) return;
    RequestConversion(key);
}

bool ShellIconCache::Draw(ID2D1DeviceContext* dc, const D2D1_RECT_F& dest,
                          const std::wstring& path, const std::wstring& name,
                          bool is_dir, DWORD attrs, float opacity,
                          ID2D1Effect* color_effect) {
    if (!dc) return false;
    const float desired = std::max(dest.right - dest.left, dest.bottom - dest.top);
    ID2D1Bitmap* bitmap = BitmapFor(path, name, is_dir, attrs, desired);
    if (!bitmap) return false;
    // An icon with only a small image: at most twice its size, centered.
    D2D1_RECT_F target = dest;
    for (const auto& [key, cached] : bitmaps_) {
        if (cached.get() != bitmap) continue;
        const auto bounds = artwork_bounds_.find(key);
        if (bounds != artwork_bounds_.end() && bounds->second.native_side) {
            const float width = dest.right - dest.left, height = dest.bottom - dest.top;
            const float side = IconDrawSide((std::min)(width, height), bounds->second.native_side);
            target.left = dest.left + std::round((width - side) * 0.5f);
            target.top = dest.top + std::round((height - side) * 0.5f);
            target.right = target.left + side;
            target.bottom = target.top + side;
        }
        break;
    }
    if (color_effect) {
        const D2D1_SIZE_F bmp_size = bitmap->GetSize();
        if (bmp_size.width > 0.0f && bmp_size.height > 0.0f) {
            D2D1_MATRIX_3X2_F saved{};
            dc->GetTransform(&saved);
            dc->SetTransform(D2D1::Matrix3x2F::Scale((target.right - target.left) / bmp_size.width,
                                                     (target.bottom - target.top) / bmp_size.height) *
                             D2D1::Matrix3x2F::Translation(target.left, target.top) * saved);
            color_effect->SetInput(0, bitmap);
            dc->DrawImage(color_effect, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            color_effect->SetInput(0, nullptr);
            dc->SetTransform(saved);
            return true;
        }
    }
    dc->DrawBitmap(bitmap, &target, opacity, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC,
                   nullptr, nullptr);
    return true;
}


ID2D1Bitmap* ShellIconCache::BitmapFor(const std::wstring& path, const std::wstring& name,
                                       bool is_dir, DWORD attrs, float desired_dips) {
    int index = -1;
    const bool exact = NeedsExactIcon(name, is_dir, path, attrs) && !path.empty();
    if (exact) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = exact_index_.find(path);
        if (it != exact_index_.end()) {
            index = it->second;
            last_used_[path] = ++access_clock_;
        }
    }
    if (index < 0 && exact) RequestExact(path);
    if (index < 0) index = GenericIndex(name, is_dir, attrs);
    const int list_id = ImageListId(desired_dips);
    if (auto* bitmap = BitmapForIndex(index, list_id)) return bitmap;
    return BitmapForIndex(GenericIndex(L"", is_dir, attrs), list_id);
}

ID2D1Bitmap* ShellIconCache::CachedBitmapFor(const std::wstring& path, const std::wstring& name,
                                             bool is_dir, DWORD attrs, float desired_dips) {
    const auto key = CachedBitmapKey(path, name, is_dir, attrs, desired_dips, true);
    return key ? bitmaps_.at(*key).get() : nullptr;
}

ID2D1Bitmap* ShellIconCache::ExactBitmapFor(const std::wstring& path, float desired_dips) {
    if (path.empty()) return nullptr;
    int index = -1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = exact_index_.find(path); it != exact_index_.end()) {
            index = it->second;
            last_used_[path] = ++access_clock_;
        }
    }
    if (index < 0) {
        RequestExact(path);  // throttled: a failed lookup waits before a retry
        return nullptr;
    }
    return BitmapForIndex(index, ImageListId(desired_dips));
}

IconArtworkBounds ShellIconCache::CachedArtworkBounds(const std::wstring& path,
    const std::wstring& name, bool is_dir, DWORD attrs, float desired_dips) {
    const auto key = CachedBitmapKey(path, name, is_dir, attrs, desired_dips, false);
    if (key) {
        if (const auto it = artwork_bounds_.find(*key); it != artwork_bounds_.end()) {
            return it->second;
        }
    }
    return {};
}

uint32_t ShellIconCache::CachedNativeSide(const std::wstring& path, const std::wstring& name,
                                          bool is_dir, DWORD attrs, float desired_dips) {
    const auto key = CachedBitmapKey(path, name, is_dir, attrs, desired_dips, false);
    if (!key) return 0;
    const auto it = artwork_bounds_.find(*key);
    return it == artwork_bounds_.end() ? 0 : it->second.native_side;
}

std::optional<uint64_t> ShellIconCache::CachedBitmapKey(const std::wstring& path,
    const std::wstring& name, bool is_dir, DWORD attrs, float desired_dips, bool upload_ready) {
    int exact = -1;
    if (NeedsExactIcon(name, is_dir, path, attrs) && !path.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = exact_index_.find(path); it != exact_index_.end()) exact = it->second;
    }
    int generic = -1;
    {
        std::wstring key = is_dir ? L"<dir>" : LowerExt(name);
        if (key.empty()) key = L"<file>";
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = generic_index_.find(key); it != generic_index_.end()) generic = it->second;
    }
    // Requested size first, then larger sizes (scale down cleanly), then smaller.
    const int wanted = ImageListId(desired_dips);
    static constexpr int kOrder[] = { SHIL_SMALL, SHIL_LARGE, SHIL_EXTRALARGE, SHIL_JUMBO };
    int at = 0;
    for (int i = 0; i < 4; ++i) if (kOrder[i] == wanted) at = i;
    int lists[4];
    int n = 0;
    lists[n++] = wanted;
    for (int i = at + 1; i < 4; ++i) lists[n++] = kOrder[i];
    for (int i = at - 1; i >= 0; --i) lists[n++] = kOrder[i];
    for (const int index : { exact, generic }) {
        if (index < 0) continue;
        for (int i = 0; i < n; ++i) {
            const uint64_t key = IconKey(lists[i], index);
            if (const auto it = bitmaps_.find(key); it != bitmaps_.end() && it->second.get())
                return key;
            if (upload_ready && UploadReady(key)) return key;
        }
    }
    return std::nullopt;
}
} // namespace pulse::ui
