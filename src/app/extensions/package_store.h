#pragma once
#include "manifest.h"
#include "package_revision.h"
#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::extensions {
inline constexpr size_t kMaxStorePackages = 32;
inline constexpr size_t kMaxStoreRegistryBytes = 64 * 1024;
inline constexpr size_t kMaxIconAssetBytes = 128 * 1024;
inline constexpr size_t kMaxWallpaperAssetBytes = 16 * 1024 * 1024;
inline constexpr size_t kMaxTotalVisualAssetsBytes = 64 * 1024 * 1024;
inline constexpr size_t kMaxVisualAssetFiles = 512;

inline constexpr std::array<std::string_view, 1> kIconAssetExtensions = {".svg"};
inline constexpr std::array<std::string_view, 4> kWallpaperAssetExtensions = {".png", ".jpg", ".jpeg", ".webp"};
inline constexpr std::array<std::string_view, 5> kAllVisualAssetExtensions = {".svg", ".png", ".jpg", ".jpeg", ".webp"};

// Safely resolves a package-relative asset path inside pkg_dir:
// - Enforces forward-slash relative path, no '..', drive letter, control chars, ADS or reserved names.
// - Rejects FILE_ATTRIBUTE_REPARSE_POINT on pkg_dir, intermediate directories, and target file.
// - Enforces whitelisted lowercase extensions and file size in [1, max_bytes].
// - Confirms final normalized path stays strictly inside pkg_dir.
std::optional<std::wstring> ResolveSafePackageAssetPath(
    const std::wstring& pkg_dir,
    std::string_view rel,
    std::span<const std::string_view> allowed_exts,
    size_t max_bytes,
    std::string* error = nullptr);

// Atomically validates and reads a package-relative asset file using the same
// non-reparse handle checks as ResolveSafePackageAssetPath (no TOCTOU reopen).
bool ReadSafePackageAssetBytes(
    const std::wstring& pkg_dir,
    std::string_view rel,
    std::span<const std::string_view> allowed_exts,
    size_t max_bytes,
    std::string& bytes,
    std::string* error = nullptr);

struct PackageStoreIssue {
    std::string id;
    std::string error;
};

struct PackageStoreResult {
    std::vector<Manifest> packages;
    std::string error;
    std::vector<std::string> revisions;
    // Verified startup bytes; trust refresh must not load a newer registry revision.
    std::vector<std::string> manifest_bytes;
    std::vector<std::string> signatures;
    // Aligned with packages: lowercase SHA-256 publisher fingerprint if signed, empty if unsigned.
    std::vector<std::string> publisher_ids;
    // Aligned with packages; empty for declarations without a native runtime.
    std::vector<std::wstring> native_paths;
    // Aligned with packages; package asset root directory when present on disk, empty otherwise.
    std::vector<std::wstring> package_dirs;
    // Enabled unsigned packages left out because the policy requires signatures and
    // developer mode is off. Skipped per package; the store itself still loads.
    std::vector<std::string> skipped_unsigned;
    std::vector<std::string> registered_ids;
    std::vector<PackageStoreIssue> skipped_invalid;
    explicit operator bool() const { return error.empty(); }
};
struct PackageStoreOptions {
    // Developer mode: an unsigned package is accepted where the policy would answer
    // signature_required. Every other check (hashes, native image, ids) still applies,
    // and the signature policy file is never written.
    bool allow_unsigned = false;
    // Normal startup may leave out unavailable revisions after validating the shared registry and policy.
    bool skip_invalid_packages = false;
};
// Startup-only, transactionally reads enabled declarations. Disabled versions are never opened.
PackageStoreResult LoadPackageStore(const std::wstring& directory);
PackageStoreResult LoadPackageStore(const std::wstring& directory, const PackageStoreOptions& options);

// Developer-mode folder packages (devmode::ReadRegistry shadow copies). Never fails as a
// whole: each package either loads or reports an error, aligned with the registry order.
struct DevelopmentPackage {
    std::string id;
    std::string revision;
    std::string error;          // empty when loaded
    std::optional<Manifest> manifest;
    std::wstring native_path;
    std::wstring package_dir;
};
std::vector<DevelopmentPackage> LoadDevelopmentPackages(const std::wstring& store_root,
    const std::vector<std::string>& taken_ids);

}
