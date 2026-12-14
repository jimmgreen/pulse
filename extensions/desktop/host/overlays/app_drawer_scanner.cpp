// app_drawer_scanner.cpp - Background STA scanner for FOLDERID_AppsFolder + Start Menu .lnk
// trees and visible-first async icon decoder (premultiplied BGRA8, zero UI-thread blocking).
#include "host/overlays/app_drawer_scanner.h"
#include "host/overlays/app_catalog_disk_cache.h"
#include "host/render/pixel_compression.h"

#include <commctrl.h>
#include <commoncontrols.h>
#include <knownfolders.h>
#include <propkey.h>
#include <propvarutil.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwctype>

namespace pulse::desktop::overlays {
namespace {

using Microsoft::WRL::ComPtr;

constexpr size_t kMaxScannedApps = 1500;
constexpr int kMaxStartMenuDepth = 3;

// Property keys in case older SDK headers omit any declaration.
constexpr PROPERTYKEY kPkeyLinkTargetParsingPath = {
    {0xB9B4B3FCu, 0x2B51u, 0x4A42u, {0xB5, 0xD8, 0x32, 0x41, 0x46, 0xAF, 0xCF, 0x25}}, 2};
constexpr PROPERTYKEY kPkeyAppUserModelHostEnvironment = {
    {0x9F4C2855u, 0x9F79u, 0x4B39u, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 14};

std::wstring ToLowerW(std::wstring_view sv) {
    std::wstring out(sv);
    for (auto& ch : out) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return out;
}

bool EndsWithI(std::wstring_view s, std::wstring_view suffix) noexcept {
    if (s.size() < suffix.size()) return false;
    return _wcsnicmp(s.data() + (s.size() - suffix.size()), suffix.data(), suffix.size()) == 0;
}

bool IsLocalFilePath(std::wstring_view p) noexcept {
    return p.size() >= 3 &&
           ((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z')) &&
           p[1] == L':' && (p[2] == L'\\' || p[2] == L'/');
}

int64_t FileTimeToUnixSeconds(const FILETIME& ft) noexcept {
    const uint64_t ticks = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    constexpr uint64_t kEpochDiff = 116444736000000000ull;
    if (ticks <= kEpochDiff) return 0;
    return static_cast<int64_t>((ticks - kEpochDiff) / 10000000ull);
}

int64_t QueryLocalFileMtimeUtc(const std::wstring& path) noexcept {
    if (!IsLocalFilePath(path)) return 0;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return 0;
    return FileTimeToUnixSeconds(fad.ftLastWriteTime);
}

bool LocalFileExists(const std::wstring& path) noexcept {
    if (!IsLocalFilePath(path)) return false;
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring ResolveLnkTargetSta(const std::wstring& lnk_path) {
    ComPtr<IShellLinkW> sl;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl))) || !sl) {
        return {};
    }
    ComPtr<IPersistFile> pf;
    if (FAILED(sl.As(&pf)) || !pf) return {};
    if (FAILED(pf->Load(lnk_path.c_str(), STGM_READ))) return {};

    // Never invoke SLR_UPDATE / network search / MSI repair on background scanner.
    wchar_t target[MAX_PATH * 2]{};
    WIN32_FIND_DATAW fd{};
    if (SUCCEEDED(sl->GetPath(target, ARRAYSIZE(target), &fd, SLGP_RAWPATH)) && target[0] != L'\0') {
        wchar_t expanded[MAX_PATH * 2]{};
        const DWORD n = ExpandEnvironmentStringsW(target, expanded, ARRAYSIZE(expanded));
        if (n > 0 && n < ARRAYSIZE(expanded)) {
            return std::wstring(expanded);
        }
        return std::wstring(target);
    }
    return {};
}

struct StartMenuShortcutInfo {
    std::wstring display_name;
    std::wstring shortcut_path;
    std::wstring target_path;
    std::wstring start_menu_folder;
    int64_t mtime_utc = 0;
};

struct StartMenuIndex {
    std::vector<StartMenuShortcutInfo> entries;
    std::unordered_map<std::wstring, size_t> by_target;
    std::unordered_map<std::wstring, size_t> by_name;
};

void WalkStartMenuDir(const std::wstring& root_dir, const std::wstring& rel_folder, int depth,
                      const std::atomic<bool>& stop_flag, StartMenuIndex& index) {
    if (depth > kMaxStartMenuDepth || stop_flag.load(std::memory_order_acquire) || index.entries.size() >= 2000) {
        return;
    }
    std::wstring cur_dir = root_dir;
    if (!rel_folder.empty()) {
        if (!cur_dir.empty() && cur_dir.back() != L'\\') cur_dir += L'\\';
        cur_dir += rel_folder;
    }
    std::wstring pattern = cur_dir;
    if (!pattern.empty() && pattern.back() != L'\\') pattern += L'\\';
    const std::wstring base = pattern;
    pattern += L'*';

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;

    do {
        if (stop_flag.load(std::memory_order_acquire) || index.entries.size() >= 2000) break;
        const std::wstring name(fd.cFileName);
        if (name == L"." || name == L"..") continue;
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            // Skip Startup folder (auto-run helpers, not interactive drawer apps)
            if (_wcsicmp(name.c_str(), L"Startup") == 0 || _wcsicmp(name.c_str(), L"启动") == 0) continue;
            const std::wstring next_rel = rel_folder.empty() ? name : (rel_folder + L"\\" + name);
            WalkStartMenuDir(root_dir, next_rel, depth + 1, stop_flag, index);
            continue;
        }

        if (!EndsWithI(name, L".lnk") || name.size() <= 4) continue;
        const std::wstring display = name.substr(0, name.size() - 4);
        const std::wstring lnk_path = base + name;
        const std::wstring target = ResolveLnkTargetSta(lnk_path);
        if (model::IsAppDrawerNoise(display, target)) continue;

        int64_t mtime = FileTimeToUnixSeconds(fd.ftLastWriteTime);
        if (!target.empty()) {
            mtime = std::max(mtime, QueryLocalFileMtimeUtc(target));
        }

        StartMenuShortcutInfo info;
        info.display_name = display;
        info.shortcut_path = lnk_path;
        info.target_path = target;
        info.start_menu_folder = rel_folder;
        info.mtime_utc = mtime;

        const size_t idx = index.entries.size();
        index.entries.push_back(std::move(info));
        const auto& stored = index.entries[idx];

        const std::wstring low_name = ToLowerW(stored.display_name);
        if (!low_name.empty()) {
            auto it = index.by_name.find(low_name);
            if (it == index.by_name.end() ||
                (index.entries[it->second].start_menu_folder.empty() && !stored.start_menu_folder.empty())) {
                index.by_name[low_name] = idx;
            }
        }
        if (!stored.target_path.empty()) {
            const std::wstring low_target = model::NormalizeAppId(stored.target_path);
            if (!low_target.empty()) {
                auto it = index.by_target.find(low_target);
                if (it == index.by_target.end() ||
                    (index.entries[it->second].start_menu_folder.empty() && !stored.start_menu_folder.empty())) {
                    index.by_target[low_target] = idx;
                }
            }
        }
    } while (FindNextFileW(h, &fd));

