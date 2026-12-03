// Accepts an official signed release snapshot for replay, or --online for WinHTTP.
// Never installs into the user store or loads/executes a native DLL.
#include "../app/extensions/store/package_download.h"
#include "../app/extensions/store/catalog_client.h"
#include "../app/extensions/store/publisher_trust.h"
#include "../app/extensions/store/install_transaction.h"
#include "../app/extensions/store/installed_store.h"
#include "../app/extensions/package_store.h"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace pulse::extensions;
using namespace pulse::extensions::store;
namespace {
std::string Read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("missing fixture: " + path.string());
    return {std::istreambuf_iterator<char>(in), {}};
}
void Check(bool ok, std::string_view step, const std::string& error = {}) {
    if (!ok) throw std::runtime_error(std::string(step) + ": " + error);
}
void Probe(const Catalog& catalog, const fs::path& assets, const fs::path& root, const Extension& ext) {
    const auto& rel = ext.versions.front();
    const auto tag = ext.id + "-" + rel.version;
    bool corrupt = false;
    const auto reader = [&](std::wstring_view url, uint64_t, const std::atomic<bool>&,
        const std::function<bool(const void*, DWORD)>& consume, pulse::app::UpdateError&, DWORD&) {
        const auto name = fs::path(url.substr(url.find_last_of(L'/') + 1));
        auto bytes = Read(assets / tag / name);
        if (corrupt && name.extension() == L".pulse-ext" && !bytes.empty()) bytes.back() ^= 1;
        return consume(bytes.data(), static_cast<DWORD>(bytes.size()));
    };
    std::atomic<bool> cancel{false};
    PackageDownload fetched;
    std::string error;
    if (!assets.empty()) {
        corrupt = true;
        Check(!FetchCatalogPackage(catalog, ext.id, rel.version, cancel, fetched, error, reader) &&
            error == "package_download_hash_mismatch" && !fetched.package, "tampered archive rejected", error);
        corrupt = false;
    }
    Check(assets.empty() ? FetchCatalogPackage(catalog, ext.id, rel.version, cancel, fetched, error)
                         : FetchCatalogPackage(catalog, ext.id, rel.version, cancel, fetched, error, reader),
          "signed download", error);
    const auto& package = fetched.package;
    PublisherTrustReview trust;
    PublisherTrustResult trusted;
    Check(ReviewPublisherTrust(root, package, trust, error), "publisher review", error);
    if (!trust.already_trusted)
        Check(CommitPublisherTrust(root, package, trust, true, cancel, trusted, error), "approve publisher", error);
    InstallReview review;
    InstallResult installed;
    const bool native = package.Declaration().native.has_value();
    Check(ReviewInstall(root, package, review, error) && review.native_code == native, "installation disclosure", error);
    if (native)
        Check(!CommitInstall(root, package, review, {true, false, true, true}, cancel, installed, error) &&
              error == "native_confirmation_required", "native consent required", error);
    Check(CommitInstall(root, package, review, {true, native, true, true}, cancel, installed, error) &&
        installed.changed && installed.enabled, "enabled installation", error);
    auto loaded = LoadPackageStore(root.wstring());
    Check(loaded && loaded.packages.size() == 1 && loaded.packages.front().id == ext.id, "startup read", loaded.error);
    const auto& manifest = loaded.packages.front();
    Check(native || !manifest.layouts.empty() || !manifest.themes.empty() || !manifest.icon_themes.empty(), "appearance contributions");
    if (ext.id == "pulse.theme.morning-mist")
        Check(manifest.themes.size() == 1 && manifest.themes[0].material.effect == ManifestMaterialEffect::LiquidGlass,
            "morning mist liquid-glass declaration");
    const auto refs = CollectManifestAssetRefs(manifest);
    for (const auto& ref : refs) {
        std::string bytes;
        auto allowed = ref.is_icon ? std::span<const std::string_view>(kIconAssetExtensions)
                                   : std::span<const std::string_view>(kWallpaperAssetExtensions);
        Check(ReadSafePackageAssetBytes(loaded.package_dirs.front(), ref.path, allowed,
              ref.is_icon ? kMaxIconAssetBytes : kMaxWallpaperAssetBytes, bytes, &error), "resolve installed asset", error);
        const auto it = std::find_if(package.Files().begin(), package.Files().end(), [&](const auto& f) { return f.name == ref.path; });
        Check(it != package.Files().end() && it->bytes == bytes, "equal release asset bytes");
    }
    if (!refs.empty()) {
        auto target = fs::path(loaded.package_dirs.front()) / fs::path(std::u8string(refs.front().path.begin(), refs.front().path.end()));
        Check(fs::remove(target) && !LoadPackageStore(root.wstring()), "missing installed asset rejected at startup");
        { std::ofstream out(target, std::ios::binary | std::ios::trunc); out << "tampered"; Check(bool(out), "negative fixture"); }
        Check(!LoadPackageStore(root.wstring()), "tampered installed asset rejected at startup");
        StoreChangeReview enable;
        Check(!ReviewStoreChange(root, ext.id, StoreChangeAction::Enable, enable, error), "tamper blocks enable");
    }
    StoreChangeReview remove;
    StoreChangeResult removed;
    Check(ReviewStoreChange(root, ext.id, StoreChangeAction::Uninstall, remove, error) &&
        CommitStoreChange(root, remove, {true, false, false, false}, cancel, removed, error), "uninstall", error);
    auto empty = LoadPackageStore(root.wstring());
    Check(empty && empty.packages.empty(), "uninstalled package absent");
    StoreGcResult gc;
    Check(GcInstalledStore(root, gc, error) && gc.removed_versions == 1 &&
        gc.removed_packages == (!refs.empty() || (native && !manifest.native->files.empty()) ? 1u : 0u) &&
        !fs::exists(root / "versions" / (package.Revision() + ".assets.json")) &&
        !fs::exists(root / "packages" / package.Revision()), "collect retired payload and metadata", error);
    std::cout << "[PASS] " << ext.id << "@" << rel.version << " minPulse=" << rel.min_pulse
              << " themes=" << manifest.themes.size() << " layouts=" << manifest.layouts.size()
              << " icons=" << manifest.icon_themes.size() << " verifiedAssets=" << refs.size() << '\n';
}
}
int wmain(int argc, wchar_t** argv) {
    if (argc < 3) { std::cerr << "Usage: visual-store-probe (--online | SIGNED_INDEX_DIR ASSETS_DIR) ID [ID ...]\n"; return 2; }
    try {
        Catalog catalog;
        std::string error;
        const bool online = std::wstring_view(argv[1]) == L"--online";
        const int first_id = online ? 2 : 3;
        if (argc <= first_id) return 2;
        fs::path assets;
        if (online) {
            pulse::app::SetUpdateSource(pulse::app::UpdateSource::GitHub);
            CatalogSnapshot snapshot;
            const std::atomic<bool> cancel{false};
            Check(FetchCatalog({}, cancel, snapshot, error) == CatalogFetchStatus::Online, "online signed catalog", error);
            catalog = std::move(snapshot.catalog);
        } else {
            assets = argv[2];
            const fs::path index(argv[1]);
            Check(LoadVerifiedCatalog(Read(index / L"index.json"), Read(index / L"index.sig.json"), catalog, error),
                  "official catalog signature/schema", error);
        }
        std::cout << "[PASS] official catalog entries=" << catalog.extensions.size() << '\n';
        const auto base = fs::temp_directory_path() / (L"pulse-visual-store-" + std::to_wstring(GetCurrentProcessId()) +
            L"-" + std::to_wstring(GetTickCount64()));
        Check(fs::create_directory(base), "fresh isolated root");
        int failures = 0;
        for (int i = first_id; i < argc; ++i) {
            const auto id = fs::path(argv[i]).string();
            const auto ext = std::find_if(catalog.extensions.begin(), catalog.extensions.end(),
                [&](const auto& item) { return item.id == id; });
            try {
                Check(ext != catalog.extensions.end(), "release in catalog");
                Probe(catalog, assets, base / std::to_string(i) / "extensions", *ext);
            } catch (const std::exception& e) { std::cerr << "[FAIL] " << id << " " << e.what() << '\n'; ++failures; }
        }
        if (failures) std::wcerr << L"Diagnostics retained: " << base << L'\n';
        else fs::remove_all(base);
        return failures ? 1 : 0;
    } catch (const std::exception& e) { std::cerr << "[FAIL] " << e.what() << '\n'; return 1; }
}
