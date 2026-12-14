// app_catalog_cache_test.cpp - the 应用程序 drawer's disk cache: the file format (round trip, every way a file
// can be broken), and the scanner showing a saved catalog and its icons without scanning. `--bench` also times
// what the drawer used to wait for after a restart (a real Start menu scan and the first screen of icons, read
// only) against reading the cache back.
#include "host/overlays/app_catalog_disk_cache.h"
#include "host/overlays/app_drawer_scanner.h"

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

using namespace pulse::desktop;
using namespace pulse::desktop::overlays;

namespace {

int g_failed = 0, g_total = 0;
void Check(bool ok, const char* name) {
    ++g_total;
    if (!ok) ++g_failed;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
}

double NowMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

model::AppDrawerRawItem App(int i) {
    model::AppDrawerRawItem a;
    a.app_id = L"app." + std::to_wstring(i);
    a.display_name = L"应用 " + std::to_wstring(i);
    a.launch_uri = L"shell:AppsFolder\\Fixture.App" + std::to_wstring(i);
    a.aumid = L"Fixture.App" + std::to_wstring(i);
    a.target_path = i % 2 ? L"C:\\Program Files\\Fixture\\app" + std::to_wstring(i) + L".exe" : L"";
    a.shortcut_path = L"";
    a.start_menu_folder = i % 3 ? L"Fixture" : L"";
    a.installed_utc = 1700000000 + i;
    a.is_uwp = i % 2 == 0;
    return a;
}

DecodedAppIcon Icon(const std::wstring& id, uint32_t px, uint8_t seed) {
    DecodedAppIcon icon;
    icon.app_id = id;
    icon.width = icon.height = px;
    icon.pbgra.resize(static_cast<size_t>(px) * px * 4);
    for (size_t i = 0; i < icon.pbgra.size(); ++i) icon.pbgra[i] = static_cast<uint8_t>(i * 7 + seed);
    return icon;
}

bool SameApps(const std::vector<model::AppDrawerRawItem>& a, const std::vector<model::AppDrawerRawItem>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const auto& x = a[i];
        const auto& y = b[i];
        if (x.app_id != y.app_id || x.display_name != y.display_name || x.launch_uri != y.launch_uri || x.aumid != y.aumid ||
            x.target_path != y.target_path || x.shortcut_path != y.shortcut_path || x.start_menu_folder != y.start_menu_folder ||
            x.installed_utc != y.installed_utc || x.is_uwp != y.is_uwp)
            return false;
    }
    return true;
}