    FindClose(h);
}

StartMenuIndex BuildStartMenuIndexSta(const std::atomic<bool>& stop_flag) {
    StartMenuIndex index;
    const KNOWNFOLDERID roots[2] = {FOLDERID_CommonPrograms, FOLDERID_Programs};
    for (const auto& fid : roots) {
        if (stop_flag.load(std::memory_order_acquire)) break;
        PWSTR dir = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(fid, KF_FLAG_DEFAULT, nullptr, &dir)) && dir) {
            WalkStartMenuDir(dir, L"", 0, stop_flag, index);
            CoTaskMemFree(dir);
        }
    }
    return index;
}

bool ConvertHbitmapToPbgra(HBITMAP hbm, uint32_t max_dim,
                           uint32_t& out_w, uint32_t& out_h,
                           std::vector<uint8_t>& out_pbgra) {
    if (!hbm) return false;
    BITMAP bm{};
    if (!GetObjectW(hbm, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight == 0) return false;
    const int w = bm.bmWidth;
    const int h = std::abs(bm.bmHeight);
    if (w > 1024 || h > 1024) return false;

    std::vector<uint32_t> px(static_cast<size_t>(w) * static_cast<size_t>(h));
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    HDC dc = GetDC(nullptr);
    if (!dc) return false;
    const int lines = GetDIBits(dc, hbm, 0, static_cast<UINT>(h), px.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, dc);
    if (lines != h) return false;

    bool any_alpha = false;
    bool straight = false;
    bool any_non_zero = false;
    for (uint32_t p : px) {
        if (p != 0) any_non_zero = true;
        const uint32_t a = p >> 24;
        if (a != 0) any_alpha = true;
        if (((p >> 16) & 0xFFu) > a || ((p >> 8) & 0xFFu) > a || (p & 0xFFu) > a) {
            straight = true;
        }
    }
    if (!any_non_zero) return false;

    for (uint32_t& p : px) {
        if (!any_alpha) {
            p |= 0xFF000000u;
            continue;
        }
        if (!straight) continue;
        const uint32_t a = p >> 24;
        const uint32_t r = (((p >> 16) & 0xFFu) * a + 127u) / 255u;
        const uint32_t g = (((p >> 8) & 0xFFu) * a + 127u) / 255u;
        const uint32_t b = ((p & 0xFFu) * a + 127u) / 255u;
        p = (a << 24) | (r << 16) | (g << 8) | b;
    }

    // Simple box-filter downscale if oversized (> max_dim) to keep memory compact.
    if (max_dim > 0 && (static_cast<uint32_t>(w) > max_dim || static_cast<uint32_t>(h) > max_dim)) {
        const float ratio = std::min(static_cast<float>(max_dim) / static_cast<float>(w),
                                     static_cast<float>(max_dim) / static_cast<float>(h));
        const uint32_t dw = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(w * ratio)));
        const uint32_t dh = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(h * ratio)));
        out_pbgra.resize(static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4u);
        for (uint32_t y = 0; y < dh; ++y) {
            const float sy = (static_cast<float>(y) + 0.5f) * static_cast<float>(h) / static_cast<float>(dh) - 0.5f;
            const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, h - 1);
            const int y1 = std::clamp(y0 + 1, 0, h - 1);
            const float fy = std::clamp(sy - static_cast<float>(y0), 0.0f, 1.0f);
            for (uint32_t x = 0; x < dw; ++x) {
                const float sx = (static_cast<float>(x) + 0.5f) * static_cast<float>(w) / static_cast<float>(dw) - 0.5f;
                const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, w - 1);
                const int x1 = std::clamp(x0 + 1, 0, w - 1);
                const float fx = std::clamp(sx - static_cast<float>(x0), 0.0f, 1.0f);

                const uint32_t c00 = px[static_cast<size_t>(y0) * static_cast<size_t>(w) + static_cast<size_t>(x0)];
                const uint32_t c10 = px[static_cast<size_t>(y0) * static_cast<size_t>(w) + static_cast<size_t>(x1)];
                const uint32_t c01 = px[static_cast<size_t>(y1) * static_cast<size_t>(w) + static_cast<size_t>(x0)];
                const uint32_t c11 = px[static_cast<size_t>(y1) * static_cast<size_t>(w) + static_cast<size_t>(x1)];

                uint8_t* dst = out_pbgra.data() + (static_cast<size_t>(y) * dw + x) * 4u;
                for (int ch = 0; ch < 4; ++ch) {
                    const int shift = ch * 8;
                    const float v00 = static_cast<float>((c00 >> shift) & 0xFFu);
                    const float v10 = static_cast<float>((c10 >> shift) & 0xFFu);
                    const float v01 = static_cast<float>((c01 >> shift) & 0xFFu);
                    const float v11 = static_cast<float>((c11 >> shift) & 0xFFu);
                    const float top = v00 + (v10 - v00) * fx;
                    const float bot = v01 + (v11 - v01) * fx;
                    dst[ch] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(top + (bot - top) * fy)), 0, 255));
                }
            }
        }
        out_w = dw;
        out_h = dh;
        return true;
    }

    out_w = static_cast<uint32_t>(w);
    out_h = static_cast<uint32_t>(h);
    out_pbgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
    std::memcpy(out_pbgra.data(), px.data(), out_pbgra.size());
    return true;
}

