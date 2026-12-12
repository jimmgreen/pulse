#include "../index/index_engine.h"
#include "../index/filename_pinyin.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <psapi.h>
namespace pulse::index {
struct EngineTestAccess {
    static bool WriteFixture(Engine& e, const std::wstring& path, int count, bool dense) {
        Engine::Store store;
        e.AddNodeLocked(store, -1, L"C:", Engine::kFlagDir);
        for (int i = 0; i < count; ++i) {
            const std::wstring prefix = dense ? L"中国报告项目年度财务数据统计" :
                i % 20 == 0 ? L"中国报告" : L"ordinary";
            e.AddNodeLocked(store, 0, prefix + std::to_wstring(i) + L".txt", 0);
        }
        e.AddNodeLocked(store, 0, L"重庆音乐.txt", 0);
        std::vector<Engine::VolState> volumes(1);
        volumes[0].letter = L'C';
        volumes[0].volume_id = L"pinyin-test-volume";
        volumes[0].root_idx = 0;
        volumes[0].first_idx = 0;
        volumes[0].item_count = store.nodes.size();
        return e.WriteIndexFile(path, store, volumes, 123456) &&
            MoveFileW((path + L".tmp").c_str(), path.c_str());
    }
    static bool Reload(Engine& e, const std::wstring& path, bool measure = false) {
        std::unique_ptr<Engine::MappedFile> mapped;
        if (!e.MapIndexFile(path, mapped)) return false;
        const auto committed = [] {
            PROCESS_MEMORY_COUNTERS_EX mem{};
            return K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem),
                                           sizeof(mem)) ? mem.PrivateUsage : SIZE_T{};
        };
        const auto start = std::chrono::steady_clock::now();
        const auto initial = committed();
        auto peak = initial;
        e.AdoptMappedLocked(std::move(mapped));
        while (!e.PinyinReady() && std::chrono::steady_clock::now() - start < std::chrono::seconds(30)) {
            if (measure) peak = (std::max)(peak, committed());
            Sleep(measure ? 1 : 10);
        }
        if (!e.PinyinReady()) return false;
        if (measure) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - start).count();
            std::cout << "initial=" << initial << " peak=" << peak << " ready=" << committed()
                      << " build_us=" << elapsed << " mapped=" << e.PinyinIsMappedLocked() << '\n';
            if (!initial || peak == initial) return false;
        }
        return true;
    }
    static auto Postings(const Engine& e) {
        std::vector<std::vector<int32_t>> ids;
        const auto append = [&](auto span) { ids.emplace_back(span.begin(), span.end()); };
        append(e.PinyinChineseIdsLocked());
        for (size_t b = 0; b < 676; ++b) append(e.PinyinPairIdsLocked(b));
        return ids;
    }
    static auto ReferencePostings(const Engine& e) {
        std::vector<std::vector<int32_t>> ids(677);
        for (int32_t id = 0; id < e.BaseCount(); ++id) {
            const auto name = e.NameOf(id);
            if (!HasPinyinCharacters(name)) continue;
            ids.front().push_back(id);
            const auto pairs = PinyinCandidatePairs(name);
            for (size_t b = 0; b < 676; ++b)
                if ((pairs[b / 64] >> (b % 64)) & 1) ids[b + 1].push_back(id);
        }
        return ids;
    }
    static void Rename(Engine& e, int32_t id, std::wstring_view name) {
        auto& patch = e.patches_[id];
        patch.off = static_cast<uint32_t>(e.live_.pool.size());
        patch.len = static_cast<uint16_t>(name.size());
        patch.has_name = true;
        e.live_.pool.insert(e.live_.pool.end(), name.begin(), name.end());
        e.InvalidateFilterLocked();
    }
    static void Delete(Engine& e, int32_t id) {
        e.tombstones_.insert(id);
        e.InvalidateFilterLocked();
    }
    static void ClearQueryCache(Engine& e) { e.InvalidateFilterLocked(); }
    static size_t ChineseCandidates(const Engine& e) { return e.PinyinChineseIdsLocked().size(); }
    static bool IsMapped(const Engine& e) { return e.PinyinIsMappedLocked(); }
    static size_t PrivateHeapBytes(const Engine& e) { return e.PinyinPrivateHeapBytesLocked(); }
};
}
int wmain(int argc, wchar_t** argv) {
    using namespace pulse::index;
    const int count = argc > 1 && std::wstring_view(argv[1]) == L"--million" ? 1000000 : 10000;
    const auto dir = std::filesystem::absolute(std::filesystem::path(L"bench_data") /
        (L"pinyin-test-" + std::to_wstring(GetCurrentProcessId())));
    if (!std::filesystem::create_directories(dir)) return 2;
    const auto path = (dir / L"snapshot.bin").wstring();
    const auto sidecar = path + L".pinyin-v3";
    int failures = 0;
    auto check = [&](bool ok, const char* label) {
        std::cout << (ok ? "[PASS] " : "[FAIL] ") << label << '\n';
        if (!ok) ++failures;
    };
    if (argc == 2 && std::wstring_view(argv[1]) == L"--dense") {
        Engine engine;
        constexpr int dense_count = 160000;
        check(EngineTestAccess::WriteFixture(engine, path, dense_count, true) &&
              EngineTestAccess::Reload(engine, path, true) && EngineTestAccess::IsMapped(engine),
              "dense snapshot builds a mapped sidecar");
        Query q;
        q.needle = L"zgbg";
        check(engine.Search(q).total == dense_count, "dense snapshot finds every reporting file");
    } else {
        Engine engine;
        check(EngineTestAccess::WriteFixture(engine, path, count, false) && EngineTestAccess::Reload(engine, path),
              "real snapshot fixture");
        auto search = [&](const wchar_t* text) { Query q; q.needle = text; return engine.Search(q); };
        check(search(L"chongqing").total == 1, "pinyin survives literal posting optimization");
        check(search(L"cqyy").total == 1, "polyphonic initials in snapshot");
        check(search(L"chongqing nopinyin:").total == 0, "disabled pinyin snapshot");
        check(search(L"zgbg").total == static_cast<size_t>(count / 20), "all Chinese-only candidates found");
        check(EngineTestAccess::ChineseCandidates(engine) == static_cast<size_t>(count / 20 + 1), "auxiliary IDs contain only Chinese names");
        check(EngineTestAccess::IsMapped(engine) && EngineTestAccess::PrivateHeapBytes(engine) == 0, "pinyin sidecar mapped zero-copy with zero private heap");
        check(search(L"z").total == 0 && search(L"zh").total != 0, "typing transition invalidates narrow reuse");
        EngineTestAccess::Rename(engine, count + 1, L"银行.txt");
        check(search(L"chongqing").total == 0 && search(L"yinhang").total == 1, "rename replaces cached pronunciation");
        EngineTestAccess::Rename(engine, 2, L"音乐.txt");
        check(search(L"yinyue").total == 1, "ASCII to Chinese rename enters overlay");
        EngineTestAccess::Delete(engine, 2);
        check(search(L"yinyue").total == 0, "delete removes pronunciation match");
        engine.AddForTest(L"C:\\新增文件.txt", L"新增文件.txt", false);
        check(search(L"xin增wenjian").total == 1, "new mutable name supports mixed script");
        std::vector<double> latencies;
        for (int i = 0; i < 25; ++i) {
            EngineTestAccess::ClearQueryCache(engine); // measure hot auxiliary index, not same-query cache
            const auto start = std::chrono::steady_clock::now();
            const auto result = search(i % 2 ? L"zhongguobaogao999" : L"zgbg999");
            (void)result;
            latencies.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        }
        std::sort(latencies.begin(), latencies.end());
        std::cout << "[INFO] " << count << " filenames, 5% Chinese, hot auxiliary P95=" << latencies[23] << " ms\n";
        check(latencies[23] <= 100.0, "hot pinyin P95 <= 100ms");
        bool mixed = search(L"chongqing音乐").total == 0; // renamed above
        for (const std::wstring suffix : {L"2", L"20", L"200", L"999", L"000", L"20.txt"}) {
            size_t expected_hits = 0;
            for (int i = 0; i < count; i += 20)
                expected_hits += (std::to_wstring(i) + L".txt").starts_with(suffix);
            for (const auto* prefix : {L"zgbg", L"zhongguobaogao"}) {
                EngineTestAccess::ClearQueryCache(engine);
                mixed &= search((prefix + suffix).c_str()).total == expected_hits;
            }
        }
        check(mixed, "pinyin and initials with literal suffixes agree with direct enumeration");
        engine.Stop();
        check(EngineTestAccess::Reload(engine, path) && search(L"chongqing").total == 1,
              "restart loads snapshot-bound sidecar and drops old overlay");
        check(search(L"chongqing音乐").total == 1, "literal Han pair after a syllable survives narrowing");
        const auto expected = EngineTestAccess::ReferencePostings(engine);
        check(EngineTestAccess::Postings(engine) == expected, "V3 buckets agree with a direct pass over the names");
        engine.Stop();
        {
            std::ofstream legacy(dir / L"snapshot.bin.pinyin-v2", std::ios::binary | std::ios::trunc);
            legacy << "invalid auxiliary data";
            check(static_cast<bool>(legacy.flush()), "write invalid legacy file");
        }
        check(EngineTestAccess::Reload(engine, path) && search(L"chongqing").total == 1 &&
              !std::filesystem::exists(dir / L"snapshot.bin.pinyin-v2"), "legacy V2 garbage is ignored and retired");
        engine.Stop();
        {
            std::ofstream corrupt(sidecar, std::ios::binary | std::ios::trunc);
            corrupt << "invalid auxiliary data";
            check(static_cast<bool>(corrupt.flush()), "truncate current V3 file");
        }
        check(EngineTestAccess::Reload(engine, path) && EngineTestAccess::IsMapped(engine) &&
              EngineTestAccess::Postings(engine) == expected && search(L"chongqing").total == 1,
              "corrupt sidecar rebuilds without changing filename snapshot");
        engine.Stop();
        check(DeleteFileW(sidecar.c_str()) && CreateDirectoryW(sidecar.c_str(), nullptr),
              "block publication at the V3 destination");
        check(EngineTestAccess::Reload(engine, path) && !EngineTestAccess::IsMapped(engine) &&
              EngineTestAccess::PrivateHeapBytes(engine) > 0 && EngineTestAccess::Postings(engine) == expected &&
              search(L"zgbg").total == static_cast<size_t>(count / 20) && search(L"chongqing").total == 1,
              "failed publication preserves all 676 buckets, Chinese IDs and results in memory");
        check(!std::filesystem::exists(sidecar + L".tmp-" + std::to_wstring(GetCurrentProcessId())),
              "failed publication removes its temporary file");
    }
    std::filesystem::remove_all(dir);
    return failures ? 1 : 0;
}
