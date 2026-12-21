#include "../../app/extensions/icon_registry.h"
#include "../../app/extension_settings_target.h"
#include "../../app/extensions/manifest.h"
#include "../../app/extensions/package_revision.h"
#include "../../app/extensions/package_store.h"
#include "../../common/json_value.h"
#include "../../ui/FluentTokens.h"
#include "../../ui/icon_theme_cache.h"

#include <windows.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace pulse::extensions;
namespace ui = pulse::ui;
namespace fs = std::filesystem;

int g_pass = 0;
int g_fail = 0;

void Check(bool ok, const char* label, const std::string& detail = {}) {
    if (ok) {
        ++g_pass;
        std::printf("[PASS] %s\n", label);
    } else {
        ++g_fail;
        if (detail.empty()) std::printf("[FAIL] %s\n", label);
        else std::printf("[FAIL] %s (%s)\n", label, detail.c_str());
    }
}

struct TempDir {
    fs::path path;
    explicit TempDir(const char* prefix) {
        const fs::path base = fs::temp_directory_path();
        path = base / (std::string(prefix) + "-" + std::to_string(GetCurrentProcessId()) + "-" +
                       std::to_string(GetTickCount64()));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~TempDir() {
        // Remove any junctions first without recursing into their targets.
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(path, ec); it != fs::recursive_directory_iterator(); ) {
            const DWORD attrs = GetFileAttributesW(it->path().c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
                const fs::path p = it->path();
                it.disable_recursion_pending();
                ++it;
                if (attrs & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(p.c_str());
                else DeleteFileW(p.c_str());
                continue;
            }
            ++it;
        }
        fs::remove_all(path, ec);
    }
};

bool WriteFileBytes(const fs::path& p, const std::string& bytes) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

bool CreateDirectoryJunction(const fs::path& link_path, const fs::path& target_path) {
    std::wstring cmd = L"cmd.exe /c mklink /J \"" + link_path.wstring() + L"\" \"" + target_path.wstring() + L"\" >nul 2>&1";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');
    if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    WaitForSingleObject(pi.hProcess, 5000);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return exit_code == 0;
}

std::string WrapManifest(const std::string& extra) {
    return R"({"apiVersion":1,"id":"com.example.visual","name":"Visual Pack")" + extra + "}";
}

void TestSafeAssetPathResolution() {
    TempDir tmp("pulse-l2c-safe-path");
    const fs::path pkg = tmp.path / "pkg";
    const fs::path outside = tmp.path / "outside";
    const std::string valid_svg = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><path d="M4 4h16v16H4z" fill="#4A63D8"/></svg>)";
    const std::string valid_png = std::string("\x89PNG\r\n\x1a\n", 8) + std::string(64, 'P');

    Check(WriteFileBytes(pkg / "assets" / "icons" / "rust.svg", valid_svg), "fixture: create valid svg");
    Check(WriteFileBytes(pkg / "assets" / "icons" / "UPPER.SVG", valid_svg), "fixture: create uppercase .SVG");
    Check(WriteFileBytes(pkg / "wallpapers" / "hero.png", valid_png), "fixture: create valid png");
    Check(WriteFileBytes(pkg / "wallpapers" / "night.webp", "RIFFxxxxWEBPVP8 "), "fixture: create valid webp");
    Check(WriteFileBytes(pkg / "assets" / "empty.svg", ""), "fixture: create empty svg");
    Check(WriteFileBytes(pkg / "assets" / "exact128k.svg", std::string(kMaxIconAssetBytes, 'a')), "fixture: create exact 128 KiB svg");
    Check(WriteFileBytes(pkg / "assets" / "over128k.svg", std::string(kMaxIconAssetBytes + 1, 'a')), "fixture: create oversized svg");
    Check(WriteFileBytes(pkg / "assets" / "bad.exe", "MZ"), "fixture: create disallowed .exe");
    Check(WriteFileBytes(outside / "secret.svg", valid_svg), "fixture: create outside secret.svg");
    Check(WriteFileBytes(outside / "secret.png", valid_png), "fixture: create outside secret.png");

    std::string err;
    auto ok_svg = ResolveSafePackageAssetPath(pkg.wstring(), "assets/icons/rust.svg", kIconAssetExtensions, kMaxIconAssetBytes, &err);
    Check(ok_svg.has_value(), "ResolveSafePackageAssetPath accepts valid nested .svg", err);

    auto ok_upper = ResolveSafePackageAssetPath(pkg.wstring(), "assets/icons/UPPER.SVG", kIconAssetExtensions, kMaxIconAssetBytes, &err);
    Check(ok_upper.has_value(), "ResolveSafePackageAssetPath accepts uppercase .SVG", err);

    auto ok_exact = ResolveSafePackageAssetPath(pkg.wstring(), "assets/exact128k.svg", kIconAssetExtensions, kMaxIconAssetBytes, &err);
    Check(ok_exact.has_value(), "ResolveSafePackageAssetPath accepts exact 128 KiB .svg", err);

    auto ok_png = ResolveSafePackageAssetPath(pkg.wstring(), "wallpapers/hero.png", kWallpaperAssetExtensions, kMaxWallpaperAssetBytes, &err);
    Check(ok_png.has_value(), "ResolveSafePackageAssetPath accepts valid .png wallpaper", err);

