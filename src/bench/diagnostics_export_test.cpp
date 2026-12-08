#include "../common/diagnostics_exporter.h"

#include "../common/diagnostics_package.h"
#include "../common/json_utils.h"

#include <windows.h>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace {
namespace fs = std::filesystem;
int failures = 0;

void Check(bool value, const char* name) {
    std::printf("[%s] %s\n", value ? "PASS" : "FAIL", name);
    if (!value) ++failures;
}

void Write(const fs::path& path, const std::string& text) {
    std::ofstream file(path, std::ios::binary);
    file << text;
    if (!file) throw std::runtime_error("Could not create test fixture");
}

std::string Read(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

bool Export(const fs::path& source, const fs::path& destination, std::wstring* error = nullptr) {
    fs::create_directories(destination);
    pulse::diagnostics::ExportOptions options;
    options.source_root = source.wstring();
    options.destination = destination.wstring();
    return pulse::diagnostics::Export(options, error);
}

bool Symlink(const fs::path& link, const fs::path& target, bool directory) {
    DWORD flags = (directory ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0) | 2;
    if (CreateSymbolicLinkW(link.c_str(), target.c_str(), flags)) return true;
    DWORD error = GetLastError();
    if (error == ERROR_INVALID_PARAMETER) {
        flags &= ~2u;
        if (CreateSymbolicLinkW(link.c_str(), target.c_str(), flags)) return true;
        error = GetLastError();
    }
    if (error == ERROR_PRIVILEGE_NOT_HELD || error == ERROR_NOT_SUPPORTED) {
        std::printf("[SKIP] Symlink creation unavailable (Win32 %lu)\n", error);
    } else {
        std::printf("[FAIL] Symlink fixture creation (Win32 %lu)\n", error);
        ++failures;
    }
    return false;
}

void RunSelectionPackage(const fs::path& root) {
    using namespace pulse::diagnostics;
    const auto source = root / L"source";
    const auto runtime = source / L"Diagnostics" / L"Runtime";
    const auto perf = source / L"Diagnostics" / L"Perf";
    const auto crashes = source / L"Diagnostics" / L"Crashes";
    for (const auto& dir : {runtime, perf, crashes}) fs::create_directories(dir);
    const auto epoch = fs::file_time_type::clock::now() - std::chrono::hours(24);
    const auto write = [&](const fs::path& path, const std::string& bytes, int seconds) {
        Write(path, bytes);
        fs::last_write_time(path, epoch + std::chrono::seconds(seconds));
    };
    const std::string event = "{\"event\":\"ui_slow_dispatch\",\"component\":\"app\","
        "\"data\":{\"elapsed_ms\":719,\"private\":\"PRIVATE-CANARY\"}}\n";
    const std::string deletion = "{\"event\":\"delete_preflight_ready\",\"data\":{\"elapsed_ms\":37,\"items\":2}}\n"
        "{\"event\":\"delete_recycle_quota_check\",\"data\":{\"quota_check_ms\":11,\"bin_used_bytes\":4123}}\n";
    const auto pid = GetCurrentProcessId();
    const auto current = L"app-" + std::to_wstring(pid) + L".jsonl";
    const auto recent = L"app-" + std::to_wstring(static_cast<uint64_t>(pid) + 1) + L".jsonl";
    const std::string stack = "dispatch_id=41 elapsed_ms=719\n  pulse.exe+0x1234\n";
    write(runtime / current, event + deletion, 1);
    write(runtime / (current + L".1"), event, 2);
    write(runtime / recent, event, 100);
    write(runtime / L"preview-333.jsonl", "", 2000);
    write(perf / L"frame-42.log", stack, 5);
    write(crashes / L"evidence.dmp", "dump-fixture", 3);
    for (int i = 0; i < 300; ++i)
        write(perf / (L"frame-" + std::to_wstring(1000 + i) + L".log"), "", i + 3000);

    const auto run = [&](const wchar_t* name, bool dumps, bool complete) {
        const auto parent = root / name;
        fs::create_directory(parent);
        ExportOptions options;
        options.source_root = source.wstring();
        options.support_report = true;
        options.include_dumps = dumps;
        options.install_directory = (root / L"empty-install").wstring();
        PackageResult package;
        std::wstring error;
        const bool ok = ExportSupportPackage(options, parent.wstring(), false, {}, package, error);
        Check(ok == complete && package.user_complete == complete && error.empty() == complete,
              "support package result matches evidence coverage");
        Check(fs::is_regular_file(fs::path(package.directory) / L"Pulse-diagnostics.zip"),
              "production package creates a ZIP even for partial exports");
        return fs::path(package.directory) / L"User";
    };
    const auto stats = [&](const fs::path& user, const wchar_t* name, int empty, int nonempty) {
        const auto raw = Read(user / L"diagnostics-manifest.json");
        const auto selection = pulse::json::ExtractObject(std::wstring(raw.begin(), raw.end()), L"selection");
        const auto dir = pulse::json::ExtractObject(selection, name);
        int count = 0;
        if (fs::is_directory(user / name))
            for (const auto& entry : fs::directory_iterator(user / name))
                if (entry.is_regular_file() && entry.file_size() > 0) ++count;
        const auto field = [&](const wchar_t* key) { return pulse::json::ExtractInt(dir, key, -1); };
        std::printf("folder=%ls copied_nonempty=%d eligible_nonempty=%d skipped_empty=%d omitted=%d\n",
            name, count, nonempty, field(L"empty_skipped"), field(L"omitted_nonempty"));
        Check(field(L"empty_skipped") == empty && field(L"copied") == count &&
              field(L"omitted_nonempty") == nonempty - count && field(L"omitted_file_limit") == nonempty - count &&
              field(L"omitted_byte_limit") == 0 && field(L"failed") == 0,
              "folder counts reconcile with physical nonempty files, omissions and failures");
    };

    const auto ordinary = run(L"ordinary", false, true);
    Check(Read(ordinary / L"Perf" / L"frame-42.log") == stack &&
          !fs::exists(ordinary / L"Perf" / L"frame-1299.log"),
          "newer empty Perf files do not hide older nonempty stack or enter package");
    const auto safe = Read(ordinary / L"Runtime" / current);
    Check(safe.find("ui_slow_dispatch") != safe.npos && safe.find("719") != safe.npos &&
          safe.find("PRIVATE-CANARY") == safe.npos && !fs::exists(ordinary / L"Crashes" / L"evidence.dmp"),
          "ordinary feedback keeps numeric evidence, removes private text and excludes dumps");
    stats(ordinary, L"Runtime", 1, 3);
    stats(ordinary, L"Perf", 300, 1);

    // The global flood is newer than both the current app and other directories.
    for (int i = 0; i < 300; ++i)
        write(runtime / (L"shell-" + std::to_wstring(5000 + i) + L".jsonl"), event, i + 1000);
    const auto capped = run(L"capped", true, false);
    Check(fs::exists(capped / L"Runtime" / current) && fs::exists(capped / L"Runtime" / (current + L".1")) &&
          fs::exists(capped / L"Runtime" / recent) && fs::exists(capped / L"Runtime" / L"shell-5299.jsonl"),
          "current and recent app and newest shell survive global pressure");
    Check(Read(capped / L"Perf" / L"frame-42.log") == stack &&
          Read(capped / L"Crashes" / L"evidence.dmp") == "dump-fixture",
          "older nonempty Perf and opted-in crash survive a busy Runtime");
    stats(capped, L"Runtime", 1, 303);
    stats(capped, L"Perf", 300, 1);
    stats(capped, L"Crashes", 0, 1);
    Check(Read(capped / L"diagnostics-manifest.json").find("\"copied_files\":256") != std::string::npos,
          "full package uses exactly 256 evidence slots");
}

void Run(const fs::path& root) {
    const auto source = root / L"source";
    const auto runtime = source / L"Diagnostics" / L"Runtime";
    fs::create_directories(runtime);
    Write(runtime / L"app-101.jsonl", "current\n");
    Write(runtime / L"app-101.jsonl.1", "rotated\n");
    Write(runtime / L"index-102.jsonl", "index\n");
    Write(runtime / L"index-102.jsonl.1", "index-old\n");
    Write(runtime / L"index-service-102.jsonl", "service\n");
    Write(runtime / L"index-helper-102.jsonl.1", "helper\n");
    Write(runtime / L"dialog_user_auto-106.jsonl", "user_auto\n");
    Write(runtime / L"private.jsonl", "private");
    Write(runtime / L"app-not-a-pid.jsonl", "private");
    Write(runtime / L"app-101.jsonl.2", "private");
    Write(source / L"preferences.json", "private");
    Write(source / L"index.db", "private");
    Write(source / L"pulse_shell_host.log", "legacy\n");
    fs::create_directories(source / L"Diagnostics" / L"Crashes");
    Write(source / L"Diagnostics" / L"Crashes" / L"report.json", "{}");
    Write(source / L"Diagnostics" / L"Crashes" / L"report.dmp", "dump");

    const auto good = root / L"good";
    Check(Export(source, good), "export current, rotated, index, legacy and crash logs");
    Check(Read(good / L"Runtime" / L"app-101.jsonl") == "current\n" &&
          Read(good / L"Runtime" / L"app-101.jsonl.1") == "rotated\n" &&
          Read(good / L"Runtime" / L"index-102.jsonl.1") == "index-old\n",
          "rotation contents preserved");
    Check(Read(good / L"Runtime" / L"index-service-102.jsonl") == "service\n" &&
          Read(good / L"Runtime" / L"index-helper-102.jsonl.1") == "helper\n" &&
          Read(good / L"Runtime" / L"dialog_user_auto-106.jsonl") == "user_auto\n",
          "service, helper and dialog_user_auto component names included");
    Check(!fs::exists(good / L"Runtime" / L"private.jsonl") &&
          !fs::exists(good / L"Runtime" / L"app-not-a-pid.jsonl") &&
          !fs::exists(good / L"Runtime" / L"app-101.jsonl.2") &&
          !fs::exists(good / L"preferences.json") && !fs::exists(good / L"index.db"),
          "allowlist excludes unrelated files");
    const auto manifest = Read(good / L"diagnostics-manifest.json");
    Check(manifest.find("\"schema\":2") != std::string::npos &&
          manifest.find("\"version\":") != std::string::npos &&
          manifest.find("\"build_id\":") != std::string::npos &&
          manifest.find("\"complete\":true") != std::string::npos &&
          manifest.find("\"name\":\"Runtime/app-101.jsonl\",\"bytes\":8,\"error_code\":0") != std::string::npos,
          "manifest lists filenames, actual byte counts, version and status");
    Check(manifest.find("\"status\":\"missing\"") != std::string::npos,
          "missing optional legacy logs recorded");
    Check(fs::exists(good / L"Crashes" / L"report.dmp"),
          "existing default dump inclusion preserved");
    std::wstring error;
    Check(!Export(source, good, &error) && !error.empty() &&
          Read(good / L"diagnostics-manifest.json") == manifest,
          "nonempty destination rejected without modifying previous export");

    const auto empty = root / L"empty-source";
    fs::create_directories(empty);
    Check(Export(empty, root / L"empty-export") &&
          Read(root / L"empty-export" / L"diagnostics-manifest.json").find("\"complete\":true") != std::string::npos,
          "no diagnostics is valid and produces a manifest");

    const auto live = runtime / L"app-103.jsonl";
    HANDLE writer = CreateFileW(live.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    Check(writer != INVALID_HANDLE_VALUE, "open active writer fixture");
    if (writer != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(writer, "live\n", 5, &written, nullptr);
        FlushFileBuffers(writer);
        Check(Export(source, root / L"live-export") &&
              Read(root / L"live-export" / L"Runtime" / L"app-103.jsonl") == "live\n",
              "shared-read copy exports log held open by writer");
        CloseHandle(writer);
    }

    HANDLE blocked = CreateFileW((source / L"pulse_shell_host.log").c_str(), GENERIC_READ,
        0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    Check(blocked != INVALID_HANDLE_VALUE, "open exclusive file fixture");
    if (blocked != INVALID_HANDLE_VALUE) {
        const auto partial = root / L"partial";
        Check(!Export(source, partial, &error), "copy failure reports unsuccessful export");
        const auto partial_manifest = Read(partial / L"diagnostics-manifest.json");
        Check(partial_manifest.find("\"name\":\"pulse_shell_host.log\",\"bytes\":0,\"error_code\":32") != std::string::npos &&
              partial_manifest.find("\"complete\":false") != std::string::npos &&
              fs::exists(partial / L"Runtime" / L"app-101.jsonl") && !error.empty(),
              "partial failure preserves manifest error and continues other files");
        CloseHandle(blocked);
    }

    const auto large = runtime / L"app-104.jsonl";
    HANDLE oversized = CreateFileW(large.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    Check(oversized != INVALID_HANDLE_VALUE, "open oversized fixture");
    if (oversized != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER size{};
        size.QuadPart = 64ll * 1024 * 1024 + 1;
        const bool resized = SetFilePointerEx(oversized, size, nullptr, FILE_BEGIN) && SetEndOfFile(oversized);
        CloseHandle(oversized);
        Check(resized, "create oversized log");
        Check(!Export(source, root / L"oversized") &&
              !fs::exists(root / L"oversized" / L"Runtime" / L"app-104.jsonl") &&
              Read(root / L"oversized" / L"diagnostics-manifest.json").find("\"error_code\":223") != std::string::npos,
              "file size limit rejects file and records error");
        fs::remove(large);
    }

    const auto symlink_file = runtime / L"app-105.jsonl";
    if (Symlink(symlink_file, source / L"preferences.json", false)) {
        Check(!Export(source, root / L"linked-file") &&
              !fs::exists(root / L"linked-file" / L"Runtime" / L"app-105.jsonl"),
              "reparse log file cannot export target contents");
        fs::remove(symlink_file);
    }
    const auto linked_source = root / L"linked-source";
    fs::create_directories(linked_source / L"Diagnostics");
    if (Symlink(linked_source / L"Diagnostics" / L"Runtime", runtime, true)) {
        Check(!Export(linked_source, root / L"linked-directory") &&
              !fs::exists(root / L"linked-directory" / L"Runtime"),
              "reparse runtime directory rejected");
        fs::remove(linked_source / L"Diagnostics" / L"Runtime");
    }
    const auto linked_parent = root / L"linked-parent";
    if (Symlink(linked_parent, source, true)) {
        Check(!Export(linked_parent, root / L"linked-root"), "reparse source root rejected");
        fs::remove(linked_parent);
    }

    const auto prefixed = fs::path(L"\\\\?\\" + source.wstring());
    Check(Export(prefixed, root / L"extended-path"), "extended-length path prefix supported");

    const auto many = root / L"many-source" / L"Diagnostics" / L"Runtime";
    fs::create_directories(many);
    for (int i = 0; i < 260; ++i) Write(many / (L"app-" + std::to_wstring(i) + L".jsonl"), "x");
    Check(!Export(root / L"many-source", root / L"many-export") &&
          Read(root / L"many-export" / L"diagnostics-manifest.json").find("\"omitted_file_limit\":4,") != std::string::npos,
          "file-count cap is explicit in manifest");

    const auto support_source = root / L"support-source";
    const auto support_runtime = support_source / L"Diagnostics" / L"Runtime";
    fs::create_directories(support_runtime);
    auto record = [](const char* utc, const char* component, const char* event, int error, int severity,
                     const char* extra = "") {
        return std::string("{\"schema\":1,\"utc\":\"") + utc + "\",\"tick_ms\":1,\"session\":1,\"pid\":7,\"tid\":1,\"seq\":1,"
            "\"component\":\"" + component + "\",\"version\":\"1\",\"build\":\"fixture\",\"event\":\"" + event +
            "\",\"severity\":" + std::to_string(severity) + extra + ",\"data\":{\"error\":" + std::to_string(error) + "}}\n";
    };
    std::string noisy;
    for (int i = 0; i < 300; ++i)
        noisy += record("2026-10-09T04:00:00.000Z", "index-service", "index_write_invalid_hierarchy", 13, 2);
    Write(support_runtime / L"index-service-7.jsonl", noisy);
    Write(support_runtime / L"index-service-7.critical.jsonl",
        record("2026-10-09T03:00:00.000Z", "index-service", "index_write_invalid_hierarchy", 13, 2,
               ",\"evidence\":\"first\",\"occurrences\":900") +
        record("2026-10-09T04:00:00.000Z", "index-service", "index_write_invalid_hierarchy", 13, 2,
               ",\"evidence\":\"last\",\"occurrences\":900"));
    Write(support_runtime / L"app-8.jsonl",
        record("2026-10-09T05:00:00.000Z", "app", "preview_client_failure", 109, 2) +
        record("2026-10-09T05:30:00.000Z", "app", "navigation_end", 0, 0) +
        record("2026-10-09T05:40:00.000Z", "app", "preview_client_cancelled", 1223, 0));
    const auto support = root / L"support-export";
    fs::create_directories(support);
    pulse::diagnostics::ExportOptions support_options;
    support_options.source_root = support_source.wstring();
    support_options.destination = support.wstring();
    support_options.support_report = true;
    support_options.include_dumps = false;
    std::wstring support_error;
    Check(pulse::diagnostics::Export(support_options, &support_error), "support export with runtime failures succeeds");
    const auto report = Read(support / L"support-report.json");
    const auto newest = report.find("\"event\":\"preview_client_failure\"");
    const auto repeated = report.find("\"event\":\"index_write_invalid_hierarchy\"");
    Check(newest != std::string::npos && repeated != std::string::npos && newest < repeated,
          "support report lists failure patterns newest first");
    Check(repeated != std::string::npos &&
          report.find("\"event\":\"index_write_invalid_hierarchy\"", repeated + 1) == std::string::npos,
          "a repeating failure collapses into one pattern");
    Check(report.find("{\"occurrences\":900,\"last\":") != std::string::npos &&
          report.find("{\"occurrences\":1,\"last\":") != std::string::npos,
          "pattern counts use aggregated critical occurrences");
    Check(report.find("\"failure_patterns\":2") != std::string::npos &&
          report.find("navigation_end") == std::string::npos && report.find("preview_client_cancelled") == std::string::npos,
          "successful and cancelled events are not failure patterns");
    Check(report.find("\"schema\":2") == 1, "support report schema is versioned for the pattern format");
    const auto summary = Read(support / L"summary.txt");
    Check(summary.find("Failure patterns: 2") != std::string::npos &&
          summary.find("app/preview_client_failure  error=109  x1") != std::string::npos &&
          summary.find("index-service/index_write_invalid_hierarchy  error=13  x900") != std::string::npos,
          "summary names the newest failure patterns");
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    const auto workspace = std::filesystem::canonical(std::filesystem::current_path());
    const auto fixtures = workspace / L"bench_data";
    std::filesystem::create_directories(fixtures);
    if (std::filesystem::canonical(fixtures).parent_path() != workspace) {
        std::printf("[FAIL] Fixture folder resolves outside the workspace\n");
        return 1;
    }
    const auto root = fixtures /
        (L"diagnostics-export-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (!std::filesystem::create_directory(root)) {
        std::printf("[FAIL] Fixture directory already exists\n");
        return 1;
    }
    const bool selection = (argc == 2 || (argc == 3 && std::wstring_view(argv[2]) == L"--keep")) &&
        std::wstring_view(argv[1]) == L"--selection-package";
    try {
        if (selection) RunSelectionPackage(root);
        else if (argc == 2 && std::wstring_view(argv[1]) == L"--recent-limit") {
            const auto source = root / L"source";
            const auto perf = source / L"Diagnostics" / L"Perf";
            fs::create_directories(perf);
            for (int i = 1000; i < 1300; ++i) {
                const auto file = perf / (L"frame-" + std::to_wstring(i) + L".log");
                Write(file, "fixture");
                HANDLE handle = CreateFileW(file.c_str(), FILE_WRITE_ATTRIBUTES,
                    FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
                ULARGE_INTEGER stamp{};
                stamp.QuadPart = 133000000000000000ull + static_cast<unsigned long long>(i) * 10000000ull;
                FILETIME time{stamp.LowPart, stamp.HighPart};
                const bool stamped = handle != INVALID_HANDLE_VALUE && SetFileTime(handle, nullptr, nullptr, &time);
                if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
                if (!stamped) throw std::runtime_error("timestamp fixture failed");
            }
            const auto destination = root / L"export";
            Check(!Export(source, destination), "bounded export still reports partial coverage");
            Check(fs::exists(destination / L"Perf" / L"frame-1299.log"), "newest evidence survives file limit");
            Check(!fs::exists(destination / L"Perf" / L"frame-1000.log"), "oldest evidence yields to newer evidence");
            Check(Read(destination / L"diagnostics-manifest.json").find("\"complete\":false") != std::string::npos,
                "manifest retains incomplete status");
        } else if (argc == 2 && std::wstring_view(argv[1]) == L"--crash-priority") {
            const auto source = root / L"source";
            const auto diag = source / L"Diagnostics";
            for (const auto* folder : {L"Crashes", L"Runtime", L"Perf"}) fs::create_directories(diag / folder);
            Write(diag / L"Crashes" / L"test.dmp", "fixture-dump");
            Write(diag / L"Crashes" / L"test.json", "{}");
            Write(diag / L"Runtime" / L"app-1.jsonl", "{\"event\":\"process_start\",\"data\":{}}\n");
            for (int i = 0; i < 256; ++i)
                Write(diag / L"Perf" / (L"frame-" + std::to_wstring(i) + L".log"), "");
            for (const bool dumps : {true, false}) {
                const auto dest = root / (dumps ? L"with-dumps" : L"without-dumps");
                fs::create_directory(dest);
                pulse::diagnostics::ExportOptions options;
                options.source_root = source.wstring();
                options.destination = dest.wstring();
                options.support_report = true;
                options.include_dumps = dumps;
                Check(!pulse::diagnostics::Export(options), "file cap still reports partial export");
                if (dumps) {
                    Check(Read(dest / L"Crashes" / L"test.dmp") == "fixture-dump" &&
                        Read(dest / L"Crashes" / L"test.json") == "{}", "requested crash evidence survives a full Perf directory");
                } else {
                    Check(!fs::exists(dest / L"Crashes"), "support export excludes crash artifacts without opt-in");
                }
                Check(fs::exists(dest / L"Runtime" / L"app-1.jsonl"), "runtime evidence still included");
            }
        } else if (argc == 2 && std::wstring_view(argv[1]) == L"--frame-perf") {
            const auto source = root / L"source";
            const auto perf = source / L"Diagnostics" / L"Perf";
            fs::create_directories(perf);
            const std::string frames = "frame_id=7 elapsed=90 sample=1 status=0\n  pulse.exe+0x1234\n";
            for (const auto* name : {L"frame-123.log", L"frame-123.log.1"}) Write(perf / name, frames);
            Write(perf / L"perf-environment-123.json", "{\"module\":\"pulse.exe\",\"rva\":4660}");
            Write(perf / L"frame-private.log", "private");
            Write(perf / L"frame-123.log.2", "private");
            Write(perf / L"private.json", "private");
            pulse::diagnostics::ExportOptions options;
            options.source_root = source.wstring();
            options.support_report = true;
            options.include_dumps = false;
            auto run = [&](const wchar_t* name) {
                const auto destination = root / name;
                fs::create_directory(destination);
                options.destination = destination.wstring();
                return pulse::diagnostics::Export(options);
            };
            Check(run(L"perf-export"), "ordinary support export includes performance evidence without dumps");
            const auto output = root / L"perf-export" / L"Perf";
            Check(Read(output / L"frame-123.log") == frames && Read(output / L"frame-123.log.1") == frames,
                "module RVA stack text and rotated performance evidence remain exact");
            Check(Read(output / L"perf-environment-123.json") == Read(perf / L"perf-environment-123.json"),
                "allowlisted performance environment evidence is exported");
            Check(!fs::exists(output / L"frame-private.log") && !fs::exists(output / L"frame-123.log.2") &&
                !fs::exists(output / L"private.json"), "performance allowlist excludes unrelated files");
            Write(root / L"outside.log", "outside-content");
            if (Symlink(perf / L"frame-456.log", root / L"outside.log", false)) {
                Check(!run(L"perf-file-link"), "performance file reparse point is rejected");
                Check(!fs::exists(root / L"perf-file-link" / L"Perf" / L"frame-456.log") &&
                    Read(root / L"perf-file-link" / L"Perf" / L"frame-123.log") == frames,
                    "reparse rejection preserves ordinary evidence without reading link target");
                fs::remove(perf / L"frame-456.log");
            }
            const auto linked_source = root / L"linked-source";
            fs::create_directories(linked_source / L"Diagnostics");
            if (Symlink(linked_source / L"Diagnostics" / L"Perf", perf, true)) {
                options.source_root = linked_source.wstring();
                Check(!run(L"perf-directory-link"), "performance directory reparse point is rejected");
                Check(!fs::exists(root / L"perf-directory-link" / L"Perf" / L"frame-123.log"),
                    "linked performance directory is not traversed");
            }
        } else if (argc == 2 && std::wstring_view(argv[1]) == L"--win-e-context") {
            const auto source = root / L"source";
            const auto runtime = source / L"Diagnostics" / L"Runtime";
            fs::create_directories(runtime);
            const auto record = [](const std::string& value, const char* event = "win_e_context_process") {
                return std::string("{\"event\":\"") + event +
                    "\",\"component\":\"app\",\"data\":{\"context_id\":7,\"program\":\"" + value +
                    "\",\"private\":\"omit-me\"}}\n";
            };
            std::string events = record("explorer.exe") + record("My App.exe");
            for (const auto& invalid : {std::string("C:\\\\private\\\\secret.exe"),
                std::string("folder/private.exe"), std::string("stream:secret.exe"),
                std::string("bad\\tname.exe"), std::string("bad\\u007fname.exe"),
                std::string("bad\\u0085name.exe"), std::string(256, 'x'), std::string(".."), std::string()})
                events += record(invalid);
            events += record("unrelated.exe", "unrelated_event");
            Write(runtime / L"app-123.jsonl", events);
            for (const auto* name : {L"hotkey_broker-456.jsonl", L"hotkey_broker-456.jsonl.1", L"hotkey_broker-456.critical.jsonl"})
                Write(runtime / name, record("explorer.exe"));
            Write(runtime / L"hotkey_broker-private.jsonl", events);
            const auto destination = root / L"export";
            fs::create_directory(destination);
            pulse::diagnostics::ExportOptions options;
            options.source_root = source.wstring();
            options.destination = destination.wstring();
            options.support_report = true;
            options.install_directory = (root / L"install").wstring();
            Check(pulse::diagnostics::Export(options), "Win+E context support export succeeds");
            const auto exported = Read(destination / L"Runtime" / L"app-123.jsonl");
            Check(exported.find("\"program\":\"explorer.exe\"") != std::string::npos &&
                exported.find("\"program\":\"My App.exe\"") != std::string::npos,
                "Win+E executable basenames survive real support sanitization");
            size_t count = 0;
            for (size_t pos = 0; (pos = exported.find("\"program\":", pos)) != std::string::npos; ++pos) ++count;
            Check(count == 2 && exported.find("omit-me") == std::string::npos &&
                exported.find("unrelated.exe") == std::string::npos,
                "paths, controls, oversized names and unrelated text remain redacted");
            Check(exported.find("\"context_id\":7") != std::string::npos,
                "numeric process correlation survives export");
            for (const auto* name : {L"hotkey_broker-456.jsonl", L"hotkey_broker-456.jsonl.1", L"hotkey_broker-456.critical.jsonl"})
                Check(Read(destination / L"Runtime" / name).find("\"program\":\"explorer.exe\"") != std::string::npos,
                    "broker current, rotated and critical logs survive support export");
            Check(!fs::exists(destination / L"Runtime" / L"hotkey_broker-private.jsonl"),
                "broker nonnumeric process suffix remains excluded");
            Check(Read(destination / L"support-report.json").find("pulse_hotkey_broker.exe") != std::string::npos,
                "support component inventory includes hotkey broker");
        } else if (argc == 2 && std::wstring_view(argv[1]) == L"--launcher") {
            const auto source = root / L"source";
            const auto runtime = source / L"Diagnostics" / L"Runtime";
            fs::create_directories(runtime);
            const std::string event = "{\"event\":\"shell_entry_launch_failed\",\"component\":\"launcher\",\"data\":{\"phase\":1,\"error\":126,\"native_attempted\":1,\"native_error\":0}}\n";
            for (const auto* name : {L"launcher-123.jsonl", L"launcher-123.jsonl.1", L"launcher-123.critical.jsonl"})
                Write(runtime / name, event);
            Write(runtime / L"launcher-private.jsonl", event);
            const auto destination = root / L"export";
            fs::create_directory(destination);
            pulse::diagnostics::ExportOptions options;
            options.source_root = source.wstring();
            options.destination = destination.wstring();
            options.support_report = true;
            options.install_directory = (root / L"install").wstring();
            Check(pulse::diagnostics::Export(options), "launcher failure support export succeeds");
            for (const auto* name : {L"launcher-123.jsonl", L"launcher-123.jsonl.1", L"launcher-123.critical.jsonl"}) {
                const auto exported = Read(destination / L"Runtime" / name);
                Check(exported.find("shell_entry_launch_failed") != std::string::npos &&
                    exported.find("\"native_attempted\":1") != std::string::npos &&
                    exported.find("\"error\":126") != std::string::npos,
                    "launcher failure and fallback evidence survive support sanitization");
            }
            Check(!fs::exists(destination / L"Runtime" / L"launcher-private.jsonl"), "invalid launcher process suffix excluded");
        } else if (argc == 2 && std::wstring_view(argv[1]) == L"--dialog-auto") {
            const auto source = root / L"source";
            const auto runtime = source / L"Diagnostics" / L"Runtime";
            fs::create_directories(runtime);
            const std::string event = "{\"event\":\"native\",\"component\":\"dialog_auto\",\"data\":{\"reason\":2}}\n"
                "{\"event\":\"loaded_bridge\",\"component\":\"dialog_auto\",\"data\":{\"path\":\"C:\\\\Pulse\\\\bridge.dll\",\"private\":\"omit-me\"}}\n"
                "{\"event\":\"contract_decision\",\"component\":\"dialog_auto\",\"text_truncated\":true,\"data\":{\"reason_name\":\"SetterFailed\"}}\n";
            for (const auto* name : {L"dialog_auto-123.jsonl", L"dialog_auto-123.jsonl.1", L"dialog_auto-123.critical.jsonl"})
                Write(runtime / name, event);
            Write(runtime / L"dialog_auto-private.jsonl", event);
            const auto destination = root / L"export";
            fs::create_directory(destination);
            pulse::diagnostics::ExportOptions options;
            options.source_root = source.wstring();
            options.destination = destination.wstring();
            options.support_report = true;
            options.install_directory = (root / L"install").wstring();
            Check(pulse::diagnostics::Export(options), "dialog auto support export succeeds");
            const auto installation = Read(destination / L"support-report.json");
            Check(installation.find("\"dialog_installation\"") != std::string::npos &&
                installation.find("\"exporting_executable\"") != std::string::npos &&
                installation.find("\"registrations\"") != std::string::npos,
                "dialog installation includes executable and both registration views");
            Check(installation.find("PulseDialogAuto64.dll") != std::string::npos &&
                installation.find("\"status\":\"missing\"") != std::string::npos &&
                installation.find("\"modified_filetime\"") != std::string::npos,
                "dialog component inventory records missing files and timestamps");
            for (const auto* name : {L"dialog_auto-123.jsonl", L"dialog_auto-123.jsonl.1", L"dialog_auto-123.critical.jsonl"})
                Check(Read(destination / L"Runtime" / name).find("native") != std::string::npos, "dialog auto event preserved");
            Check(!fs::exists(destination / L"Runtime" / L"dialog_auto-private.jsonl"), "invalid process suffix excluded");
            const auto exported = Read(destination / L"Runtime" / L"dialog_auto-123.jsonl");
            Check(exported.find("bridge.dll") != std::string::npos && exported.find("SetterFailed") != std::string::npos &&
                exported.find("omit-me") == std::string::npos && exported.find("\"text_truncated\":true") != std::string::npos,
                "allowlisted dialog diagnostic text and truncation survive export without unrelated strings");
        } else if (argc == 2 && std::wstring_view(argv[1]) == L"--dialog-coverage") {
            const auto source = root / L"source";
            const auto runtime = source / L"Diagnostics" / L"Runtime";
            const auto destination = root / L"export";
            fs::create_directories(runtime);
            fs::create_directory(destination);
            const std::string begin = R"({"schema":1,"pid":123,"session":456,"event":"dialog_show_begin","component":"dialog_runtime","data":{"dialog":42,"show_sequence":7,"request":"42:7","entry_family":"OFN_W","launch_route":"managed","dialog_kind":"save","filename":"private-document.pptx"}})";
            const std::string terminal = R"({"schema":1,"pid":123,"session":456,"event":"dialog_show_terminal","component":"dialog_runtime","data":{"dialog":42,"show_sequence":7,"request":"42:7","terminal_status":"native","reason_name":"UnsupportedOptions","fallback_reason":"PROVIDER_PREPARE_FAILED_BEFORE_UI","hr":2147500037}})";
            Write(runtime / L"dialog_runtime-123.jsonl", begin + '\n' + terminal + '\n');
            Write(runtime / L"dialog_runtime-123.jsonl.1", begin + '\n');
            Write(runtime / L"dialog_runtime-123.critical.jsonl", terminal + '\n');
            Write(runtime / L"dialog_admin_auto-124.jsonl",
                "{\"event\":\"admin_auto_target_result\",\"component\":\"dialog_admin_auto\",\"data\":{\"target_pid\":123,\"error\":5}}\n");
            Write(runtime / L"dialog_runtime-sample.jsonl", begin + '\n');
            Write(runtime / L"dialog_admin_auto-private.jsonl", begin + '\n');
            const std::string rejected =
                R"({"event":"dialog_show_begin","component":"dialog_auto","data":{"request":"private.docx","entry_family":"SECRET","launch_route":"SECRET","dialog_kind":"SECRET"}})";
            const std::string identity =
                R"({"event":"dialog_identity","component":"dialog_auto","data":{"app_basename":"msedge.exe","creation_time_filetime":123456}})";
            const std::string path_identity =
                R"({"event":"dialog_identity","component":"dialog_auto","data":{"app_basename":"C:\\Users\\Private\\wrong.exe"}})";
            Write(runtime / L"dialog_auto-123.jsonl", identity + '\n' + rejected + '\n' + path_identity + '\n');
            pulse::diagnostics::ExportOptions options;
            options.source_root = source.wstring();
            options.destination = destination.wstring();
            options.support_report = true;
            Check(pulse::diagnostics::Export(options), "dialog coverage support export succeeds");
            const auto exported = Read(destination / L"Runtime" / L"dialog_runtime-123.jsonl");
            Check(exported.find("\"request\":\"42:7\"") != std::string::npos &&
                exported.find("\"entry_family\":\"OFN_W\"") != std::string::npos &&
                exported.find("\"launch_route\":\"managed\"") != std::string::npos &&
                exported.find("\"dialog_kind\":\"save\"") != std::string::npos,
                "managed dialog begin survives with request and route");
            Check(exported.find("\"terminal_status\":\"native\"") != std::string::npos &&
                exported.find("\"reason_name\":\"UnsupportedOptions\"") != std::string::npos &&
                exported.find("\"fallback_reason\":\"PROVIDER_PREPARE_FAILED_BEFORE_UI\"") != std::string::npos,
                "dialog terminal retains cause and result");
            Check(fs::exists(destination / L"Runtime" / L"dialog_runtime-123.jsonl.1") &&
                fs::exists(destination / L"Runtime" / L"dialog_runtime-123.critical.jsonl") &&
                Read(destination / L"Runtime" / L"dialog_admin_auto-124.jsonl").find("\"error\":5") != std::string::npos,
                "rotated and critical runtime files and admin events are exported");
            const auto automatic = Read(destination / L"Runtime" / L"dialog_auto-123.jsonl");
            Check(automatic.find("\"app_basename\":\"msedge.exe\"") != std::string::npos,
                "application basename remains available for PID attribution");
            Check(!fs::exists(destination / L"Runtime" / L"dialog_runtime-sample.jsonl") &&
                !fs::exists(destination / L"Runtime" / L"dialog_admin_auto-private.jsonl") &&
                automatic.find("SECRET") == std::string::npos &&
                automatic.find("wrong.exe") == std::string::npos &&
                automatic.find("private.docx") == std::string::npos &&
                exported.find("private-document.pptx") == std::string::npos,
                "export excludes unrecognised metadata, paths and user file names");
        } else Run(root);
    } catch (const std::exception& error) {
        std::printf("[FAIL] Exception: %s\n", error.what());
        ++failures;
    }
    std::error_code cleanup_error;
    if (selection && argc == 3)
        std::printf("FIXTURE=%ls\n", root.c_str());
    else if (std::filesystem::canonical(root).parent_path() == std::filesystem::canonical(fixtures))
        std::filesystem::remove_all(root, cleanup_error);
    else
        cleanup_error = std::make_error_code(std::errc::permission_denied);
    if (!selection || argc != 3) Check(!cleanup_error, "isolated fixture cleanup");
    std::printf("Diagnostics export tests: %d failures\n", failures);
    return failures ? 1 : 0;
}
