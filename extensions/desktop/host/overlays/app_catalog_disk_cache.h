// app_catalog_disk_cache.h - The 应用程序 drawer's catalog and decoded icons on disk, so a restarted host (an
// update of the extension, a sign-in) opens the drawer at once instead of scanning and decoding from nothing.
// A small versioned binary file; anything unexpected in it reads as "no cache".
#pragma once
#include "host/model/app_drawer_catalog.h"
#include "host/overlays/app_drawer_scanner.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pulse::desktop::overlays {

struct AppCatalogDiskCache {
    std::vector<model::AppDrawerRawItem> apps;
    std::vector<DecodedAppIcon> icons;   // most recently used first
};

inline constexpr uint32_t kAppCatalogCacheVersion = 1;
inline constexpr size_t kAppCatalogCacheMaxApps = 1500;
inline constexpr size_t kAppCatalogCacheMaxIcons = 640;
inline constexpr uint32_t kAppCatalogCacheMaxIconPx = 128;

std::vector<uint8_t> EncodeAppCatalogCache(const AppCatalogDiskCache& cache);
bool DecodeAppCatalogCache(const uint8_t* data, size_t size, AppCatalogDiskCache& out);

// Whole-file read; the write goes to a temporary next to it and replaces the old one in one step.
bool ReadAppCatalogCacheFile(const std::wstring& path, AppCatalogDiskCache& out);
bool WriteAppCatalogCacheFile(const std::wstring& path, const AppCatalogDiskCache& cache);

} // namespace pulse::desktop::overlays
