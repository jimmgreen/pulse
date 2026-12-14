// Search master switch: the machine index config keeps the switch, and the
// toolbar drops the search field (only the folder filter remains) when it is off.
#include "../index/index_config.h"
#include "../index/index_purge.h"
#include "../index/search_pack/semantic_file.h"
#include "../ui/toolbar_layout.h"

#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace {

int checks = 0;
int failures = 0;

void Check(bool ok, const char* what, int line) {
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("FAIL line %d: %s\n", line, what);
    }
}
#define CHECK(expr) Check((expr), #expr, __LINE__)

bool WriteText(const std::wstring& path, const char* text) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const DWORD bytes = static_cast<DWORD>(strlen(text));
    const bool ok = WriteFile(file, text, bytes, &written, nullptr) && written == bytes;
    CloseHandle(file);
    return ok;
}

bool LoadSwitch(const std::wstring& path, const char* json, bool& enabled) {
    if (json && !WriteText(path, json)) return false;
    pulse::index::IndexConfig config;
    if (!pulse::index::LoadIndexConfigFrom(path, L"C:\\PulseIndexTest", config)) return false;
    enabled = config.search_enabled;
    return true;
}

void ConfigTests() {
    wchar_t temp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring dir = std::wstring(temp) + L"pulse_search_switch_test_" +
                             std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring path = dir + L"\\config.json";
    bool enabled = false;
    // No config file yet: search stays on.
    CHECK(LoadSwitch(path, nullptr, enabled) && enabled);
    // Configs written before the switch existed: on.
    CHECK(LoadSwitch(path, "{\n  \"version\":1,\n  \"generation\":3\n}\n", enabled) && enabled);
    CHECK(LoadSwitch(path, "{\n  \"version\":1,\n  \"generation\":3,\n  \"search_enabled\":false\n}\n",
                     enabled) && !enabled);
    CHECK(LoadSwitch(path, "{\n  \"version\":1,\n  \"generation\":4,\n  \"search_enabled\":true\n}\n",
                     enabled) && enabled);
    DeleteFileW(path.c_str());
    RemoveDirectoryW(dir.c_str());
}