    auto ok_webp = ResolveSafePackageAssetPath(pkg.wstring(), "wallpapers/night.webp", kWallpaperAssetExtensions, kMaxWallpaperAssetBytes, &err);
    Check(ok_webp.has_value(), "ResolveSafePackageAssetPath accepts valid .webp wallpaper", err);

    // Traversal, drive, backslash, control chars, ADS, reserved names, bad extensions, empty/oversized.
    const char* bad_icon_paths[] = {
        "",
        "../outside/secret.svg",
        "assets/../../outside/secret.svg",
        "/assets/icons/rust.svg",
        "assets\\icons\\rust.svg",
        "C:/Windows/win.svg",
        "C:rust.svg",
        "assets/icons/rust.svg:stream",
        "assets/icons/rust\n.svg",
        "assets/CON.svg",
        "assets/NUL.svg",
        "assets/COM1.svg",
        "assets/icons//rust.svg",
        "assets/icons/./rust.svg",
        "assets/bad.exe",
        "wallpapers/hero.png",
        "assets/empty.svg",
        "assets/over128k.svg",
        "assets/missing.svg",
    };
    for (const char* bad : bad_icon_paths) {
        std::string rerr;
        const auto res = ResolveSafePackageAssetPath(pkg.wstring(), bad, kIconAssetExtensions, kMaxIconAssetBytes, &rerr);
        Check(!res.has_value(), (std::string("ResolveSafePackageAssetPath rejects icon path: ") + bad).c_str(), rerr);
    }

    // Disallowed wallpaper extension (.svg not allowed for wallpaper) and custom max_bytes cap.
    Check(!ResolveSafePackageAssetPath(pkg.wstring(), "assets/icons/rust.svg", kWallpaperAssetExtensions, kMaxWallpaperAssetBytes).has_value(),
          "ResolveSafePackageAssetPath rejects .svg under wallpaper whitelist");
    Check(!ResolveSafePackageAssetPath(pkg.wstring(), "wallpapers/hero.png", kWallpaperAssetExtensions, 16).has_value(),
          "ResolveSafePackageAssetPath enforces max_bytes ceiling for wallpaper");

    // NTFS directory junction reparse point inside pkg_dir pointing outside.
    const fs::path junction = pkg / "linked_outside";
    const bool junction_created = CreateDirectoryJunction(junction, outside);
    Check(junction_created, "fixture: create NTFS junction without elevation");
    if (junction_created) {
        std::string jerr;
        Check(!ResolveSafePackageAssetPath(pkg.wstring(), "linked_outside/secret.svg", kIconAssetExtensions, kMaxIconAssetBytes, &jerr).has_value(),
              "ResolveSafePackageAssetPath blocks NTFS directory junction traversal", jerr);
        std::string jbytes;
        Check(!ReadSafePackageAssetBytes(pkg.wstring(), "linked_outside/secret.svg", kIconAssetExtensions, kMaxIconAssetBytes, jbytes, &jerr),
              "ReadSafePackageAssetBytes blocks NTFS directory junction read", jerr);
    }

    // Package root itself being a junction must also be rejected.
    const fs::path pkg_junction = tmp.path / "pkg_link";
    if (CreateDirectoryJunction(pkg_junction, pkg)) {
        std::string rerr;
        Check(!ResolveSafePackageAssetPath(pkg_junction.wstring(), "assets/icons/rust.svg", kIconAssetExtensions, kMaxIconAssetBytes, &rerr).has_value(),
              "ResolveSafePackageAssetPath rejects pkg_dir that is itself a reparse point", rerr);
    }

    // Optional file symlink check (only if OS grants symlink privilege without elevation).
    const fs::path file_link = pkg / "assets" / "sym.svg";
    if (CreateSymbolicLinkW(file_link.c_str(), (outside / "secret.svg").c_str(), 0)) {
        Check(!ResolveSafePackageAssetPath(pkg.wstring(), "assets/sym.svg", kIconAssetExtensions, kMaxIconAssetBytes).has_value(),
              "ResolveSafePackageAssetPath blocks file symlink reparse point");
    }
}

