#include "../ops/recycle_empty.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    namespace recycle = pulse::recycle_empty;
    int failures = 0;
    auto check = [&](bool passed, const char* message) {
        std::cout << (passed ? "[PASS] " : "[FAIL] ") << message << '\n';
        if (!passed) ++failures;
    };
    if (argc == 2 && std::string_view(argv[1]) == "--result-only") {
        const auto state = [&](HRESULT query, LONGLONG items, DWORD physical, bool cancelled = false) {
            recycle::Result native{};
            native.cancelled = cancelled;
            return recycle::FinalizeResult(native, E_FAIL, {}, query, items, physical);
        };
        check(state(S_OK, 0, ERROR_SUCCESS) == S_OK,
            "failed Shell result reconciles only after both checks confirm empty");
        check(state(E_ACCESSDENIED, 0, ERROR_SUCCESS) == E_FAIL,
            "failed aggregate query is not evidence of an empty bin");
        check(state(S_FALSE, 0, ERROR_SUCCESS) == E_FAIL,
            "incomplete aggregate query is not evidence of an empty bin");
        check(state(S_OK, 1, ERROR_SUCCESS) == E_FAIL,
            "remaining Shell items preserve the original failure");
        check(state(S_OK, 0, ERROR_DIR_NOT_EMPTY) == E_FAIL,
            "remaining physical entries preserve the original failure");
        check(state(S_OK, 0, ERROR_ACCESS_DENIED) == E_FAIL,
            "unknown physical state preserves the original failure");
        check(state(S_OK, 0, ERROR_SUCCESS, true) == HRESULT_FROM_WIN32(ERROR_CANCELLED),
            "cancellation takes precedence even after both checks confirm empty");
        check(recycle::FinalizeResult({}, HRESULT_FROM_WIN32(ERROR_CANCELLED), {},
            S_OK, 0, ERROR_SUCCESS) == HRESULT_FROM_WIN32(ERROR_CANCELLED),
            "explicit Shell cancellation cannot be reconciled to success");
        check(recycle::FinalizeResult({}, E_ABORT, {}, S_OK, 0, ERROR_SUCCESS) ==
              HRESULT_FROM_WIN32(ERROR_CANCELLED), "Shell E_ABORT enters the explicit cancellation UI path");
        const auto simulate = [&](std::initializer_list<std::pair<HRESULT, LONGLONG>> responses,
                                  DWORD first_disk, DWORD next_disk = ERROR_SUCCESS, DWORD cancel_at = 999) {
            auto response = responses.begin();
            DWORD waited = 0;
            unsigned disk_reads = 0;
            return recycle::VerifyAfterShellFailure([&](LONGLONG& count) {
                if (response == responses.end()) return E_UNEXPECTED;
                count = response->second;
                return (response++)->first;
            }, [&] { return ++disk_reads == 1 ? first_disk : next_disk; },
                [&] { return waited >= cancel_at; }, [&](DWORD delay) { waited += delay; });
        };
        const auto verdict = [&](const recycle::EmptyVerification& v) {
            return recycle::FinalizeResult({}, E_FAIL, {}, v.query, v.items, v.physical);
        };
        auto stale = simulate({{S_OK, 2}, {S_OK, 1}, {S_OK, 0}}, ERROR_SUCCESS);
        check(stale.attempts == 3 && verdict(stale) == S_OK, "stale positive Shell count settles to confirmed complete");
        auto remaining = simulate({{S_OK, 1}, {S_OK, 1}, {S_OK, 1}, {S_OK, 1}}, ERROR_SUCCESS);
        check(remaining.attempts == 4 && verdict(remaining) == E_FAIL, "persistent Shell contents keep original failure with bounded polling");
        auto raced = simulate({{S_OK, 1}, {S_OK, 0}}, ERROR_SUCCESS, ERROR_DIR_NOT_EMPTY);
        check(raced.attempts == 2 && verdict(raced) == E_FAIL, "new physical entry during retry prevents false success");
        auto immediate_race = simulate({{S_OK, 0}}, ERROR_SUCCESS, ERROR_DIR_NOT_EMPTY);
        check(immediate_race.attempts == 1 && verdict(immediate_race) == E_FAIL,
            "even an immediate zero count is followed by physical confirmation");
        auto blocked = simulate({{S_OK, 0}}, ERROR_ACCESS_DENIED);
        check(blocked.attempts == 0 && verdict(blocked) == E_FAIL, "unreadable physical roots never reconcile");
        auto unknown = simulate({{S_OK, 1}, {E_ACCESSDENIED, 0}, {S_OK, 0}}, ERROR_SUCCESS);
        check(unknown.attempts == 2 && verdict(unknown) == E_FAIL, "unavailable follow-up query cannot accidentally clear failure");
        auto cancel = simulate({{S_OK, 1}, {S_OK, 0}}, ERROR_SUCCESS, ERROR_SUCCESS, 50);
        check(cancel.attempts == 1 && verdict(cancel) == E_FAIL, "cancellation during wait stops before the next query");
        return failures ? 1 : 0;
    }
    const auto root = fs::absolute(fs::path("bench_data") /
        ("empty-completion-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64())));
    fs::create_directories(root);
    {
        const auto bin = root / "empty";
        fs::create_directory(bin);
        const std::vector<std::wstring> folders{bin.wstring()};
        check(recycle::detail::BinEnumerationError(bin.wstring(), ERROR_ACCESS_DENIED) == ERROR_ACCESS_DENIED &&
              recycle::detail::BinEnumerationError(bin.wstring(), ERROR_NOT_READY) == ERROR_NOT_READY,
              "initial access denial and disconnected drive are not empty");
        const auto invalid = root / "ordinary-file";
        std::ofstream(invalid) << "preserve";
        auto failed = recycle::EmptyFolders({invalid.wstring()}, {}, {}, 1);
        check(failed.failed_entries == 1 && FAILED(recycle::FinalizeResult(failed, S_OK, {invalid.wstring()})),
              "initial invalid root cannot succeed with zero Shell items");
        const auto empty = recycle::EmptyFolders(folders, {}, {}, 1);
        check(recycle::FinalizeResult(empty, S_OK, folders) == S_OK, "an accessible empty bin succeeds");
        std::ofstream(bin / "$Inew") << "new";
        check(FAILED(recycle::FinalizeResult(empty, S_OK, folders)) && fs::exists(bin / "$Inew"),
              "new index after clean pass is reported and preserved");
        for (int i = 0; i < 10; ++i) std::ofstream(bin / ("$I" + std::to_string(i))) << "index";
        int probes = 0;
        auto stopped = recycle::EmptyFolders(folders, [&] { return ++probes == 5; }, {}, 1);
        check(stopped.cancelled && fs::exists(bin / "$Inew"), "cancel during initial listing leaves entries");
        bool tail = false;
        int reports = 0;
        stopped = recycle::EmptyFolders(folders, [&] { return tail; }, [&](const auto&) {
            if (++reports == 2) tail = true;
        }, 1);
        check(stopped.cancelled && fs::exists(bin / "$Inew"), "cancel before tail cleanup preserves indexes");
    }
    for (bool orphan : {false, true}) {
        const auto bin = root / (orphan ? "orphan" : "payload");
        fs::create_directory(bin);
        { std::ofstream file(bin / "$Ifixture"); file << "isolated index"; }
        { std::ofstream file(bin / "desktop.ini"); file << "must remain"; }
        if (!orphan) { std::ofstream file(bin / "$Rfixture"); file << "isolated payload"; }
        const auto locked = bin / (orphan ? "$Ifixture" : "$Rfixture");
        HANDLE handle = CreateFileW(locked.c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, 0, nullptr);
        check(handle != INVALID_HANDLE_VALUE, "lock only an isolated recycle-shaped fixture");
        const std::vector<std::wstring> folders{bin.wstring()};
        const auto native = recycle::EmptyFolders(folders, {}, {}, 1);
        check(native.failed_entries > 0 && native.first_error != ERROR_SUCCESS && fs::exists(locked),
            "native pass records a real failure and leaves the locked file intact");
        check(FAILED(recycle::FinalizeResult(native, S_OK, folders)),
            "zero Shell count or successful fallback cannot override remaining I/R entries");
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        const auto fallback = recycle::EmptyFolders(folders, {}, {}, 1);
        check(!fallback.failed_entries && !fs::exists(bin / "$Ifixture") && !fs::exists(bin / "$Rfixture"),
            "isolated fallback or external cleanup actually removes the failed entries");
        const bool old_failure = FAILED(S_OK) || native.failed_entries != 0;
        check(old_failure && SUCCEEDED(recycle::FinalizeResult(native, S_OK, folders)),
            "same historical native result fails old predicate but succeeds after verified empty reconciliation");
        check(fs::exists(bin / "desktop.ini"), "verification ignores and preserves unrelated bin metadata");
        check(FAILED(recycle::FinalizeResult(native, E_ACCESSDENIED, folders)),
            "unknown Shell query or failed fallback is not disguised by zero items");
        auto cancelled = native; cancelled.cancelled = true;
        check(recycle::FinalizeResult(cancelled, S_OK, folders) == HRESULT_FROM_WIN32(ERROR_CANCELLED),
            "cancellation stays cancelled even after the directory becomes empty");
        check(FAILED(recycle::FinalizeResult(native, S_OK, {})),
            "missing original directory evidence cannot clear a prior failure");
        const auto invalid = root / "not-a-directory";
        { std::ofstream file(invalid); file << "not enumerable"; }
        check(FAILED(recycle::FinalizeResult(native, S_OK, {invalid.wstring()})),
            "failed directory verification preserves failure");
    }
    fs::remove_all(root);
    return failures ? 1 : 0;
}
