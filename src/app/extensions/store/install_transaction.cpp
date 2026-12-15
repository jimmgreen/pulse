#include "install_transaction.h"
#include "install_rename.h"
#include "publisher_trust.h"
#include "installed_store.h"
#include "../native_image_verify.h"
#include "../package_signature.h"
#include "../package_store.h"
#include "../developer_mode.h"
#include "../resource_settings.h"
#include "../command_projection_cache.h"
#include "../associations_cleanup.h"
#include "../../../common/json_value.h"
#include <windows.h>
#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>

namespace pulse::extensions::store {
namespace {
namespace fs = std::filesystem;
using json::Value;
#ifdef PULSE_EXTENSION_INSTALL_TRANSACTION_TESTING
thread_local const testing::InstallHooks* install_hooks = nullptr;
#endif
struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    Handle() = default;
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value(std::exchange(other.value, INVALID_HANDLE_VALUE)) {}
    Handle& operator=(Handle&& other) noexcept {
        if (this != &other) {
            if (value != INVALID_HANDLE_VALUE) CloseHandle(value);
            value = std::exchange(other.value, INVALID_HANDLE_VALUE);
        }
        return *this;
    }
    ~Handle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
[[noreturn]] void Fail(const std::string& text) { throw std::runtime_error(text); }
[[noreturn]] void Io(const char* operation) { Fail(std::string(operation) + ":" + std::to_string(GetLastError())); }
void CheckCancel(const std::atomic<bool>& cancelled) { if (cancelled) Fail("install_cancelled"); }
bool Exists(const fs::path& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES) return true;
    if (GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND) Io("store_stat");
    return false;
}
std::unique_ptr<Handle> Open(const fs::path& path, bool directory, DWORD access = FILE_READ_ATTRIBUTES,
    DWORD sharing = FILE_SHARE_READ | FILE_SHARE_WRITE) {
    auto handle = std::make_unique<Handle>();
    handle->value = CreateFileW(path.c_str(), access, sharing, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | (directory ? FILE_FLAG_BACKUP_SEMANTICS : 0), nullptr);
    BY_HANDLE_FILE_INFORMATION info{};
    if (handle->value == INVALID_HANDLE_VALUE) Io("store_open");
    if (!GetFileInformationByHandle(handle->value, &info)) Io("store_file_info");
    if (GetFileType(handle->value) != FILE_TYPE_DISK || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        !!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory) Fail("store_requires_ordinary_path");
    return handle;
}
std::unique_ptr<Handle> OpenPublished(const fs::path& path, bool directory, const std::atomic<bool>& cancelled,
    DWORD access = FILE_READ_ATTRIBUTES, DWORD sharing = FILE_SHARE_READ | FILE_SHARE_WRITE) {
    for (unsigned attempt = 0;; ++attempt) {
        CheckCancel(cancelled);
        auto handle = std::make_unique<Handle>();
        handle->value = CreateFileW(path.c_str(), access, sharing, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | (directory ? FILE_FLAG_BACKUP_SEMANTICS : 0), nullptr);
        if (handle->value == INVALID_HANDLE_VALUE) {
            const DWORD code = GetLastError();
            if (detail::IsInstallRenameRetryable(code) && attempt < detail::kPayloadRenameMaxAttempts) {
                detail::SleepCancellableSlice(detail::BackoffDelayMs(attempt), cancelled);
                continue;
            }
            SetLastError(code);
            Io("store_open");
        }
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle->value, &info)) Io("store_file_info");
        if (GetFileType(handle->value) != FILE_TYPE_DISK || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            !!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory) Fail("store_requires_ordinary_path");
        return handle;
    }
}
std::string Read(const fs::path& path, size_t limit, std::vector<std::unique_ptr<Handle>>* pins = nullptr) {
    auto file = Open(path, false, GENERIC_READ, FILE_SHARE_READ);
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(file->value, &length)) Io("store_size");
    if (length.QuadPart < 0 || static_cast<uint64_t>(length.QuadPart) > limit) Fail("store_size_limit");
    std::string bytes(static_cast<size_t>(length.QuadPart), '\0');
    size_t offset = 0;
    while (offset < bytes.size()) {
        DWORD count = 0;
        const auto wanted = static_cast<DWORD>((std::min)(bytes.size() - offset, size_t{65536}));
        if (!ReadFile(file->value, bytes.data() + offset, wanted, &count, nullptr) || count != wanted) Io("store_read");
        offset += count;
    }
    if (pins) pins->push_back(std::move(file));
    return bytes;
}
std::string ReadPublished(const fs::path& path, size_t limit, const std::atomic<bool>& cancelled,
    std::vector<std::unique_ptr<Handle>>* pins = nullptr) {
    auto file = OpenPublished(path, false, cancelled, GENERIC_READ, FILE_SHARE_READ);
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(file->value, &length)) Io("store_size");
    if (length.QuadPart < 0 || static_cast<uint64_t>(length.QuadPart) > limit) Fail("store_size_limit");
    std::string bytes(static_cast<size_t>(length.QuadPart), '\0');
    size_t offset = 0;
    while (offset < bytes.size()) {
        CheckCancel(cancelled);
        DWORD count = 0;
        const auto wanted = static_cast<DWORD>((std::min)(bytes.size() - offset, size_t{65536}));
        if (!ReadFile(file->value, bytes.data() + offset, wanted, &count, nullptr) || count != wanted) Io("store_read");
        offset += count;
    }
    if (pins) pins->push_back(std::move(file));
    return bytes;
}
bool Fields(const Value& v, std::initializer_list<std::string_view> allowed) {
    if (!v.is_object()) return false;
    for (const auto& key : v.keys()) if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) return false;
    return true;
}
bool Hash(const std::string& value) {
    return value.size() == 64 && std::all_of(value.begin(), value.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}
struct Session {
    fs::path root;
    std::vector<std::unique_ptr<Handle>> pins;
    std::unique_ptr<Handle> lock;
    bool root_exists = false;
    bool root_created = false;
    explicit Session(const fs::path& path, bool create_root = false, bool allow_missing = false) : root(path) {
        if (!root.is_absolute() || root.root_name().native().size() != 2 || root.native().find(L'\0') != fs::path::string_type::npos)
            Fail("store_requires_absolute_local_path");
        for (const auto& component : root) {
            const auto name = component.native();
            if (!name.empty() && (name.back() == L'.' || name.back() == L' ')) Fail("store_path_alias");
        }
        root = root.lexically_normal();
        if (root == root.root_path()) Fail("store_volume_root_forbidden");
        const auto type = GetDriveTypeW(root.root_path().c_str());
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_RAMDISK) Fail("store_requires_local_volume");
        // Keep ancestors pinned against rename/reparse replacement while paths are used.
        std::vector<fs::path> ancestors;
        for (auto parent = root;; parent = parent.parent_path()) {
            ancestors.push_back(parent);
            if (parent == parent.root_path()) break;
        }
        for (auto parent = ancestors.rbegin(); parent != ancestors.rend(); ++parent) {
            if (!Exists(*parent)) {
                if (!create_root) {
                    if (allow_missing) return;
                    Fail("store_root_missing");
                }
                if (!CreateDirectoryW(parent->c_str(), nullptr)) {
                    if (const DWORD error = GetLastError(); error != ERROR_ALREADY_EXISTS) {
                        // Name the folder: an access-denied here is usually security software, not the code.
                        const auto name = parent->u8string();
                        Fail("store_create_root:" + std::to_string(error) + ":" + std::string(name.begin(), name.end()));
                    }
                } else if (*parent == root) root_created = true;
            }
            pins.push_back(Open(*parent, true));
        }
        root_exists = true;
        const auto lock_path = root / L".registry.lock";
        Handle created;
        created.value = CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (created.value == INVALID_HANDLE_VALUE) Io("store_lock_open");
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(created.value, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) || info.nNumberOfLinks != 1 ||
            GetFileType(created.value) != FILE_TYPE_DISK) Fail("store_lock_not_regular");
        OVERLAPPED overlap{};
        if (!LockFileEx(created.value, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &overlap)) Fail("store_busy");
        lock = std::make_unique<Handle>(); lock->value = created.value; created.value = INVALID_HANDLE_VALUE;
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(lock->value, &size)) Io("store_lock_size");
        if (size.QuadPart == 0) {
            DWORD written = 0; const char zero = 0;
            if (!WriteFile(lock->value, &zero, 1, &written, nullptr) || written != 1) Io("store_lock_initialize");
        }
    }
    void Directory(const fs::path& path) {
        if (!CreateDirectoryW(path.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) Io("store_create_directory");
        pins.push_back(Open(path, true));
    }
};
Value Registry(Session& session) {
    const auto path = session.root / L"registry.json";
    Value registry;
    std::string error;
    if (!Exists(path)) { registry = Value::Object(); registry.set("formatVersion", 1); registry.set("packages", Value::Array()); return registry; }
    if (!json::Parse(Read(path, kMaxStoreRegistryBytes), registry, &error, {kMaxStoreRegistryBytes, 4}) ||
        !Fields(registry, {"formatVersion", "packages"}) || !registry.find("formatVersion") ||
        !registry.find("packages") || !registry.find("packages")->is_array()) Fail("invalid_store_registry");
    int64_t version = 0;
    if (!registry.find("formatVersion")->get_int(version, 1, 1) || registry.find("packages")->size() > kMaxStorePackages) Fail("invalid_store_registry");
    std::set<std::string> ids;
    for (const auto& item : registry.find("packages")->items()) {
        if (!Fields(item, {"id", "name", "enabled", "activeRevision", "previousRevision"}) ||
            !item.find("enabled") || !item.find("enabled")->is_bool() || !Hash(item.get_string("activeRevision")) ||
            (item.find("previousRevision") && !Hash(item.get_string("previousRevision")))) Fail("invalid_store_entry");
        auto identity = Value::Object();
        identity.set("apiVersion", 1); identity.set("id", item.get_string("id")); identity.set("name", item.get_string("name"));
        if (!ParseManifest(json::Serialize(identity)) || !ids.insert(item.get_string("id")).second) Fail("invalid_store_identity");
    }
    return registry;
}
const Value* Entry(const Value& registry, const std::string& id) {
    for (const auto& item : registry.find("packages")->items()) if (item.get_string("id") == id) return &item;
    return nullptr;
}
std::string Policy(Session& session, const VerifiedPackage& package) {
    const auto path = session.root / L"signature-policy.json";
    if (!Exists(path)) Fail("publisher_trust_required");
    auto bytes = Read(path, kMaxStoreRegistryBytes, &session.pins);
    // Verify against the store policy again, not just the catalog's publisher.
    std::string error;
    if (!VerifyPackageSignature(package.ManifestBytes(), package.SignatureBytes(), bytes, error))
        Fail("store_publisher_policy:" + error);
    return bytes;
}
InstallReview Review(Session& session, const VerifiedPackage& package, const Value& registry,
    std::string_view rotation = {}, std::string* resolved_rotation = nullptr) {
    if (resolved_rotation) resolved_rotation->clear();
    InstallReview review; review.root = session.root.native();
    review.id = package.Declaration().id; review.revision = package.Revision(); review.publisher_id = package.PublisherId();
    review.native_code = package.Declaration().native.has_value();
    review.added_resources = package.Declaration().resources;
    const auto policy = Policy(session, package);
    if (const auto* entry = Entry(registry, review.id)) {
        review.active_revision = entry->get_string("activeRevision"); review.currently_enabled = entry->get_bool("enabled");
        session.pins.push_back(Open(session.root / L"versions", true));
        const auto old_bytes = Read(session.root / L"versions" / (review.active_revision + ".json"), kMaxManifestBytes, &session.pins);
        // An unsigned active revision (a developer-mode install) has no publisher to keep:
        // a verified signed package may replace it (e.g. restoring the official build).
        const bool old_unsigned = !Exists(session.root / L"versions" / (review.active_revision + ".sig.json")) &&
            !Exists(session.root / L"versions" / (review.active_revision + ".rotation.json"));
        const auto old_signature = old_unsigned ? std::string{}
            : Read(session.root / L"versions" / (review.active_revision + ".sig.json"), 16384, &session.pins);
        const auto old = ParseManifest(old_bytes);
        if (!old || PackageRevision(old_bytes) != review.active_revision || old.manifest->id != review.id ||
            old.manifest->name != entry->get_string("name"))
            Fail("invalid_active_revision");
        std::string disk_rotation;
        const auto rotation_path = session.root / L"versions" / (review.revision + ".rotation.json");
        if (Exists(rotation_path)) disk_rotation = Read(rotation_path, 16384, &session.pins);
        if (!rotation.empty() && !disk_rotation.empty() && disk_rotation != rotation) Fail("immutable_revision_conflict");
        const std::string effective_rotation = !rotation.empty() ? std::string(rotation) : disk_rotation;
        Value signature;
        const bool sig_parsed = json::Parse(old_signature, signature, nullptr, {16384, 4});
        const std::string old_publisher = sig_parsed ? signature.get_string("publisher") : std::string{};
        std::string error;
        if (old_unsigned) {
            if (!rotation.empty()) Fail("unexpected_publisher_rotation");
        } else {
        if (!VerifyPackageSignature(old_bytes, old_signature, policy, error)) {
            bool verified_retired = false;
            if (error == "unknown_publisher" && !effective_rotation.empty() && !old_publisher.empty() &&
                old_publisher != package.PublisherId()) {
                Value rot_doc;
                if (json::Parse(effective_rotation, rot_doc, nullptr, {16384, 4}) &&
                    rot_doc.find("oldPublicKey") && rot_doc.find("oldPublicKey")->is_string()) {
                    auto retired_pin = Value::Object();
                    retired_pin.set("id", old_publisher);
                    retired_pin.set("publicKey", rot_doc.get_string("oldPublicKey"));
                    auto retired_pins = Value::Array();
                    retired_pins.push(std::move(retired_pin));
                    auto retired_policy = Value::Object();
                    retired_policy.set("formatVersion", 1);
                    retired_policy.set("requireSigned", true);
                    retired_policy.set("publishers", std::move(retired_pins));
                    std::string retired_err;
                    verified_retired = VerifyPackageSignature(old_bytes, old_signature, json::Serialize(retired_policy), retired_err);
                }
            }
            if (!verified_retired) Fail("invalid_active_revision");
        }
        // Do not allow an unrelated trusted publisher to take over an installed id without an explicit rotation proof.
        if (!sig_parsed || old_publisher.empty()) Fail("installed_publisher_mismatch");
        if (old_publisher != package.PublisherId()) {
            if (effective_rotation.empty()) Fail("installed_publisher_mismatch");
            std::string rot_error;
            if (!VerifyPublisherRotationPolicy(review.id, old_publisher, package.PublisherId(), effective_rotation, policy, rot_error))
                Fail("invalid_publisher_rotation:" + rot_error);
            if (review.revision == review.active_revision) Fail("rotation_requires_new_revision");
            review.publisher_rotated = true;
            review.previous_publisher_id = old_publisher;
            if (resolved_rotation) *resolved_rotation = effective_rotation;
        } else if (!rotation.empty()) {
            Fail("unexpected_publisher_rotation");
        }
        }
        std::erase_if(review.added_resources, [&](const auto& value) {
            return std::find(old.manifest->resources.begin(), old.manifest->resources.end(), value) != old.manifest->resources.end();
        });
    } else {
        if (registry.find("packages")->size() >= kMaxStorePackages) Fail("store_full");
        if (!rotation.empty()) Fail("unexpected_publisher_rotation");
    }
    std::sort(review.added_resources.begin(), review.added_resources.end());
    return review;
}
std::function<void(const fs::path&, DWORD)> RenameRetryCallback() {
#ifdef PULSE_EXTENSION_INSTALL_TRANSACTION_TESTING
    return [](const fs::path& path, DWORD error) {
        if (install_hooks && install_hooks->rename_retry) install_hooks->rename_retry(path, error);
    };
#else
    return {};
#endif
}
detail::StagedTempFile WriteTemporary(const fs::path& parent, std::string_view bytes, const std::atomic<bool>& cancelled) {
    auto file = detail::WriteStagedTempFile(parent, L".install-", bytes, cancelled);
#ifdef PULSE_EXTENSION_INSTALL_TRANSACTION_TESTING
    if (install_hooks && install_hooks->after_temp_write) install_hooks->after_temp_write(file.path);
#endif
    return file;
}
void Rename(detail::StagedTempFile& file, const fs::path& target, bool replace, const std::atomic<bool>& cancelled,
    unsigned max_attempts = detail::kMetadataRenameMaxAttempts) {
    detail::RenameStagedTempFile(file, target, replace, cancelled, max_attempts, RenameRetryCallback());
}
void ImmutableFile(Session& session, const fs::path& target, std::string_view bytes, const std::atomic<bool>& cancelled,
    bool pin = true, bool payload_budget = false) {
    if (Exists(target)) {
        if (ReadPublished(target, bytes.size(), cancelled, pin ? &session.pins : nullptr) != bytes) Fail("immutable_revision_conflict");
        return;
    }
    auto temporary = WriteTemporary(target.parent_path(), bytes, cancelled);
    CheckCancel(cancelled);
    Rename(temporary, target, false, cancelled,
        payload_budget ? detail::kPayloadRenameMaxAttempts : detail::kMetadataRenameMaxAttempts);
    if (pin && ReadPublished(target, bytes.size(), cancelled, &session.pins) != bytes) Fail("immutable_revision_conflict");
}
void Payload(Session& session, const VerifiedPackage& package, const std::atomic<bool>& cancelled) {
    const auto parent = session.root / L"packages";
    session.Directory(parent);
    const auto target = parent / package.Revision();
    if (Exists(target)) {
        session.pins.push_back(OpenPublished(target, true, cancelled));
        std::set<std::string> expected;
        for (const auto& file : package.Files()) {
            CheckCancel(cancelled);
            expected.insert(file.name);
            if (ReadPublished(target / detail::PathFromUtf8(file.name), file.bytes.size(), cancelled, &session.pins) != file.bytes) {
                Fail("immutable_revision_conflict");
            }
        }
        for (const auto& item : fs::directory_iterator(target))
            if (!expected.contains(json::Utf8(item.path().filename().wstring()))) Fail("immutable_revision_extra_member");
        return;
    }
    auto temporary = detail::CreateStagedPayloadDir(parent, L".package-install-", cancelled);
    for (const auto& file : package.Files()) {
        detail::WriteStagedMemberFile(temporary, file.name, file.bytes, cancelled);
    }
    CheckCancel(cancelled);
#ifdef PULSE_EXTENSION_INSTALL_TRANSACTION_TESTING
    if (install_hooks && install_hooks->before_payload_publish) install_hooks->before_payload_publish(temporary.path);
#endif
    detail::RenameStagedDirectory(temporary, target, cancelled, detail::kPayloadRenameMaxAttempts, RenameRetryCallback());
    session.pins.push_back(OpenPublished(target, true, cancelled));
    std::set<std::string> expected;
    for (const auto& file : package.Files()) {
        CheckCancel(cancelled);
        expected.insert(file.name);
        if (ReadPublished(target / detail::PathFromUtf8(file.name), file.bytes.size(), cancelled, &session.pins) != file.bytes) {
            Fail("immutable_revision_conflict");
        }
    }
    for (const auto& item : fs::directory_iterator(target))
        if (!expected.contains(json::Utf8(item.path().filename().wstring()))) Fail("immutable_revision_extra_member");
}
// Only the authenticated catalog archive path supplies declarative payload bytes.
// Pin every parent before using a child path. Activation is the final registry
// rename; a cancelled installation can only leave an inactive immutable revision.
void VisualPayload(Session& session, const std::string& revision, const Manifest& manifest,
    const VerifiedPackage* incoming, const std::atomic<bool>& cancelled) {
    const auto refs = CollectManifestAssetRefs(manifest);
    if (refs.empty()) return;
    if (refs.size() > kMaxVisualAssetFiles) Fail("invalid_visual_asset_count");
    const auto packages = session.root / L"packages", root = packages / revision;
    std::set<fs::path> directories;
    auto pin_dir = [&](const fs::path& dir) {
        if (!directories.insert(dir).second) return;
        if (incoming && !CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
            Io("store_create_visual_directory");
        session.pins.push_back(Open(dir, true, FILE_READ_ATTRIBUTES, FILE_SHARE_READ));
    };
    pin_dir(packages);
    pin_dir(root);
    std::map<fs::path, std::set<fs::path>> children;
    auto hashes = Value::Array();
    size_t total = 0;
    for (const auto& ref : refs) {
        CheckCancel(cancelled);
        const auto rel = detail::PathFromUtf8(ref.path);
        auto parent = root;
        for (const auto& segment : rel.parent_path()) {
            children[parent].insert(segment);
            parent /= segment;
            pin_dir(parent);
        }
        children[parent].insert(rel.filename());
        const auto target = parent / rel.filename();
        const auto limit = ref.is_icon ? kMaxIconAssetBytes : kMaxWallpaperAssetBytes;
        std::string digest;
        if (incoming) {
            const auto& files = incoming->Files();
            const auto it = std::find_if(files.begin(), files.end(), [&](const auto& f) { return f.name == ref.path; });
            if (it == files.end()) Fail("invalid_verified_payload");
            ImmutableFile(session, target, it->bytes, cancelled, true, true);
            digest = PackageRevision(it->bytes);
        } else {
            const auto bytes = ReadPublished(target, limit, cancelled, &session.pins);
            if (bytes.empty() || bytes.size() > kMaxTotalVisualAssetsBytes - total) Fail("invalid_visual_asset");
            total += bytes.size();
            digest = PackageRevision(bytes);
        }
        auto hash = Value::Object(); hash.set("path", ref.path); hash.set("sha256", digest); hashes.push(std::move(hash));
    }
    for (const auto& [dir, expected] : children)
        for (const auto& entry : fs::directory_iterator(dir))
            if (!expected.contains(entry.path().filename())) Fail("immutable_revision_extra_member");

    const auto path = session.root / L"versions" / (revision + ".assets.json");
    auto metadata = Value::Object();
    metadata.set("formatVersion", 1); metadata.set("manifestSha256", revision); metadata.set("assets", hashes);
    if (incoming && !Exists(path)) {
        ImmutableFile(session, path, json::Serialize(metadata), cancelled);
    } else {
        Value stored;
        if (!json::Parse(Read(path, kMaxStoreRegistryBytes, &session.pins), stored, nullptr, {kMaxStoreRegistryBytes, 6}) ||
            !Fields(stored, {"formatVersion", "manifestSha256", "assets"}) || stored.get_string("manifestSha256") != revision ||
            !stored.find("formatVersion") || stored.find("formatVersion")->as_number() != 1.0 ||
            !stored.find("assets") || !stored.find("assets")->is_array() || stored.find("assets")->size() != refs.size())
            Fail("visual_hash_manifest_mismatch");
        std::map<std::string, std::string> expected;
        for (const auto& item : hashes.items()) expected.emplace(item.get_string("path"), item.get_string("sha256"));
        for (const auto& item : stored.find("assets")->items()) {
            const auto it = expected.find(item.get_string("path"));
            if (!Fields(item, {"path", "sha256"}) || it == expected.end() || it->second != item.get_string("sha256"))
                Fail("visual_asset_hash_mismatch");
            expected.erase(it);
        }
    }
}
InstallResult Commit(Session& session, const VerifiedPackage& package, const InstallReview& authorized,
    const InstallConsent& consent, const std::atomic<bool>& cancelled, const std::function<void()>& hook,
    std::string_view rotation = {}) {
    CheckCancel(cancelled);
    auto registry = Registry(session);
    std::string resolved_rotation;
    const auto review = Review(session, package, registry, rotation, &resolved_rotation);
    if (authorized.root != review.root || authorized.id != review.id || authorized.revision != review.revision || authorized.active_revision != review.active_revision ||
        authorized.publisher_id != review.publisher_id ||
        authorized.previous_publisher_id != review.previous_publisher_id ||
        authorized.publisher_rotated != review.publisher_rotated ||
        authorized.currently_enabled != review.currently_enabled || authorized.native_code != review.native_code ||
        authorized.added_resources != review.added_resources) Fail("install_review_stale");
    if (!consent.approved) Fail("install_confirmation_required");
    if (review.native_code && !consent.native_execution) Fail("native_confirmation_required");
    if (!review.added_resources.empty() && !consent.added_resources) Fail("resource_confirmation_required");
    session.Directory(session.root / L"versions");
    if (package.Declaration().native) {
        const auto& native = *package.Declaration().native;
        if (native.files.empty()) {
            session.Directory(session.root / L"binaries");
            const auto file = std::find_if(package.Files().begin(), package.Files().end(), [&](const auto& item) { return item.name == native.library; });
            if (file == package.Files().end()) Fail("invalid_verified_payload");
            ImmutableFile(session, session.root / L"binaries" / (native.sha256 + ".dll"), file->bytes, cancelled, true, true);
        } else {
            Payload(session, package, cancelled);
        }
    }
    ImmutableFile(session, session.root / L"versions" / (review.revision + ".json"), package.ManifestBytes(), cancelled);
    ImmutableFile(session, session.root / L"versions" / (review.revision + ".sig.json"), package.SignatureBytes(), cancelled);
    if (review.publisher_rotated && !resolved_rotation.empty()) {
        ImmutableFile(session, session.root / L"versions" / (review.revision + ".rotation.json"), resolved_rotation, cancelled);
    }
    if (!package.Declaration().native && !CollectManifestAssetRefs(package.Declaration()).empty()) {
        if (Exists(session.root / L"versions" / (review.revision + ".assets.json")))
            VisualPayload(session, review.revision, package.Declaration(), nullptr, cancelled);
        VisualPayload(session, review.revision, package.Declaration(), &package, cancelled);
    }
    InstallResult result;
    result.id = review.id; result.revision = review.revision;
    result.enabled = review.active_revision.empty() ? consent.enable_new : review.currently_enabled;
    result.changed = review.active_revision != review.revision;
    if (!result.changed) { result.restart_required = false; return result; }
    result.previous_revision = review.active_revision; result.restart_required = true;
    auto replacement = Value::Object();
    replacement.set("id", review.id); replacement.set("name", package.Declaration().name);
    replacement.set("enabled", result.enabled); replacement.set("activeRevision", review.revision);
    if (!review.active_revision.empty()) replacement.set("previousRevision", review.active_revision);
    auto packages = Value::Array();
    for (const auto& item : registry.find("packages")->items()) if (item.get_string("id") != review.id) packages.push(item);
    packages.push(std::move(replacement)); registry.set("packages", std::move(packages));
    const auto bytes = json::Serialize(registry);
    if (bytes.size() > kMaxStoreRegistryBytes) Fail("registry_size_limit");
    auto temporary = WriteTemporary(session.root, bytes, cancelled);
    if (hook) hook();
    CheckCancel(cancelled);
    if (Exists(session.root / L"registry.json")) { auto pin = Open(session.root / L"registry.json", false); }
    Rename(temporary, session.root / L"registry.json", true, cancelled);
    command_projection::Invalidate(review.id);
    return result;
}
// Management shares the exact install I/O, lock, pin and atomic publication path.
std::string RegistryRevision(Session& session) {
    const auto path = session.root / L"registry.json";
    return Exists(path) ? PackageRevision(Read(path, kMaxStoreRegistryBytes)) : std::string{};
}
struct StoredPrivate {
    Manifest manifest;
    std::string publisher;
};
// allow_unsigned: a revision without .sig.json (a developer-mode install) is accepted
// with an empty publisher; a rotation file without a signature is still refused.
StoredPrivate VerifyStoredPrivate(Session& session, const Value& entry, const std::string& revision,
    bool active, bool payload, bool allow_unsigned = false) {
    session.pins.push_back(Open(session.root / L"versions", true));
    const auto bytes = Read(session.root / L"versions" / (revision + ".json"), kMaxManifestBytes, &session.pins);
    const auto parsed = ParseManifest(bytes);
    if (!parsed || PackageRevision(bytes) != revision || parsed.manifest->id != entry.get_string("id") ||
        (active && parsed.manifest->name != entry.get_string("name"))) Fail("invalid_stored_revision");
    Value signed_by;
    if (allow_unsigned && !Exists(session.root / L"versions" / (revision + ".sig.json"))) {
        if (Exists(session.root / L"versions" / (revision + ".rotation.json"))) Fail("stored_publisher_required");
        signed_by = Value::Object();
    } else {
        const auto signature = Read(session.root / L"versions" / (revision + ".sig.json"), 16384, &session.pins);
        const auto policy = Read(session.root / L"signature-policy.json", kMaxStoreRegistryBytes, &session.pins);
        std::string error;
        if (!VerifyPackageSignature(bytes, signature, policy, error)) Fail("store_signature:" + error);
        if (!json::Parse(signature, signed_by) || signed_by.get_string("publisher").empty()) Fail("stored_publisher_required");
    }
    if (payload && parsed.manifest->native) {
        const auto& native = *parsed.manifest->native;
        // Pin each path before using the shared production hash/PE verifier.
        const auto parent = native.files.empty() ? session.root / L"binaries" : session.root / L"packages" / revision;
        if (!native.files.empty()) session.pins.push_back(Open(session.root / L"packages", true));
        session.pins.push_back(Open(parent, true));
        std::vector<HANDLE> locks;
        const auto entry_path = parent / (native.files.empty() ? native.sha256 + ".dll" : native.library);
        std::string error;
        if (!OpenVerifiedNativePackage(entry_path.wstring(), native, locks, error)) Fail("stored_payload:" + error);
        // Transfer all read locks into Session before any further operation.
        struct Acquired { std::vector<HANDLE>& values; ~Acquired() { for (auto h : values) if (h != INVALID_HANDLE_VALUE) CloseHandle(h); } } acquired{locks};
        session.pins.reserve(session.pins.size() + locks.size());
        for (auto& raw : locks) { auto pin = std::make_unique<Handle>(); pin->value = raw; raw = INVALID_HANDLE_VALUE; session.pins.push_back(std::move(pin)); }
        if (!native.files.empty()) {
            std::set<std::string> expected{native.library};
            for (const auto& file : native.files) expected.insert(file.path);
            for (const auto& file : fs::directory_iterator(parent))
                if (!expected.contains(json::Utf8(file.path().filename().wstring()))) Fail("immutable_revision_extra_member");
        }
    }
    if (payload && !parsed.manifest->native) {
        const std::atomic<bool> not_cancelled{false};
        VisualPayload(session, revision, *parsed.manifest, nullptr, not_cancelled);
    }
    return {*parsed.manifest, signed_by.get_string("publisher")};
}
StoreChangeReview ChangeReview(Session& session, const Value& registry, const std::string& id, StoreChangeAction action) {
    if (action != StoreChangeAction::Enable && action != StoreChangeAction::Disable &&
        action != StoreChangeAction::Uninstall && action != StoreChangeAction::Rollback) Fail("invalid_store_action");
    const auto* entry = Entry(registry, id);
    if (!entry) Fail("store_entry_missing");
    StoreChangeReview review;
    review.root = session.root; review.id = id; review.action = action;
    const auto root_pin = Open(session.root, true);
    BY_HANDLE_FILE_INFORMATION identity{};
    if (!GetFileInformationByHandle(root_pin->value, &identity)) Io("store_root_identity");
    review.store_identity = std::to_string(identity.dwVolumeSerialNumber) + ":" +
        std::to_string(identity.nFileIndexHigh) + ":" + std::to_string(identity.nFileIndexLow);
    review.registry_revision = RegistryRevision(session);
    review.active_revision = entry->get_string("activeRevision");
    review.previous_revision = entry->get_string("previousRevision");
    review.enabled = entry->get_bool("enabled");
    if (action == StoreChangeAction::Disable || action == StoreChangeAction::Uninstall) return review;
    const auto policy_path = session.root / L"signature-policy.json";
    std::string policy_bytes;
    bool policy_allows_unsigned = false;
    // Local developer installs need not have a publisher policy yet. Absence
    // is not an explicit unsigned policy: only developer mode can authorize
    // unsigned targets in that case. Signed revisions still require the real
    // policy in VerifyStoredPrivate. Keep absence distinct in the review.
    if (Exists(policy_path)) {
        policy_bytes = Read(policy_path, kMaxStoreRegistryBytes, &session.pins);
        if (policy_bytes.empty()) Fail("invalid_signature_policy");
        review.policy_revision = PackageRevision(policy_bytes);
        std::string policy_err;
        policy_allows_unsigned = VerifyPackageSignature({}, {}, policy_bytes, policy_err);
        if (!policy_allows_unsigned && policy_err != "signature_required") Fail("invalid_signature_policy:" + policy_err);
    }
    const bool allow_unsigned_enable = devmode::Enabled(session.root) || policy_allows_unsigned;
    // Rolling back leaves the active revision, so an unsigned developer build may be left
    // even with developer mode off; enabling or rolling back TO an unsigned revision needs
    // developer mode (or a store policy with requireSigned:false).
    auto current = VerifyStoredPrivate(session, *entry, review.active_revision, true, action == StoreChangeAction::Enable,
        action == StoreChangeAction::Rollback || (action == StoreChangeAction::Enable && allow_unsigned_enable));
    review.publisher_id = current.publisher;
    auto target = current;
    if (action == StoreChangeAction::Rollback) {
        if (review.previous_revision.empty() || review.previous_revision == review.active_revision) Fail("store_rollback_unavailable");
        target = VerifyStoredPrivate(session, *entry, review.previous_revision, false, true, devmode::Enabled(session.root));
        // Between a signed and an unsigned revision there is no publisher to rotate.
        if (target.publisher != current.publisher && !target.publisher.empty() && !current.publisher.empty()) {
            bool rotation_verified = false;
            const auto active_rot = session.root / L"versions" / (review.active_revision + ".rotation.json");
            const auto prev_rot = session.root / L"versions" / (review.previous_revision + ".rotation.json");
            std::string rot_err;
            if (Exists(active_rot)) {
                const auto rot_bytes = Read(active_rot, 16384, &session.pins);
                rotation_verified = VerifyPublisherRotationPolicy(id, target.publisher, current.publisher, rot_bytes, policy_bytes, rot_err);
            }
            if (!rotation_verified && Exists(prev_rot)) {
                const auto rot_bytes = Read(prev_rot, 16384, &session.pins);
                rotation_verified = VerifyPublisherRotationPolicy(id, current.publisher, target.publisher, rot_bytes, policy_bytes, rot_err);
            }
            if (!rotation_verified) Fail("installed_publisher_mismatch");
        }
    }
    review.native_code = target.manifest.native.has_value();
    review.added_resources = target.manifest.resources;
    // Enabling is a new execution grant: disclose all resources, even if disabled
    // metadata was previously installed. Rollback discloses only newly added ones.
    if (action == StoreChangeAction::Rollback) std::erase_if(review.added_resources, [&](const auto& resource) {
        return std::find(current.manifest.resources.begin(), current.manifest.resources.end(), resource) != current.manifest.resources.end();
    });
    std::sort(review.added_resources.begin(), review.added_resources.end());
    return review;
}
StoreChangeResult CommitChange(Session& session, const StoreChangeReview& authorized, const StoreChangeConsent& consent,
    const std::atomic<bool>& cancelled, const std::function<void()>& hook) {
    CheckCancel(cancelled);
    auto registry = Registry(session);
    const auto review = ChangeReview(session, registry, authorized.id, authorized.action);
    if (review != authorized) Fail("store_review_stale");
    if (!consent.approved) Fail("store_confirmation_required");
    if (review.native_code && !consent.native_execution) Fail("native_confirmation_required");
    if (!review.added_resources.empty() && !consent.added_resources) Fail("resource_confirmation_required");
    StoreChangeResult result;
    result.changed = review.action == StoreChangeAction::Uninstall || review.action == StoreChangeAction::Rollback ||
        (review.action == StoreChangeAction::Enable ? !review.enabled : review.enabled);
    CheckCancel(cancelled);
    if (!result.changed) return result;
    auto packages = Value::Array();
    for (auto item : registry.find("packages")->items()) {
        if (item.get_string("id") == review.id) {
            if (review.action == StoreChangeAction::Uninstall) continue;
            if (review.action == StoreChangeAction::Rollback) {
                const auto target = VerifyStoredPrivate(session, item, review.previous_revision, false, false,
                    devmode::Enabled(session.root));
                item.set("name", target.manifest.name);
                item.set("activeRevision", review.previous_revision); item.set("previousRevision", review.active_revision);
            } else item.set("enabled", review.action == StoreChangeAction::Enable);
        }
        packages.push(std::move(item));
    }
    registry.set("packages", std::move(packages));
    auto temporary = WriteTemporary(session.root, json::Serialize(registry), cancelled);
    if (hook) hook();
    CheckCancel(cancelled);
    if (RegistryRevision(session) != review.registry_revision) Fail("store_review_stale");
    if (Exists(session.root / L"registry.json")) { auto pin = Open(session.root / L"registry.json", false); }
    Rename(temporary, session.root / L"registry.json", true, cancelled);
    result.restart_required = true; // No checks/cancellation after the commit point.
    if (review.action == StoreChangeAction::Uninstall || review.action == StoreChangeAction::Rollback) {
        command_projection::Invalidate(review.id);
    }
    if (review.action == StoreChangeAction::Disable || review.action == StoreChangeAction::Uninstall) {
        NotifyPackageAssociationsCleanup(review.id);
    }
    if (review.action == StoreChangeAction::Uninstall) {
        try { (void)PurgeCommandProjectionFile(session.root.parent_path().wstring(), review.id); } catch (...) {}
        if (consent.purge_data) {
            try { (void)PurgeOwnSettings(session.root.parent_path().wstring(), review.id); } catch (...) {}
        }
    }
    return result;
}
struct TrustProposal {
    PublisherTrustReview review;
    std::string original, proposed;
};
TrustProposal Trust(Session& session, const VerifiedPackage& package) {
    TrustProposal proposal;
    auto& review = proposal.review;
    review.root = session.root.native(); review.package_revision = package.Revision();
    review.publisher_id = package.PublisherId(); review.store_exists = session.root_exists;
    Value policy;
    const auto path = session.root / L"signature-policy.json";
    if (session.root_exists && Exists(path)) {
        proposal.original = Read(path, kMaxStoreRegistryBytes);
        std::string error;
        // Reuse the complete policy validator without granting a signing identity.
        const bool valid = VerifyPackageSignature({}, {}, proposal.original, error);
        if ((!valid && error != "signature_required") || !json::Parse(proposal.original, policy)) Fail("invalid_signature_policy:" + error);
        review.policy_revision = PackageRevision(proposal.original);
    } else {
        policy = Value::Object(); policy.set("formatVersion", 1); policy.set("requireSigned", !session.root_exists || session.root_created); policy.set("publishers", Value::Array());
    }
    const auto* entries = policy.find("publishers");
    if (!entries || !entries->is_array()) Fail("invalid_signature_policy");
    auto pins = *entries;
    for (const auto& pin : pins.items()) if (pin.get_string("id") == package.PublisherId()) {
        if (pin.get_string("publicKey") != package.PublisherKey()) Fail("publisher_key_changed");
        review.already_trusted = true;
    }
    if (!review.already_trusted) {
        if (pins.size() >= 32) Fail("publisher_policy_full");
        auto pin = Value::Object(); pin.set("id", package.PublisherId()); pin.set("publicKey", package.PublisherKey()); pins.push(std::move(pin));
        policy.set("publishers", std::move(pins));
    }
    proposal.proposed = review.already_trusted ? proposal.original : json::Serialize(policy);
    if (proposal.proposed.size() > kMaxStoreRegistryBytes) Fail("publisher_policy_size_limit");
    std::string error;
    if (!VerifyPackageSignature(package.ManifestBytes(), package.SignatureBytes(), proposal.proposed, error)) Fail("publisher_proposal_invalid:" + error);
    return proposal;
}
} // namespace
bool ReadInstalledStore(const fs::path& root, InstalledSnapshot& out, std::string& error) {
    error.clear();
    try {
        Session session(root, false, true);
        InstalledSnapshot snapshot; snapshot.root = session.root; snapshot.missing = !session.root_exists;
        if (session.root_exists) {
            const auto policy_path = session.root / L"signature-policy.json";
            if (Exists(policy_path)) {
                try {
                    const auto policy_bytes = Read(policy_path, kMaxStoreRegistryBytes, &session.pins);
                    std::string policy_err;
                    snapshot.policy_allows_unsigned = VerifyPackageSignature({}, {}, policy_bytes, policy_err);
                } catch (...) {
                    snapshot.policy_allows_unsigned = false;
                }
            }
            const auto registry = Registry(session); snapshot.registry_revision = RegistryRevision(session);
            for (const auto& item : registry.find("packages")->items()) {
                InstalledEntry row;
                row.id = item.get_string("id"); row.name = item.get_string("name"); row.enabled = item.get_bool("enabled");
                row.revision = item.get_string("activeRevision"); row.previous_revision = item.get_string("previousRevision");
                try {
                    const auto metadata = VerifyStoredPrivate(session, item, row.revision, true, false);
                    row.publisher_id = metadata.publisher; row.resources = metadata.manifest.resources;
                    row.native_code = metadata.manifest.native.has_value();
                    if (metadata.manifest.showcase) row.version = metadata.manifest.showcase->version;
                } catch (const std::exception& e) { row.error = e.what(); }
                snapshot.entries.push_back(std::move(row));
            }
        }
        out = std::move(snapshot); return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}
bool ReviewStoreChange(const fs::path& root, const std::string& id, StoreChangeAction action,
    StoreChangeReview& out, std::string& error) {
    error.clear();
    try {
        Session session(root); const auto registry = Registry(session);
        auto review = ChangeReview(session, registry, id, action); out = std::move(review); return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}
namespace {
bool CommitChangePublic(const fs::path& root, const StoreChangeReview& review, const StoreChangeConsent& consent,
    const std::atomic<bool>& cancelled, StoreChangeResult& out, std::string& error, const std::function<void()>& hook) {
    error.clear();
    try {
        CheckCancel(cancelled);
        if (review.root != root.lexically_normal()) Fail("store_review_stale");
        Session session(root);
        auto result = CommitChange(session, review, consent, cancelled, hook); out = result; return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}
}
bool CommitStoreChange(const fs::path& root, const StoreChangeReview& review, const StoreChangeConsent& consent,
    const std::atomic<bool>& cancelled, StoreChangeResult& out, std::string& error) {
    return CommitChangePublic(root, review, consent, cancelled, out, error, {});
}
namespace {
bool IsGcSkipError(DWORD code) noexcept {
    return code == ERROR_SHARING_VIOLATION || code == ERROR_LOCK_VIOLATION ||
        code == ERROR_USER_MAPPED_FILE || code == ERROR_ACCESS_DENIED;
}
enum class GcOpenStatus { Opened, Locked, Missing, SkipNonRegular };
struct GcFileHandle {
    Handle handle;
    uint64_t bytes = 0;
};
GcOpenStatus OpenExclusiveRegularForDelete(const fs::path& path, GcFileHandle& out) {
    out.bytes = 0;
    out.handle.value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (out.handle.value == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return GcOpenStatus::Missing;
        if (IsGcSkipError(code)) return GcOpenStatus::Locked;
        SetLastError(code);
        Io("gc_open");
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(out.handle.value, &info)) Io("gc_file_info");
    if (GetFileType(out.handle.value) != FILE_TYPE_DISK ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
        CloseHandle(out.handle.value);
        out.handle.value = INVALID_HANDLE_VALUE;
        return GcOpenStatus::SkipNonRegular;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(out.handle.value, &size) || size.QuadPart < 0) Io("gc_file_size");
    out.bytes = static_cast<uint64_t>(size.QuadPart);
    return GcOpenStatus::Opened;
}
bool MarkGroupForDelete(std::vector<GcFileHandle>& handles, uint64_t& bytes_out, bool& locked_out) {
    bytes_out = 0;
    locked_out = false;
    FILE_DISPOSITION_INFO mark{TRUE};
    for (size_t i = 0; i < handles.size(); ++i) {
        if (!SetFileInformationByHandle(handles[i].handle.value, FileDispositionInfo, &mark, sizeof(mark))) {
            const DWORD code = GetLastError();
            FILE_DISPOSITION_INFO unmark{FALSE};
            for (size_t j = 0; j < i; ++j) {
                SetFileInformationByHandle(handles[j].handle.value, FileDispositionInfo, &unmark, sizeof(unmark));
            }
            if (IsGcSkipError(code)) { locked_out = true; return false; }
            SetLastError(code);
            Io("gc_delete");
        }
        bytes_out += handles[i].bytes;
    }
    return true;
}
bool ParseVersionArtifact(std::string_view name, std::string& sha) {
    for (std::string_view suffix : {std::string_view(".assets.json"), std::string_view(".rotation.json"), std::string_view(".sig.json"), std::string_view(".json")}) {
        if (name.size() == 64 + suffix.size() && name.substr(64) == suffix) {
            std::string candidate(name.substr(0, 64));
            if (Hash(candidate)) { sha = std::move(candidate); return true; }
            return false;
        }
    }
    return false;
}
} // namespace
bool GcInstalledStore(const fs::path& root, StoreGcResult& out, std::string& error) {
    error.clear();
    try {
        Session session(root, false, true);
        StoreGcResult result;
        if (!session.root_exists) { out = result; return true; }
        const auto registry = Registry(session);
        std::set<std::string> retained_revisions;
        for (const auto& item : registry.find("packages")->items()) {
            retained_revisions.insert(item.get_string("activeRevision"));
            if (const auto prev = item.get_string("previousRevision"); !prev.empty()) retained_revisions.insert(prev);
        }
        std::set<std::string> retained_binaries;
        bool can_sweep_binaries = true;
        const auto versions_dir = session.root / L"versions";
        const bool versions_exists = Exists(versions_dir);
        if (versions_exists) session.pins.push_back(Open(versions_dir, true));
        if (!retained_revisions.empty()) {
            if (!versions_exists) {
                can_sweep_binaries = false;
            } else {
                for (const auto& rev : retained_revisions) {
                    const auto manifest_path = versions_dir / (rev + ".json");
                    if (!Exists(manifest_path)) { can_sweep_binaries = false; continue; }
                    try {
                        const auto bytes = Read(manifest_path, kMaxManifestBytes);
                        const auto parsed = ParseManifest(bytes);
                        if (!parsed) { can_sweep_binaries = false; continue; }
                        if (parsed.manifest->native && parsed.manifest->native->files.empty())
                            retained_binaries.insert(parsed.manifest->native->sha256);
                    } catch (...) {
                        can_sweep_binaries = false;
                    }
                }
            }
        }
        // Only descend into directories described by a valid orphan visual manifest.
        // Other (including foreign/reparse) subdirectories retain the old skip behavior.
        std::map<std::string, std::vector<ManifestAssetRef>> orphan_assets;
        std::map<std::string, std::vector<fs::path>> version_groups;
        if (versions_exists) {
            for (const auto& entry : fs::directory_iterator(versions_dir)) {
                std::string sha;
                const auto name = json::Utf8(entry.path().filename().wstring());
                if (ParseVersionArtifact(name, sha) && !retained_revisions.contains(sha)) {
                    version_groups[sha].push_back(entry.path());
                }
            }
            for (auto& [sha, paths] : version_groups) {
                const auto manifest_path = versions_dir / (sha + ".json");
                if (Exists(manifest_path)) {
                    try {
                        const auto bytes = Read(manifest_path, kMaxManifestBytes);
                        const auto parsed = ParseManifest(bytes);
                        if (parsed && !parsed.manifest->native && PackageRevision(bytes) == sha) {
                            auto refs = CollectManifestAssetRefs(*parsed.manifest);
                            if (!refs.empty() && refs.size() <= kMaxVisualAssetFiles) orphan_assets.emplace(sha, std::move(refs));
                        }
                    } catch (const std::exception&) { /* unreadable metadata never authorizes descent */ }
                }
            }
        }
        const auto binaries_dir = session.root / L"binaries";
        if (can_sweep_binaries && Exists(binaries_dir)) {
            session.pins.push_back(Open(binaries_dir, true));
            std::vector<fs::path> candidates;
            for (const auto& entry : fs::directory_iterator(binaries_dir)) {
                const auto name = json::Utf8(entry.path().filename().wstring());
                if (name.size() == 68 && name.substr(64) == ".dll") {
                    const std::string sha = name.substr(0, 64);
                    if (Hash(sha) && !retained_binaries.contains(sha)) candidates.push_back(entry.path());
                }
            }
            std::sort(candidates.begin(), candidates.end());
            for (const auto& p : candidates) {
                std::vector<GcFileHandle> handles(1);
                const auto status = OpenExclusiveRegularForDelete(p, handles[0]);
                if (status == GcOpenStatus::Locked) { ++result.skipped_locked; continue; }
                if (status != GcOpenStatus::Opened) continue;
                uint64_t file_bytes = 0;
                bool locked = false;
                if (!MarkGroupForDelete(handles, file_bytes, locked)) {
                    if (locked) ++result.skipped_locked;
                    continue;
                }
                handles.clear();
                ++result.removed_binaries;
                result.reclaimed_bytes += file_bytes;
            }
        }
        const auto packages_dir = session.root / L"packages";
        if (Exists(packages_dir)) {
            session.pins.push_back(Open(packages_dir, true));
            std::vector<fs::path> candidates;
            for (const auto& entry : fs::directory_iterator(packages_dir)) {
                const auto name = json::Utf8(entry.path().filename().wstring());
                if (Hash(name) && !retained_revisions.contains(name)) candidates.push_back(entry.path());
            }
            std::sort(candidates.begin(), candidates.end());
            for (const auto& pkg_dir : candidates) {
                Handle dir_handle;
                dir_handle.value = CreateFileW(pkg_dir.c_str(), FILE_READ_ATTRIBUTES | DELETE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
                if (dir_handle.value == INVALID_HANDLE_VALUE) {
                    const DWORD code = GetLastError();
                    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) continue;
                    if (IsGcSkipError(code)) { ++result.skipped_locked; continue; }
                    SetLastError(code);
                    Io("gc_open_package");
                }
                BY_HANDLE_FILE_INFORMATION dir_info{};
                if (!GetFileInformationByHandle(dir_handle.value, &dir_info)) Io("gc_package_info");
                if (GetFileType(dir_handle.value) != FILE_TYPE_DISK ||
                    (dir_info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
                    !(dir_info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                    continue;
                }
                std::vector<fs::path> member_paths;
                std::vector<Handle> child_dirs;
                const auto visual = orphan_assets.find(json::Utf8(pkg_dir.filename().wstring()));
                if (visual != orphan_assets.end()) {
                    std::set<fs::path> allowed_dirs, allowed_files;
                    for (const auto& ref : visual->second) {
                        const auto file = pkg_dir / detail::PathFromUtf8(ref.path);
                        allowed_files.insert(file);
                        for (auto dir = file.parent_path(); dir != pkg_dir; dir = dir.parent_path())
                            allowed_dirs.insert(dir);
                    }
                    // Open parents before children; keep handles against rename until
                    // all files have been removed. Never follow an indirection.
                    bool valid = true;
                    std::vector<fs::path> queue{pkg_dir};
                    for (size_t i = 0; valid && i < queue.size(); ++i) {
                        for (const auto& child : fs::directory_iterator(queue[i])) {
                            if (allowed_files.contains(child.path())) { member_paths.push_back(child.path()); continue; }
                            if (!allowed_dirs.contains(child.path())) { valid = false; break; }
                            try {
                                auto h = Open(child.path(), true, FILE_READ_ATTRIBUTES | DELETE, FILE_SHARE_READ);
                                child_dirs.push_back(std::move(*h));
                                queue.push_back(child.path());
                            } catch (const std::exception&) { valid = false; break; }
                        }
                    }
                    if (!valid) { ++result.skipped_locked; continue; }
                } else {
                    for (const auto& member : fs::directory_iterator(pkg_dir)) member_paths.push_back(member.path());
                }
                std::sort(member_paths.begin(), member_paths.end());
                std::vector<GcFileHandle> handles;
                bool locked = false;
                bool skip_pkg = false;
                for (const auto& member_path : member_paths) {
                    GcFileHandle item;
                    const auto status = OpenExclusiveRegularForDelete(member_path, item);
                    if (status == GcOpenStatus::Opened) handles.push_back(std::move(item));
                    else if (status == GcOpenStatus::Locked) { locked = true; break; }
                    else if (status == GcOpenStatus::SkipNonRegular) { skip_pkg = true; break; }
                }
                if (locked) { ++result.skipped_locked; continue; }
                if (skip_pkg) continue;
                uint64_t pkg_bytes = 0;
                if (!handles.empty() && !MarkGroupForDelete(handles, pkg_bytes, locked)) {
                    if (locked) ++result.skipped_locked;
                    continue;
                }
                handles.clear();
                FILE_DISPOSITION_INFO mark_dir{TRUE};
                while (!child_dirs.empty()) {
                    if (!SetFileInformationByHandle(child_dirs.back().value, FileDispositionInfo, &mark_dir, sizeof(mark_dir))) {
                        skip_pkg = true;
                        break;
                    }
                    child_dirs.pop_back();
                }
                if (skip_pkg) { ++result.skipped_locked; result.reclaimed_bytes += pkg_bytes; continue; }
                if (!SetFileInformationByHandle(dir_handle.value, FileDispositionInfo, &mark_dir, sizeof(mark_dir))) {
                    const DWORD code = GetLastError();
                    CloseHandle(dir_handle.value);
                    dir_handle.value = INVALID_HANDLE_VALUE;
                    if (!RemoveDirectoryW(pkg_dir.c_str())) {
                        const DWORD rm_code = GetLastError();
                        result.reclaimed_bytes += pkg_bytes;
                        if (IsGcSkipError(code) || IsGcSkipError(rm_code) || rm_code == ERROR_DIR_NOT_EMPTY) {
                            ++result.skipped_locked;
                            continue;
                        }
                        SetLastError(rm_code);
                        Io("gc_delete_package");
                    }
                } else {
                    CloseHandle(dir_handle.value);
                    dir_handle.value = INVALID_HANDLE_VALUE;
                }
                ++result.removed_packages;
                result.reclaimed_bytes += pkg_bytes;
            }
        }
        for (auto& [sha, paths] : version_groups) {
            // Keep the manifest available for a later exact-tree sweep when locked.
            if (orphan_assets.contains(sha) && Exists(session.root / L"packages" / sha)) continue;
            std::sort(paths.begin(), paths.end());
            std::vector<GcFileHandle> handles;
            bool locked = false;
            bool skip_group = false;
            for (const auto& p : paths) {
                GcFileHandle item;
                const auto status = OpenExclusiveRegularForDelete(p, item);
                if (status == GcOpenStatus::Opened) handles.push_back(std::move(item));
                else if (status == GcOpenStatus::Locked) { locked = true; break; }
                else if (status == GcOpenStatus::SkipNonRegular) { skip_group = true; break; }
            }
            if (locked) { ++result.skipped_locked; continue; }
            if (skip_group || handles.empty()) continue;
            uint64_t group_bytes = 0;
            if (!MarkGroupForDelete(handles, group_bytes, locked)) {
                if (locked) ++result.skipped_locked;
                continue;
            }
            handles.clear();
            ++result.removed_versions;
            result.reclaimed_bytes += group_bytes;
        }
        out = result;
        return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}
#ifdef PULSE_EXTENSION_INSTALLED_STORE_TESTING
namespace testing {
bool CommitStoreChangeWithHook(const fs::path& root, const StoreChangeReview& review, const StoreChangeConsent& consent,
    const std::atomic<bool>& cancelled, StoreChangeResult& out, std::string& error, const std::function<void()>& hook) {
    return CommitChangePublic(root, review, consent, cancelled, out, error, hook);
}
}
#endif
bool ReviewPublisherTrust(const fs::path& root, const VerifiedPackage& package, PublisherTrustReview& out, std::string& error) {
    error.clear();
    try {
        if (!package) Fail("invalid_verified_package");
        Session session(root, false, true);
        auto proposal = Trust(session, package); out = std::move(proposal.review); return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}
bool CommitPublisherTrust(const fs::path& root, const VerifiedPackage& package, const PublisherTrustReview& review,
    bool approved, const std::atomic<bool>& cancelled, PublisherTrustResult& out, std::string& error) {
    error.clear();
    try {
        CheckCancel(cancelled);
        if (!package) Fail("invalid_verified_package");
        if (!approved) Fail("publisher_confirmation_required");
        if (review.root != root.lexically_normal().native() || review.package_revision != package.Revision() || review.publisher_id != package.PublisherId())
            Fail("publisher_review_stale");
        Session session(root, true);
        CheckCancel(cancelled);
        auto proposal = Trust(session, package);
        if (review.store_exists != !session.root_created || review.policy_revision != proposal.review.policy_revision ||
            review.already_trusted != proposal.review.already_trusted) Fail("publisher_review_stale");
        PublisherTrustResult result; result.root_created = session.root_created;
        if (proposal.proposed != proposal.original) {
            auto temporary = WriteTemporary(session.root, proposal.proposed, cancelled);
            const auto path = session.root / L"signature-policy.json";
            const bool exists = Exists(path);
            if (exists != !proposal.review.policy_revision.empty()) Fail("publisher_review_stale");
            const auto current = exists ? Read(path, kMaxStoreRegistryBytes) : std::string{};
            if (current != proposal.original) Fail("publisher_review_stale");
            CheckCancel(cancelled);
            Rename(temporary, path, true, cancelled);
            result.changed = true;
        } else CheckCancel(cancelled);
        out = result; return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}
bool ReviewInstallWithRotation(const fs::path& root, const VerifiedPackage& package,
    std::string_view rotation, InstallReview& out, std::string& error) {
    error.clear();
    try {
        if (!package) Fail("invalid_verified_package");
        Session session(root); const auto registry = Registry(session);
        auto review = Review(session, package, registry, rotation); out = std::move(review); return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}
bool ReviewInstall(const fs::path& root, const VerifiedPackage& package, InstallReview& out, std::string& error) {
    return ReviewInstallWithRotation(root, package, {}, out, error);
}
namespace {
bool CommitPublic(const fs::path& root, const VerifiedPackage& package, std::string_view rotation,
    const InstallReview& review, const InstallConsent& consent, const std::atomic<bool>& cancelled,
    InstallResult& out, std::string& error, const std::function<void()>& hook) {
    error.clear();
    try {
        CheckCancel(cancelled); if (!package) Fail("invalid_verified_package");
        Session session(root); auto result = Commit(session, package, review, consent, cancelled, hook, rotation);
        out = std::move(result); return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}
}
bool CommitInstallWithRotation(const fs::path& root, const VerifiedPackage& package,
    std::string_view rotation, const InstallReview& review, const InstallConsent& consent,
    const std::atomic<bool>& cancelled, InstallResult& out, std::string& error) {
    return CommitPublic(root, package, rotation, review, consent, cancelled, out, error, {});
}
bool CommitInstall(const fs::path& root, const VerifiedPackage& package, const InstallReview& review,
    const InstallConsent& consent, const std::atomic<bool>& cancelled, InstallResult& out, std::string& error) {
    return CommitPublic(root, package, {}, review, consent, cancelled, out, error, {});
}
#ifdef PULSE_EXTENSION_INSTALL_TRANSACTION_TESTING
namespace testing {
bool CommitInstallWithHooks(const fs::path& root, const VerifiedPackage& package, const InstallReview& review,
    const InstallConsent& consent, const std::atomic<bool>& cancelled, InstallResult& out, std::string& error,
    const InstallHooks& hooks) {
    struct Scope {
        const InstallHooks* previous = install_hooks;
        explicit Scope(const InstallHooks& value) { install_hooks = &value; }
        ~Scope() { install_hooks = previous; }
    } scope(hooks);
    return CommitPublic(root, package, {}, review, consent, cancelled, out, error, hooks.before_commit);
}
bool CommitInstallWithHook(const fs::path& root, const VerifiedPackage& package, const InstallReview& review,
    const InstallConsent& consent, const std::atomic<bool>& cancelled, InstallResult& out, std::string& error,
    const BeforeCommit& before_commit) {
    return CommitPublic(root, package, {}, review, consent, cancelled, out, error, before_commit);
}
}
#endif
}