bool TryExtractShellItemImage(const std::wstring& parsing_path, uint32_t want_px, bool icon_only,
                              uint32_t& out_w, uint32_t& out_h, std::vector<uint8_t>& out_pbgra) {
    if (parsing_path.empty()) return false;
    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(SHCreateItemFromParsingName(parsing_path.c_str(), nullptr, IID_PPV_ARGS(&factory))) || !factory) {
        return false;
    }
    const SIZE sz{static_cast<LONG>(want_px), static_cast<LONG>(want_px)};
    HBITMAP hbm = nullptr;
    const SIIGBF flags = icon_only
                             ? static_cast<SIIGBF>(SIIGBF_RESIZETOFIT | SIIGBF_ICONONLY)
                             : static_cast<SIIGBF>(SIIGBF_RESIZETOFIT | SIIGBF_BIGGERSIZEOK);
    const HRESULT hr = factory->GetImage(sz, flags, &hbm);
    if (FAILED(hr) || !hbm) return false;
    const bool ok = ConvertHbitmapToPbgra(hbm, 96u, out_w, out_h, out_pbgra);
    DeleteObject(hbm);
    return ok;
}

bool TryExtractShFileIcon(const std::wstring& file_path, uint32_t& out_w, uint32_t& out_h,
                          std::vector<uint8_t>& out_pbgra) {
    if (!LocalFileExists(file_path)) return false;
    HICON hicon = nullptr;
    SHFILEINFOW sfi{};
    if (SHGetFileInfoW(file_path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX) != 0) {
        ComPtr<IImageList> il;
        if (SUCCEEDED(SHGetImageList(SHIL_EXTRALARGE, IID_PPV_ARGS(&il))) && il) {
            il->GetIcon(sfi.iIcon, ILD_TRANSPARENT, &hicon);
        }
    }
    if (!hicon) {
        SHFILEINFOW sfi2{};
        if (SHGetFileInfoW(file_path.c_str(), 0, &sfi2, sizeof(sfi2), SHGFI_ICON | SHGFI_LARGEICON) != 0) {
            hicon = sfi2.hIcon;
        }
    }
    if (!hicon) return false;

    bool ok = false;
    ComPtr<IWICImagingFactory> wic;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) && wic) {
        ComPtr<IWICBitmap> wic_bmp;
        if (SUCCEEDED(wic->CreateBitmapFromHICON(hicon, &wic_bmp)) && wic_bmp) {
            ComPtr<IWICFormatConverter> conv;
            if (SUCCEEDED(wic->CreateFormatConverter(&conv)) && conv &&
                SUCCEEDED(conv->Initialize(wic_bmp.Get(), GUID_WICPixelFormat32bppPBGRA,
                                           WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                UINT w = 0, h = 0;
                if (SUCCEEDED(conv->GetSize(&w, &h)) && w > 0 && h > 0 && w <= 512 && h <= 512) {
                    out_pbgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
                    if (SUCCEEDED(conv->CopyPixels(nullptr, w * 4u, static_cast<UINT>(out_pbgra.size()), out_pbgra.data()))) {
                        out_w = w;
                        out_h = h;
                        ok = true;
                    }
                }
            }
        }
    }
    DestroyIcon(hicon);
    return ok;
}

} // namespace

