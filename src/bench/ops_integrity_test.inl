#include "../ops/operation_receipt.h"

// Exercise actual worker/queue boundaries. A second volume enables the copy/delete move path.
namespace integrity {
namespace disk = std::filesystem;
using namespace pulse::ops;

void Write(const disk::path& path, const char* text) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << text;
    output.close();
    if (!output) throw std::runtime_error("fixture write");
}

std::string Read(const disk::path& path) {
    std::ifstream input(path, std::ios::binary);
    std::string value;
    input >> value;
    return value;
}

void Swap(const disk::path& source) {
    disk::rename(source, source.wstring() + L".old");
    Write(source, "REPLACED");
}

struct Hold {
    HANDLE handle;
    explicit Hold(const disk::path& path, DWORD share = 0) : handle(CreateFileW(path.c_str(),
        share ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {
        if (handle == INVALID_HANDLE_VALUE) throw std::runtime_error("fixture hold");
    }
    void Release() {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        handle = INVALID_HANDLE_VALUE;
    }
    ~Hold() { Release(); }
};

struct Worker {
    OpsManager ops;
    Worker() { ops.Start([] {}); }
    ~Worker() { ops.Stop(); }

    OpStatus Wait(uint64_t id, const std::function<void()>& conflict = {}) {
        const auto deadline = GetTickCount64() + 15000;
        if (!id) throw std::runtime_error("request refused");
        for (;;) {
            if (const auto result = ops.FinalStatus(id)) return *result;
            if (const auto item = ops.PendingConflict()) {
                if (conflict) conflict();
                ops.ResolveConflict(item->token, conflict ? ConflictChoice::Skip : ConflictChoice::Cancel, false);
            }
            if (GetTickCount64() >= deadline) {
                const auto st = ops.Status();
                wprintf(L"[DETAIL] timeout waiting for %llu, current task %llu, type %d, phase %d, error 0x%08lX\n",
                    id, st.task_id, static_cast<int>(st.type), static_cast<int>(st.phase), static_cast<unsigned long>(st.last_error_hr));
                throw std::runtime_error("task timeout");
            }
            Sleep(5);
        }
    }
};

OpRequest Request(OpType type, const disk::path& path, const disk::path& out) {
    OpRequest req;
    req.type = type;
    req.sources = {path.wstring()};
    if (type == OpType::Copy || type == OpType::Move) req.dest_dir = out.wstring();
    if (type == OpType::Rename) req.new_name = L"renamed.txt";
    return req;
}

void Retry(const disk::path& root, OpType type, bool list, bool missing = false) {
    disk::create_directories(root / "out");
    const auto file = root / "sample.txt";
    Write(file, "ORIGINAL");
    Hold held(file);
    Worker run;
    auto req = Request(type, file, root / "out");
    if (type == OpType::Copy) req.collision_policy = CollisionPolicy::Replace;
    const auto first = run.Wait(run.ops.Submit(req));
    held.Release();
    if (first.phase != OpPhase::Failed || first.lock_owners.empty()) throw std::runtime_error("no lock reported");
    const auto dest = type == OpType::Rename ? root / "renamed.txt" : root / "out" / file.filename();
    if (type == OpType::Copy) Write(dest, "NEW");
    else if (missing) disk::rename(file, root / "saved.txt");
    else Swap(file);
    uint64_t retry = 0;
    if (list) {
        const auto items = run.ops.RetryFailedItems(first.task_id);
        if (items.size() == 1) retry = items.front().task_id;
    } else if (run.ops.RetryLockedOperation(first.task_id, false)) {
        // This private manager has no other submitters.
        retry = first.task_id + 1;
    }
    bool asked = false;
    const auto result = run.Wait(retry, [&] { asked = true; });
    if (type == OpType::Copy) {
        Check(asked && Read(dest) == "NEW" && Read(file) == "ORIGINAL",
            list ? L"failed-item retry asks about a late target" : L"lock retry asks about a late target");
    } else if (missing) {
        Check(result.phase == OpPhase::Failed && Read(root / "saved.txt") == "ORIGINAL" && !disk::exists(dest),
            L"missing source without a destination cannot complete a move");
    } else {
        Check(result.phase == OpPhase::Failed && Read(file) == "REPLACED" &&
            Read(file.wstring() + L".old") == "ORIGINAL" && !disk::exists(dest),
            list ? L"failed delete retry keeps replacement" : type == OpType::Rename ? L"rename retry keeps replacement" :
            type == OpType::Move ? L"move retry keeps replacement" : L"delete retry keeps replacement");
    }
}

void TwoLocks(const disk::path& dir) {
    disk::create_directories(dir / "out");
    const auto a = dir / "a", b = dir / "b";
    Write(a, "FIRST");
    Write(b, "SECOND");
    Hold one(a), two(b);
    Worker run;
    const auto x = run.Wait(run.ops.Submit(Request(OpType::Move, a, dir / "out")));
    const auto y = run.Wait(run.ops.Submit(Request(OpType::Move, b, dir / "out")));
    one.Release();
    two.Release();
    const bool first = run.ops.RetryLockedOperation(x.task_id, false);
    const bool second = run.ops.RetryLockedOperation(y.task_id, false);
    Check(first && second && !run.ops.RetryLockedOperation(x.task_id, false) &&
        run.Wait(y.task_id + 1).phase == OpPhase::Completed && run.Wait(y.task_id + 2).phase == OpPhase::Completed &&
        Read(dir / "out/a") == "FIRST" && Read(dir / "out/b") == "SECOND", L"independent lock retries execute once each");
}

void Queued(const disk::path& dir, bool swap, bool cancel) {
    disk::create_directories(dir / "out");
    const auto file = dir / "item";
    Write(file, "ORIGINAL");
    Write(dir / "out/item", "CONFLICT");
    Worker run;
    const auto first = run.ops.Submit(Request(OpType::Copy, file, dir / "out"));
    const auto end = GetTickCount64() + 5000;
    while (!run.ops.PendingConflict() && GetTickCount64() < end) Sleep(5);
    if (!run.ops.PendingConflict()) throw std::runtime_error("expected queued conflict");
    const auto second = run.ops.Submit(Request(OpType::RealDelete, file, {}));
    if (swap) Swap(file);
    else if (!run.ops.PauseTask(second)) throw std::runtime_error("pause rejected");
    run.Wait(first, [] {});
    if (!swap) {
        Sleep(300);
        Check(!run.ops.FinalStatus(second) && Read(file) == "ORIGINAL", L"paused delete has not run after predecessor ends");
        if (cancel) run.ops.CancelTask(second);
        else run.ops.ResumeTask(second);
    }
    const auto final = run.Wait(second);
    if (swap) Check(final.phase == OpPhase::Failed && Read(file) == "REPLACED", L"queued delete rejects replacement");
    else if (cancel) Check(final.phase == OpPhase::Failed && Read(file) == "ORIGINAL", L"cancel paused delete");
    else Check(final.phase == OpPhase::Completed && !disk::exists(file), L"explicit resume permits delete");
}

void BeforeConfirmation(const disk::path& dir) {
    disk::create_directories(dir);
    const auto file = dir / "item";
    Write(file, "ORIGINAL");
    auto request = Request(OpType::RealDelete, file, {});
    request.source_versions = receipt::Capture(request.sources);
    Swap(file);
    Worker run;
    const auto result = run.Wait(run.ops.Submit(request));
    Check(result.phase == OpPhase::Failed && Read(file) == "REPLACED",
        L"delete honors the selection captured before the confirmation prompt");
}

void SilentRetry(const disk::path& dir) {
    disk::create_directories(dir);
    auto file = dir / "held.txt";
    Write(file, "ORIGINAL");
    if (!diagnostics::runtime::Initialize(dir.wstring(), "integrity")) throw std::runtime_error("runtime log");
    struct Shutdown {
        ~Shutdown() { diagnostics::runtime::Shutdown(); }
    } shutdown;
    Hold held(file);
    Worker run;
    auto id = run.ops.Submit(Request(OpType::RealDelete, file, {}));
    const auto log = dir / "Diagnostics/Runtime" / (L"integrity-" + std::to_wstring(GetCurrentProcessId()) + L".jsonl");
    bool first_blocked = false;
    const auto end = GetTickCount64() + 1500;
    while (!first_blocked && GetTickCount64() < end) {
        diagnostics::runtime::Flush(100);
        std::ifstream input(log);
        std::string line;
        while (std::getline(input, line)) {
            if (line.find("operation_delete_backend_end") != std::string::npos &&
                line.find("\"error\":32") != std::string::npos) first_blocked = true;
        }
        if (!first_blocked) Sleep(5);
    }
    const bool waiting = first_blocked && !run.ops.FinalStatus(id);
    held.Release();
    if (waiting) Swap(file);
    const auto final = run.Wait(id);
    Check(waiting && final.phase == OpPhase::Failed && Read(file) == "REPLACED" &&
        Read(file.wstring() + L".old") == "ORIGINAL", L"short automatic delete retry rejects a replacement before any dialog");
}

void MoveCleanup(const disk::path& source, const disk::path& dest, bool change) {
    disk::create_directories(source);
    disk::create_directories(dest);
    const auto file = source / "a.txt";
    Write(file, "ORIGINAL");
    Write(dest / "a.txt", "PREEXISTING");
    Hold held(file, FILE_SHARE_READ | FILE_SHARE_WRITE);
    Worker run;
    auto req = Request(OpType::Move, file, dest);
    req.collision_policy = CollisionPolicy::KeepBoth;
    const auto first = run.Wait(run.ops.Submit(req));
    disk::path copied;
    for (const auto& child : disk::directory_iterator(dest))
        if (Read(child.path()) == "ORIGINAL") copied = child.path();
    Check(first.phase == OpPhase::Failed && first.failures.size() == 1 &&
        first.failures.front().copied_move && !copied.empty() && disk::exists(file),
        L"move records exact output after copying succeeds but source disposition fails");
    held.Release();
    if (copied.empty()) return;
    if (change) Write(copied, "EDITED!!");
    const auto tasks = run.ops.RetryFailedItems(first.task_id);
    const auto final = run.Wait(tasks.empty() ? 0 : tasks.front().task_id);
    const auto count = std::distance(disk::directory_iterator(dest), disk::directory_iterator{});
    Check(count == 2 && Read(dest / "a.txt") == "PREEXISTING" &&
        (change ? final.phase == OpPhase::Failed && Read(file) == "ORIGINAL" && Read(copied) == "EDITED!!" :
                  final.phase == OpPhase::Completed && !disk::exists(file) && Read(copied) == "ORIGINAL"),
        change ? L"cleanup refuses changed copy and never makes a third file" :
                 L"cleanup reuses KeepBoth output without copying again");
}

void PooledMove(const disk::path& src, const disk::path& dst) {
    disk::create_directories(src);
    disk::create_directories(dst);
    for (int n = 0; n < 72; ++n) Write(src / std::to_wstring(n), n ? "CONTENT" : "");
    if (!SetFileAttributesW((src / "1").c_str(), FILE_ATTRIBUTE_READONLY))
        throw std::runtime_error("readonly fixture");
    Worker run;
    auto result = run.Wait(run.ops.Submit(Request(OpType::Move, src, dst)));
    const auto out = dst / src.filename();
    if (result.phase != OpPhase::Completed)
        wprintf(L"[DETAIL] pooled move phase=%d error=%ls failures=%zu\n",
            static_cast<int>(result.phase), result.last_error.c_str(), result.failures.size());
    bool intact = !disk::exists(src) && disk::is_regular_file(out / "0") && disk::file_size(out / "0") == 0 &&
        (GetFileAttributesW((out / "1").c_str()) & FILE_ATTRIBUTE_READONLY);
    for (int n = 1; n < 72; ++n) intact = intact && Read(out / std::to_wstring(n)) == "CONTENT";
    Check(result.phase == OpPhase::Completed && intact, L"cross-volume folder with empty and read-only files");
}

enum class Change { None, EditSource, EditTarget, SwapSource, SwapTarget, MissingTarget };
void Batch(const disk::path& src, const disk::path& dst, Change change) {
    disk::create_directories(src);
    disk::create_directories(dst);
    const auto a = src / "a", b = src / "b", c = src / "c", out = dst / "b";
    Write(a, "FIRST");
    Write(b, "ORIGINAL");
    Write(c, "LAST");
    Write(dst / "c", "CONFLICT");
    auto req = Request(OpType::Move, a, dst);
    req.sources.push_back(b.wstring());
    req.sources.push_back(c.wstring());
    Worker run;
    bool reached = false;
    const auto result = run.Wait(run.ops.Submit(req), [&] {
        reached = Read(b) == "ORIGINAL" && Read(out) == "ORIGINAL" && Read(dst / "a") == "FIRST";
        if (!reached) return;
        if (change == Change::EditSource) Write(b, "EDITED!!");
        if (change == Change::EditTarget) Write(out, "EDITED!!");
        if (change == Change::SwapSource) Swap(b);
        if (change == Change::SwapTarget) Swap(out);
        if (change == Change::MissingTarget) disk::remove(out);
    });
    const bool preserved = change == Change::None ? !disk::exists(b) && result.phase == OpPhase::Completed :
        result.phase == OpPhase::Failed && Read(b) == (change == Change::EditSource ? "EDITED!!" :
            change == Change::SwapSource ? "REPLACED" : "ORIGINAL");
    Check(reached && preserved && Read(c) == "LAST" && Read(dst / "c") == "CONFLICT" &&
        Read(out) == (change == Change::EditTarget ? "EDITED!!" : change == Change::SwapTarget ? "REPLACED" :
            change == Change::MissingTarget ? "" : "ORIGINAL"), src.filename().c_str());
}

int Run(const wchar_t* other_volume) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    l10n::Initialize(GetModuleHandleW(nullptr), L"en");
    try {
        const auto leaf = L"integrity-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
        const auto root = disk::path(SandboxRoot()) / leaf;
        if (!disk::create_directories(root)) throw std::runtime_error("test root already exists");
        SilentRetry(root / "silent");
        BeforeConfirmation(root / "confirm");
        Retry(root / "delete", OpType::RealDelete, false);
        Retry(root / "delete-list", OpType::RealDelete, true);
        Retry(root / "move", OpType::Move, false);
        Retry(root / "rename", OpType::Rename, false);
        Retry(root / "missing", OpType::Move, false, true);
        Retry(root / "copy", OpType::Copy, false);
        Retry(root / "copy-list", OpType::Copy, true);
        TwoLocks(root / "overlap");
        Queued(root / "paused", false, false);
        Queued(root / "cancel", false, true);
        Queued(root / "swap", true, false);
        if (other_volume) {
            const auto src = disk::absolute(other_volume) / leaf;
            if (src.root_name() == root.root_name() || !disk::create_directories(src))
                throw std::runtime_error("second volume required");
            MoveCleanup(src / "cleanup", root / "cleanup", false);
            MoveCleanup(src / "changed-copy", root / "changed-copy", true);
            PooledMove(src / "many", root / "pooled");
            for (const auto& [name, change] : std::initializer_list<std::pair<const char*, Change>>{
                {"unchanged", Change::None}, {"edit-source", Change::EditSource}, {"edit-target", Change::EditTarget},
                {"swap-source", Change::SwapSource}, {"swap-target", Change::SwapTarget}, {"lost-target", Change::MissingTarget}})
                Batch(src / name, root / name, change);
        } else wprintf(L"[SKIP] second volume not supplied\n");
    } catch (const std::exception& error) {
        wprintf(L"[FAIL] integrity fixture %hs\n", error.what());
        ++g_fail;
    }
    CoUninitialize();
    wprintf(L"integrity checks: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
} // namespace integrity