void TestManifestIconThemesAndWallpaperMaterial() {
    // 1. Declarative-only iconThemes + inline contributes.icons + .svg paths.
    const std::string valid_icon_manifest = WrapManifest(
        R"(,"contributes":{)"
        R"("icons":[{"id":"rust-mark","viewBox":24,"layers":[{"path":"M4 4h16v16H4z","fill":true,"color":"accent"}]}],)"
        R"("iconThemes":[)"
        R"({"id":"dev-icons","name":{"zh":"开发图标","en":"Dev Icons"},"base":"fallback",)"
        R"("defaultFile":"icons/file.svg","defaultFolder":"icon:folder","defaultFolderOpen":"icons/folder-open.svg",)"
        R"("fileExtensions":{".rs":"icon:rust-mark",".tar.gz":"icons/archive.svg",".gz":"icon:archive"},)"
        R"("fileNames":{"CMakeLists.txt":"icons/cmake.svg",".gitignore":"icons/git.svg"},)"
        R"("folderNames":{"src":"icons/folder-src.svg","node_modules":"icon:box"}},)"
        R"({"id":"minimal-replace","name":"Minimal Replace","base":"replace","defaultFile":"icons/file.svg","defaultFolder":"icons/folder.svg"}]})");
    const auto parsed_icons = ParseManifest(valid_icon_manifest);
    Check(parsed_icons && !parsed_icons.manifest->native && parsed_icons.manifest->icon_themes.size() == 2,
          "ParseManifest accepts declarative-only contributes.iconThemes (no native)", parsed_icons.error);
    if (parsed_icons && parsed_icons.manifest->icon_themes.size() == 2) {
        const auto& t0 = parsed_icons.manifest->icon_themes[0];
        const auto& t1 = parsed_icons.manifest->icon_themes[1];
        Check(t0.id == "dev-icons" && t0.name.zh == "开发图标" && t0.name.en == "Dev Icons" &&
                  t0.base == ManifestIconThemeBase::Fallback &&
                  t0.default_file.kind == ManifestIconRefKind::SvgAsset &&
                  t0.default_file.svg_path == "icons/file.svg" &&
                  t0.default_folder.kind == ManifestIconRefKind::BuiltinIcon &&
                  t0.default_folder_open.kind == ManifestIconRefKind::SvgAsset &&
                  t0.file_extensions.size() == 3 &&
                  t0.file_names.size() == 2 &&
                  t0.folder_names.size() == 2 &&
                  t1.base == ManifestIconThemeBase::Replace,
              "ParseManifest preserves iconThemes fields, kinds and lowercased keys");
        const auto refs = CollectManifestAssetRefs(*parsed_icons.manifest);
        Check(refs.size() == 7, "CollectManifestAssetRefs deduplicates .svg assets and skips icon:<id>");
    }

    // Reject invalid iconThemes cases.
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"iconThemes":[]})")), "iconThemes rejects empty array");
    std::string icon_list;
    for (int i = 0; i < 9; ++i) {
        if (i) icon_list += ",";
        icon_list += R"({"id":"icons-)" + std::to_string(i) + R"(","name":"Icons","defaultFile":"a.svg"})";
        if (i == 4 || i == 7 || i == 8) {
            const auto parsed = ParseManifest(WrapManifest(R"(,"contributes":{"iconThemes":[)" + icon_list + "]}"));
            Check(i == 8 ? !parsed : static_cast<bool>(parsed),
                  i == 4 ? "collection supports five distinct icon themes" :
                  i == 7 ? "iconThemes accepts eight icon themes" : "iconThemes rejects nine icon themes");
        }
    }
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"iconThemes":[{"id":"empty","name":"Empty"}]})")),
          "iconThemes rejects theme with zero rules/defaults");
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"iconThemes":[{"id":"a","name":"A","base":"overlay","defaultFile":"a.svg"}]})")),
          "iconThemes rejects unknown base");
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"iconThemes":[{"id":"a","name":"A","defaultFile":"icon:does-not-exist"}]})")),
          "iconThemes rejects unknown icon:<id>");
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"iconThemes":[{"id":"a","name":"A","defaultFile":"../escape.svg"}]})")),
          "iconThemes rejects traversal .svg path");
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"iconThemes":[{"id":"a","name":"A","defaultFile":"icons/a.png"}]})")),
          "iconThemes rejects non-.svg asset path");
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"iconThemes":[{"id":"a","name":"A","fileExtensions":{"rs":"a.svg"}}]})")),
          "iconThemes rejects extension without leading dot");
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"iconThemes":[{"id":"a","name":"A","fileExtensions":{".RS":"a.svg"}}]})")),
          "iconThemes rejects uppercase extension");
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"iconThemes":[{"id":"a","name":"A","fileNames":{"Makefile":"a.svg","makefile":"b.svg"}}]})")),
          "iconThemes rejects case-insensitive duplicate fileNames");
    {
        std::string many_exts = R"(,"contributes":{"iconThemes":[{"id":"a","name":"A","fileExtensions":{)";
        for (int i = 0; i < 257; ++i) {
            if (i) many_exts += ",";
            many_exts += "\".e" + std::to_string(i) + "\":\"a.svg\"";
        }
        many_exts += "}}]}";
        Check(!ParseManifest(WrapManifest(many_exts)), "iconThemes rejects >256 fileExtensions");
    }

    // 2. contributes.themes[] wallpaper + material.
    const std::string theme_wp_str = WrapManifest(
        R"(,"contributes":{"themes":[{"id":"aurora","name":"Aurora","base":"dark",)"
        R"("wallpaper":"wallpapers/aurora.webp",)"
        R"("material":{"effect":"acrylic-material","panelTransparency":65,"wallpaperBlur":18,"frameTransparency":40}}]})");
    const auto parsed_t1 = ParseManifest(theme_wp_str);
    Check(parsed_t1 && parsed_t1.manifest->themes.size() == 1 &&
              parsed_t1.manifest->themes[0].wallpaper.light == "wallpapers/aurora.webp" &&
              parsed_t1.manifest->themes[0].wallpaper.dark == "wallpapers/aurora.webp" &&
              parsed_t1.manifest->themes[0].material.effect == ManifestMaterialEffect::Acrylic &&
              parsed_t1.manifest->themes[0].material.panel_transparency == 65 &&
              parsed_t1.manifest->themes[0].material.wallpaper_blur == 18 &&
              parsed_t1.manifest->themes[0].material.frame_transparency == 40,
          "ParseManifest accepts theme single-string wallpaper and material recipe", parsed_t1.error);

    const std::string theme_wp_obj = WrapManifest(
        R"(,"contributes":{"themes":[{"id":"daynight","name":"DayNight",)"
        R"("wallpaper":{"light":"wp/day.png","dark":"wp/night.jpeg"},)"
        R"("material":{"effect":"none","panelTransparency":0,"wallpaperBlur":40,"frameTransparency":100}}]})");
    const auto parsed_t2 = ParseManifest(theme_wp_obj);
    Check(parsed_t2 && parsed_t2.manifest->themes.size() == 1 &&
              parsed_t2.manifest->themes[0].wallpaper.light == "wp/day.png" &&
              parsed_t2.manifest->themes[0].wallpaper.dark == "wp/night.jpeg" &&
              parsed_t2.manifest->themes[0].material.effect == ManifestMaterialEffect::None &&
              parsed_t2.manifest->themes[0].material.panel_transparency == 0 &&
              parsed_t2.manifest->themes[0].material.wallpaper_blur == 40 &&
              parsed_t2.manifest->themes[0].material.frame_transparency == 100,
          "ParseManifest accepts theme {light, dark} wallpaper object and boundary material ints", parsed_t2.error);

    const std::string theme_mat_only = WrapManifest(
        R"(,"contributes":{"themes":[{"id":"mica-only","name":"Mica","material":{"effect":"mica-alt"}}]})");
    Check(static_cast<bool>(ParseManifest(theme_mat_only)), "ParseManifest accepts material-only theme");

    // Reject invalid wallpaper and material cases.
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"themes":[{"id":"b","name":"B","wallpaper":"../evil.png"}]})")),
          "theme wallpaper rejects traversal path");
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"themes":[{"id":"b","name":"B","wallpaper":"wp/bg.svg"}]})")),
          "theme wallpaper rejects .svg extension");
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"themes":[{"id":"b","name":"B","wallpaper":{}}]})")),
          "theme wallpaper rejects empty object");
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"themes":[{"id":"b","name":"B","material":{"effect":"glass"}}]})")),
          "theme material rejects unknown effect");
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"themes":[{"id":"b","name":"B","material":{"panelTransparency":91}}]})")),
          "theme material rejects panelTransparency > 90");
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"themes":[{"id":"b","name":"B","material":{"wallpaperBlur":41}}]})")),
          "theme material rejects wallpaperBlur > 40");
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"themes":[{"id":"b","name":"B","material":{"frameTransparency":101}}]})")),
          "theme material rejects frameTransparency > 100");
    Check(!ParseManifest(WrapManifest(R"(,"contributes":{"themes":[{"id":"b","name":"B","material":{}}]})")),
          "theme material rejects empty material-only theme");
}