AppDrawerScanner::~AppDrawerScanner() {
    Stop();
}

void AppDrawerScanner::Stop() noexcept {
    stop_flag_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(scan_mu_);
        scan_stop_ = true;
        scan_notify_hwnd_ = nullptr;
    }
    scan_cv_.notify_all();
    if (scan_thread_.joinable()) {
        scan_thread_.join();
    }

    {
        std::lock_guard<std::mutex> lk(icon_mu_);
        icon_stop_ = true;
        icon_notify_hwnd_ = nullptr;
        icon_queue_.clear();
        icon_queued_ids_.clear();
        ready_icons_.clear();
    }
    icon_cv_.notify_all();
    if (icon_thread_.joinable()) {
        icon_thread_.join();
    }
}

bool AppDrawerScanner::RequestScan(HWND notify_hwnd, UINT notify_msg, bool force_refresh) {
    if (force_refresh) {
        ClearIconCache();
    }
    std::lock_guard<std::mutex> lk(scan_mu_);
    if (scan_stop_) return false;
    const uint64_t now = GetTickCount64();
    if (!force_refresh && !cached_apps_.empty() && cache_tick_ms_ != 0 && (now - cache_tick_ms_) < kCacheTtlMs) {
        return false;
    }
    scan_notify_hwnd_ = notify_hwnd;
    scan_notify_msg_ = notify_msg;
    scan_requested_ = true;
    scanning_.store(true, std::memory_order_release);
    if (!scan_thread_.joinable()) {
        scan_thread_ = std::thread(&AppDrawerScanner::ScanWorkerLoop, this);
    }
    scan_cv_.notify_one();
    return true;
}

std::vector<model::AppDrawerRawItem> AppDrawerScanner::CachedApps() const {
    std::lock_guard<std::mutex> lk(scan_mu_);
    return cached_apps_;
}

bool AppDrawerScanner::HasCachedApps() const noexcept {
    std::lock_guard<std::mutex> lk(scan_mu_);
    return !cached_apps_.empty();
}

struct AppDrawerScanner::CachedIcon {
    DecodedAppIcon image;
    std::unique_ptr<BYTE[]> packed;
    size_t packed_size = 0;

    explicit CachedIcon(DecodedAppIcon icon) : image(std::move(icon)) {}

    static IconPtr Compact(const DecodedAppIcon& source) try {
        const auto bytes = source.pbgra.size();
        if (source.failed || bytes < 4096 || bytes != static_cast<size_t>(source.width) * source.height * 4) return {};
        const auto limit = bytes - bytes / 8;
        auto buffer = std::make_unique_for_overwrite<BYTE[]>(limit);
        size_t written = 0;
        if (render::CompressPixels(source.pbgra.data(), bytes, buffer.get(), limit, written) != ERROR_SUCCESS ||
            !written || written > limit) return {};
        auto entry = std::make_shared<CachedIcon>(DecodedAppIcon{source.app_id, source.width, source.height, {}, false});
        entry->packed = std::make_unique_for_overwrite<BYTE[]>(written);
        std::copy_n(buffer.get(), written, entry->packed.get());
        entry->packed_size = written;
        return entry;
    } catch (const std::bad_alloc&) {
        return {};  // Keep the existing uncompressed image.
    }

    bool Read(DecodedAppIcon& out) const {
        out = image;
        if (!packed) return true;
        out.pbgra.resize(static_cast<size_t>(image.width) * image.height * 4);
        if (render::DecompressPixels(packed.get(), packed_size, out.pbgra.data(), out.pbgra.size())) return true;
        out = {};
        return false;
    }
};

bool AppDrawerScanner::LookupCachedIcon(const std::wstring& app_id, DecodedAppIcon& out_icon) {
    IconPtr entry;
    {
        std::lock_guard<std::mutex> lk(icon_mu_);
        auto it = icon_cpu_cache_.find(app_id);
        if (it == icon_cpu_cache_.end()) return false;
        icon_lru_order_.splice(icon_lru_order_.begin(), icon_lru_order_, it->second.lru_it);
        entry = it->second.icon;
    }
    if (entry->Read(out_icon)) return true;
    // A failed decode must not suppress a fresh extraction or evict a newer icon.
    std::lock_guard<std::mutex> lk(icon_mu_);
    auto it = icon_cpu_cache_.find(app_id);
    if (it != icon_cpu_cache_.end() && it->second.icon == entry) {
        icon_lru_order_.erase(it->second.lru_it);
        icon_cpu_cache_.erase(it);
    }
    return false;
}

