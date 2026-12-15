// app_catalog_disk_cache.cpp - see the header. Little-endian: "PDAC", version, the apps, then the icons.
#include "host/overlays/app_catalog_disk_cache.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstring>

namespace pulse::desktop::overlays {
namespace {

constexpr uint32_t kMagic = 0x43414450u;   // "PDAC"
constexpr uint32_t kMaxStringChars = 4096;
constexpr uint64_t kMaxFileBytes = 96ull * 1024 * 1024;

class Writer {
public:
    void U8(uint8_t v) { bytes_.push_back(v); }
    void U32(uint32_t v) { for (int i = 0; i < 4; ++i) bytes_.push_back(static_cast<uint8_t>(v >> (8 * i))); }
    void I64(int64_t v) {
        const auto u = static_cast<uint64_t>(v);
        for (int i = 0; i < 8; ++i) bytes_.push_back(static_cast<uint8_t>(u >> (8 * i)));
    }
    void Str(const std::wstring& s) {
        const uint32_t n = static_cast<uint32_t>(std::min<size_t>(s.size(), kMaxStringChars));
        U32(n);
        for (uint32_t i = 0; i < n; ++i) {
            const auto c = static_cast<uint16_t>(s[i]);
            bytes_.push_back(static_cast<uint8_t>(c));
            bytes_.push_back(static_cast<uint8_t>(c >> 8));
        }
    }
    void Raw(const uint8_t* p, size_t n) { bytes_.insert(bytes_.end(), p, p + n); }
    std::vector<uint8_t> Take() { return std::move(bytes_); }
private:
    std::vector<uint8_t> bytes_;
};

class Reader {
public:
    Reader(const uint8_t* p, size_t n) : p_(p), n_(n) {}
    bool U8(uint8_t& v) {
        if (n_ - at_ < 1) return false;
        v = p_[at_++];
        return true;
    }
    bool U32(uint32_t& v) {
        if (n_ - at_ < 4) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(p_[at_ + i]) << (8 * i);
        at_ += 4;
        return true;
    }
    bool I64(int64_t& v) {
        if (n_ - at_ < 8) return false;
        uint64_t u = 0;
        for (int i = 0; i < 8; ++i) u |= static_cast<uint64_t>(p_[at_ + i]) << (8 * i);
        at_ += 8;
        v = static_cast<int64_t>(u);
        return true;
    }
    bool Str(std::wstring& s) {
        uint32_t len = 0;
        if (!U32(len) || len > kMaxStringChars || (n_ - at_) / 2 < len) return false;
        s.resize(len);
        for (uint32_t i = 0; i < len; ++i)
            s[i] = static_cast<wchar_t>(static_cast<uint16_t>(p_[at_ + 2 * i]) | (static_cast<uint16_t>(p_[at_ + 2 * i + 1]) << 8));
        at_ += static_cast<size_t>(len) * 2;
        return true;
    }
    bool Raw(std::vector<uint8_t>& out, size_t n) {
        if (n_ - at_ < n) return false;
        out.assign(p_ + at_, p_ + at_ + n);
        at_ += n;
        return true;
    }
    bool AtEnd() const noexcept { return at_ == n_; }
private:
    const uint8_t* p_;
    size_t n_;
    size_t at_ = 0;
};

} // namespace

std::vector<uint8_t> EncodeAppCatalogCache(const AppCatalogDiskCache& cache) {
    Writer w;
    w.U32(kMagic);
    w.U32(kAppCatalogCacheVersion);
    const size_t apps = std::min(cache.apps.size(), kAppCatalogCacheMaxApps);
    w.U32(static_cast<uint32_t>(apps));
    for (size_t i = 0; i < apps; ++i) {
        const auto& a = cache.apps[i];
        w.Str(a.app_id);
        w.Str(a.display_name);
        w.Str(a.launch_uri);
        w.Str(a.aumid);
        w.Str(a.target_path);
        w.Str(a.shortcut_path);
        w.Str(a.start_menu_folder);
        w.I64(a.installed_utc);
        w.U8(a.is_uwp ? 1 : 0);
    }
    std::vector<const DecodedAppIcon*> icons;
    for (const auto& icon : cache.icons) {
        if (icons.size() >= kAppCatalogCacheMaxIcons) break;
        if (icon.failed || icon.app_id.empty() || !icon.width || !icon.height || icon.width > kAppCatalogCacheMaxIconPx ||
            icon.height > kAppCatalogCacheMaxIconPx || icon.pbgra.size() != static_cast<size_t>(icon.width) * icon.height * 4u)
            continue;
        icons.push_back(&icon);
    }
    w.U32(static_cast<uint32_t>(icons.size()));
    for (const auto* icon : icons) {
        w.Str(icon->app_id);
        w.U32(icon->width);
        w.U32(icon->height);
        w.Raw(icon->pbgra.data(), icon->pbgra.size());
    }
    return w.Take();
}

bool DecodeAppCatalogCache(const uint8_t* data, size_t size, AppCatalogDiskCache& out) {
    out = {};
    if (!data) return false;
    Reader r(data, size);
    uint32_t magic = 0, version = 0, apps = 0, icons = 0;
    if (!r.U32(magic) || magic != kMagic || !r.U32(version) || version != kAppCatalogCacheVersion) return false;
    if (!r.U32(apps) || apps > kAppCatalogCacheMaxApps) return false;
    AppCatalogDiskCache c;
    c.apps.resize(apps);
    for (auto& a : c.apps) {
        uint8_t uwp = 0;
        if (!r.Str(a.app_id) || !r.Str(a.display_name) || !r.Str(a.launch_uri) || !r.Str(a.aumid) || !r.Str(a.target_path) ||
            !r.Str(a.shortcut_path) || !r.Str(a.start_menu_folder) || !r.I64(a.installed_utc) || !r.U8(uwp) || uwp > 1 ||
            a.app_id.empty())
            return false;
        a.is_uwp = uwp != 0;
    }
    if (!r.U32(icons) || icons > kAppCatalogCacheMaxIcons) return false;
    c.icons.resize(icons);
    for (auto& icon : c.icons) {
        if (!r.Str(icon.app_id) || icon.app_id.empty() || !r.U32(icon.width) || !r.U32(icon.height) || !icon.width || !icon.height ||
            icon.width > kAppCatalogCacheMaxIconPx || icon.height > kAppCatalogCacheMaxIconPx ||
            !r.Raw(icon.pbgra, static_cast<size_t>(icon.width) * icon.height * 4u))
            return false;
    }
    if (!r.AtEnd()) return false;
    out = std::move(c);
    return true;
}

bool ReadAppCatalogCacheFile(const std::wstring& path, AppCatalogDiskCache& out) {
    out = {};
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    std::vector<uint8_t> bytes;
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 0 && static_cast<uint64_t>(size.QuadPart) <= kMaxFileBytes;
    if (ok) {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        size_t got = 0;
        while (ok && got < bytes.size()) {
            DWORD n = 0;
            const DWORD want = static_cast<DWORD>(std::min<size_t>(bytes.size() - got, 1u << 24));
            ok = ReadFile(f, bytes.data() + got, want, &n, nullptr) && n > 0;
            got += n;
        }
    }
    CloseHandle(f);
    return ok && DecodeAppCatalogCache(bytes.data(), bytes.size(), out);
}

bool WriteAppCatalogCacheFile(const std::wstring& path, const AppCatalogDiskCache& cache) {
    if (path.empty()) return false;
    const std::vector<uint8_t> bytes = EncodeAppCatalogCache(cache);
    const std::wstring tmp = path + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";   // two hosts never share one
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    size_t put = 0;
    while (ok && put < bytes.size()) {
        DWORD n = 0;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(bytes.size() - put, 1u << 24));
        ok = WriteFile(f, bytes.data() + put, want, &n, nullptr) && n == want;
        put += n;
    }
    ok = ok && FlushFileBuffers(f);
    CloseHandle(f);
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

} // namespace pulse::desktop::overlays