void TestPackageStoreVisualAssetsHashVerification() {
    TempDir tmp("pulse-l2c-store");
    const fs::path store = tmp.path / "store";
    const std::string manifest_text = WrapManifest(
        R"(,"contributes":{)"
        R"("themes":[{"id":"t","name":"T","wallpaper":"wp/bg.png","material":{"effect":"mica"}}],)"
        R"("iconThemes":[{"id":"ic","name":"IC","defaultFile":"icons/file.svg"}]})");
    const std::string rev = PackageRevision(manifest_text);
    const std::string svg_bytes = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16"><path d="M2 2h12v12H2z" fill="#3366CC"/></svg>)";
    const std::string png_bytes = std::string("\x89PNG\r\n\x1a\n", 8) + "fake-png-payload";

    const fs::path pkg_dir = store / "packages" / rev;
    WriteFileBytes(store / "versions" / (rev + ".json"), manifest_text);
    WriteFileBytes(pkg_dir / "icons" / "file.svg", svg_bytes);
    WriteFileBytes(pkg_dir / "wp" / "bg.png", png_bytes);
    WriteFileBytes(store / "registry.json",
        std::string(R"({"formatVersion":1,"packages":[{"id":"com.example.visual","name":"Visual Pack","enabled":true,"activeRevision":")") +
        rev + R"("}]})");

    const std::string assets_manifest =
        std::string(R"({"formatVersion":1,"manifestSha256":")") + rev +
        R"(","assets":[{"path":"icons/file.svg","sha256":")" + PackageRevision(svg_bytes) +
        R"("},{"path":"wp/bg.png","sha256":")" + PackageRevision(png_bytes) + R"("}]})";
    WriteFileBytes(store / "versions" / (rev + ".assets.json"), assets_manifest);

    auto loaded = LoadPackageStore(store.wstring());
    Check(static_cast<bool>(loaded) && loaded.packages.size() == 1 &&
              loaded.package_dirs.size() == 1 &&
              fs::path(loaded.package_dirs[0]).lexically_normal() == pkg_dir.lexically_normal(),
          "LoadPackageStore verifies SHA-256 visual asset manifest and populates package_dirs", loaded.error);

    // Tamper 1 byte of icons/file.svg -> must reject!
    WriteFileBytes(pkg_dir / "icons" / "file.svg", svg_bytes + " ");
    auto tampered = LoadPackageStore(store.wstring());
    Check(!tampered && tampered.error.find("SHA-256") != std::string::npos,
          "LoadPackageStore rejects tampered visual asset with SHA-256 mismatch", tampered.error);

    // Restore file, then delete .assets.json -> must reject!
    WriteFileBytes(pkg_dir / "icons" / "file.svg", svg_bytes);
    std::error_code ec;
    fs::remove(store / "versions" / (rev + ".assets.json"), ec);
    auto missing_meta = LoadPackageStore(store.wstring());
    Check(!missing_meta, "LoadPackageStore rejects visual asset package missing .assets.json", missing_meta.error);
}

