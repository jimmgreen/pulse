// Included by index_engine_test.cpp after EngineTestAccess.
namespace pulse::index {
bool EngineTestAccess::OverlayProperties() {
    constexpr int32_t edges[] = {INT32_MIN, INT32_MIN + 1, -65537, -65536, -65, -64, -8, -7, -1,
        0, 1, 63, 64, 65, 32767, 32768, 65535, 65536, 65537, 1000000, INT32_MAX - 1, INT32_MAX};
    constexpr unsigned seed = 0x5e701a;
    std::mt19937 random(seed);
    OverlaySet set;
    OverlayMap<int> map;
    std::unordered_set<int32_t> keys;
    std::unordered_map<int32_t, int> values;
    auto verify = [&] {
        auto remaining = keys;
        for (const auto id : set) if (remaining.erase(id) != 1) return false;
        if (!remaining.empty() || set.size() != keys.size() || map.size() != values.size()) return false;
        for (const auto& [id, value] : values) {
            const auto it = map.find(id);
            if (it == map.end() || it->second != value) return false;
        }
        return true;
    };
    for (int step = 0; step < 40000; ++step) {
        const auto id = random() % 3 ? edges[random() % std::size(edges)] :
            static_cast<int32_t>(random() % 3000000) - 1500000;
        switch (random() % 5) {
        case 0: case 1: {
            const auto [it, added] = set.insert(id);
            if (it == set.end() || *it != id || added != keys.insert(id).second) return false;
            map[id] = values[id] = step;
            break;
        }
        case 2:
            if (set.erase(id) != keys.erase(id) || map.erase(id) != values.erase(id)) return false;
            break;
        default:
            if (set.contains(id) != keys.contains(id) || map.count(id) != values.count(id)) return false;
        }
        if (set.size() != keys.size() || map.size() != values.size()) return false;
        if (step % 499 == 0 && !verify()) return false;
        if (step % 4000 == 3999) {
            if (!verify()) return false;
            set.clear();
            map.clear();
            keys.clear();
            values.clear();
            if (!set.empty() || !map.empty() || set.begin() != set.end()) return false;
        }
    }
    return true;
}

bool EngineTestAccess::OverlayLoad(bool with_meta) {
    namespace fs = std::filesystem;
    using Clock = std::chrono::steady_clock;
    constexpr int count = 240000;
    const auto dir = fs::absolute(fs::path(L"bench_data") / (L"overlay-" + std::to_wstring(GetCurrentProcessId())));
    if (!fs::create_directories(dir)) return false;
    const auto file = (dir / L"base.bin").wstring();
    auto run = [&] {
        Engine e;
        {
            Engine::Store store;
            e.AddNodeLocked(store, -1, L"Q:", Engine::kFlagDir);
            for (int i = 1; i <= count; ++i)
                e.AddNodeLocked(store, 0, L"ledger-" + std::to_wstring(i) + L".txt", 0);
            if (!e.WriteIndexFile(file, store, {}, 123456) || !MoveFileW((file + L".tmp").c_str(), file.c_str()))
                return false;
        }
        auto reload = [&] {
            std::unique_ptr<Engine::MappedFile> mapped;
            if (!e.MapIndexFile(file, mapped)) return false;
            {
                std::unique_lock lock(e.mutex_);
                e.AdoptMappedLocked(std::move(mapped));
                e.ready_ = true;
            }
            for (int i = 0; i < 3000 && !e.PinyinReady(); ++i) Sleep(5);
            return e.PinyinReady();
        };
        auto snapshot = [](const char* phase) {
            PROCESS_MEMORY_COUNTERS_EX mem{};
            if (!K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem),
                                         sizeof(mem))) return false;
            printf("phase=%s private=%zu ws=%zu\n", phase, mem.PrivateUsage, mem.WorkingSetSize);
            return true;
        };
        auto search = [&](const char* phase, int stride) {
            Query q;
            q.needle = L"ledger";
            q.limit = 48;
            q.rank = false;
            for (int pass = 0; pass < 9; ++pass) {
                if (!(pass % 2)) e.InvalidateFilterLocked();
                const auto start = Clock::now();
                const auto result = e.Search(q);
                const auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
                printf("query=%s pass=%d us=%lld hits=%zu total=%zu\n", phase, pass, us,
                       result.hits.size(), size_t(result.total));
                if (result.total != size_t(count / stride) || result.hits.size() != 48) return false;
                for (const auto& hit : result.hits) {
                    const auto pos = hit.path.find(L"ledger-");
                    if (pos == std::wstring::npos || std::stoi(hit.path.substr(pos + 7)) % stride != 0) return false;
                }
            }
            return true;
        };
        if (!reload() || !search("base", 1) || !snapshot("base")) return false;
        auto start = Clock::now();
        for (int i = 1; i <= count; ++i) if (i % 4) e.tombstones_.insert(i);
        printf("insert_us=%lld\n", std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
        e.deleted_ = count * 3 / 4;
        e.InvalidateFilterLocked();
        if (!snapshot("deleted") || !search("deleted", 4)) return false;
        for (int i = 2; i <= count; i += 4) if (!e.tombstones_.erase(i)) return false;
        e.deleted_ = count / 2;
        e.InvalidateFilterLocked();
        if (!search("restored", 2)) return false;
        for (int i = 2; i <= count; i += 2) {
            auto& p = e.patches_[i];
            p.has_attr = true;
            if (!with_meta) continue;
            // Like a data-write USN refresh on a mapped file.
            p.has_meta = true;
            p.parent = 0;
            p.attr.size = i;
            p.attr.mtime = 1700000000u + i;
        }
        e.InvalidateFilterLocked();
        if (!snapshot("patched") || !search("patched", 2)) return false;
        if (with_meta) {
            Query q;
            q.needle = L"ledger";
            q.rank = false;
            q.limit = 3;
            q.sort_desc = true;
            for (auto sort : {ResultSort::Size, ResultSort::Mtime}) {
                q.sort = sort;
                const auto page = e.Search(q);
                if (page.total != count / 2 || page.hits.size() != q.limit) return false;
                for (size_t j = 0; j < q.limit; ++j) {
                    const auto& hit = page.hits[j];
                    if (hit.size != count - 2 * j || hit.mtime != (11644473600ull + 1700000000 + hit.size) * 10000000)
                        return false;
                }
            }
            e.patches_[2].flags = Engine::kFlagHidden;
            e.patches_[4].flags = Engine::kFlagDeleted;
            e.patches_[6].flags = Engine::kFlagDir;
            e.patches_[8].parent = -1;
            auto& renamed = e.patches_[10];
            constexpr std::wstring_view name = L"report-10.txt";
            renamed.off = static_cast<uint32_t>(e.live_.pool.size());
            renamed.len = static_cast<uint16_t>(name.size());
            renamed.has_name = true;
            e.live_.pool.insert(e.live_.pool.end(), name.begin(), name.end());
            e.patches_[12].parent = 6;
            e.InvalidateFilterLocked();
            q.sort = ResultSort::Index;
            q.sort_desc = false;
            for (const auto* term : {L"g", L"LEDGER", L"ledger size:<15", L"report"}) {
                q.needle = term;
                const auto page = e.Search(q);
                const size_t expected = q.needle == L"report" ? 1 : q.needle == L"ledger size:<15" ? 3 : count / 2 - 4;
                if (page.total != expected || page.hits.size() != (std::min)(q.limit, expected)) return false;
                if (expected == 1) {
                    if (page.hits[0].name != name || page.hits[0].size != 10) return false;
                } else if (!page.hits[0].is_dir || page.hits[0].size != 6 ||
                           page.hits[1].path != L"Q:\\ledger-6.txt\\ledger-12.txt" || page.hits[2].size != 14) return false;
            }
            q.needle = L"ledger";
            q.folders_only = true;
            if (e.Search(q).total != 1) return false;
            printf("[PASS] attribute sort and filtering, visibility, moves, rename and folder scope\n");
        }
        return reload() && e.patches_.empty() && e.tombstones_.empty() && snapshot("reloaded") &&
            search("reloaded", 1);
    };
    const bool passed = run();
    fs::remove_all(dir);
    return passed;
}
} // namespace pulse::index