void AppDrawerScanner::PutCachedIconLocked(IconPtr icon) {
    const std::wstring key = icon->image.app_id;
    auto it = icon_cpu_cache_.find(key);
    if (it != icon_cpu_cache_.end()) {
        it->second.icon = std::move(icon);
        icon_lru_order_.splice(icon_lru_order_.begin(), icon_lru_order_, it->second.lru_it);
        return;
    }
    while (icon_cpu_cache_.size() >= kMaxCachedIcons && !icon_lru_order_.empty()) {
        const std::wstring victim = icon_lru_order_.back();
        icon_lru_order_.pop_back();
        icon_cpu_cache_.erase(victim);
    }
    icon_lru_order_.push_front(key);
    LruEntry entry;
    entry.icon = std::move(icon);
    entry.lru_it = icon_lru_order_.begin();
    icon_cpu_cache_.emplace(key, std::move(entry));
}

void AppDrawerScanner::RequestIcons(HWND notify_hwnd, UINT notify_msg,
                                    const std::vector<AppIconRequest>& requests, uint32_t icon_px) {
    if (requests.empty()) return;
    std::lock_guard<std::mutex> lk(icon_mu_);
    if (icon_stop_) return;
    icon_notify_hwnd_ = notify_hwnd;
    icon_notify_msg_ = notify_msg;
    icon_px_ = std::clamp<uint32_t>(icon_px, 32u, 96u);

    bool added = false;
    // Insert high-priority items in reverse so the first visible item ends up at queue front.
    for (auto it = requests.rbegin(); it != requests.rend(); ++it) {
        if (!it->high_priority) continue;
        if (it->app_id.empty()) continue;
        if (icon_cpu_cache_.contains(it->app_id) || icon_queued_ids_.contains(it->app_id)) continue;
        icon_queued_ids_.insert(it->app_id);
        icon_queue_.push_front(*it);
        added = true;
    }
    for (const auto& req : requests) {
        if (req.high_priority) continue;
        if (req.app_id.empty()) continue;
        if (icon_cpu_cache_.contains(req.app_id) || icon_queued_ids_.contains(req.app_id)) continue;
        icon_queued_ids_.insert(req.app_id);
        icon_queue_.push_back(req);
        added = true;
    }

    if (added) {
        if (!icon_thread_.joinable()) {
            icon_thread_ = std::thread(&AppDrawerScanner::IconWorkerLoop, this);
        }
        icon_cv_.notify_one();
    }
}

std::vector<DecodedAppIcon> AppDrawerScanner::DrainReadyIcons(size_t max_count) {
    std::vector<DecodedAppIcon> out;
    std::lock_guard<std::mutex> lk(icon_mu_);
    icon_notify_posted_.store(false, std::memory_order_release);
    const size_t n = std::min(max_count, ready_icons_.size());
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        out.push_back(std::move(ready_icons_.front()));
        ready_icons_.pop_front();
    }
    return out;
}

bool AppDrawerScanner::HasReadyIcons() const {
    std::lock_guard<std::mutex> lk(icon_mu_);
    return !ready_icons_.empty();
}

void AppDrawerScanner::ClearIconCache() {
    std::lock_guard<std::mutex> lk(icon_mu_);
    icon_queue_.clear();
    icon_queued_ids_.clear();
    ready_icons_.clear();
    icon_cpu_cache_.clear();
    icon_lru_order_.clear();
    icon_notify_posted_.store(false, std::memory_order_release);
}