void TestIconThemeRulePriorityAndAsyncCache() {
    TempDir tmp("pulse-l2c-icon-cache");
    const fs::path pkg = tmp.path / "pkg";
    const fs::path outside = tmp.path / "outside";
    const std::string svg_cmake = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><path d="M12 2L2 22h20z" fill="#064F8C"/></svg>)";
    const std::string svg_tar = R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24"><rect x="3" y="3" width="18" height="18" fill="#D97706"/></svg>)";
    WriteFileBytes(pkg / "icons" / "cmake.svg", svg_cmake);
    WriteFileBytes(pkg / "icons" / "tar.svg", svg_tar);
    WriteFileBytes(pkg / "icons" / "oversized.svg", std::string(kMaxIconAssetBytes + 10, 'x'));
    WriteFileBytes(outside / "secret.svg", svg_cmake);
    const bool junction_ok = CreateDirectoryJunction(pkg / "junc", outside);

    // Register a manifest custom icon to test "icon:<id>" resolution too.
    const std::string manifest_text = WrapManifest(
        R"(,"contributes":{)"
        R"("icons":[{"id":"rust-mark","viewBox":24,"layers":[{"path":"M4 4h16v16H4z","fill":true}]}],)"
        R"("iconThemes":[{"id":"dev","name":"Dev","base":"fallback",)"
        R"("defaultFile":"icons/cmake.svg","defaultFolder":"icon:folder","defaultFolderOpen":"icons/tar.svg",)"
        R"("fileExtensions":{".rs":"icon:rust-mark",".tar.gz":"icons/tar.svg",".gz":"icon:archive"},)"
        R"("fileNames":{"CMakeLists.txt":"icons/cmake.svg",".gitignore":"icon:file","special.exe":"icon:rust-mark"},)"
        R"("folderNames":{"src":"icons/tar.svg"}}]})");
    const auto parsed = ParseManifest(manifest_text);
    Check(static_cast<bool>(parsed), "fixture: parse icon theme manifest for priority test", parsed.error);
    SyncManifestIcons(*parsed.manifest);
    const auto custom_id = icons::GlobalRegistry().ResolveName("com.example.visual", "rust-mark");
    Check(custom_id.has_value() && icons::IsCustomIconId(*custom_id), "SyncManifestIcons registers custom icon id");

    // Build ActiveIconTheme (mirrors BuildActiveIconTheme).
    auto build = [&](ManifestIconThemeBase base_mode) {
        auto theme = std::make_shared<ui::ActiveIconTheme>();
        theme->key = L"com.example.visual/dev";
        theme->package_id = "com.example.visual";
        theme->package_dir = pkg.wstring();
        theme->package_generation = 1;
        theme->base = base_mode;
        theme->default_file = {ui::ActiveIconTheme::Entry::Kind::SvgAsset, 0, "icons/cmake.svg"};
        theme->default_folder = {ui::ActiveIconTheme::Entry::Kind::ExtensionIcon, PULSE_ICON_FOLDER, {}};
        theme->default_folder_open = {ui::ActiveIconTheme::Entry::Kind::SvgAsset, 0, "icons/tar.svg"};
        theme->file_extensions[".rs"] = {ui::ActiveIconTheme::Entry::Kind::ExtensionIcon, *custom_id, {}};
        theme->file_extensions[".tar.gz"] = {ui::ActiveIconTheme::Entry::Kind::SvgAsset, 0, "icons/tar.svg"};
        theme->file_extensions[".gz"] = {ui::ActiveIconTheme::Entry::Kind::ExtensionIcon, PULSE_ICON_ARCHIVE, {}};
        theme->file_names["cmakelists.txt"] = {ui::ActiveIconTheme::Entry::Kind::SvgAsset, 0, "icons/cmake.svg"};
        theme->file_names[".gitignore"] = {ui::ActiveIconTheme::Entry::Kind::ExtensionIcon, PULSE_ICON_FILE, {}};
        theme->file_names["special.exe"] = {ui::ActiveIconTheme::Entry::Kind::ExtensionIcon, *custom_id, {}};
        theme->folder_names["src"] = {ui::ActiveIconTheme::Entry::Kind::SvgAsset, 0, "icons/tar.svg"};
        return theme;
    };

    auto fb = build(ManifestIconThemeBase::Fallback);
    // Priority checks:
    // 1. fileNames beats extension & defaultFile (case-insensitive).
    auto m_cmake = fb->Resolve(L"CMAKELISTS.TXT", false);
    Check(m_cmake.specific && m_cmake.entry.svg_rel_path == "icons/cmake.svg",
          "ActiveIconTheme::Resolve matches fileNames case-insensitively");
    // 2. Dotfile matches fileNames, not extension.
    auto m_git = fb->Resolve(L".gitignore", false);
    Check(m_git.specific && m_git.entry.kind == ui::ActiveIconTheme::Entry::Kind::ExtensionIcon &&
              m_git.entry.extension_icon_id == PULSE_ICON_FILE,
          "ActiveIconTheme::Resolve matches dotfile in fileNames");
    // 3. Compound extension (.tar.gz) beats shorter extension (.gz).
    auto m_targz = fb->Resolve(L"backup.TAR.GZ", false);
    Check(m_targz.specific && m_targz.entry.svg_rel_path == "icons/tar.svg",
          "ActiveIconTheme::Resolve prefers compound extension .tar.gz over .gz");
    // 4. Shorter extension matches when compound doesn't.
    auto m_gz = fb->Resolve(L"notes.txt.gz", false);
    Check(m_gz.specific && m_gz.entry.extension_icon_id == PULSE_ICON_ARCHIVE,
          "ActiveIconTheme::Resolve falls back to single extension .gz");
    // 5. Custom icon ref ("icon:rust-mark") resolves to registered custom icon id.
    auto m_rs = fb->Resolve(L"main.rs", false);
    Check(m_rs.specific && m_rs.entry.kind == ui::ActiveIconTheme::Entry::Kind::ExtensionIcon &&
              m_rs.entry.extension_icon_id == *custom_id,
          "ActiveIconTheme::Resolve maps icon:<id> to registered custom icon id");
    // 6. Fallback mode preserves OS embedded icon for generic .exe while allowing explicit fileNames override.
    auto m_exe = fb->Resolve(L"notepad.exe", false);
    Check(!m_exe.entry.Valid(), "base=fallback skips defaultFile for .exe with embedded shell icon");
    auto m_special_exe = fb->Resolve(L"special.exe", false);
    Check(m_special_exe.specific && m_special_exe.entry.extension_icon_id == *custom_id,
          "base=fallback honors explicit fileNames rule for special.exe");
    // 7. Replace mode applies defaultFile even to .exe.
    auto rep = build(ManifestIconThemeBase::Replace);
    auto m_rep_exe = rep->Resolve(L"notepad.exe", false);
    Check(!m_rep_exe.specific && m_rep_exe.entry.svg_rel_path == "icons/cmake.svg",
          "base=replace applies defaultFile to .exe");
    // 8. Directory matching: folderNames > defaultFolderOpen (when open) > defaultFolder.
    auto m_src = fb->Resolve(L"SRC", true, false);
    Check(m_src.specific && m_src.entry.svg_rel_path == "icons/tar.svg",
          "ActiveIconTheme::Resolve matches folderNames case-insensitively");
    auto m_dir_closed = fb->Resolve(L"docs", true, false);
    Check(!m_dir_closed.specific && m_dir_closed.entry.extension_icon_id == PULSE_ICON_FOLDER,
          "ActiveIconTheme::Resolve uses defaultFolder when closed");
    auto m_dir_open = fb->Resolve(L"docs", true, true);
    Check(!m_dir_open.specific && m_dir_open.entry.svg_rel_path == "icons/tar.svg",
          "ActiveIconTheme::Resolve uses defaultFolderOpen when open");

    // Async worker cache test (no GPU required).
    ui::IconThemeCache cache;
    const uint64_t rev_before = cache.Revision();
    Check(!cache.RequestSvgAsync(pkg.wstring(), "icons/cmake.svg"),
          "IconThemeCache initial RequestSvgAsync returns false (non-blocking miss)");
    Check(cache.WaitIdle(5000), "IconThemeCache worker finishes queued SVG read");
    size_t loaded_bytes = 0;
    Check(cache.InspectSvgState(pkg.wstring(), "icons/cmake.svg", &loaded_bytes) == ui::IconThemeCache::AssetLoadState::Ready &&
              loaded_bytes == svg_cmake.size(),
          "IconThemeCache caches loaded SVG bytes accurately");
    Check(cache.Revision() > rev_before, "IconThemeCache bumps Revision() on worker load completion");
    Check(cache.RequestSvgAsync(pkg.wstring(), "icons/cmake.svg"),
          "IconThemeCache subsequent RequestSvgAsync hits in-memory cache immediately");

    // Oversized, missing, traversal, and junction paths must become Failed (negative cache).
    cache.RequestSvgAsync(pkg.wstring(), "icons/oversized.svg");
    cache.RequestSvgAsync(pkg.wstring(), "icons/missing.svg");
    cache.RequestSvgAsync(pkg.wstring(), "../outside/secret.svg");
    if (junction_ok) cache.RequestSvgAsync(pkg.wstring(), "junc/secret.svg");
    Check(cache.WaitIdle(5000), "IconThemeCache worker finishes negative cache requests");
    Check(cache.InspectSvgState(pkg.wstring(), "icons/oversized.svg") == ui::IconThemeCache::AssetLoadState::Failed,
          "IconThemeCache rejects >128 KiB SVG into negative cache");
    Check(cache.InspectSvgState(pkg.wstring(), "icons/missing.svg") == ui::IconThemeCache::AssetLoadState::Failed,
          "IconThemeCache records missing SVG as Failed");
    Check(cache.InspectSvgState(pkg.wstring(), "../outside/secret.svg") == ui::IconThemeCache::AssetLoadState::Failed,
          "IconThemeCache rejects traversal SVG path on worker");
    if (junction_ok) {
        Check(cache.InspectSvgState(pkg.wstring(), "junc/secret.svg") == ui::IconThemeCache::AssetLoadState::Failed,
              "IconThemeCache rejects NTFS junction SVG path on worker");
    }

    // Active theme publication bumps cache Revision().
    const uint64_t rev_theme_before = cache.Revision();
    ui::SetActiveIconTheme(fb);
    Check(cache.Revision() > rev_theme_before, "SetActiveIconTheme bumps IconThemeCache::Revision()");
    ui::SetActiveIconTheme(nullptr);
    cache.Reset();
    icons::GlobalRegistry().ClearManifestIconsForMissingPackages({});
}

