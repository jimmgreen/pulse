#include <pulse/file_writer.hpp>
#include "../../app/extensions/native/staging_adapter.h"
#include <winioctl.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <stdexcept>

namespace {
using namespace pulse::sdk;
using namespace pulse::extensions::native;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

int failures = 0;
void Check(bool ok, const char* name) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++failures;
}
std::string Utf8(const fs::path& path) {
    const auto text = path.u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}
std::string Read(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Could not open the expected output file");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
Selection Select(const fs::path& root, std::initializer_list<fs::path> names) {
    Selection s;
    s.directory = Utf8(root);
    for (const auto& name : names) s.items.push_back({Utf8(root / name), Utf8(name), false});
    return s;
}

// A local junction and a tagged ordinary file work without the symlink privilege.
bool MakeJunction(const fs::path& path, const fs::path& target) {
    if (!fs::create_directory(path)) return false;
    pulse::worker::UniqueHandle dir(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    struct Mount {
        DWORD tag;
        WORD length, reserved, offset, size, print_offset, print_size;
        wchar_t path[2048];
    } data{};
    const auto name = L"\\??\\" + target.wstring();
    if (!dir || name.size() + 2 > std::size(data.path)) return false;
    data.tag = IO_REPARSE_TAG_MOUNT_POINT;
    data.size = static_cast<WORD>(name.size() * sizeof(wchar_t));
    data.print_offset = static_cast<WORD>(data.size + sizeof(wchar_t));
    data.length = static_cast<WORD>(8 + data.print_offset + sizeof(wchar_t));
    std::memcpy(data.path, name.c_str(), data.size + sizeof(wchar_t));
    DWORD count = 0;
    return DeviceIoControl(dir.Get(), FSCTL_SET_REPARSE_POINT, &data, data.length + 8,
        nullptr, 0, &count, nullptr) != FALSE;
}

bool MakeTaggedFile(const fs::path& path) {
    pulse::worker::UniqueHandle file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    REPARSE_GUID_DATA_BUFFER tag{};
    tag.ReparseTag = 0x42;
    tag.ReparseGuid = {0x52cae49c, 0x7271, 0x4fc1, {0x93, 0xa7, 0x7c, 0x9f, 0x21, 0xe2, 0x56, 0x43}};
    DWORD count = 0;
    return file && DeviceIoControl(file.Get(), FSCTL_SET_REPARSE_POINT, &tag,
        REPARSE_GUID_DATA_BUFFER_HEADER_SIZE, nullptr, 0, &count, nullptr);
}

struct Progress {
    std::atomic<bool> cancelled = false;
    bool stop_after_first = false;
    bool stop_during_batch = false;
    static uint32_t PULSE_CALL Cancelled(void* user) noexcept {
        return static_cast<Progress*>(user)->cancelled.load() ? 1u : 0u;
    }
    static PulseStatus PULSE_CALL Report(void* user, const PulseTaskProgress* p) noexcept {
        auto& self = *static_cast<Progress*>(user);
        if (self.stop_after_first && p->completed_items == 1) self.cancelled = true;
        if (self.stop_during_batch && p->percent > 0 && p->percent < 90) self.cancelled = true;
        return PULSE_OK;
    }
    PulseTaskContext context{1, this, Report, Cancelled};
    TaskProgress task{context};
};

// The production staging adapter handles creation, locking, inspection,
// cancellation and cleanup. Replace only the interactive confirmation/transfer
// backend, using a real non-replacing move on another worker.
struct Delivery {
    Progress& progress;
    std::future<StageOperation> operation;
    bool pending_cancel = false;
    bool cancelled = false;
    bool current_cancelled = false;
    std::atomic<size_t> submissions = 0;
    std::atomic<size_t> expected_roots = 1;
    StagingBackend Backend() {
        StagingBackend backend;
        backend.submit = [this](const StageSubmission& request) {
            ++submissions;
            if (request.sources.size() != expected_roots) return StageSubmitResult{};
            current_cancelled = false;
            pending_cancel = std::any_of(request.sources.begin(), request.sources.end(),
                [](const auto& path) { return fs::path(path).filename() == L"cancel.bin"; });
            if (pending_cancel) {
                progress.cancelled = true;
            } else {
                operation = std::async(std::launch::async, [sources = request.sources, root = request.destination]() mutable {
                    std::sort(sources.begin(), sources.end());
                    StageOperation result;
                    result.total_items = sources.size();
                    for (const auto& source : sources) {
                        const auto name = fs::path(source).filename();
                        if (name == L"partial.bin") {
                            result.state = PULSE_STAGE_PARTIAL;
                            result.error = "partial transfer";
                            return result;
                        }
                        if (!MoveFileW(source.c_str(), (fs::path(root) / name).c_str())) {
                            result.state = result.completed_items ? PULSE_STAGE_PARTIAL : PULSE_STAGE_FAILED;
                            result.error = "move rejected";
                            return result;
                        }
                        ++result.completed_items;
                    }
                    result.state = PULSE_STAGE_COMPLETED;
                    return result;
                });
            }
            return StageSubmitResult{PULSE_OK, request.id};
        };
        backend.cancel = [this](uint64_t) { current_cancelled = cancelled = true; };
        backend.query = [this](uint64_t) {
            StageOperation result;
            if (pending_cancel) {
                if (current_cancelled) result.state = PULSE_STAGE_CANCELLED;
            } else if (operation.wait_for(0ms) == std::future_status::ready) {
                result = operation.get();
            }
            return result;
        };
        return backend;
    }
};

void TestWrites(const fs::path& root, const StagingClient& staging, Progress& p) {
    const auto destination = Utf8(root);
    const auto& task = p.task;
    const std::string text("Pulse\0SDK\n", 10);
    const auto report = root / L"结果.txt";
    auto result = FileWriter::WriteText(task, staging, destination + "\\", Utf8(report.filename()), text);
    Check(result.state == PULSE_TASK_COMPLETED && result.completed == 1 && Read(report) == text,
        "Unicode name and exact text bytes reach the destination after host commit");
    if (result.state != PULSE_TASK_COMPLETED) {
        std::printf("status=%u win32=%u error=%s\n", result.status, result.system_error, result.error.c_str());
        throw std::runtime_error("initial stage failed");
    }
    result = FileWriter::Create(task, staging, destination, "empty.txt");
    Check(result.state == PULSE_TASK_COMPLETED && fs::file_size(root / L"empty.txt") == 0,
        "empty file goes through the same commit");
    const std::wstring long_name = std::wstring(208, L'x') + L".bin";
    const auto long_file = fs::path(L"\\\\?\\" + (root / long_name).wstring());
    std::string bytes(1024 * 1024 + 19, '\xff');
    bytes[1024 * 1024] = '\0';
    result = FileWriter::Write(task, staging, destination, Utf8(long_name), std::as_bytes(std::span(bytes)));
    Check(result.state == PULSE_TASK_COMPLETED && Read(long_file) == bytes,
        "multi-chunk binary write and extended-length file path");
    if (fs::exists(long_file)) fs::remove(long_file);
    result = FileWriter::WriteText(task, staging, destination, Utf8(report.filename()), "replacement");
    Check(result.state == PULSE_TASK_FAILED && result.error == "move rejected" && Read(report) == text,
        "host conflict rejection leaves existing bytes intact");
    result = FileWriter::Create(task, staging, destination, "partial.bin");
    Check(result.state == PULSE_TASK_PARTIAL && result.error == "partial transfer" && !fs::exists(root / L"partial.bin"),
        "partial host result is not reported as success");
    result = FileWriter::Create(task, staging, destination, "cancel.bin");
    Check(result.state == PULSE_TASK_CANCELLED && !fs::exists(root / L"cancel.bin"),
        "worker cancellation propagates to the running host transfer");
    result = FileWriter::Create(task, staging, destination, "never.bin");
    Check(result.state == PULSE_TASK_CANCELLED && !fs::exists(root / L"never.bin"), "pre-cancelled write");
    p.cancelled = false;
    result = FileWriter::Create(task, staging, Utf8(root / L"missing"), "none.txt");
    Check(result.state == PULSE_TASK_FAILED && !result.error.empty(), "host stage creation failure preserves diagnostics");
    Check(FileWriter::Create(task, {}, destination, "none.txt").status == PULSE_ERROR_UNAVAILABLE,
        "missing staging service fails closed");
    bool rejected = true;
    for (std::string_view name : {"", ".", "..", "..\\escape", "child/file", "A:file", "\\root", "bad.",
                                  "bad ", "CON", "nul.txt", "COM1.bin", "LPT²", "x?x", "\xff"}) {
        if (FileWriter::Create(task, staging, destination, name).status != PULSE_ERROR_ARGUMENT) rejected = false;
    }
    Check(rejected && FileWriter::Create(task, staging, destination, std::string_view("x\0y", 3)).status == PULSE_ERROR_ARGUMENT,
        "single leaf rejects traversal, streams, device names, aliases, invalid UTF-8 and embedded NUL");
    Check(FileWriter::Create(task, staging, destination + "\\..", "x").status == PULSE_ERROR_ARGUMENT &&
          FileWriter::Create(task, staging, "relative", "x").status == PULSE_ERROR_ARGUMENT &&
          FileWriter::Create(task, staging, "\\\\server\\share", "x").status == PULSE_ERROR_ARGUMENT,
        "relative, parent and UNC destinations rejected without fallback");
}

void TestBatch(const fs::path& root, const StagingClient& staging, Delivery& delivery) {
    using Entry = FileWriteEntry;
    auto& p = delivery.progress;
    const auto& task = p.task;
    const auto destination = Utf8(root);
    const auto start = delivery.submissions.load();
    auto result = FileWriter::CreateFolder(task, staging, destination, "tree/branch\\empty");
    const auto empty = root / L"tree/branch/empty";
    Check(result.state == PULSE_TASK_COMPLETED && result.completed == 1 &&
          fs::is_directory(empty) && fs::is_empty(empty), "new empty folder with implicit parents");
    fs::remove(empty);
    fs::remove(root / L"tree/branch");
    fs::remove(root / L"tree");

    delivery.expected_roots = 2;
    const std::string original("B\0\xff", 3);
    auto bytes = original;
    const std::array entries{
        Entry::Directory("report/empty"),
        Entry::Binary("report\\nested/data.bin", std::as_bytes(std::span(bytes))),
        Entry::Text("report/摘要.txt", "批量测试\n"),
        Entry::Text("readme.txt", "root\r\n"),
        Entry::Directory("report"),
        Entry::Binary("report/nested/zero.bin", {})
    };
    bytes.clear();
    result = FileWriter::WriteBatch(task, staging, destination, entries);
    Check(result.state == PULSE_TASK_COMPLETED && result.completed == 2 && delivery.submissions == start + 2,
        "one submission for an unordered tree with two top-level items");
    Check(fs::is_directory(root / L"report/empty") && fs::is_empty(root / L"report/empty") &&
          Read(root / L"report/摘要.txt") == "批量测试\n" && Read(root / L"readme.txt") == "root\r\n" &&
          Read(root / L"report/nested/data.bin") == original && fs::file_size(root / L"report/nested/zero.bin") == 0,
        "batch preserves owned binary bytes, empty files, empty folders and UTF-8 text");
    for (const auto* path : {L"report/empty", L"report/摘要.txt", L"readme.txt", L"report/nested/data.bin",
                             L"report/nested/zero.bin", L"report/nested", L"report"}) fs::remove(root / path);

    size_t creates = 0;
    auto probe = staging.Table();
    probe.context = &creates;
    probe.create = [](void* ptr, PulseStringView, PulseStageCreateFn, void*) noexcept -> PulseStatus {
        ++*static_cast<size_t*>(ptr);
        return PULSE_ERROR_UNAVAILABLE;
    };
    const StagingClient rejected(probe);
    const auto invalid = [&](std::initializer_list<Entry> input) {
        return FileWriter::WriteBatch(task, rejected, destination, std::span(input.begin(), input.size())).status ==
            PULSE_ERROR_ARGUMENT;
    };
    Check(invalid({}) && invalid({Entry::Directory("")}) && invalid({Entry::Text("a/../b", "")}) &&
          invalid({Entry::Directory("a//b")}) && invalid({Entry::Directory("/root")}) &&
          invalid({Entry::Text("a/c:stream", "")}) && invalid({Entry::Text("a/NUL.txt", "")}) &&
          invalid({Entry::Text("a/.", "")}) && invalid({Entry::Directory("a\\")}) &&
          invalid({Entry::Text(std::string_view("a/b\0c", 5), "")}) && invalid({Entry::Directory("a/invalid\xff")}),
        "batch rejects empty, absolute, invalid, ambiguous and escaping paths");
    Check(invalid({Entry::Directory("a"), Entry::Directory("a")}) &&
          invalid({Entry::Text("a/b", "1"), Entry::Text("a\\b", "2")}) &&
          invalid({Entry::Text("file", ""), Entry::Directory("file")}) &&
          invalid({Entry::Text("x/sub/file", ""), Entry::Text("x/sub", "")}) &&
          invalid({Entry::Text("a", ""), Entry::Directory("a/b")}) &&
          invalid({Entry::Text("case/x", ""), Entry::Text("CASE/y", "")}) &&
          invalid({Entry::Text("é.txt", ""), Entry::Text("É.txt", "")}) &&
          invalid({Entry{"bad", {std::byte{1}}, true}}),
        "duplicate, case-only, ancestor and file/folder conflicts rejected in either order");
    std::vector<Entry> excessive;
    for (size_t i = 0; i <= 4096; ++i) excessive.push_back(Entry::Directory("top-" + std::to_string(i)));
    Check(FileWriter::WriteBatch(task, rejected, destination, excessive).status == PULSE_ERROR_ARGUMENT && !creates,
        "all malformed batches and excess top-level items rejected before requesting a stage");

    p.stop_during_batch = true;
    result = FileWriter::WriteBatch(task, staging, destination, entries);
    p.stop_during_batch = false;
    p.cancelled = false;
    Check(result.state == PULSE_TASK_CANCELLED && !result.completed && delivery.submissions == start + 2 &&
          !fs::exists(root / L"report") && !fs::exists(root / L"readme.txt"),
        "cancellation during preparation discards all staged output without submitting");
    const std::array interrupted{Entry::Directory("cancelled/empty"), Entry::Text("cancel.bin", "cancel")};
    result = FileWriter::WriteBatch(task, staging, destination, interrupted);
    p.cancelled = false;
    Check(result.state == PULSE_TASK_CANCELLED && !result.completed && delivery.submissions == start + 3 &&
          !fs::exists(root / L"cancelled") && !fs::exists(root / L"cancel.bin"),
        "post-submit cancellation waits for host terminal state");

    delivery.expected_roots = 3;
    std::ofstream(root / L"z-existing.txt") << "keep";
    const std::array partial{Entry::Text("z-existing.txt", "attempt"), Entry::Text("a.txt", "ok"),
                             Entry::Directory("b/child")};
    result = FileWriter::WriteBatch(task, staging, destination, partial);
    Check(result.state == PULSE_TASK_PARTIAL && result.completed == 2 && result.error == "move rejected" &&
          delivery.submissions == start + 4 && Read(root / L"a.txt") == "ok" &&
          fs::is_directory(root / L"b/child") && Read(root / L"z-existing.txt") == "keep",
        "partial batch reports both moved roots and preserves the conflicting file");
    for (const auto* path : {L"a.txt", L"b/child", L"b", L"z-existing.txt"}) fs::remove(root / path);
    delivery.expected_roots = 1;
}

void TestAttributes(const fs::path& root, const StagingClient& staging, Progress& p) {
    constexpr auto hidden = FILE_ATTRIBUTE_HIDDEN;
    constexpr auto readonly = FILE_ATTRIBUTE_READONLY;
    constexpr auto archive = FILE_ATTRIBUTE_ARCHIVE;
    const auto& task = p.task;
    const auto a = root / L"结果.txt", b = root / L"empty.txt";
    const auto files = Select(root, {a.filename(), b.filename()});
    const auto bits = [](const fs::path& file) { return GetFileAttributesW(file.c_str()); };
    Check(SetFileAttributesW(a.c_str(), archive | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED) &&
          SetFileAttributesW(b.c_str(), archive), "prepare unrelated attributes");
    const auto original = bits(a);
    auto result = FileWriter::SetAttributes(task, files, hidden | readonly, archive);
    Check(result.state == PULSE_TASK_COMPLETED && result.completed == 2 &&
          bits(a) == ((original | hidden | readonly) & ~archive) && bits(b) == (hidden | readonly),
        "set and clear bits on two selected files while preserving unrelated flags");
    result = FileWriter::SetAttributes(task, files, 0, hidden | readonly);
    Check(result.state == PULSE_TASK_COMPLETED && bits(a) == (original & ~archive) && bits(b) == FILE_ATTRIBUTE_NORMAL,
        "clear the final bit using FILE_ATTRIBUTE_NORMAL");
    Check(FileWriter::SetAttributes(task, files, FILE_ATTRIBUTE_SYSTEM).status == PULSE_ERROR_ARGUMENT &&
          FileWriter::SetAttributes(task, files, hidden, hidden).status == PULSE_ERROR_ARGUMENT &&
          FileWriter::SetAttributes(task, {}, hidden).status == PULSE_ERROR_ARGUMENT,
        "unsupported bits, ambiguous masks and empty selection rejected");
    auto forged = files;
    forged.items.back().path = Utf8(root.parent_path() / b.filename());
    Check(FileWriter::SetAttributes(task, forged, hidden).status == PULSE_ERROR_ARGUMENT && !(bits(a) & hidden),
        "mismatched selection path fails before earlier files change");
    auto duplicate = Select(root, {a.filename(), a.filename()});
    Check(FileWriter::SetAttributes(task, duplicate, hidden).state == PULSE_TASK_FAILED && !(bits(a) & hidden),
        "duplicate file identities rejected");
    const auto folder = root / L"folder";
    fs::create_directory(folder);
    Check(FileWriter::SetAttributes(task, Select(root, {a.filename(), folder.filename()}), hidden).state == PULSE_TASK_FAILED &&
          !(bits(a) & hidden), "directory masquerading as a file rejected in preflight");
    const auto link = root / L"link.txt";
    fs::create_hard_link(a, link);
    Check(FileWriter::SetAttributes(task, files, hidden).state == PULSE_TASK_FAILED && !(bits(link) & hidden),
        "hard-linked file rejected to protect unselected names");
    fs::remove(link);
    const auto junction = root / L"alias";
    const bool tagged = MakeTaggedFile(link);
    Check(tagged && (bits(link) & FILE_ATTRIBUTE_REPARSE_POINT) &&
          FileWriter::SetAttributes(task, Select(root, {link.filename()}), hidden).state == PULSE_TASK_FAILED &&
          !(bits(link) & hidden), "reparse file rejected without editing its metadata");
    Check(DeleteFileW(link.c_str()) != FALSE, "remove isolated tagged fixture");
    const bool redirected = MakeJunction(junction, folder);
    Check(redirected, "create isolated junction fixture");
    if (redirected) {
        const auto target = folder / L"target.txt";
        std::ofstream(target) << "untouched";
        Check(FileWriter::SetAttributes(task, Select(junction, {target.filename()}), hidden).state == PULSE_TASK_FAILED &&
              !(bits(target) & hidden), "reparse ancestor rejected before opening selected file");
        Check(FileWriter::Create(task, staging, Utf8(junction), "out.txt").state == PULSE_TASK_FAILED &&
              !fs::exists(folder / L"out.txt"), "host rejects a redirected destination");
        fs::remove(target);
    }
    Check(RemoveDirectoryW(junction.c_str()) != FALSE, "remove isolated junction fixture");
    fs::remove(folder);
    p.stop_after_first = true;
    result = FileWriter::SetAttributes(task, files, hidden);
    Check(result.state == PULSE_TASK_CANCELLED && result.completed == 1 && (bits(a) & hidden) && !(bits(b) & hidden),
        "cancellation reports the completed prefix and preserves remaining files");
    p.cancelled = false;
    p.stop_after_first = false;
    SetFileAttributesW(a.c_str(), FILE_ATTRIBUTE_NORMAL);
    SetFileAttributesW(b.c_str(), FILE_ATTRIBUTE_NORMAL);
    fs::remove(a);
    fs::remove(b);
}

int Run(const fs::path& root) {
    Progress progress;
    Delivery delivery{progress, {}};
    StagingAdapter adapter(reinterpret_cast<HWND>(1), [] { return true; }, delivery.Backend());
    PulseStagingV1 api{};
    if (adapter.Query(PULSE_STAGING_VERSION_1, &api, sizeof(api)) != PULSE_OK) return 1;
    const StagingClient client(api);
    auto work = std::async(std::launch::async, [&] {
        TestWrites(root, client, progress);
        TestBatch(root, client, delivery);
        TestAttributes(root, client, progress);
    });
    const auto deadline = GetTickCount64() + 30000;
    while (work.wait_for(1ms) != std::future_status::ready || adapter.HasPendingWork()) {
        adapter.Poll();
        if (GetTickCount64() > deadline) {
            std::fprintf(stderr, "[FAIL] worker or host cleanup stalled\n");
            std::abort();
        }
    }
    work.get();
    Check(delivery.cancelled && fs::is_empty(root), "host received cancellation and all private stages were released");
    if (fs::is_empty(root)) fs::remove(root);
    return failures ? 1 : 0;
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        const auto repo = fs::absolute(__FILE__).parent_path().parent_path().parent_path().parent_path();
        // The extended-length verification path below requires native separators.
        auto base = argc > 1 ? fs::absolute(argv[1]) : repo / L"bench_data/native-file-writer";
        base.make_preferred();
        fs::create_directories(base);
        const auto root = base / (L"writer-测试-" + std::to_wstring(GetCurrentProcessId()) +
                                  L"-" + std::to_wstring(GetTickCount64()));
        if (!fs::create_directory(root)) return 1;
        return Run(root);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[FAIL] %s\n", e.what());
        return 1;
    }
}