void AppDrawerScanner::ScanWorkerLoop() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    for (;;) {
        HWND notify_hwnd = nullptr;
        UINT notify_msg = 0;
        bool load_disk = false;
        {
            std::unique_lock<std::mutex> lk(scan_mu_);
            scan_cv_.wait(lk, [&]() { return scan_stop_ || scan_requested_ || disk_load_requested_; });
            if (scan_stop_) break;
            // The saved catalog first: the drawer can show it while the scan that follows refreshes it.
            if (disk_load_requested_) {
                disk_load_requested_ = false;
                load_disk = true;
            } else {
                scan_requested_ = false;
            }
            notify_hwnd = scan_notify_hwnd_;
            notify_msg = scan_notify_msg_;
        }
        if (load_disk) {
            LoadDiskCacheOnWorker();
            continue;
        }

        auto scanned = ScanInstalledAppsSta(stop_flag_);
        uint32_t gen = 0;
        bool catalog_changed = false;
        std::vector<std::wstring> stale_icons;
        {
            std::lock_guard<std::mutex> lk(scan_mu_);
            if (scan_stop_) break;
            // An app whose shortcut, exe or install time moved may have a new icon: decode it again.
            std::unordered_map<std::wstring, const model::AppDrawerRawItem*> before;
            before.reserve(cached_apps_.size());
            for (const auto& a : cached_apps_) before.emplace(a.app_id, &a);
            catalog_changed = scanned.size() != cached_apps_.size();
            for (const auto& a : scanned) {
                const auto it = before.find(a.app_id);
                if (it == before.end()) {
                    catalog_changed = true;
                    continue;
                }
                const auto& b = *it->second;
                if (b.launch_uri != a.launch_uri || b.target_path != a.target_path || b.shortcut_path != a.shortcut_path ||
                    b.installed_utc != a.installed_utc) {
                    stale_icons.push_back(a.app_id);
                    catalog_changed = true;
                } else if (b.display_name != a.display_name || b.aumid != a.aumid || b.start_menu_folder != a.start_menu_folder ||
                           b.is_uwp != a.is_uwp) {
                    catalog_changed = true;
                }
            }
            if (!scanned.empty() || cached_apps_.empty()) cached_apps_ = std::move(scanned);
            else catalog_changed = false;   // a failed scan never wipes a good catalog
            cache_tick_ms_ = GetTickCount64();
            gen = scan_generation_.fetch_add(1, std::memory_order_acq_rel) + 1u;
            if (!scan_requested_) {
                scanning_.store(false, std::memory_order_release);
            }
        }
        if (!stale_icons.empty()) {
            std::lock_guard<std::mutex> lk(icon_mu_);
            for (const auto& id : stale_icons) {
                if (auto it = icon_cpu_cache_.find(id); it != icon_cpu_cache_.end()) {
                    icon_lru_order_.erase(it->second.lru_it);
                    icon_cpu_cache_.erase(it);
                }
            }
        }

        if (notify_hwnd && notify_msg != 0 && IsWindow(notify_hwnd)) {
            PostMessageW(notify_hwnd, notify_msg, static_cast<WPARAM>(gen), 0);
        }
        if (catalog_changed) SaveDiskCache();
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

void AppDrawerScanner::UseDiskCache(std::wstring path) {
    if (path.empty()) return;
    std::lock_guard<std::mutex> lk(scan_mu_);
    if (scan_stop_ || !disk_path_.empty()) return;
    disk_path_ = std::move(path);
    disk_load_requested_ = true;
    if (!scan_thread_.joinable()) {
        scan_thread_ = std::thread(&AppDrawerScanner::ScanWorkerLoop, this);
    }
    scan_cv_.notify_one();
}

void AppDrawerScanner::LoadDiskCacheOnWorker() {
    std::wstring path;
    {
        std::lock_guard<std::mutex> lk(scan_mu_);
        path = disk_path_;
    }
    AppCatalogDiskCache disk;
    if (path.empty() || !ReadAppCatalogCacheFile(path, disk) || disk.apps.empty()) return;
    // Publish immediately, oldest first to preserve the on-disk MRU order.
    std::vector<IconPtr> icons;
    icons.reserve(disk.icons.size());
    for (auto it = disk.icons.rbegin(); it != disk.icons.rend(); ++it) {
        if (stop_flag_.load(std::memory_order_acquire)) return;
        icons.push_back(std::make_shared<CachedIcon>(std::move(*it)));
    }
    HWND notify_hwnd = nullptr;
    UINT notify_msg = 0;
    uint32_t gen = 0;
    {
        std::scoped_lock lk(scan_mu_, icon_mu_);
        if (scan_stop_ || !cached_apps_.empty()) return;   // a scan got there first: it is newer
        for (const auto& icon : icons)
            if (!icon_cpu_cache_.contains(icon->image.app_id)) PutCachedIconLocked(icon);
        cached_apps_ = std::move(disk.apps);
        cache_tick_ms_ = 0;   // stale by definition: the next RequestScan still refreshes it
        gen = scan_generation_.fetch_add(1, std::memory_order_acq_rel) + 1u;
        notify_hwnd = scan_notify_hwnd_;
        notify_msg = scan_notify_msg_;
    }
    if (notify_hwnd && notify_msg != 0 && IsWindow(notify_hwnd)) {
        PostMessageW(notify_hwnd, notify_msg, static_cast<WPARAM>(gen), 0);
    }
    // The drawer can already read the originals. A refresh, eviction or new
    // extraction during compression must win over the previous disk image.
    for (auto& icon : icons) {
        if (stop_flag_.load(std::memory_order_acquire)) return;
        auto raw = std::move(icon);
        auto packed = CachedIcon::Compact(raw->image);
        if (!packed) continue;
        std::lock_guard<std::mutex> lk(icon_mu_);
        auto it = icon_cpu_cache_.find(raw->image.app_id);
        if (it != icon_cpu_cache_.end() && it->second.icon == raw) it->second.icon = std::move(packed);
    }
}

void AppDrawerScanner::SaveDiskCache() {
    AppCatalogDiskCache snapshot;
    std::wstring path;
    {
        std::lock_guard<std::mutex> lk(scan_mu_);
        if (disk_path_.empty() || cached_apps_.empty()) return;
        path = disk_path_;
        snapshot.apps = cached_apps_;
    }
    icons_dirty_.store(false, std::memory_order_release);
    std::vector<IconPtr> icons;
    {
        std::unordered_set<std::wstring> listed;
        listed.reserve(snapshot.apps.size());
        for (const auto& a : snapshot.apps) listed.insert(a.app_id);
        std::lock_guard<std::mutex> lk(icon_mu_);
        icons.reserve(icon_cpu_cache_.size());
        for (const auto& id : icon_lru_order_) {
            const auto it = icon_cpu_cache_.find(id);
            if (it == icon_cpu_cache_.end() || it->second.icon->image.failed || !listed.contains(id)) continue;
            icons.push_back(it->second.icon);
        }
    }
    std::lock_guard<std::mutex> lk(save_mu_);
    snapshot.icons.reserve(icons.size());
    for (const auto& icon : icons) {
        DecodedAppIcon decoded;
        if (icon->Read(decoded)) snapshot.icons.push_back(std::move(decoded));
    }
    WriteAppCatalogCacheFile(path, snapshot);
}

void AppDrawerScanner::IconWorkerLoop() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    for (;;) {
        AppIconRequest req;
        HWND notify_hwnd = nullptr;
        UINT notify_msg = 0;
        uint32_t px = 64;
        {
            std::unique_lock<std::mutex> lk(icon_mu_);
            icon_cv_.wait(lk, [&]() { return icon_stop_ || !icon_queue_.empty(); });
            if (icon_stop_) break;
            req = std::move(icon_queue_.front());
            icon_queue_.pop_front();
            icon_queued_ids_.erase(req.app_id);
            if (icon_cpu_cache_.contains(req.app_id)) continue;
            notify_hwnd = icon_notify_hwnd_;
            notify_msg = icon_notify_msg_;
            px = icon_px_;
        }

        DecodedAppIcon decoded = ExtractIconSta(req, px);
        auto cached = CachedIcon::Compact(decoded);
        if (!cached) cached = std::make_shared<CachedIcon>(decoded);
        bool should_post = false;
        bool drained = false;
        {
            std::lock_guard<std::mutex> lk(icon_mu_);
            if (icon_stop_) break;
            if (!decoded.failed) icons_dirty_.store(true, std::memory_order_release);
            PutCachedIconLocked(std::move(cached));
            ready_icons_.push_back(std::move(decoded));
            if (notify_hwnd && notify_msg != 0 &&
                !icon_notify_posted_.exchange(true, std::memory_order_acq_rel)) {
                should_post = true;
            }
            drained = icon_queue_.empty();
        }
        if (should_post && IsWindow(notify_hwnd)) {
            PostMessageW(notify_hwnd, notify_msg, 0, 0);
        }
        // Once a batch is decoded, keep it for the next start (one write per batch, never per icon).
        if (drained && icons_dirty_.load(std::memory_order_acquire)) SaveDiskCache();
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

std::vector<model::AppDrawerRawItem> AppDrawerScanner::ScanInstalledAppsSta(const std::atomic<bool>& stop_flag) {
    std::vector<model::AppDrawerRawItem> out;
    const StartMenuIndex sm_index = BuildStartMenuIndexSta(stop_flag);
    if (stop_flag.load(std::memory_order_acquire)) return out;

    std::unordered_set<std::wstring> seen_ids;
    std::unordered_set<std::wstring> seen_names;
    std::unordered_set<std::wstring> seen_targets;

    ComPtr<IShellItem> apps_folder;
    if (SUCCEEDED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&apps_folder))) &&
        apps_folder) {
        ComPtr<IEnumShellItems> enumerator;
        if (SUCCEEDED(apps_folder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&enumerator))) && enumerator) {
            for (;;) {
                if (stop_flag.load(std::memory_order_acquire) || out.size() >= kMaxScannedApps) break;
                ComPtr<IShellItem> item;
                ULONG fetched = 0;
                if (enumerator->Next(1, &item, &fetched) != S_OK || !item) break;

                PWSTR display_raw = nullptr;
                PWSTR parsing_raw = nullptr;
                const HRESULT hr_disp = item->GetDisplayName(SIGDN_NORMALDISPLAY, &display_raw);
                const HRESULT hr_parse = item->GetDisplayName(SIGDN_PARENTRELATIVEPARSING, &parsing_raw);
                std::wstring display = (SUCCEEDED(hr_disp) && display_raw) ? std::wstring(display_raw) : std::wstring{};
                std::wstring parsing = (SUCCEEDED(hr_parse) && parsing_raw) ? std::wstring(parsing_raw) : std::wstring{};
                if (display_raw) CoTaskMemFree(display_raw);
                if (parsing_raw) CoTaskMemFree(parsing_raw);

                if (display.empty() || parsing.empty()) continue;

                std::wstring target_path;
                bool host_env_uwp = false;
                ComPtr<IShellItem2> item2;
                if (SUCCEEDED(item.As(&item2)) && item2) {
                    PWSTR target_raw = nullptr;
                    if (SUCCEEDED(item2->GetString(kPkeyLinkTargetParsingPath, &target_raw)) && target_raw) {
                        target_path = target_raw;
                        CoTaskMemFree(target_raw);
                    }
                    ULONG host_env = 0;
                    if (SUCCEEDED(item2->GetUInt32(kPkeyAppUserModelHostEnvironment, &host_env)) && host_env != 0) {
                        host_env_uwp = true;
                    }
                }

                if (target_path.empty() && IsLocalFilePath(parsing)) {
                    target_path = parsing;
                }

                // Match against Start Menu .lnk index to enrich folder hint, shortcut path, target, & mtime.
                const StartMenuShortcutInfo* sm_match = nullptr;
                if (!target_path.empty()) {
                    const std::wstring norm_t = model::NormalizeAppId(target_path);
                    if (auto it = sm_index.by_target.find(norm_t); it != sm_index.by_target.end()) {
                        sm_match = &sm_index.entries[it->second];
                    }
                }
                if (!sm_match) {
                    const std::wstring low_d = ToLowerW(display);
                    if (auto it = sm_index.by_name.find(low_d); it != sm_index.by_name.end()) {
                        sm_match = &sm_index.entries[it->second];
                    }
                }

                std::wstring shortcut_path;
                std::wstring start_menu_folder;
                int64_t installed_utc = 0;
                if (sm_match) {
                    shortcut_path = sm_match->shortcut_path;
                    start_menu_folder = sm_match->start_menu_folder;
                    if (target_path.empty() && !sm_match->target_path.empty()) {
                        target_path = sm_match->target_path;
                    }
                    installed_utc = sm_match->mtime_utc;
                }
                if (!target_path.empty()) {
                    installed_utc = std::max(installed_utc, QueryLocalFileMtimeUtc(target_path));
                }

                if (model::IsAppDrawerNoise(display, target_path)) continue;

                const std::wstring low_target = ToLowerW(target_path);
                const bool in_windows_apps = (low_target.find(L"\\windowsapps\\") != std::wstring::npos);
                const bool has_real_win32_exe = !target_path.empty() && !in_windows_apps && LocalFileExists(target_path);
                const bool is_uwp = host_env_uwp || in_windows_apps ||
                                    (!has_real_win32_exe && parsing.find(L'!') != std::wstring::npos);

                const std::wstring app_id = model::NormalizeAppId(parsing);
                if (app_id.empty() || !seen_ids.insert(app_id).second) continue;

                const std::wstring low_name = ToLowerW(display);
                if (!seen_names.insert(low_name).second) continue;
                if (!low_target.empty()) {
                    seen_targets.insert(model::NormalizeAppId(target_path));
                }

                model::AppDrawerRawItem raw;
                raw.app_id = app_id;
                raw.display_name = std::move(display);
                raw.launch_uri = L"shell:AppsFolder\\" + parsing;
                raw.aumid = std::move(parsing);
                raw.target_path = std::move(target_path);
                raw.shortcut_path = std::move(shortcut_path);
                raw.start_menu_folder = std::move(start_menu_folder);
                raw.installed_utc = installed_utc;
                raw.is_uwp = is_uwp;
                out.push_back(std::move(raw));
            }
        }
    }

    // Supplement with valid Start Menu .lnk entries pointing to real local .exe not seen in AppsFolder.
    for (const auto& sm : sm_index.entries) {
        if (stop_flag.load(std::memory_order_acquire) || out.size() >= kMaxScannedApps) break;
        if (sm.display_name.empty() || sm.target_path.empty() || !EndsWithI(sm.target_path, L".exe")) continue;
        if (!LocalFileExists(sm.target_path)) continue;
        if (model::IsAppDrawerNoise(sm.display_name, sm.target_path)) continue;

        const std::wstring norm_target = model::NormalizeAppId(sm.target_path);
        const std::wstring low_name = ToLowerW(sm.display_name);
        if (seen_targets.contains(norm_target) || seen_names.contains(low_name)) continue;
        if (!seen_ids.insert(norm_target).second) continue;
        seen_targets.insert(norm_target);
        seen_names.insert(low_name);

        model::AppDrawerRawItem raw;
        raw.app_id = norm_target;
        raw.display_name = sm.display_name;
        raw.launch_uri = !sm.shortcut_path.empty() ? sm.shortcut_path : sm.target_path;
        raw.target_path = sm.target_path;
        raw.shortcut_path = sm.shortcut_path;
        raw.start_menu_folder = sm.start_menu_folder;
        raw.installed_utc = sm.mtime_utc;
        raw.is_uwp = false;
        out.push_back(std::move(raw));
    }

    return out;
}

