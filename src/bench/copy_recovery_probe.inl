// Included only by the fault-test executable. The real API still writes the
// partial file; only its final error is substituted, inside a unique fixture.
namespace copy_recovery_probe {
using CopyApi = HRESULT (WINAPI*)(PCWSTR, PCWSTR, COPYFILE2_EXTENDED_PARAMETERS*);
using pulse::ops::OpStatus;
struct Injection {
    std::wstring destination_prefix;
    DWORD error = ERROR_SUCCESS;
    bool early_nonfatal = false;
    bool fail_before_io = false;
    std::wstring fault_leaf = L"2.bin";
    std::atomic<unsigned> calls{0};
    std::atomic<uint64_t> interrupted_bytes{0};
} fixture;
struct Proxy {
    PCOPYFILE2_PROGRESS_ROUTINE callback;
    void* context;
};
COPYFILE2_MESSAGE_ACTION CALLBACK Interrupt(const COPYFILE2_MESSAGE* message, PVOID context) {
    auto& proxy = *static_cast<Proxy*>(context);
    const auto action = proxy.callback ? proxy.callback(message, proxy.context) : COPYFILE2_PROGRESS_CONTINUE;
    if (action != COPYFILE2_PROGRESS_CONTINUE) return action;
    if (message->Type == COPYFILE2_CALLBACK_CHUNK_FINISHED) {
        const auto& chunk = message->Info.ChunkFinished;
        if (const auto bytes = chunk.uliTotalBytesTransferred.QuadPart;
            bytes > 0 && bytes < chunk.uliTotalFileSize.QuadPart) {
            fixture.interrupted_bytes = bytes;
            return COPYFILE2_PROGRESS_CANCEL;
        }
    }
    return COPYFILE2_PROGRESS_CONTINUE;
}
HRESULT WINAPI Copy(PCWSTR from, PCWSTR to, COPYFILE2_EXTENDED_PARAMETERS* parameters) {
    static const auto real = reinterpret_cast<CopyApi>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "CopyFile2"));
    if (!real) return E_NOTIMPL;
    if (!fixture.error || !parameters || !std::wstring_view(to).starts_with(fixture.destination_prefix))
        return real(from, to, parameters);
    ++fixture.calls;
    const auto name = fs::path(from).filename().wstring();
    if (fixture.early_nonfatal && name == L"0.bin") return HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
    if (name != fixture.fault_leaf) return real(from, to, parameters);
    if (fixture.fail_before_io || fixture.error == ERROR_ACCESS_DENIED) return HRESULT_FROM_WIN32(fixture.error);
    auto actual = *parameters;
    Proxy proxy{actual.pProgressRoutine, actual.pvCallbackContext};
    actual.pProgressRoutine = Interrupt;
    actual.pvCallbackContext = &proxy;
    const HRESULT hr = real(from, to, &actual);
    if (SUCCEEDED(hr) || fixture.interrupted_bytes.load() == 0) return E_UNEXPECTED;
    return HRESULT_FROM_WIN32(fixture.error);
}

static OpStatus Wait(pulse::ops::OpsManager& manager, uint64_t id, bool& succeeded,
                     const std::vector<std::wstring>* expected_sources = nullptr,
                     std::function<void(const pulse::ops::ConflictItemInfo&)> on_conflict = {}) {
    const auto deadline = Clock::now() + std::chrono::seconds(12);
    while (id && Clock::now() < deadline) {
        if (on_conflict)
            if (const auto pending = manager.PendingConflict()) on_conflict(*pending);
        for (const auto& result : manager.DrainFinishedTasks())
            if (result.task_id == id) {
                if (expected_sources && result.sources != *expected_sources)
                    throw std::runtime_error("retry touched sources outside the failed item");
                succeeded = result.success;
                if (result.final_status) return *result.final_status;
                return manager.FinalStatus(id).value_or(manager.Status());
            }
        Sleep(1);
    }
    throw std::runtime_error("fault transfer did not publish its own result");
}