void PurgeTests(const std::filesystem::path& base) {
    namespace fs = std::filesystem;
    using pulse::index::IndexPurgeScope;
    using pulse::index::PurgeIndexArtifacts;
    const auto fixture = fs::absolute(base) / (L"search-switch-purge-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    fs::create_directories(base);
    if (!fs::create_directory(fixture)) {
        CHECK(false);
        return;
    }
    struct Cleanup {
        fs::path fixture;
        ~Cleanup() { std::error_code error; fs::remove_all(fixture, error); }
    } cleanup{fixture};
    constexpr char sample[] = "search switch fixture";
    const auto put = [&](const fs::path& path) {
        fs::create_directories(path.parent_path());
        CHECK(WriteText(path.wstring(), sample));
    };
    const auto unchanged = [&](const fs::path& path) {
        std::ifstream file(path, std::ios::binary);
        return file && std::string(std::istreambuf_iterator<char>(file), {}) == sample;
    };

    const auto profile = fixture / L"Pulse";
    const wchar_t* user_index_files[] = {
        L"pulse-index.bin", L"pulse-index.bin.tmp", L"pulse-index-C.dlt", L"pulse-index.dlt",
        L"changes-S-1-5-18.bin", L"changes-S-1-5-18.bin.log",
        L"v9/volumes/00000000000000AB/base-a.bin", L"v9/volumes/00000000000000AB/manifest.json.tmp",
        L"volumes/00000000000000CD/wal-b.log", L"v9/00000000000000EF/base-b.bin",
        L"NetworkIndex/network-000000000000ABCD-1.bin", L"NetworkIndex/network-000000000000ABCD.bin.build.pool.tmp",
        L"ContentIndex/content-v1.sqlite", L"ContentIndex/content-v1.sqlite-wal",
        L"ContentIndex/content-v1.sqlite-shm", L"ContentIndex/content-v1.sqlite.status"
    };
    const wchar_t* user_data_files[] = {
        L"app.json", L"config.json", L"extensions/registry.json", L"extensions/versions/manifest.json",
        L"extension-settings/pulse.desktop/settings.json", L"wallpaper-cache/wallpaper.mp4",
        L"network-index.json", L"ContentIndex/content-v1.sqlite.config", L"ContentIndex/semantic-v1.pvec.notes",
        L"NetworkIndex/network-000000000000ABCD-notes.bin", L"pulse-index-archive.dlt",
        L"changes-S-1-5-18.bin.backup", L"v9/volumes/00000000000000AB/manifest.json.backup",
        L"v9/volumes/other/manifest.json", L"wallpaper-cache/pulse-index.bin"
    };
    for (const auto* name : user_index_files) put(profile / name);
    for (const auto* name : user_data_files) put(profile / name);
    const auto outside = fixture / L"outside.txt";
    put(outside);
    const auto hard_link = profile / L"v9/volumes/00000000000000AB/wal-a.log";
    CHECK(CreateHardLinkW(hard_link.c_str(), outside.c_str(), nullptr));
    CHECK(PurgeIndexArtifacts(profile.wstring(), IndexPurgeScope::User));
    for (const auto* name : user_index_files) CHECK(!fs::exists(profile / name));
    for (const auto* name : user_data_files) CHECK(unchanged(profile / name));
    CHECK(unchanged(outside) && unchanged(hard_link));
    const auto vectors = profile / L"ContentIndex" / pulse::index::enhanced::kVectorFile;
    put(vectors);
    CHECK(PurgeIndexArtifacts(profile.wstring(), IndexPurgeScope::User));
    CHECK(unchanged(vectors));
    CHECK(WriteText(vectors.wstring(), pulse::index::enhanced::kVectorMagic));
    CHECK(PurgeIndexArtifacts(profile.wstring(), IndexPurgeScope::Machine));
    CHECK(fs::exists(vectors));
    CHECK(PurgeIndexArtifacts(profile.wstring(), IndexPurgeScope::User));
    CHECK(!fs::exists(vectors));
    CHECK(PurgeIndexArtifacts(profile.wstring(), IndexPurgeScope::User));
    CHECK(PurgeIndexArtifacts((fixture / L"missing").wstring(), IndexPurgeScope::User));
    CHECK(!PurgeIndexArtifacts(L"relative", IndexPurgeScope::User));
    CHECK(!PurgeIndexArtifacts(profile.root_path().wstring(), IndexPurgeScope::User));

    const auto custom = fixture / L"Custom";
    const auto blocked = custom / L"pulse-index.bin";
    const auto other_shard = custom / L"volumes/00000000000000CD/base-a.bin";
    const auto notice = custom / L"keep.txt";
    const auto user_database = custom / L"ContentIndex/content-v1.sqlite";
    for (const auto& path : {blocked, other_shard, notice, user_database}) put(path);
    const HANDLE lock = CreateFileW(blocked.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(lock != INVALID_HANDLE_VALUE);
    CHECK(!PurgeIndexArtifacts(custom.wstring(), IndexPurgeScope::Machine));
    CHECK(unchanged(blocked) && !fs::exists(other_shard));
    if (lock != INVALID_HANDLE_VALUE) CloseHandle(lock);
    CHECK(PurgeIndexArtifacts(custom.wstring(), IndexPurgeScope::Machine));
    CHECK(!fs::exists(blocked) && unchanged(notice) && unchanged(user_database));
}

void ToolbarTests() {
    const float widths[] = {1600.0f, 1000.0f, 620.0f, 500.0f, 420.0f};
    const float scales[] = {1.0f, 1.25f, 2.0f};
    for (float scale : scales) {
        for (float dip : widths) {
            const float w = dip * scale, margin = 8.0f * scale, create = 84.0f * scale;
            const auto shown = pulse::ui::MakeToolbarLayout(w, scale, 0.0f, margin, create, 0.0f, 0.0f, 0.0f);
            const auto hidden = pulse::ui::MakeToolbarLayout(w, scale, 0.0f, margin, create, 0.0f, 0.0f, -1.0f);
            CHECK(shown.search.right - shown.search.left >= 31.0f * scale);
            // Off: no field and no narrow-window search button either.
            CHECK(hidden.search.right - hidden.search.left <= 0.5f);
            // The address bar takes the room the field used.
            CHECK(hidden.address_text.right > shown.address_text.right);
            CHECK(hidden.address_text.right <= hidden.navigation[3].left);
            CHECK(hidden.navigation[3].right <= w - margin + 0.5f);
            // Everything else in the toolbar is unchanged.
            CHECK(hidden.create.left == shown.create.left && hidden.create.right == shown.create.right);
        }
    }
    // A results page asks for a wider field; hidden still wins.
    const auto editing = pulse::ui::MakeToolbarLayout(1400.0f, 1.0f, 0.0f, 8.0f, 84.0f, 0.0f, 0.0f, 520.0f);
    CHECK(editing.search.right - editing.search.left >= 500.0f);
    for (float scale : scales) {
        for (float width : {320.0f, 459.0f, 460.0f, 599.0f, 600.0f, 759.0f, 760.0f, 1100.0f}) {
            const auto layout = pulse::ui::MakeResponsiveNavigation(width * scale, 0, 0, 8 * scale, scale, false, 0);
            CHECK(layout.merged == (width < 460));
            CHECK(layout.refresh_inside == (width < 760));
            CHECK((layout.navigation[1].right > layout.navigation[1].left) == (width >= 600));
            CHECK(layout.address_text.right <= layout.navigation[3].left);
            CHECK(layout.navigation[3].right <= width * scale - 8 * scale);
            if (width >= 460 && width < 600) CHECK(layout.search.right - layout.search.left == 112 * scale);
            if (width >= 600 && width < 760) {
                CHECK(layout.search.right - layout.search.left >= 180 * scale);
                CHECK(layout.search.right - layout.search.left <= 260 * scale);
            }
            const auto query = pulse::ui::MakeResponsiveNavigation(width * scale, 0, 0, 8 * scale, scale, false, 520);
            CHECK(query.search.left >= query.navigation[2].right);
            CHECK(query.search.right > query.search.left);
            if (width < 460) {
                CHECK(query.address.right == query.address.left);
                CHECK(query.navigation[3].right == query.navigation[3].left);
                CHECK(query.search.right - query.search.left >= 200 * scale);
            }
        }
    }
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    ConfigTests();
    ToolbarTests();
    PurgeTests(argc > 1 ? std::filesystem::path(argv[1]) : std::filesystem::path(L"bench_data"));
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