template <class Pred>
bool WaitFor(Pred pred, double ms) {
    const double until = NowMs() + ms;
    while (!pred()) {
        if (NowMs() > until) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

} // namespace

int main(int argc, char** argv) {
    const bool bench = argc > 1 && std::string(argv[1]) == "--bench";
    std::error_code ec;
    const auto dir = std::filesystem::temp_directory_path() / (L"pulse-app-catalog-test-" + std::to_wstring(GetCurrentProcessId()));
    std::filesystem::create_directories(dir, ec);

    // 1. The format.
    AppCatalogDiskCache cache;
    for (int i = 0; i < 5; ++i) cache.apps.push_back(App(i));
    cache.icons = {Icon(L"app.0", 64, 1), Icon(L"app.3", 96, 2)};
    DecodedAppIcon failed = Icon(L"app.4", 64, 3);
    failed.failed = true;
    DecodedAppIcon torn = Icon(L"app.1", 64, 4);
    torn.pbgra.resize(10);
    cache.icons.push_back(failed);
    cache.icons.push_back(torn);
    const auto bytes = EncodeAppCatalogCache(cache);
    AppCatalogDiskCache back;
    Check(DecodeAppCatalogCache(bytes.data(), bytes.size(), back) && SameApps(back.apps, cache.apps),
          "format: every app field comes back");
    Check(back.icons.size() == 2 && back.icons[0].app_id == L"app.0" && back.icons[0].pbgra == cache.icons[0].pbgra &&
              back.icons[1].width == 96 && back.icons[1].pbgra == cache.icons[1].pbgra,
          "format: decoded icons come back bit for bit, in their order; failed and torn ones are not kept");
    {
        bool all_short_rejected = true;
        for (size_t n = 0; n < bytes.size(); n += std::max<size_t>(1, bytes.size() / 211)) {
            AppCatalogDiskCache c;
            if (DecodeAppCatalogCache(bytes.data(), n, c) || !c.apps.empty()) all_short_rejected = false;
        }
        Check(all_short_rejected, "format: a file cut short anywhere reads as no cache");
        auto extra = bytes;
        extra.push_back(0);
        AppCatalogDiskCache c;
        Check(!DecodeAppCatalogCache(extra.data(), extra.size(), c), "format: trailing bytes are refused");
        auto magic = bytes;
        magic[0] ^= 0xFF;
        Check(!DecodeAppCatalogCache(magic.data(), magic.size(), c), "format: another file's magic is refused");
        auto version = bytes;
        version[4] = static_cast<uint8_t>(kAppCatalogCacheVersion + 1);
        Check(!DecodeAppCatalogCache(version.data(), version.size(), c), "format: another version is refused");
        AppCatalogDiskCache huge;
        huge.apps.push_back(App(0));
        huge.icons.push_back(Icon(L"app.0", kAppCatalogCacheMaxIconPx + 1, 5));
        const auto hb = EncodeAppCatalogCache(huge);
        Check(DecodeAppCatalogCache(hb.data(), hb.size(), c) && c.icons.empty(), "format: an icon over the size limit is not written");
    }
    const std::wstring path = (dir / L"catalog.cache").wstring();
    {
        AppCatalogDiskCache c;
        const bool wrote = WriteAppCatalogCacheFile(path, cache);
        size_t leftovers = 0;
        for (const auto& e : std::filesystem::directory_iterator(dir, ec))
            if (e.path().extension() == L".tmp") ++leftovers;
        Check(wrote && leftovers == 0 && ReadAppCatalogCacheFile(path, c) && SameApps(c.apps, cache.apps) && c.icons.size() == 2,
              "file: written in one replace (no temporary left) and read back");
        Check(!ReadAppCatalogCacheFile((dir / L"missing.cache").wstring(), c) && c.apps.empty(), "file: none there reads as no cache");
    }

    // 2. The scanner: a saved catalog is there, with its icons, before (and without) any scan.
    {
        AppDrawerScanner scanner;
        const double t0 = NowMs();
        scanner.UseDiskCache(path);
        const bool loaded = WaitFor([&] { return scanner.HasCachedApps(); }, 3000);
        const double load_ms = NowMs() - t0;
        DecodedAppIcon i0, i3, i1;
        Check(loaded && SameApps(scanner.CachedApps(), cache.apps) && !scanner.IsScanning() && scanner.ScanGeneration() == 1,
              "scanner: the saved apps are its catalog without a scan");
        Check(scanner.LookupCachedIcon(L"app.0", i0) && i0.pbgra == cache.icons[0].pbgra && scanner.LookupCachedIcon(L"app.3", i3) &&
                  !scanner.LookupCachedIcon(L"app.1", i1),
              "scanner: the saved icons are in its icon cache, nothing else");
        std::printf("       loaded %zu apps from disk in %.1f ms\n", cache.apps.size(), load_ms);
        AppIconRequest next;
        next.app_id = L"app.1";
        wchar_t self[MAX_PATH]{};
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        next.target_path = self;
        scanner.RequestIcons(nullptr, 0, {next}, 64);
        const bool ready = WaitFor([&] { return scanner.HasReadyIcons(); }, 5000);
        const auto decoded = scanner.DrainReadyIcons();
        Check(ready && decoded.size() == 1 && !decoded[0].failed && !decoded[0].pbgra.empty() &&
                  scanner.LookupCachedIcon(next.app_id, i1) && i1.pbgra == decoded[0].pbgra,
              "scanner: a freshly extracted icon and its cached copy have identical pixels");
        scanner.Stop();
        AppCatalogDiskCache saved;
        const auto matches = [&](const DecodedAppIcon& expected) {
            for (const auto& icon : saved.icons)
                if (icon.app_id == expected.app_id)
                    return icon.width == expected.width && icon.height == expected.height && icon.pbgra == expected.pbgra;
            return false;
        };
        Check(ReadAppCatalogCacheFile(path, saved) && saved.icons.size() == 3 && matches(cache.icons[0]) &&
                  matches(cache.icons[1]) && matches(i1),
              "scanner: saving preserves both restored and newly extracted pixels in the original disk format");
        scanner.ClearIconCache();
        Check(!scanner.LookupCachedIcon(L"app.0", i0) && !scanner.LookupCachedIcon(next.app_id, i1),
              "scanner: clearing removes restored and new icons");
    }
    {
        AppCatalogDiskCache batch;
        for (int i = 0; i < 64; ++i) {
            batch.apps.push_back(App(i));
            batch.icons.push_back(Icon(batch.apps.back().app_id, 96, static_cast<uint8_t>(i)));
        }
        uint32_t seed = 17;
        for (auto& byte : batch.icons.front().pbgra) {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            byte = static_cast<uint8_t>(seed);
        }
        AppDrawerScanner scanner;
        const auto batch_path = (dir / L"batch.cache").wstring();
        Check(WriteAppCatalogCacheFile(batch_path, batch), "scanner: write a mixed icon batch");
        scanner.UseDiskCache(batch_path);
        DecodedAppIcon restored;
        Check(WaitFor([&] { return scanner.HasCachedApps(); }, 3000) &&
                  scanner.LookupCachedIcon(L"app.0", restored) && restored.pbgra == batch.icons.front().pbgra,
              "scanner: a detailed icon is immediately usable during background compression");
        scanner.ClearIconCache();
        scanner.Stop();
        bool empty = true;
        for (const auto& icon : batch.icons) if (scanner.LookupCachedIcon(icon.app_id, restored)) empty = false;
        Check(empty, "scanner: pending work never republishes an invalidated icon");
    }
    {
        const std::wstring broken = (dir / L"broken.cache").wstring();
        auto cut = bytes;
        cut.resize(cut.size() / 2);
        if (HANDLE f = CreateFileW(broken.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr); f != INVALID_HANDLE_VALUE) {
            DWORD n = 0;
            WriteFile(f, cut.data(), static_cast<DWORD>(cut.size()), &n, nullptr);
            CloseHandle(f);
        }
        AppDrawerScanner scanner;
        scanner.UseDiskCache(broken);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        Check(!scanner.HasCachedApps(), "scanner: a broken file is ignored (the drawer scans as before)");
        scanner.Stop();
    }

    if (bench) {
        // The wait after a restart before this change: a real Start menu scan and the first screen of icons (48, as
        // the drawer asks for them), then the same catalog and icons read back from the cache.
        AppDrawerScanner cold;
        double t0 = NowMs();
        cold.RequestScan(nullptr, 0, false);
        WaitFor([&] { return !cold.IsScanning() && cold.HasCachedApps(); }, 60000);
        const double scan_ms = NowMs() - t0;
        const auto apps = cold.CachedApps();
        std::vector<AppIconRequest> reqs;
        for (size_t i = 0; i < apps.size() && reqs.size() < 48; ++i) {
            AppIconRequest r;
            r.app_id = apps[i].app_id;
            r.launch_uri = apps[i].launch_uri;
            r.target_path = apps[i].target_path;
            r.shortcut_path = apps[i].shortcut_path;
            r.is_uwp = apps[i].is_uwp;
            reqs.push_back(std::move(r));
        }
        t0 = NowMs();
        cold.RequestIcons(nullptr, 0, reqs, 96);
        WaitFor([&] {
            DecodedAppIcon d;
            for (const auto& r : reqs) if (!cold.LookupCachedIcon(r.app_id, d)) return false;
            return true;
        }, 60000);
        const double icons_ms = NowMs() - t0;
        AppCatalogDiskCache real;
        real.apps = apps;
        for (const auto& r : reqs) {
            DecodedAppIcon d;
            if (cold.LookupCachedIcon(r.app_id, d) && !d.failed) real.icons.push_back(std::move(d));
        }
        cold.Stop();
        const std::wstring real_path = (dir / L"real.cache").wstring();
        WriteAppCatalogCacheFile(real_path, real);
        AppDrawerScanner warm;
        t0 = NowMs();
        warm.UseDiskCache(real_path);
        WaitFor([&] { return warm.HasCachedApps(); }, 10000);
        DecodedAppIcon d;
        WaitFor([&] { return reqs.empty() || warm.LookupCachedIcon(reqs.back().app_id, d); }, 10000);
        const double warm_ms = NowMs() - t0;
        std::printf("       bench: before - scan %zu apps %.0f ms + first 48 icons %.0f ms = %.0f ms; after - cache (%zu icons, %.1f MB) %.1f ms\n",
                    apps.size(), scan_ms, icons_ms, scan_ms + icons_ms, real.icons.size(),
                    static_cast<double>(std::filesystem::file_size(real_path, ec)) / 1048576.0, warm_ms);
        warm.Stop();
    }

    std::filesystem::remove_all(dir, ec);
    std::printf("App catalog cache: %d cases, %d failures\n", g_total, g_failed);
    return g_failed ? 1 : 0;
}
