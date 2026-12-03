#ifdef PULSE_WITH_SELFTEST
#include "folder_sizes.h"
#include "../index/index_feed.h"
#include <filesystem>
#include <fstream>
#include <thread>
#include <cstdio>

namespace pulse::app {
namespace {
class FolderSizePipeFixture {
public:
    std::atomic<uint64_t> bytes{800};
    std::atomic<bool> available{true}, stall{false}, disconnect{false}, listening{false};
    std::atomic<unsigned> requests{0}, responses{0};
    explicit FolderSizePipeFixture(const wchar_t* pipe_name = nullptr) {
        wchar_t old[256]{};
        const auto count = GetEnvironmentVariableW(L"PULSE_INDEX_FEED_PIPE", old, 256);
        if (count && count < 256) previous_ = old;
        name_ = pipe_name ? pipe_name : L"\\\\.\\pipe\\PulseFolderSizeTest-" + std::to_wstring(GetCurrentProcessId());
        SetEnvironmentVariableW(L"PULSE_INDEX_FEED_PIPE", name_.c_str());
        thread_ = std::thread([this] { Run(); });
        WaitForSingleObject(ready_, 3000);
    }
    ~FolderSizePipeFixture() {
        SetEvent(stop_); CancelSynchronousIo(thread_.native_handle()); thread_.join();
        CloseHandle(ready_); CloseHandle(stop_);
        SetEnvironmentVariableW(L"PULSE_INDEX_FEED_PIPE", previous_.empty() ? nullptr : previous_.c_str());
    }
private:
    HANDLE ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread thread_;
    std::wstring previous_, name_;
    static bool Transfer(HANDLE pipe, void* data, DWORD count, bool write) {
        auto* bytes = static_cast<BYTE*>(data);
        while (count) {
            DWORD done = 0;
            const bool ok = (write ? WriteFile(pipe, bytes, count, &done, nullptr) : ReadFile(pipe, bytes, count, &done, nullptr)) != FALSE;
            if (!ok || !done) return false;
            count -= done; bytes += done;
        }
        return true;
    }
    void Run() {
        while (WaitForSingleObject(stop_, 0) != WAIT_OBJECT_0) {
            HANDLE pipe = CreateNamedPipeW(name_.c_str(), PIPE_ACCESS_DUPLEX,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 4096, 4096, 0, nullptr);
            SetEvent(ready_);
            if (pipe == INVALID_HANDLE_VALUE) return;
            listening = true;
            const bool connected = ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED;
            listening = false;
            while (connected && WaitForSingleObject(stop_, 0) != WAIT_OBJECT_0) {
                ipc::MsgHeader header{};
                if (!Transfer(pipe, &header, sizeof(header), false) || header.magic != index::kFeedMagic ||
                    header.type != index::kFolderSizeRequest || header.payload_size > 256 * 1024) break;
                std::vector<uint8_t> payload(header.payload_size);
                if (!Transfer(pipe, payload.data(), header.payload_size, false)) break;
                ipc::PayloadReader reader(payload.data(), payload.size()); uint32_t version = 0, count = 0;
                if (!reader.GetU32(version) || version != 1 || !reader.GetU32(count) || count > index::kFolderSizeBatch) break;
                std::vector<index::IndexedFolderSize> values;
                for (uint32_t i = 0; i < count; ++i) {
                    std::wstring path;
                    if (!reader.GetString(path)) break;
                    values.push_back({available.load(), path.ends_with(L"\\empty") ? 0 : bytes.load()});
                }
                ++requests;
                if (disconnect) break;
                while (stall && WaitForSingleObject(stop_, 5) != WAIT_OBJECT_0) {}
                if (WaitForSingleObject(stop_, 0) == WAIT_OBJECT_0) break;
                ipc::PayloadWriter writer; index::PutFolderSizes(writer, values);
                header.type = index::kFolderSizeResponse; header.payload_size = static_cast<uint32_t>(writer.data().size());
                if (!Transfer(pipe, &header, sizeof(header), true) ||
                    !Transfer(pipe, const_cast<uint8_t*>(writer.data().data()), header.payload_size, true)) break;
                ++responses;
            }
            DisconnectNamedPipe(pipe); CloseHandle(pipe);
        }
    }
};
class ScanStartGate {
public:
    ScanStartGate() : event_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~ScanStartGate() { if (event_) CloseHandle(event_); }
    void Hold(FolderSizes& sizes) {
        sizes.SetCachePath([this] {
            // Cache-path callbacks already run on the scan worker. Hold only
            // its startup until the independent real index request is observed.
            if (event_) WaitForSingleObject(event_, 10000);
            return std::wstring();
        });
    }
    void Release() { if (event_) SetEvent(event_); }
private:
    HANDLE event_;
};
}
int RunFolderSizeFakeIndexServer(const wchar_t* pipe_name) {
    FolderSizePipeFixture pipe(pipe_name);
    std::printf("[READY] isolated folder-size feed; estimate=800; lifetime=30s\n");
    std::fflush(stdout);
    Sleep(30000);
    std::printf("[INFO] fake index requests=%u\n", pipe.requests.load());
    return 0;
}
bool RunFolderSizeIndexClientTest(const std::filesystem::path& fixture, std::ofstream& log) {
    FolderSizePipeFixture pipe;
    bool ok = true;
    auto check = [&](bool passed, const char* label) { log << (passed ? "[PASS] " : "[FAIL] ") << label << std::endl; ok &= passed; };
    auto wait = [](const auto& predicate) {
        const auto until = GetTickCount64() + 5000;
        while (GetTickCount64() < until) { if (predicate()) return true; Sleep(10); }
        return predicate();
    };
    const auto nested = (fixture / L"nested").wstring(), empty = (fixture / L"empty").wstring();
    const auto estimate_root = fixture / L"index-estimate-workload";
    for (unsigned folder = 0; folder < 64; ++folder) {
        const auto directory = estimate_root / std::to_wstring(folder);
        std::filesystem::create_directories(directory);
        for (unsigned file = 0; file < 32; ++file)
            std::ofstream(directory / (std::to_wstring(file) + L".bin"), std::ios::binary) << "thirteen-byte";
    }
    {
        check(wait([&] { return pipe.listening.load(); }), "estimate fixture pipe is listening before client starts");
        ScanStartGate gate;
        FolderSizes sizes;
        gate.Hold(sizes);
        bool estimated = false, invalid_estimate = false;
        const auto first = GetTickCount64();
        sizes.Sync({{estimate_root.wstring(), true, false}}, {});
        check(wait([&] {
            const auto value = sizes.Get(estimate_root.wstring());
            estimated = value.state == FolderSizeState::Indexed;
            if (estimated)
                invalid_estimate = value.bytes != 800 || value.source != FolderSizeSource::Index || value.verified;
            return estimated;
        }) && !invalid_estimate, "offscreen sort receives the unverified index estimate");
        log << "[TIMING] first_estimate_ms=" << GetTickCount64() - first << std::endl;
        gate.Release();
        sizes.Sync({{estimate_root.wstring()}}, {});
        Sleep(60);
        sizes.Sync({{estimate_root.wstring(), true, false}}, {});
        Sleep(1100);
        check(sizes.Get(estimate_root.wstring()).state == FolderSizeState::Indexed &&
              sizes.ReadStats().jobs_started == 0,
              "a transient visible estimate does not start walking after it scrolls away");
        const auto start = GetTickCount64();
        sizes.Sync({{estimate_root.wstring()}}, {});
        for (int i = 0; i < 5; ++i) {
            sizes.Sync({{estimate_root.wstring()}, {i % 2 ? nested : empty, false}}, {});
            Sleep(80);
        }
        const auto exact = [&] {
            const auto v = sizes.Get(estimate_root.wstring());
            return v.state == FolderSizeState::Ready && v.bytes == 64 * 32 * 13 &&
                   v.source == FolderSizeSource::Scan && !v.partial;
        };
        check(wait(exact) && sizes.ReadStats().jobs_completed == 1,
              "stable visible estimate becomes the exact logical size without a click");
        log << "[TIMING] visible_to_exact_ms=" << GetTickCount64() - start
            << " exact=" << exact() << std::endl;
        const auto hot = sizes.ReadStats();
        sizes.Sync({}, {}); sizes.Sync({{estimate_root.wstring()}}, {}); Sleep(1100);
        check(exact() && hot.jobs_started == sizes.ReadStats().jobs_started &&
              hot.entries_scanned == sizes.ReadStats().entries_scanned,
              "hot return immediately retains exact bytes with no new enumeration");
        sizes.Stop();
    }
    {
        check(wait([&] { return pipe.listening.load(); }), "exact-total fixture pipe is listening before client starts");
        FolderSizes sizes;
        sizes.Sync({{nested, true, false}, {empty, true, false}}, {});
        check(wait([&] { return sizes.Get(nested).state == FolderSizeState::Indexed; }) && sizes.Get(nested).bytes == 800 &&
            sizes.Get(nested).source == FolderSizeSource::Index,
            "sort-only folder shows the service total");
        check(wait([&] { return sizes.Get(empty).state == FolderSizeState::Indexed; }) &&
            sizes.Get(empty).has_value && sizes.Get(empty).bytes == 0,
            "batched requests preserve an indexed empty folder as known zero");
        pipe.bytes = 1200;
        sizes.Invalidate(nested);
        check(wait([&] { return sizes.Get(nested).bytes == 1200; }) &&
            sizes.Get(nested).source == FolderSizeSource::Index && sizes.ReadStats().jobs_started == 0,
            "changes follow updated service totals without automatic rescans");
        const auto manual_before = sizes.ReadStats();
        sizes.Calculate(empty);
        check(wait([&] { return sizes.Get(empty).source == FolderSizeSource::Scan; }) &&
              sizes.Get(empty).bytes == 0 && sizes.ReadStats().jobs_completed > manual_before.jobs_completed,
              "explicit click verifies an indexed zero without waiting for visible dwell");
        pipe.available = false;
        sizes.Invalidate(nested);
        check(wait([&] { return sizes.Get(nested).state == FolderSizeState::Ready; }) && sizes.Get(nested).bytes == 13567,
            "journal gap or unavailable index falls back to actual directory scan");
        pipe.available = true;
        Sleep(1100);
        check(sizes.Get(nested).state == FolderSizeState::Ready && sizes.Get(nested).bytes == 13567,
            "index recovery does not replace a completed exact scan");
        sizes.Calculate(nested);
        check(wait([&] { return sizes.Get(nested).state == FolderSizeState::Ready; }) && sizes.Get(nested).bytes == 13567,
            "manual refresh retains the correct exact total");
        Sleep(1100);
        check(sizes.Get(nested).state == FolderSizeState::Ready && sizes.Get(nested).bytes == 13567,
            "later service polls cannot overwrite manually verified totals");
        sizes.Stop();
    }
    Sleep(20);
    {
        check(wait([&] { return pipe.listening.load(); }), "batch fixture pipe is listening before client starts");
        FolderSizes sizes;
        std::vector<FolderSizeRequest> visible;
        for (unsigned i = 0; i < 140; ++i) {
            const auto path = fixture / (L"batch-" + std::to_wstring(i));
            std::filesystem::create_directories(path);
            std::ofstream(path / L"one.bin", std::ios::binary) << 'x';
            visible.push_back({path.wstring(), true, false});
        }
        sizes.Sync(visible, {});
        check(wait([&] {
            for (const auto& row : visible) if (sizes.Get(row.path).state != FolderSizeState::Indexed || sizes.Get(row.path).bytes != 1200) return false;
            return true;
        }) && sizes.ReadStats().jobs_started == 0, "offscreen sort rows beyond one IPC batch all receive service totals without scans");
        pipe.available = false;
        sizes.Invalidate(visible.front().path);
        check(wait([&] { return sizes.Get(visible.front().path).state == FolderSizeState::Ready &&
                                sizes.Get(visible.front().path).bytes == 1; }),
              "an unavailable answer for one folder falls back to its real scan");
        pipe.available = true;
        sizes.Stop();
    }
    Sleep(20);
    {
        check(wait([&] { return pipe.listening.load(); }), "cancelled epoch fixture pipe is listening before client starts");
        ScanStartGate gate;
        FolderSizes sizes; gate.Hold(sizes);
        pipe.bytes = 2400;
        sizes.Sync({{estimate_root.wstring()}}, {});
        check(wait([&] { return sizes.Get(estimate_root.wstring()).has_value; }),
              "cancelled epoch fixture retains an initial published estimate");
        pipe.stall = true; pipe.bytes = 4800;
        const auto requests_before = pipe.requests.load();
        sizes.Invalidate(estimate_root.wstring());
        check(wait([&] { return pipe.requests > requests_before; }),
              "cancelled epoch fixture reaches an in-flight replacement estimate");
        sizes.Cancel(estimate_root.wstring());
        const auto responses_before = pipe.responses.load();
        pipe.stall = false;
        check(wait([&] { return pipe.responses > responses_before; }),
              "cancelled epoch replacement response is actually delivered");
        Sleep(100);
        check(sizes.Get(estimate_root.wstring()).bytes == 2400 &&
              sizes.GetWork(estimate_root.wstring()).activity == FolderSizeActivity::Cancelled,
              "late index response cannot replace the published value after request cancellation");
        gate.Release(); sizes.Stop();
        pipe.bytes = 2400;
    }
    Sleep(20);
    pipe.stall = true;
    {
        check(wait([&] { return pipe.listening.load(); }), "stalled fixture pipe is listening before client starts");
        const auto before = pipe.requests.load();
        ScanStartGate gate;
        FolderSizes sizes; gate.Hold(sizes); sizes.Sync({{estimate_root.wstring()}, {nested}}, {});
        check(wait([&] { return pipe.requests > before; }), "cancellation fixture reaches an in-flight service request");
        const auto scan_start = GetTickCount64();
        gate.Release();
        check(wait([&] { return sizes.Get(nested).state == FolderSizeState::Ready; }) && sizes.Get(nested).bytes == 13567 &&
              GetTickCount64() - scan_start < 600,
              "stalled index response does not block a tiny real scan for its 750ms IPC timeout");
        const auto response_count = pipe.responses.load();
        pipe.stall = false;
        check(wait([&] { return pipe.responses > response_count; }), "late wrong index response is actually sent after scan completion");
        Sleep(100);
        check(sizes.Get(nested).state == FolderSizeState::Ready && sizes.Get(nested).source == FolderSizeSource::Scan &&
              sizes.Get(nested).bytes == 13567,
              "late wrong index response cannot replace the completed scan");
        sizes.Stop();
    }
    Sleep(20);
    pipe.stall = true;
    {
        check(wait([&] { return pipe.listening.load(); }), "shutdown fixture pipe is listening before client starts");
        const auto before = pipe.requests.load();
        ScanStartGate gate;
        FolderSizes sizes; gate.Hold(sizes); sizes.Sync({{estimate_root.wstring()}}, {});
        check(wait([&] { return pipe.requests > before; }), "shutdown fixture has a stalled index request");
        gate.Release();
        sizes.Sync({{empty}}, {});
        const auto start = GetTickCount64(); sizes.Stop();
        check(GetTickCount64() - start < 1000 && sizes.Get(empty).bytes != 2400,
            "navigation rejects stale responses and stop cancels stalled IPC promptly");
    }
    pipe.stall = false;
    pipe.disconnect = true;
    Sleep(20);
    {
        check(wait([&] { return pipe.listening.load(); }), "disconnected fixture pipe is listening before client starts");
        FolderSizes sizes; sizes.Sync({{nested}}, {});
        check(wait([&] { return sizes.Get(nested).state == FolderSizeState::Ready; }) && sizes.Get(nested).bytes == 13567,
              "disconnected index service does not prevent exact local scan");
        sizes.Stop();
    }
    return ok;
}
}
#endif