void TestThemeWallpaperAndMaterialLosslessRestore() {
    TempDir tmp("pulse-l2c-theme-material");
    const fs::path pkg = tmp.path / "pkg";
    const std::string img = std::string("\x89PNG\r\n\x1a\n", 8) + "wallpaper-data";
    WriteFileBytes(pkg / "wp" / "light.png", img);
    WriteFileBytes(pkg / "wp" / "dark.webp", "RIFFxxxxWEBPVP8 ");

    // Simulated user AppPrefs values (must NEVER be mutated by theme packs!).
    const ui::EffectiveMaterialConfig user_prefs{
        ui::WindowEffect::MicaAlt,
        L"C:\\Users\\Demo\\my_wallpaper.jpg",
        50,
        14,
        10,
        0,
        false,
    };

    // Baseline: no active theme palette -> exact user prefs.
    ui::SetActiveThemePalette(nullptr);
    const auto baseline = ui::ResolveEffectiveMaterial(user_prefs, ui::ActiveThemePalette(), true);
    Check(!baseline.from_theme_pack &&
              baseline.effect == ui::WindowEffect::MicaAlt &&
              baseline.background_image == user_prefs.background_image &&
              baseline.panel_transparency == 50 &&
              baseline.wallpaper_blur == 14 &&
              baseline.frame_transparency == 10,
          "ResolveEffectiveMaterial returns user prefs untouched when no theme pack is active");

    // Active theme pack with light/dark wallpapers + material recipe.
    auto palette = std::make_unique<ui::ThemePalette>();
    palette->key = L"com.example.visual/aurora";
    palette->material.generation = 7;
    palette->material.wallpaper_light = *ResolveSafePackageAssetPath(
        pkg.wstring(), "wp/light.png", kWallpaperAssetExtensions, kMaxWallpaperAssetBytes);
    palette->material.wallpaper_dark = *ResolveSafePackageAssetPath(
        pkg.wstring(), "wp/dark.webp", kWallpaperAssetExtensions, kMaxWallpaperAssetBytes);
    palette->material.effect = ui::WindowEffect::Acrylic;
    palette->material.panel_transparency = 72;
    palette->material.wallpaper_blur = 22;
    palette->material.frame_transparency = 45;
    ui::SetActiveThemePalette(std::move(palette));

    const auto eff_light = ui::ResolveEffectiveMaterial(user_prefs, ui::ActiveThemePalette(), false);
    const auto eff_dark = ui::ResolveEffectiveMaterial(user_prefs, ui::ActiveThemePalette(), true);
    Check(eff_light.from_theme_pack &&
              eff_light.effect == ui::WindowEffect::Acrylic &&
              eff_light.background_image == (pkg / "wp" / "light.png").lexically_normal().wstring() &&
              eff_light.panel_transparency == 72 &&
              eff_light.wallpaper_blur == 22 &&
              eff_light.frame_transparency == 45 &&
              eff_light.theme_generation == 7,
          "ThemePalette material override applies light wallpaper and material recipe");
    Check(eff_dark.from_theme_pack &&
              eff_dark.background_image == (pkg / "wp" / "dark.webp").lexically_normal().wstring(),
          "ThemePalette material override switches to dark wallpaper in dark mode");

    // Partial override (dark-only wallpaper, no effect override) keeps user's light wallpaper & effect.
    auto partial = std::make_unique<ui::ThemePalette>();
    partial->key = L"com.example.visual/night-only";
    partial->material.generation = 8;
    partial->material.wallpaper_dark = (pkg / "wp" / "dark.webp").lexically_normal().wstring();
    ui::SetActiveThemePalette(std::move(partial));
    const auto partial_light = ui::ResolveEffectiveMaterial(user_prefs, ui::ActiveThemePalette(), false);
    const auto partial_dark = ui::ResolveEffectiveMaterial(user_prefs, ui::ActiveThemePalette(), true);
    Check(partial_light.background_image == user_prefs.background_image &&
              partial_light.effect == ui::WindowEffect::MicaAlt,
          "Dark-only theme wallpaper keeps user's wallpaper and effect in light mode");
    Check(partial_dark.from_theme_pack &&
              partial_dark.background_image == (pkg / "wp" / "dark.webp").lexically_normal().wstring() &&
              partial_dark.effect == ui::WindowEffect::MicaAlt,
          "Dark-only theme wallpaper overrides wallpaper in dark mode while keeping user's effect");

    // User manual effect override takes precedence over theme pack's material.effect
    // without losing the pack's wallpaper or transparency recipe.
    {
        auto none_pack = std::make_unique<ui::ThemePalette>();
        none_pack->key = L"com.example.visual/flat-none";
        none_pack->material.generation = 9;
        none_pack->material.effect = ui::WindowEffect::None;
        none_pack->material.wallpaper_light = (pkg / "wp" / "light.png").lexically_normal().wstring();
        none_pack->material.wallpaper_dark = (pkg / "wp" / "dark.webp").lexically_normal().wstring();
        none_pack->material.panel_transparency = 68;
        none_pack->material.wallpaper_blur = 20;
        none_pack->material.frame_transparency = 35;
        ui::SetActiveThemePalette(std::move(none_pack));

        const ui::ThemePalette* active = ui::ActiveThemePalette();
        Check(ui::ResolveEffectiveWindowEffect(ui::WindowEffect::MicaAlt, false, active) == ui::WindowEffect::None,
              "ResolveEffectiveWindowEffect follows theme pack material.effect when not overridden");
        const auto pack_default = ui::ResolveEffectiveMaterial(user_prefs, active, false);
        Check(pack_default.from_theme_pack && pack_default.effect == ui::WindowEffect::None,
              "ResolveEffectiveMaterial applies theme pack material.effect=None when user_effect_override is false");

        ui::EffectiveMaterialConfig overridden = user_prefs;
        overridden.effect = ui::WindowEffect::Acrylic;
        overridden.user_effect_override = true;
        Check(ui::ResolveEffectiveWindowEffect(overridden.effect, true, active) == ui::WindowEffect::Acrylic,
              "ResolveEffectiveWindowEffect honors user effect when user_effect_override is true");
        const auto eff_override = ui::ResolveEffectiveMaterial(overridden, active, false);
        Check(eff_override.from_theme_pack &&
                  eff_override.effect == ui::WindowEffect::Acrylic &&
                  eff_override.background_image == (pkg / "wp" / "light.png").lexically_normal().wstring() &&
                  eff_override.panel_transparency == 68 &&
                  eff_override.wallpaper_blur == 20 &&
                  eff_override.frame_transparency == 35,
              "user_effect_override keeps user Acrylic effect without dropping pack wallpaper/transparency");

        // Effect-only theme pack with user_effect_override=true should not mark from_theme_pack.
        auto effect_only = std::make_unique<ui::ThemePalette>();
        effect_only->key = L"com.example.visual/effect-only-none";
        effect_only->material.generation = 10;
        effect_only->material.effect = ui::WindowEffect::None;
        ui::SetActiveThemePalette(std::move(effect_only));

        overridden.effect = ui::WindowEffect::MicaAlt;
        const auto eff_only_override = ui::ResolveEffectiveMaterial(overridden, ui::ActiveThemePalette(), true);
        Check(!eff_only_override.from_theme_pack &&
                  eff_only_override.effect == ui::WindowEffect::MicaAlt &&
                  eff_only_override.background_image == user_prefs.background_image,
              "effect-only pack with user_effect_override keeps user MicaAlt and leaves from_theme_pack false");
    }

    // Switch back to default theme -> 100% lossless restoration of user prefs!
    ui::SetActiveThemePalette(nullptr);
    const auto restored = ui::ResolveEffectiveMaterial(user_prefs, ui::ActiveThemePalette(), true);
    Check(!restored.from_theme_pack &&
              restored.effect == user_prefs.effect &&
              restored.background_image == user_prefs.background_image &&
              restored.panel_transparency == user_prefs.panel_transparency &&
              restored.wallpaper_blur == user_prefs.wallpaper_blur &&
              restored.frame_transparency == user_prefs.frame_transparency &&
              restored.theme_generation == 0,
          "Switching back to default theme restores user wallpaper & material losslessly");
}