DecodedAppIcon AppDrawerScanner::ExtractIconSta(const AppIconRequest& req, uint32_t icon_px) {
    DecodedAppIcon out;
    out.app_id = req.app_id;

    // 1. Primary path: shell:AppsFolder\<AUMID> (or .lnk/.exe launch_uri).
    // For Win32 apps, ICONONLY gives crisp transparent icons; for UWP apps, BIGGERSIZEOK gives crisp Store icons.
    if (!req.launch_uri.empty()) {
        if (req.is_uwp) {
            if (TryExtractShellItemImage(req.launch_uri, icon_px, false, out.width, out.height, out.pbgra) ||
                TryExtractShellItemImage(req.launch_uri, icon_px, true, out.width, out.height, out.pbgra)) {
                return out;
            }
        } else {
            if (TryExtractShellItemImage(req.launch_uri, icon_px, true, out.width, out.height, out.pbgra) ||
                TryExtractShellItemImage(req.launch_uri, icon_px, false, out.width, out.height, out.pbgra)) {
                return out;
            }
        }
    }

    // 2. Fallback: shortcut .lnk or resolved .exe target.
    if (!req.shortcut_path.empty() &&
        TryExtractShellItemImage(req.shortcut_path, icon_px, true, out.width, out.height, out.pbgra)) {
        return out;
    }
    if (!req.target_path.empty()) {
        if (TryExtractShellItemImage(req.target_path, icon_px, true, out.width, out.height, out.pbgra)) {
            return out;
        }
        if (TryExtractShFileIcon(req.target_path, out.width, out.height, out.pbgra)) {
            return out;
        }
    }

    out.failed = true;
    return out;
}

} // namespace pulse::desktop::overlays