int Run() {
    using namespace pulse::ops;
    GUID guid{};
    wchar_t text[40]{};
    if (FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, text, 40)) return 2;
    const auto base = fs::absolute(L"bench_data").lexically_normal();
    const auto root = base / (std::wstring(L"copy_recovery_") + text);
    if (!fs::create_directories(root / L"source")) return 2;
    constexpr uint64_t kib = 1024, small_bytes = 4 * kib, large = 16 * 1024 * kib;
    const std::array<uint64_t, 4> sizes{small_bytes, small_bytes, large, small_bytes};
    const auto write = [](const fs::path& path, uint64_t bytes, uint32_t seed) {
        std::vector<char> payload(64 * 1024);
        std::ofstream out(path, std::ios::binary);
        while (bytes) {
            const auto count = static_cast<size_t>((std::min<uint64_t>)(bytes, payload.size()));
            for (size_t i = 0; i < count; ++i) {
                seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
                payload[i] = static_cast<char>(seed);
            }
            out.write(payload.data(), static_cast<std::streamsize>(count));
            bytes -= count;
        }
        out.close();
        if (!out) throw std::runtime_error("fault fixture write");
    };
    unsigned failures = 0;
    try {
        std::vector<std::wstring> sources;
        std::array<Digest, 4> original{};
        for (size_t i = 0; i < sizes.size(); ++i) {
            const auto path = root / L"source" / (std::to_wstring(i) + L".bin");
            write(path, sizes[i], static_cast<uint32_t>(81 + i));
            sources.push_back(path.wstring());
            original[i] = Hash(path);
        }
        for (const auto& [code, mixed] : {std::pair<DWORD, bool>{ERROR_DISK_FULL, false},
                  {ERROR_NETNAME_DELETED, false}, {ERROR_DEVICE_NOT_CONNECTED, false},
                  {ERROR_NETNAME_DELETED, true}, {ERROR_ACCESS_DENIED, false}}) {
            const auto target = root / (std::to_wstring(code) + (mixed ? L"-mixed" : L""));
            if (!fs::create_directory(target)) throw std::runtime_error("fault target");
            const bool fatal = code != ERROR_ACCESS_DENIED;
            const auto old = target / L"2.bin";
            Digest old_digest{};
            if (fatal) {
                // The copy is staged beside an existing target; on failure
                // the old file must survive and no stage may be published.
                write(old, small_bytes, 4242);
                old_digest = Hash(old);
            }
            fixture.destination_prefix = target.wstring() + L"\\";
            fixture.calls = 0;
            fixture.interrupted_bytes = 0;
            fixture.early_nonfatal = mixed;
            fixture.error = code;
            OpsManager manager;
            manager.SetJournalPath(L"");
            manager.Start([] {}, false);
            OpRequest req;
            req.type = OpType::Copy;
            req.sources = sources;
            req.dest_dir = target.wstring();
            req.collision_policy = CollisionPolicy::Replace;
            const auto started = Clock::now();
            const auto id = manager.Submit(std::move(req));
            bool succeeded = false;
            const auto terminal = Wait(manager, id, succeeded);
            const double elapsed = Ms(started);
            bool ok = !succeeded && !terminal.active && terminal.phase == OpPhase::Failed;
            for (size_t i = 0; i < sources.size(); ++i) ok = ok && Hash(sources[i]) == original[i];
            if (fatal) {
                ok = ok && terminal.last_error_hr == HRESULT_FROM_WIN32(code) &&
                     terminal.completed_items == (mixed ? 1 : 2) &&
                     terminal.transferred_bytes == (mixed ? small_bytes : 2 * small_bytes) &&
                     terminal.total_bytes == 3 * small_bytes + large &&
                     terminal.total_items == sizes.size() &&
                     terminal.percent >= 0 && terminal.percent < 1.0f &&
                     fixture.calls == 3 && fixture.interrupted_bytes > 0 &&
                     !fs::exists(target / L"3.bin") &&
                     (!mixed ? Hash(target / L"0.bin") == original[0] : !fs::exists(target / L"0.bin")) &&
                     Hash(target / L"1.bin") == original[1] && Hash(old) == old_digest &&
                     std::distance(fs::directory_iterator(target), fs::directory_iterator{}) == (mixed ? 2 : 3);
            } else {
                ok = ok && terminal.failed_items == 1 && terminal.failures.size() == 1 &&
                    terminal.failures[0].source == sources[2] && !fs::exists(old) && fixture.calls == 4;
                fixture.error = ERROR_SUCCESS;
                const auto retries = manager.RetryFailedItems(id);
                bool retry_succeeded = false;
                const std::vector<std::wstring> expected_retry{sources[2]};
                if (retries.size() == 1) Wait(manager, retries[0].task_id, retry_succeeded, &expected_retry);
                ok = ok && retry_succeeded;
                for (size_t i = 0; i < sources.size(); ++i)
                    ok = ok && Hash(target / fs::path(sources[i]).filename()) == original[i];
            }
            manager.Stop();
            fixture.error = ERROR_SUCCESS;
            printf("[%s] code=%lu mixed=%d elapsed_ms=%.3f hr=0x%08lx completed=%llu bytes=%llu partial_io=%llu calls=%u\n",
                ok ? "PASS" : "FAIL", code, mixed, elapsed, static_cast<unsigned long>(terminal.last_error_hr),
                static_cast<unsigned long long>(terminal.completed_items),
                static_cast<unsigned long long>(terminal.transferred_bytes),
                static_cast<unsigned long long>(fixture.interrupted_bytes.load()), fixture.calls.load());
            if (!ok) ++failures;
        }

        for (unsigned scenario = 0; scenario < 5; ++scenario) {
            const auto target = root / (L"retry-" + std::to_wstring(scenario));
            if (!fs::create_directory(target)) throw std::runtime_error("retry target");
            fixture.destination_prefix = target.wstring() + L"\\";
            fixture.error = ERROR_DISK_FULL;
            fixture.early_nonfatal = scenario == 0;
            fixture.fault_leaf = L"2.bin";
            fixture.interrupted_bytes = 0;
            const auto journal = root / L"resume-journal.json";
            OpsManager manager;
            manager.SetJournalPath(journal.wstring());
            manager.Start([] {}, false);
            OpRequest request;
            request.type = OpType::Copy;
            request.dest_dir = target.wstring();
            request.sources = sources;
            request.collision_policy = scenario == 3 ? CollisionPolicy::System : CollisionPolicy::Replace;
            const auto foreign = target / L"0.bin";
            if (scenario == 3) write(foreign, small_bytes, 100);
            bool succeeded = false;
            const auto id = manager.Submit(request);
            auto user_skip = [&](const ConflictItemInfo& pending) {
                manager.ResolveConflict(pending.token, ConflictChoice::Skip, false);
            };
            const auto stopped = Wait(manager, id, succeeded, nullptr, user_skip);
            bool ok = !succeeded && stopped.last_error_hr == HRESULT_FROM_WIN32(ERROR_DISK_FULL) &&
                manager.CanRetryCopyRemainder(id);
            fixture.error = ERROR_SUCCESS;
            // Modify a confirmed target after the fault: retry must not open,
            // recopy, or report a conflict for that already completed path.
            write(target / L"1.bin", small_bytes, 551);
            const auto completed_digest = Hash(target / L"1.bin");
            const auto old_dir = root / L"original-directory";
            if (scenario == 1) {
                fs::rename(target, old_dir);
                fs::create_directory(target);
                write(target / L"marker.txt", small_bytes, 51);
            } else if (scenario == 2) {
                write(sources[3], small_bytes + 1, 123);
            } else if (scenario == 0 || scenario == 4) {
                write(target / L"3.bin", small_bytes, 204);
            }
            auto expected = std::vector<std::wstring>{sources[2], sources[3]};
            if (scenario == 0) expected.insert(expected.begin(), sources[0]);
            const auto retry_id = manager.RetryCopyRemainder(id);
            const bool one_shot = retry_id && manager.RetryCopyRemainder(id) == 0;
            unsigned conflicts = 0;
            auto on_conflict = [&](const ConflictItemInfo& pending) {
                ++conflicts;
                // A bound retry must never be persisted as an unbound path-only job.
                std::ifstream input(journal, std::ios::binary);
                const std::string contents{std::istreambuf_iterator<char>(input), {}};
                ok = ok && pending.source == sources[3] && input.is_open() &&
                    contents.find("3.bin") == std::string::npos && contents.find("\"entries\":[]") != std::string::npos;
                const auto redirected = root / L"should-not-rename-during-retry";
                std::error_code ec;
                fs::rename(target, redirected, ec);
                if (!ec) {
                    fs::rename(redirected, target);
                    ok = false;
                }
                manager.ResolveConflict(pending.token, ConflictChoice::Skip, false);
            };
            const auto retried = Wait(manager, retry_id, succeeded, &expected, on_conflict);
            ok = ok && one_shot;
            if (scenario == 1) {
                ok = ok && !succeeded && retried.last_error_hr == HRESULT_FROM_WIN32(ERROR_FILE_INVALID) &&
                    manager.CanRetryCopyRemainder(retry_id) && !fs::exists(target / L"2.bin") &&
                    std::distance(fs::directory_iterator(target), fs::directory_iterator{}) == 1 &&
                    Hash(old_dir / L"1.bin") == completed_digest;
                if (ok) {
                    fs::rename(target, root / L"quarantined-alternate-directory");
                    fs::rename(old_dir, target);
                    bool recovered = false;
                    Wait(manager, manager.RetryCopyRemainder(retry_id), recovered, &expected);
                    ok = recovered && Hash(target / L"1.bin") == completed_digest &&
                        Hash(target / L"2.bin") == original[2] && Hash(target / L"3.bin") == original[3];
                }
            } else if (scenario == 2) {
                ok = ok && !succeeded && retried.last_error_hr == HRESULT_FROM_WIN32(ERROR_FILE_INVALID) &&
                    !fs::exists(target / L"2.bin") && !manager.CanRetryCopyRemainder(retry_id);
                write(sources[3], sizes[3], 84);
            } else {
                ok = ok && succeeded && Hash(target / L"2.bin") == original[2] &&
                    Hash(target / L"1.bin") == completed_digest;
                if (scenario == 0 || scenario == 4) {
                    ok = ok && conflicts == 1 && Hash(target / L"3.bin") != original[3];
                    if (scenario == 0) ok = ok && Hash(foreign) == original[0];
                } else {
                    ok = ok && conflicts == 0 && Hash(foreign) != original[0] &&
                        Hash(target / L"3.bin") == original[3];
                }
            }
            manager.Stop();
            printf("[%s] retry scenario=%u conflicts=%u one_shot=%d\n",
                ok ? "PASS" : "FAIL", scenario, conflicts, one_shot);
            if (!ok) ++failures;
        }

        // Pool results can arrive out of order: compare the retained set,
        // rather than assuming that a completed prefix implies success.
        const auto pooled_source = root / L"pooled-source";
        const auto pooled_target = root / L"pooled-target";
        if (!fs::create_directory(pooled_source) || !fs::create_directory(pooled_target))
            throw std::runtime_error("pool fault fixture directories");
        OpRequest request;
        request.type = OpType::Copy;
        request.dest_dir = pooled_target.wstring();
        std::vector<Digest> pooled_expected;
        for (unsigned i = 0; i < 128; ++i) {
            const auto path = pooled_source / (std::to_wstring(i) + L".bin");
            write(path, small_bytes, 414 + i);
            request.sources.push_back(path.wstring());
            pooled_expected.push_back(Hash(path));
        }
        fixture.destination_prefix = pooled_target.wstring() + L"\\";
        fixture.error = ERROR_DEVICE_NOT_CONNECTED;
        fixture.early_nonfatal = false;
        fixture.fail_before_io = true;
        fixture.fault_leaf = L"52.bin";
        fixture.calls = 0;
        OpsManager manager;
        manager.SetJournalPath(L"");
        manager.Start([] {}, false);
        bool succeeded = false;
        const auto terminal = Wait(manager, manager.Submit(request), succeeded);
        fixture.error = ERROR_SUCCESS;
        size_t retained = 0;
        bool contents_ok = true;
        for (size_t i = 0; i < request.sources.size(); ++i) {
            const fs::path source = request.sources[i];
            const auto target = pooled_target / source.filename();
            contents_ok = (Hash(source) == pooled_expected[i]) && contents_ok;
            if (fs::is_regular_file(target)) {
                ++retained;
                contents_ok = (Hash(target) == pooled_expected[i]) && contents_ok;
            }
        }
        contents_ok = contents_ok && std::distance(fs::directory_iterator(pooled_target), fs::directory_iterator{}) ==
            static_cast<std::ptrdiff_t>(retained);
        const bool ok = contents_ok && !succeeded && retained > 0 && retained < request.sources.size() &&
            terminal.last_error_hr == HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED) &&
            terminal.transferred_bytes == retained * small_bytes &&
            terminal.completed_items == retained && !fs::exists(pooled_target / fixture.fault_leaf);
        printf("[%s] pool stop: retained=%zu reported=%llu attempted=%u\n",
            ok ? "PASS" : "FAIL", retained, static_cast<unsigned long long>(terminal.completed_items),
            fixture.calls.load());
        if (!ok) ++failures;
        std::vector<std::wstring> remaining;
        for (const auto& source : request.sources)
            if (!fs::exists(pooled_target / fs::path(source).filename())) remaining.push_back(source);
        bool pool_retried = false;
        Wait(manager, manager.RetryCopyRemainder(terminal.task_id), pool_retried, &remaining);
        for (size_t i = 0; i < request.sources.size(); ++i)
            pool_retried = pool_retried && Hash(pooled_target / fs::path(request.sources[i]).filename()) == pooled_expected[i];
        manager.Stop();
        printf("[%s] pooled remainder excludes all %zu out-of-order committed files\n",
            pool_retried ? "PASS" : "FAIL", retained);
        if (!pool_retried) ++failures;

        for (unsigned scenario = 0; scenario != 4; ++scenario) {
            const auto container = root / (L"tree-source-" + std::to_wstring(scenario));
            const auto target = root / (L"tree-target-" + std::to_wstring(scenario));
            const auto tree = container / L"tree";
            const auto copied = target / tree.filename();
            fs::create_directories(tree / L"a-data");
            fs::create_directories(tree / L"z-empty" / L"deep");
            fs::create_directories(target);
            write(tree / L"a-data" / L"0.bin", small_bytes, 9111);
            write(tree / L"a-data" / L"2.bin", large, 9222);
            write(tree / L"a-data" / L"3.bin", large, 9333);
            write(tree / L"b.bin", small_bytes, 9444);
            const auto file2 = Hash(tree / L"a-data" / L"2.bin");
            const auto file3 = Hash(tree / L"a-data" / L"3.bin");
            const auto fileb = Hash(tree / L"b.bin");
            const auto stamp = fs::file_time_type::clock::now() - std::chrono::hours(24 * 30);
            fs::last_write_time(tree / L"a-data", stamp);
            fs::last_write_time(tree / L"z-empty" / L"deep", stamp);
            if (scenario == 3) {
                fs::create_directories(copied / L"a-data");
                write(copied / L"a-data" / L"foreign.bin", small_bytes, 9500);
            }
            fixture.destination_prefix = target.wstring() + L"\\";
            fixture.error = ERROR_DISK_FULL;
            fixture.early_nonfatal = false;
            fixture.fail_before_io = false;
            fixture.fault_leaf = L"2.bin";
            fixture.interrupted_bytes = 0;
            OpsManager tree_manager;
            tree_manager.SetJournalPath(L"");
            tree_manager.Start([] {}, false);
            OpRequest tree_request;
            tree_request.type = OpType::Copy;
            tree_request.sources = {tree.wstring()};
            tree_request.dest_dir = target.wstring();
            bool tree_succeeded = false;
            const auto first = Wait(tree_manager, tree_manager.Submit(tree_request), tree_succeeded);
            bool tree_ok = !tree_succeeded && first.last_error_hr == HRESULT_FROM_WIN32(ERROR_DISK_FULL) &&
                fs::exists(copied / L"a-data" / L"0.bin") && !fs::exists(copied / L"a-data" / L"2.bin") &&
                tree_manager.CanRetryCopyRemainder(first.task_id);
            fixture.error = ERROR_SUCCESS;
            if (!tree_ok) {
                printf("[FAIL] tree remainder unavailable scenario=%u phase=%d hr=%08lx items=%llu calls=%u\n",
                    scenario, static_cast<int>(first.phase), static_cast<unsigned long>(first.last_error_hr),
                    static_cast<unsigned long long>(first.completed_items), fixture.calls.load());
                tree_manager.Stop();
                ++failures;
                continue;
            }
            // A completed source is no longer there and a new source appears.
            // Neither belongs to the immutable retry plan.
            fs::remove(tree / L"a-data" / L"0.bin");
            write(tree / L"a-data" / L"new-after-stop.bin", small_bytes, 9610);
            write(copied / L"a-data" / L"0.bin", small_bytes, 9660);
            const auto retained_before = Hash(copied / L"a-data" / L"0.bin");
            const std::vector<std::wstring> expected{
                tree.wstring(), (tree / L"a-data").wstring(), (tree / L"a-data" / L"2.bin").wstring(),
                (tree / L"a-data" / L"3.bin").wstring(), (tree / L"b.bin").wstring(), (tree / L"z-empty").wstring(),
                (tree / L"z-empty" / L"deep").wstring()
            };
            auto id = first.task_id;
            if (scenario == 1 || scenario == 2) {
                const auto wrong = root / (L"tree-wrong-" + std::to_wstring(scenario));
                if (scenario == 1) {
                    fs::rename(copied / L"a-data", wrong);
                    fs::create_directory(copied / L"a-data");
                    write(copied / L"a-data" / L"sentinel.txt", small_bytes, 9876);
                } else {
                    fs::create_directory(copied / L"z-empty");
                    write(copied / L"z-empty" / L"sentinel.txt", small_bytes, 9892);
                }
                const auto rejected = Wait(tree_manager, tree_manager.RetryCopyRemainder(id), tree_succeeded, &expected);
                tree_ok = tree_ok && !tree_succeeded && rejected.last_error_hr == HRESULT_FROM_WIN32(ERROR_FILE_INVALID) &&
                    !fs::exists(copied / L"b.bin") && !fs::exists(copied / L"a-data" / L"2.bin") &&
                    tree_manager.CanRetryCopyRemainder(rejected.task_id);
                id = rejected.task_id;
                if (scenario == 1) {
                    fs::rename(copied / L"a-data", root / L"detached-untrusted-a-data");
                    fs::rename(wrong, copied / L"a-data");
                } else {
                    fs::rename(copied / L"z-empty", root / L"detached-untrusted-z-empty");
                }
            }
            auto next_expected = expected;
            if (scenario == 0) {
                fixture.error = ERROR_DISK_FULL;
                fixture.fault_leaf = L"3.bin";
                fixture.interrupted_bytes = 0;
                const auto second = Wait(tree_manager, tree_manager.RetryCopyRemainder(id), tree_succeeded, &expected);
                tree_ok = tree_ok && !tree_succeeded && second.last_error_hr == HRESULT_FROM_WIN32(ERROR_DISK_FULL) &&
                    fs::exists(copied / L"a-data" / L"2.bin") && !fs::exists(copied / L"a-data" / L"3.bin") &&
                    tree_manager.CanRetryCopyRemainder(second.task_id);
                id = second.task_id;
                next_expected.erase(next_expected.begin() + 2);
                fixture.error = ERROR_SUCCESS;
            }
            const auto original_file3 = copied / L"a-data" / L"3.bin";
            auto copied_file3 = original_file3;
            Digest collision_contents{};
            unsigned tree_conflicts = 0;
            if (scenario == 3) {
                write(original_file3, small_bytes, 9114);
                collision_contents = Hash(original_file3);
            }
            const auto retry = tree_manager.RetryCopyRemainder(id);
            const auto end = Wait(tree_manager, retry, tree_succeeded, &next_expected, [&](const ConflictItemInfo& conflict) {
                ++tree_conflicts;
                tree_ok = tree_ok && scenario == 3 && conflict.destination == original_file3.wstring() &&
                    !conflict.keep_both_name.empty();
                copied_file3 = original_file3.parent_path() / conflict.keep_both_name;
                tree_manager.ResolveConflict(conflict.token, ConflictChoice::KeepBoth, false);
            });
            tree_ok = tree_ok && tree_succeeded && end.phase == OpPhase::Completed &&
                tree_conflicts == (scenario == 3 ? 1u : 0u) &&
                (scenario != 3 || (copied_file3 != original_file3 && Hash(original_file3) == collision_contents)) &&
                Hash(copied / L"a-data" / L"0.bin") == retained_before &&
                Hash(copied / L"a-data" / L"2.bin") == file2 && Hash(copied_file3) == file3 &&
                Hash(copied / L"b.bin") == fileb && !fs::exists(copied / L"a-data" / L"new-after-stop.bin") &&
                fs::is_empty(copied / L"z-empty" / L"deep") &&
                fs::last_write_time(copied / L"a-data") == stamp &&
                fs::last_write_time(copied / L"z-empty" / L"deep") == stamp &&
                (scenario != 3 || fs::exists(copied / L"a-data" / L"foreign.bin"));
            tree_manager.Stop();
            printf("[%s] tree retry scenario=%u finished=%d hr=%08lx pending_items=%zu\n",
                tree_ok ? "PASS" : "FAIL", scenario, tree_succeeded, static_cast<unsigned long>(end.last_error_hr), next_expected.size());
            if (!tree_ok) ++failures;
        }
    } catch (const std::exception& e) {
        fprintf(stderr, "[FAIL] %s\n", e.what());
        ++failures;
    }
    fixture.error = ERROR_SUCCESS;
    wprintf(L"[INFO] retained isolated recovery fixture: %ls\n", root.c_str());
    return failures ? 1 : 0;
}
}
extern "C" { copy_recovery_probe::CopyApi __imp_CopyFile2 = copy_recovery_probe::Copy; }