// 设置 on a store card: a theme pack has no plugin settings page (that page lists native
// packages only), so it must not be sent there; it opened 7-Zip's page instead.
void TestPackageSettingsTarget() {
    using pulse::app::PackageSettingsTarget;
    using pulse::app::PackageSettingsTargetFor;
    const auto collection = ParseManifest(WrapManifest(
        R"(,"contributes":{"themes":[{"id":"t","name":"T","material":{"effect":"mica"}}],)"
        R"("iconThemes":[{"id":"ic","name":"IC","base":"fallback","defaultFile":"icons/file.svg"}]})"));
    Check(collection && !collection.manifest->native &&
              PackageSettingsTargetFor(*collection.manifest) == PackageSettingsTarget::ThemePacks,
          "a theme pack's 设置 opens 外观 › 主题包, not the plugin settings page", collection.error);
    const auto icons = ParseManifest(WrapManifest(
        R"(,"contributes":{"iconThemes":[{"id":"ic","name":"IC","base":"fallback","defaultFile":"icons/file.svg"}]})"));
    Check(icons && PackageSettingsTargetFor(*icons.manifest) == PackageSettingsTarget::IconThemes,
          "an icon-theme-only pack's 设置 opens 外观 › 图标主题", icons.error);
    Manifest native_pkg;
    native_pkg.native = NativeRuntime{};
    native_pkg.themes.push_back({});
    Check(PackageSettingsTargetFor(native_pkg) == PackageSettingsTarget::PluginPage,
          "a native package keeps its plugin settings page, themes or not");
    Check(PackageSettingsTargetFor(Manifest{}) == PackageSettingsTarget::None,
          "a pack with neither code nor themes offers no 设置");
}

}  // namespace

int main() {
    TestSafeAssetPathResolution();
    TestManifestIconThemesAndWallpaperMaterial();
    TestPackageStoreVisualAssetsHashVerification();
    TestIconThemeRulePriorityAndAsyncCache();
    TestThemeWallpaperAndMaterialLosslessRestore();
    TestPackageSettingsTarget();

    std::printf("\nSummary: %d PASS, %d FAIL\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
