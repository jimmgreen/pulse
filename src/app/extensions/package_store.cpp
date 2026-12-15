#include "package_store.h"
#include "package_signature.h"
#include "native_image_verify.h"
#include "developer_mode.h"
#include "../../common/json_value.h"
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <memory>
#include <set>

#pragma comment(lib, "bcrypt.lib")

namespace pulse::extensions {
namespace {
struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~Handle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
bool Only(const json::Value& value, std::initializer_list<std::string_view> allowed) {
    if (!value.is_object()) return false;
    for (const auto& key : value.keys())
        if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) return false;
    return true;
}
bool Revision(const json::Value* value) {
    if (!value || !value->is_string() || value->as_string().size() != 64) return false;
    return std::all_of(value->as_string().begin(), value->as_string().end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}
bool Directory(const std::filesystem::path& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) &&
        !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
}
bool Read(const std::filesystem::path& path, size_t limit, std::string& bytes, std::string& error) {
    Handle file{CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
    BY_HANDLE_FILE_INFORMATION information{};
    if (file.value == INVALID_HANDLE_VALUE || GetFileType(file.value) != FILE_TYPE_DISK ||
        !GetFileInformationByHandle(file.value, &information) ||
        (information.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
        error = "Cannot read a regular, non-reparse package store file.";
        return false;
    }
    bytes.assign(limit + 1, '\0');
    size_t used = 0;
    while (used < bytes.size()) {
        DWORD count = 0;
        if (!ReadFile(file.value, bytes.data() + used, static_cast<DWORD>(bytes.size() - used), &count, nullptr)) {
            error = "Cannot read the complete package store file.";
            return false;
        }
        if (!count) break;
        used += count;
    }
    if (used > limit) { error = "Package store file exceeds its 65536-byte limit."; return false; }
    bytes.resize(used);
    return true;
}
std::string LowerAsciiString(std::string value) {
    for (auto& c : value) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return value;
}
bool Utf8ToWideStrict(std::string_view utf8, std::wstring& out) {
    out.clear();
    if (utf8.empty()) return true;
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
        utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return false;
    out.resize(static_cast<size_t>(needed));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
        utf8.data(), static_cast<int>(utf8.size()), out.data(), needed) == needed;
}
bool FinalNormalizedPath(HANDLE handle, std::wstring& out) {
    out.clear();
    const DWORD needed = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (needed == 0 || needed > 32768) return false;
    std::wstring buf(needed, L'\0');
    const DWORD written = GetFinalPathNameByHandleW(handle, buf.data(), needed, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (written == 0 || written >= needed) return false;
    buf.resize(written);
    out = std::move(buf);
    return true;
}
bool ResolveAndOpenSafeAsset(const std::wstring& pkg_dir,
                             std::string_view rel,
                             std::span<const std::string_view> allowed_exts,
                             size_t max_bytes,
                             std::wstring& out_path,
                             std::string* out_bytes,
                             std::string* error) {
    auto fail = [&](const char* msg) -> bool {
        if (error) *error = msg;
        return false;
    };
    out_path.clear();
    if (out_bytes) out_bytes->clear();
    if (pkg_dir.empty() || max_bytes == 0 || allowed_exts.empty()) {
        return fail("Invalid package asset resolution arguments.");
    }
    for (const wchar_t wc : pkg_dir) {
        if (wc < 0x20 || wc == 0x7f) return fail("Package directory contains control characters.");
    }
    if (!IsSafePackageAssetRelPath(rel, allowed_exts)) {
        return fail("Asset path is unsafe or uses a disallowed extension.");
    }
    try {
        const auto root = std::filesystem::path(pkg_dir).lexically_normal();
        const auto drive = root.root_name().wstring();
        if (!root.is_absolute() || drive.size() != 2 || drive[1] != L':' ||
            root.relative_path().wstring().find(L':') != std::wstring::npos) {
            return fail("Package directory must be an absolute local drive path.");
        }
        const UINT drive_type = GetDriveTypeW(root.root_path().c_str());
        if (drive_type != DRIVE_FIXED && drive_type != DRIVE_REMOVABLE && drive_type != DRIVE_RAMDISK) {
            return fail("Package directory must reside on a local drive.");
        }

        // Open and verify pkg_dir itself (no reparse point allowed).
        Handle root_handle{CreateFileW(root.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
        BY_HANDLE_FILE_INFORMATION root_info{};
        if (root_handle.value == INVALID_HANDLE_VALUE ||
            !GetFileInformationByHandle(root_handle.value, &root_info) ||
            !(root_info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (root_info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            return fail("Package directory does not exist or is a reparse point.");
        }
        std::wstring canon_root;
        if (!FinalNormalizedPath(root_handle.value, canon_root) || canon_root.empty()) {
            return fail("Cannot canonicalize package directory.");
        }
        if (canon_root.back() != L'\\') canon_root.push_back(L'\\');

        // Split relative path by '/' and pin every intermediate directory against reparse points.
        std::vector<std::unique_ptr<Handle>> pinned_dirs;
        std::filesystem::path current = root;
        size_t pos = 0;
        while (pos < rel.size()) {
            const size_t slash = rel.find('/', pos);
            const bool is_last = slash == std::string_view::npos;
            const std::string_view seg = is_last ? rel.substr(pos) : rel.substr(pos, slash - pos);
            std::wstring seg_w;
            if (!Utf8ToWideStrict(seg, seg_w) || seg_w.empty()) {
                return fail("Asset path contains invalid UTF-8.");
            }
            current /= seg_w;
            if (!is_last) {
                auto dir_handle = std::make_unique<Handle>();
                dir_handle->value = CreateFileW(current.c_str(), FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                BY_HANDLE_FILE_INFORMATION dir_info{};
                if (dir_handle->value == INVALID_HANDLE_VALUE ||
                    !GetFileInformationByHandle(dir_handle->value, &dir_info) ||
                    !(dir_info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
                    (dir_info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                    return fail("Asset parent directory is missing or is a reparse point.");
                }
                pinned_dirs.push_back(std::move(dir_handle));
                pos = slash + 1;
            } else {
                break;
            }
        }

        // Open final file with FILE_FLAG_OPEN_REPARSE_POINT so symlinks are never followed.
        Handle file{CreateFileW(current.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
        BY_HANDLE_FILE_INFORMATION file_info{};
        LARGE_INTEGER file_size{};
        if (file.value == INVALID_HANDLE_VALUE || GetFileType(file.value) != FILE_TYPE_DISK ||
            !GetFileInformationByHandle(file.value, &file_info) ||
            (file_info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
            !GetFileSizeEx(file.value, &file_size)) {
            return fail("Asset file is missing, unreadable, or is a reparse point.");
        }
        if (file_size.QuadPart <= 0 || static_cast<uint64_t>(file_size.QuadPart) > max_bytes) {
            return fail("Asset file is empty or exceeds the maximum byte limit.");
        }

        std::wstring canon_file;
        if (!FinalNormalizedPath(file.value, canon_file)) {
            return fail("Cannot canonicalize asset file path.");
        }
        if (canon_file.size() <= canon_root.size() ||
            CompareStringOrdinal(canon_file.c_str(), static_cast<int>(canon_root.size()),
                                 canon_root.c_str(), static_cast<int>(canon_root.size()), TRUE) != CSTR_EQUAL) {
            return fail("Resolved asset path escapes the package directory.");
        }

        if (out_bytes) {
            const size_t expected = static_cast<size_t>(file_size.QuadPart);
            std::string buf(max_bytes + 1, '\0');
            size_t used = 0;
            while (used < buf.size()) {
                DWORD count = 0;
                const DWORD chunk = static_cast<DWORD>(std::min<size_t>(buf.size() - used, 1024 * 1024));
                if (!ReadFile(file.value, buf.data() + used, chunk, &count, nullptr)) {
                    return fail("Failed reading package asset bytes.");
                }
                if (count == 0) break;
                used += count;
            }
            if (used == 0 || used > max_bytes || used != expected) {
                return fail("Package asset changed or exceeded its size limit while reading.");
            }
            buf.resize(used);
            *out_bytes = std::move(buf);
        }

        out_path = current.lexically_normal().wstring();
        return true;
    } catch (const std::exception& ex) {
        if (error) *error = ex.what();
        return false;
    }
}
bool VerifyStoreVisualAssets(const std::filesystem::path& store_root,
                             const std::string& revision,
                             const Manifest& manifest,
                             std::wstring& out_pkg_dir,
                             std::string& error) {
    const auto refs = CollectManifestAssetRefs(manifest);
    if (refs.empty()) return true;
    if (refs.size() > kMaxVisualAssetFiles) {
        error = "Package declares too many visual asset files.";
        return false;
    }
    const auto packages_root = store_root / "packages";
    const auto pkg_dir = packages_root / revision;
    if (!Directory(packages_root) || !Directory(pkg_dir)) {
        error = "Visual asset package requires a non-reparse packages/<revision> directory.";
        return false;
    }
    std::string manifest_bytes;
    const auto assets_manifest_path = store_root / "versions" / (revision + ".assets.json");
    if (!Read(assets_manifest_path, kMaxStoreRegistryBytes, manifest_bytes, error)) {
        error = "Missing or unreadable visual assets hash manifest: " + error;
        return false;
    }
    json::Value doc;
    if (!json::Parse(manifest_bytes, doc, &error, {kMaxStoreRegistryBytes, 6})) {
        error = "Malformed visual assets hash manifest: " + error;
        return false;
    }
    if (!Only(doc, {"formatVersion", "manifestSha256", "assets"})) {
        error = "Visual assets hash manifest contains unexpected fields.";
        return false;
    }
    int64_t fmt = 0;
    const auto* fmt_v = doc.find("formatVersion");
    const auto* rev_v = doc.find("manifestSha256");
    const auto* assets_v = doc.find("assets");
    if (!fmt_v || !fmt_v->get_int(fmt, 1, 1) || !Revision(rev_v) || rev_v->as_string() != revision ||
        !assets_v || !assets_v->is_array() || assets_v->size() != refs.size()) {
        error = "Visual assets hash manifest does not match revision or asset count.";
        return false;
    }
    std::map<std::string, std::string> expected_hashes;
    std::set<std::string> seen_lower;
    for (const auto& item : assets_v->items()) {
        if (!Only(item, {"path", "sha256"})) {
            error = "Visual assets hash entry contains unexpected fields.";
            return false;
        }
        const auto* p_v = item.find("path");
        const auto* s_v = item.find("sha256");
        if (!p_v || !p_v->is_string() || !Revision(s_v)) {
            error = "Visual assets hash entry requires valid path and lowercase SHA-256.";
            return false;
        }
        const std::string& rel = p_v->as_string();
        if (!seen_lower.insert(LowerAsciiString(rel)).second) {
            error = "Visual assets hash manifest contains case-insensitive duplicate path.";
            return false;
        }
        expected_hashes.emplace(rel, s_v->as_string());
    }
    size_t total_bytes = 0;
    const std::wstring pkg_dir_w = pkg_dir.wstring();
    for (const auto& ref : refs) {
        const auto found = expected_hashes.find(ref.path);
        if (found == expected_hashes.end()) {
            error = "Visual asset missing from SHA-256 hash manifest: " + ref.path;
            return false;
        }
        const std::span<const std::string_view> allowed = ref.is_icon
            ? std::span<const std::string_view>(kIconAssetExtensions)
            : std::span<const std::string_view>(kWallpaperAssetExtensions);
        const size_t limit = ref.is_icon ? kMaxIconAssetBytes : kMaxWallpaperAssetBytes;
        std::string bytes;
        std::string asset_err;
        if (!ReadSafePackageAssetBytes(pkg_dir_w, ref.path, allowed, limit, bytes, &asset_err)) {
            error = "Visual asset verification failed (" + ref.path + "): " + asset_err;
            return false;
        }
        if (bytes.size() > kMaxTotalVisualAssetsBytes - total_bytes) {
            error = "Package visual assets exceed the 64 MiB total budget.";
            return false;
        }
        total_bytes += bytes.size();
        if (PackageRevision(bytes) != found->second) {
            error = "Visual asset SHA-256 mismatch: " + ref.path;
            return false;
        }
    }
    out_pkg_dir = pkg_dir_w;
    return true;
}
struct Entry {
    std::string id;
    std::string name;
    std::string revision;
    bool enabled = false;
};
std::string LoadStorePackage(const std::filesystem::path& root, const Entry& entry,
                             std::string_view signature_policy, bool allow_unsigned,
                             PackageStoreResult& result) {
    std::string bytes;
    std::string error;
    if (!Read(root / "versions" / (entry.revision + ".json"), kMaxManifestBytes, bytes, error))
        return error;
    if (PackageRevision(bytes) != entry.revision) return "manifest SHA-256 does not match activeRevision.";
    std::string signature;
    const auto signature_path = root / "versions" / (entry.revision + ".sig.json");
    if (GetFileAttributesW(signature_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (!Read(signature_path, 16384, signature, error)) return error;
        if (signature.empty()) return "invalid empty signature.";
    } else if (GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND) {
        return "Cannot inspect package signature.";
    }
    if (!VerifyPackageSignature(bytes, signature, signature_policy, error)) {
        if (!(signature.empty() && error == "signature_required")) return error;
        if (!allow_unsigned) {
            result.skipped_unsigned.push_back(entry.id);
            return {};
        }
        error.clear();
    }
    std::string publisher_id;
    if (!signature.empty()) {
        json::Value signed_value;
        if (!json::Parse(signature, signed_value, nullptr, {16384, 4}) ||
            !publish_trust_detail::ValidPublisherPin(signed_value.get_string("publisher")))
            return "invalid signature publisher.";
        publisher_id = signed_value.get_string("publisher");
    }
    auto parsed = ParseManifest(bytes);
    if (!parsed) return parsed.error;
    if (parsed.manifest->id != entry.id || parsed.manifest->name != entry.name)
        return "manifest id or name does not match registry.";
    std::wstring native_path;
    std::wstring package_dir;
    if (parsed.manifest->native) {
        const auto& native = *parsed.manifest->native;
        native_path = native.files.empty()
            ? (root / "binaries" / (native.sha256 + ".dll")).wstring()
            : (root / "packages" / entry.revision / native.library).wstring();
        std::vector<HANDLE> locks;
        const bool valid = OpenVerifiedNativePackage(native_path, native, locks, error);
        for (HANDLE handle : locks) CloseHandle(handle);
        if (!valid) return error;
        if (!native.files.empty()) {
            package_dir = (root / "packages" / entry.revision).wstring();
        }
    }
    if (!VerifyStoreVisualAssets(root, entry.revision, *parsed.manifest, package_dir, error)) {
        return error;
    }
    if (package_dir.empty()) {
        const auto candidate_dir = root / "packages" / entry.revision;
        if (Directory(candidate_dir)) package_dir = candidate_dir.wstring();
    }
    result.packages.push_back(std::move(*parsed.manifest));
    result.revisions.push_back(entry.revision);
    result.manifest_bytes.push_back(std::move(bytes));
    result.signatures.push_back(std::move(signature));
    result.publisher_ids.push_back(std::move(publisher_id));
    result.native_paths.push_back(std::move(native_path));
    result.package_dirs.push_back(std::move(package_dir));
    return {};
}
PackageStoreResult Failure(std::string error) {
    PackageStoreResult result;
    result.error = std::move(error);
    return result;
}
}

std::optional<std::wstring> ResolveSafePackageAssetPath(
    const std::wstring& pkg_dir,
    std::string_view rel,
    std::span<const std::string_view> allowed_exts,
    size_t max_bytes,
    std::string* error) {
    std::wstring resolved;
    if (!ResolveAndOpenSafeAsset(pkg_dir, rel, allowed_exts, max_bytes, resolved, nullptr, error)) {
        return std::nullopt;
    }
    return resolved;
}

bool ReadSafePackageAssetBytes(
    const std::wstring& pkg_dir,
    std::string_view rel,
    std::span<const std::string_view> allowed_exts,
    size_t max_bytes,
    std::string& bytes,
    std::string* error) {
    std::wstring resolved;
    return ResolveAndOpenSafeAsset(pkg_dir, rel, allowed_exts, max_bytes, resolved, &bytes, error);
}

PackageStoreResult LoadPackageStore(const std::wstring& directory) {
    return LoadPackageStore(directory, PackageStoreOptions{});
}
PackageStoreResult LoadPackageStore(const std::wstring& directory, const PackageStoreOptions& options) {
    try {
        const auto root = std::filesystem::path(directory).lexically_normal();
        const auto drive = root.root_name().wstring();
        if (!root.is_absolute() || drive.size() != 2 || drive[1] != L':')
            return Failure("The extension store must use an absolute local drive path.");
        const UINT drive_type = GetDriveTypeW(root.root_path().c_str());
        if (drive_type != DRIVE_FIXED && drive_type != DRIVE_REMOVABLE && drive_type != DRIVE_RAMDISK)
            return Failure("Network extension stores are not supported.");
        for (auto ancestor = root; !ancestor.empty(); ancestor = ancestor.parent_path()) {
            if (!Directory(ancestor)) return Failure("The store and its ancestors must be existing directories without reparse points.");
            if (ancestor == ancestor.root_path()) break;
        }
        std::string bytes;
        std::string error;
        if (!Read(root / "registry.json", kMaxStoreRegistryBytes, bytes, error)) return Failure(error);
        json::Value registry;
        if (!json::Parse(bytes, registry, &error, {kMaxStoreRegistryBytes, 4})) return Failure(error);
        if (!Only(registry, {"formatVersion", "packages"})) return Failure("Invalid package registry fields.");
        const auto* version = registry.find("formatVersion");
        int64_t format = 0;
        const auto* packages = registry.find("packages");
        if (!version || !version->get_int(format, 1, 1) || !packages || !packages->is_array() || packages->size() > kMaxStorePackages)
            return Failure("Registry requires formatVersion 1 and at most 32 packages.");
        std::vector<Entry> entries;
        std::set<std::string> ids;
        for (const auto& item : packages->items()) {
            if (!Only(item, {"id", "name", "enabled", "activeRevision", "previousRevision"}))
                return Failure("Package registry entry contains unknown fields.");
            const auto* enabled = item.find("enabled");
            if (!enabled || !enabled->is_bool() || !Revision(item.find("activeRevision")) ||
                (item.find("previousRevision") && !Revision(item.find("previousRevision"))))
                return Failure("Invalid enabled flag or revision hash in package registry.");
            auto identity = json::Value::Object();
            identity.set("apiVersion", 1);
            identity.set("id", item.find("id") ? *item.find("id") : json::Value());
            identity.set("name", item.find("name") ? *item.find("name") : json::Value());
            const auto parsed_identity = ParseManifest(json::Serialize(identity));
            if (!parsed_identity) return Failure("Invalid registry package identity: " + parsed_identity.error);
            if (!ids.insert(parsed_identity.manifest->id).second) return Failure("Duplicate package id in registry.");
            entries.push_back({parsed_identity.manifest->id, parsed_identity.manifest->name,
                item.get_string("activeRevision"), enabled->as_bool()});
        }
        std::string signature_policy;
        const auto policy_path = root / "signature-policy.json";
        if (GetFileAttributesW(policy_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            if (!Read(policy_path, kMaxStoreRegistryBytes, signature_policy, error)) return Failure(error);
            if (signature_policy.empty()) return Failure("Invalid empty signature policy.");
        } else if (GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND) {
            return Failure("Cannot inspect signature policy.");
        }
        PackageStoreResult result;
        bool versions_checked = false;
        for (const auto& entry : entries) {
            result.registered_ids.push_back(entry.id);
            if (!entry.enabled) continue;
            if (!versions_checked) {
                if (!Directory(root / "versions")) return Failure("Enabled packages require a non-reparse versions directory.");
                versions_checked = true;
            }
            auto package_error = LoadStorePackage(root, entry, signature_policy, options.allow_unsigned, result);
            if (package_error.empty()) continue;
            if (!options.skip_invalid_packages) return Failure(entry.id + ": " + package_error);
            // Distinguish a bad package from an invalid shared policy before allowing partial startup.
            if (result.skipped_invalid.empty() && !signature_policy.empty() &&
                !VerifyPackageSignature({}, {}, signature_policy, error) && error != "signature_required")
                return Failure(error);
            result.skipped_invalid.push_back({entry.id, std::move(package_error)});
        }
        return result;
    } catch (const std::exception& error) { return Failure(error.what()); }
}
std::vector<DevelopmentPackage> LoadDevelopmentPackages(const std::wstring& store_root,
    const std::vector<std::string>& taken_ids) {
    std::vector<DevelopmentPackage> out;
    const auto entries = devmode::ReadRegistry(store_root);
    for (const auto& entry : entries) {
        DevelopmentPackage package{entry.id, entry.revision, {}, std::nullopt, {}, {}};
        try {
            if (std::find(taken_ids.begin(), taken_ids.end(), entry.id) != taken_ids.end()) {
                package.error = "dev_id_conflict";
                out.push_back(std::move(package));
                continue;
            }
            const auto directory = devmode::ShadowDirectory(store_root, entry);
            std::string bytes, error;
            if (!Directory(directory) || !Read(directory / "manifest.json", kMaxManifestBytes, bytes, error)) {
                package.error = "dev_shadow_missing";
            } else if (PackageRevision(bytes) != entry.revision) {
                package.error = "dev_shadow_changed";
            } else if (auto parsed = ParseManifest(bytes); !parsed) {
                package.error = parsed.error;
            } else if (parsed.manifest->id != entry.id) {
                package.error = "dev_id_mismatch";
            } else {
                if (parsed.manifest->native) {
                    const auto& native = *parsed.manifest->native;
                    package.native_path = (directory / native.library).wstring();
                    std::vector<HANDLE> locks;
                    const bool valid = OpenVerifiedNativePackage(package.native_path, native, locks, error);
                    for (HANDLE handle : locks) CloseHandle(handle);
                    if (!valid) package.error = error.empty() ? "dev_native_invalid" : error;
                }
                if (package.error.empty()) {
                    package.package_dir = directory.lexically_normal().wstring();
                    package.manifest = std::move(*parsed.manifest);
                }
            }
        } catch (const std::exception& error) { package.error = error.what(); }
        if (!package.error.empty()) {
            package.manifest.reset();
            package.native_path.clear();
            package.package_dir.clear();
        }
        out.push_back(std::move(package));
    }
    return out;
}
}
