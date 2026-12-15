#include "../index/index_engine.h"
#include "../index/index_delta.h"
#include "../index/index_path_builder.h"
#include "../index/index_paths.h"
#include <shlwapi.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <new>
#include <numeric>
#include <random>
#include <string_view>
#include <unordered_map>

namespace {
thread_local bool count_allocations = false;
thread_local size_t allocation_calls = 0, allocation_bytes = 0;
std::atomic<bool> measuring_scan{false};
std::atomic<size_t> large_scan_bytes{0};
int failures = 0;
void Check(bool ok, const char* label) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
    failures += !ok;
}
}
namespace pulse::index {
struct EngineTestAccess {
    static bool Fixture(Engine& engine, const std::wstring& path, int files) {
        Engine::Store store;
        engine.AddNodeLocked(store, -1, L"C:", Engine::kFlagDir);
        int ordinal = 0;
        for (const auto* directory : {L"Allowed", L"Hidden"}) {
            const int parent = static_cast<int>(store.nodes.size());
            engine.AddNodeLocked(store, 0, directory, Engine::kFlagDir);
            for (int i = 0; i < files / 2; ++i, ++ordinal) {
                wchar_t name[64]{};
                swprintf_s(name, L"match_%06d_%ls.txt", ordinal, ordinal % 3 ? L"file" : L"中文");
                const int id = engine.AddNodeLocked(store, parent, name, 0);
                store.nodes[id].unused = static_cast<uint32_t>(id + 1);
                store.attrs[id].size = static_cast<uint64_t>((ordinal * 31) % 9991);
                store.attrs[id].mtime = 1700000000u + static_cast<uint32_t>((ordinal * 17) % 7651);
            }
            store.nodes[parent].unused = static_cast<uint32_t>(store.nodes.size());
        }
        store.nodes[0].unused = static_cast<uint32_t>(store.nodes.size());
        std::vector<Engine::VolState> volumes(1);
        volumes[0].letter = L'C'; volumes[0].volume_id = L"match-cache-owned-fixture";
        volumes[0].root_idx = 0; volumes[0].first_idx = 0;
        volumes[0].item_count = static_cast<uint32_t>(store.nodes.size());
        if (!engine.WriteIndexFile(path, store, volumes, 123456) ||
            !MoveFileExW((path + L".tmp").c_str(), path.c_str(), 0)) return false;
        std::unique_ptr<Engine::MappedFile> mapped;
        if (!engine.MapIndexFile(path, mapped)) return false;
        engine.AdoptMappedLocked(std::move(mapped));
        // Adoption starts the real pinyin builder. Wait for its publication so
        // benchmark modes do not race background CPU work / cache invalidation.
        const auto deadline = GetTickCount64() + 30000;
        while (GetTickCount64() < deadline) {
            {
                std::shared_lock lock(engine.mutex_);
                if (engine.pinyin_ready_) return true;
            }
            Sleep(1);
        }
        return false;
    }
    static void Cold(Engine& engine) { engine.InvalidateFilterLocked(); }
    // Prepare once, then replay in fresh processes so creation of the base
    // and buffering the WAL do not contribute to peak commit.
    static int ReplayProfile(std::string_view mode) {
        namespace fs = std::filesystem;
        constexpr int files = 500000, first = files + 3, adds = 100000;
        constexpr std::string_view cases[]{"empty", "sparse", "attrs", "growth", "saves"};
        const auto root = fs::absolute(fs::path(L"bench_data") / L"replay-profile");
        const auto file = (root / L"snapshot.bin").wstring();
        SetMachineIndexScope(false);
        Engine e;
        if (mode == "prepare") {
            if (!fs::create_directory(root) || !Fixture(e, file, files)) return 2;
            for (auto key : cases) {
                const auto dir = root / key;
                if (!fs::create_directory(dir)) return 2;
                SetActiveIndexDirectory(dir.wstring());
                DeltaLog log;
                if (!log.Open(DeltaFilePathForVolume(e.vols_.front().volume_id), e.built_unix_)) return 2;
                if (key == "sparse" || key == "attrs") {
                    const int stride = key == "sparse" ? 8000 : 2;
                    for (int i = 0; i < files; i += stride)
                        log.QueuePatch(i + (i < files / 2 ? 2 : 3), static_cast<uint8_t>(PatchBits::Attr),
                                       0, 0, 123, (1ull << 44) + i, {});
                } else if (key != "empty") {
                    for (int i = 0; i < adds; ++i) {
                        const auto name = key == "saves" ? L"recreated-file.txt" :
                            L"added-file-" + std::to_wstring(i) + L".txt";
                        log.QueueAdd(first + i, 1, 0, 100, i, name, i + 100);
                        if (key == "saves" && i) log.QueueTomb(first + i - 1);
                    }
                }
                if (key != "empty") log.QueueUsn(908, 9009);
                if (!log.Flush()) return 2;
            }
            return 0;
        }
        if (std::find(std::begin(cases), std::end(cases), mode) == std::end(cases)) return 2;
        SetActiveIndexDirectory((root / mode).wstring());
        std::unique_ptr<Engine::MappedFile> mapped;
        using Clock = std::chrono::steady_clock;
        const auto start = Clock::now();
        if (!e.MapIndexFile(file, mapped)) return 2;
        std::unique_lock lock(e.mutex_);
        e.AdoptMappedLocked(std::move(mapped));
        const auto before = Clock::now();
        if (!e.ReplayDeltasLocked()) return 2;
        const auto end = Clock::now();
        PROCESS_MEMORY_COUNTERS_EX mem{};
        if (!K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem),
                                      sizeof(mem))) return 2;
        std::printf("map_us=%lld replay_us=%lld private=%zu peak=%zu ws=%zu buckets=%zu\n",
            std::chrono::duration_cast<std::chrono::microseconds>(before - start).count(),
            std::chrono::duration_cast<std::chrono::microseconds>(end - before).count(),
            mem.PrivateUsage, mem.PeakPagefileUsage, mem.WorkingSetSize, e.child_map_.bucket_count());
        const auto& volume = e.vols_.front();
        if (mode != "empty" && (volume.next_usn != 9009 || volume.journal_id != 908)) return 1;
        if (mode == "growth" || mode == "saves") {
            const auto last = first + adds - 1;
            const auto visible = mode == "growth" ? adds : 1;
            return e.LiveCount() == first + adds && e.indexed_ == first + visible &&
                e.AttrAt(last).size == adds - 1 && e.FindByFrnLocked(volume, 100 + adds - 1) == last &&
                e.FindChildLiveLocked(1, mode == "saves" ? L"recreated-file.txt" : L"added-file-99999.txt") == last &&
                e.IsTomb(first) == (mode == "saves") ? 0 : 1;
        }
        const auto expected = mode == "empty" ? 0u : mode == "sparse" ? 63u : files / 2;
        return e.LiveCount() == first && e.changed_attrs_.size() == expected &&
            (!expected || e.AttrAt(2).size == (1ull << 44)) ? 0 : 1;
    }
    static void AttributeReplay(Engine& e, const std::wstring& dir) {
        SetMachineIndexScope(false);
        SetActiveIndexDirectory(dir);
        constexpr auto attr = static_cast<uint8_t>(PatchBits::Attr);
        constexpr auto name = static_cast<uint8_t>(PatchBits::Name);
        constexpr auto meta = static_cast<uint8_t>(PatchBits::Meta);
        const Attr original = e.AttrAt(2);
        const int32_t added = e.LiveCount();
        const int32_t hidden = e.ResolvePathLocked(L"C:\\Hidden");
        const std::wstring unmoved(e.NameOf(5));
        const std::wstring deleted(e.NameOf(6));
        {
            DeltaLog log;
            if (!log.Open(DeltaFilePathForVolume(e.vols_[0].volume_id), e.built_unix_)) {
                Check(false, "open mapped fixture log");
                return;
            }
            log.QueuePatch(2, attr, 0, 0, 800, 900, {});
            log.QueuePatch(2, attr, 0, 0, original.mtime, original.size, {});
            log.QueuePatch(3, attr, 0, 0, 42, 43, {});
            log.QueuePatch(3, name, 0, 0, 0, 0, L"renamed.txt");
            log.QueuePatch(4, attr, 0, 0, 51, 52, {});
            log.QueuePatch(4, meta | name | attr, hidden, 0, 53, 54, L"moved.txt");
            log.QueuePatch(5, attr, 0, 0, 0, UINT64_MAX, {});
            log.QueueTomb(6);
            log.QueueAdd(added, 1, 0, 70, 71, L"added.txt", 0);
            log.QueuePatch(added, attr, 0, 0, 72, 73, {});
            Check(log.Flush(), "persist mixed changes on a mapped snapshot");
        }
        if (!e.ReplayDeltasLocked()) { Check(false, "replay mixed attribute log"); return; }
        Check(!e.changed_attrs_.Find(2) && e.AttrAt(2).size == original.size && e.AttrAt(2).mtime == original.mtime,
              "replay discards restored values");
        auto verify = [&](const std::wstring& path, uint32_t mtime, uint64_t size) {
            const int32_t id = e.ResolvePathLocked(path);
            return id >= 0 && e.AttrAt(id).mtime == mtime && e.AttrAt(id).size == size;
        };
        auto verify_all = [&] {
            return verify(L"C:\\Allowed\\renamed.txt", 42, 43) && verify(L"C:\\Hidden\\moved.txt", 53, 54) &&
                   verify(L"C:\\Allowed\\" + unmoved, 0, UINT64_MAX) && verify(L"C:\\Allowed\\added.txt", 72, 73) &&
                   e.ResolvePathLocked(L"C:\\Allowed\\" + deleted) < 0;
        };
        Check(verify_all(), "rename, move, tombstone, add and 64-bit size retain replayed values");
        e.CompactLocked();
        Check(!e.changed_attrs_.CapacityBytes() && verify_all(), "compacting consumes changed attributes and releases old pages");
    }
    static void AttributeCycle(Engine& e, int files) {
        using Clock = std::chrono::steady_clock;
        constexpr uint64_t high = 1ull << 49;
        auto mapped = [](const char* label, const void* view, size_t bytes) {
            if (!view) return;
            SYSTEM_INFO info{};
            GetSystemInfo(&info);
            std::array<PSAPI_WORKING_SET_EX_INFORMATION, 1024> batch{};
            size_t resident = 0;
            for (size_t offset = 0; offset < bytes;) {
                size_t n = 0;
                for (; n < batch.size() && offset < bytes; ++n, offset += info.dwPageSize)
                    batch[n].VirtualAddress = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(view) + offset);
                if (!K32QueryWorkingSetEx(GetCurrentProcess(), batch.data(), static_cast<DWORD>(n * sizeof(batch[0])))) {
                    Check(false, "sample page residency for isolated index mappings");
                    return;
                }
                for (size_t i = 0; i < n; ++i) if (batch[i].VirtualAttributes.Valid) resident += info.dwPageSize;
            }
            std::printf("mapping=%s bytes=%zu resident=%zu\n", label, bytes, resident);
        };
        auto update = [&](int i, bool restore) {
            const int id = i + (i < files / 2 ? 2 : 3);
            const auto original = e.map_->attrs[id];
            const auto size = restore ? original.size : high + i;
            const auto seconds = restore ? original.mtime : 1800000000u + i;
            e.AddForTest(e.BuildPathLocked(id), {}, false, size, (11644473600ull + seconds) * 10000000);
            const auto value = e.AttrAt(id);
            return value.size == size && value.mtime == seconds;
        };
        auto sample = [&](const char* phase, int stride, int remaining) {
            const auto start = Clock::now();
            bool valid = true;
            for (int i = 0; stride && i < files; i += stride) {
                if (remaining && i % remaining == 0 && remaining != stride) continue;
                valid &= update(i, remaining != stride);
            }
            const auto write_us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
            Check(valid && e.LiveCount() == files + 3, "attribute writes preserve mapped IDs and full values");
            Query q;
            q.needle = L"match"; q.rank = false; q.limit = 48;
            const auto query_start = Clock::now();
            const auto first = e.Search(q);
            const auto first_us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - query_start).count();
            Check(first.total == static_cast<size_t>(files) && first.hits.size() == 48, "file-name search preserves membership");
            q.sort = ResultSort::Size; q.sort_desc = true;
            const auto sort_start = Clock::now();
            const auto sorted = e.Search(q);
            const auto sort_us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - sort_start).count();
            bool ordered = sorted.total == static_cast<size_t>(files) && sorted.hits.size() == 48;
            for (size_t k = 0; k < sorted.hits.size(); ++k)
                ordered &= remaining ? sorted.hits[k].size == high + files - (k + 1) * remaining : sorted.hits[k].size < high;
            Check(ordered, "size order sees current attributes including restored and 49-bit values");
            if (IndexDiagnosticsEnabled()) {
                e.CaptureMemoryState();
                Check(e.filename_timing_.Memory().retained.query_cache_bytes > 0, "diagnostics see hot query storage");
                std::printf("hot=%s\n", e.filename_timing_.Memory().Json().c_str());
            }
            Check(Trim(e), "idle trim releases query caches");
            if (IndexDiagnosticsEnabled()) {
                e.CaptureMemoryState();
                const auto& r = e.filename_timing_.Memory().retained;
                const auto expected = remaining ? static_cast<size_t>(files / remaining) : 0;
                Check(r.attribute_rows == expected && (r.attribute_capacity_bytes > 0) == (expected > 0) &&
                      r.overlay_patches == 0 && r.aggregate_mapped_file_bytes > 0 && !r.query_cache_bytes &&
                      r.containers_tick == r.query_cache_tick, "idle counters separate changed attributes from disposable caches");
                std::printf("idle=%s\n", e.filename_timing_.Memory().Json().c_str());
                mapped("index", e.map_->view, e.map_->size);
                mapped("pinyin", e.pinyin_postings_.view, e.pinyin_postings_.view_bytes);
            }
            PROCESS_MEMORY_COUNTERS_EX mem{};
            mem.cb = sizeof(mem);
            Check(K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem),
                                          sizeof(mem)) != 0, "read isolated private commit");
            const auto wake = Clock::now();
            const auto resumed = e.Search(q);
            const auto wake_us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - wake).count();
            bool same = resumed.total == sorted.total && resumed.hits.size() == sorted.hits.size();
            for (size_t k = 0; same && k < sorted.hits.size(); ++k)
                same = resumed.hits[k].path == sorted.hits[k].path && resumed.hits[k].size == sorted.hits[k].size &&
                       resumed.hits[k].mtime == sorted.hits[k].mtime;
            Check(same, "post-idle size page matches pre-idle values and paths");
            if (IndexDiagnosticsEnabled()) {
                q.needle = L"match size:>1000000";
                q.sort = ResultSort::Mtime;
                const auto filtered = e.Search(q);
                bool current = filtered.total == (remaining ? static_cast<size_t>(files / remaining) : 0) &&
                    filtered.hits.size() == (remaining ? q.limit : 0);
                for (size_t k = 0; k < filtered.hits.size(); ++k) {
                    const auto ordinal = files - (k + 1) * remaining;
                    current &= filtered.hits[k].size == high + ordinal &&
                        filtered.hits[k].mtime == (11644473600ull + 1800000000u + ordinal) * 10000000;
                }
                Check(current, "size filtering and mtime order follow current values through partial and full restoration");
            }
            std::printf("phase=%s private=%zu write_us=%lld name_us=%lld sort_us=%lld wake_us=%lld patches=%zu\n",
                        phase, mem.PrivateUsage, write_us, first_us, sort_us, wake_us, e.patches_.size());
        };
        sample("base", 0, 0);
        sample("changed", 2, 2);
        sample("partial", 2, 16);
        sample("restored", 16, 0);
    }
    static void PatchRows(Engine& engine, int files) {
        for (int i = 0; i < files; i += 2) {
            auto& p = engine.patches_[i + (i < files / 2 ? 2 : 3)];
            p.has_attr = p.has_meta = true;
            p.parent = i < files / 2 ? 1 : files / 2 + 2;
            p.attr.size = (uint64_t{1} << 48) + (i * 71) % 211;
            p.attr.mtime = 1800000000u + i % 173;
        }
        engine.InvalidateFilterLocked();
    }
    static size_t CachedBytes(const Engine& engine) {
        return engine.cache_set_.ids.size() * sizeof(int32_t) + engine.cache_set_.bits.size() * sizeof(uint64_t);
    }
    static bool Dense(const Engine& engine) { return engine.cache_set_.dense; }
    static int32_t Resolve(const Engine& engine, const std::wstring& path) {
        return engine.ResolvePathLocked(path);
    }
    static bool Trim(Engine& engine) {
        engine.last_search_tick_ = GetTickCount64() - 31000;
        engine.TrimIdleMemory();
        return !engine.cache_epoch_ && !engine.cache_set_.ids.capacity() && !engine.cache_set_.bits.capacity() &&
               !engine.cache_order_.capacity() && !engine.cache_parents_.capacity();
    }
    static void MoveFirstToHidden(Engine& engine, int hidden) {
        const auto node = engine.NodeAt(2);
        const std::wstring name(engine.NameOf(2));
        engine.ChildMapRemove(node.parent, name, 2);
        auto& patch = engine.patches_[2];
        patch.parent = hidden; patch.flags = node.flags; patch.has_meta = true;
        engine.ChildMapAdd(hidden, name, 2);
        engine.InvalidateFilterLocked();
    }
};
}
namespace {
using namespace pulse::index;
bool Same(const SearchResult& a, const SearchResult& b) {
    return a.total == b.total && a.partial == b.partial && a.error == b.error &&
        a.unchecked_dirs == b.unchecked_dirs &&
        std::equal(a.hits.begin(), a.hits.end(), b.hits.begin(), b.hits.end(), [](const Hit& x, const Hit& y) {
            return x.path == y.path && x.name == y.name && x.size == y.size && x.mtime == y.mtime && x.is_dir == y.is_dir;
        });
}
struct Visibility : DirVisibility {
    int hidden = -1;
    int state = 0;
    bool top = false;
    std::atomic<uint32_t>* cancel = nullptr;
    int State(int32_t dir) const override {
        if (cancel) cancel->store(2);
        return dir == hidden ? state : 1;
    }
    bool TopFirst() const override { return top; }
};
bool CachedEqualsCold(Engine& engine, const Query& q, const DirVisibility* visibility = nullptr) {
    const auto cached = engine.Search(q, nullptr, 0, visibility);
    EngineTestAccess::Cold(engine);
    const auto cold = engine.Search(q, nullptr, 0, visibility);
    return Same(cached, cold);
}
void Regression(Engine& engine, int files) {
    Query q; q.needle = L"match"; q.rank = false; q.limit = 17;
    Query full_query = q; full_query.limit = static_cast<size_t>(files);
    const auto full_result = engine.Search(full_query);
    bool slices = full_result.hits.size() == static_cast<size_t>(files);
    for (bool descending : {false, true}) {
        auto ordered = full_result.hits;
        if (descending) std::reverse(ordered.begin(), ordered.end());
        for (size_t offset : {size_t{0}, size_t{13}, static_cast<size_t>(files - 3), static_cast<size_t>(files + 5), SIZE_MAX}) {
            for (size_t limit : {size_t{0}, size_t{1}, size_t{48}, static_cast<size_t>(files + 5)}) {
                Query page = q; page.sort_desc = descending; page.offset = offset; page.limit = limit;
                SearchResult expected; expected.total = full_result.total;
                const size_t begin = (std::min)(offset, ordered.size());
                const size_t end = begin + (std::min)(limit, ordered.size() - begin);
                expected.hits.assign(ordered.begin() + begin, ordered.begin() + end);
                slices &= Same(engine.Search(page), expected);
            }
        }
    }
    Check(slices, "Index ascending/descending pages equal independent full-order slices including SIZE_MAX offset");
    if (files > 16384 && slices) {
        bool deep = true;
        std::vector<size_t> order(full_result.hits.size());
        // The generated names have a fixed-width increasing number. Every third
        // name has a shorter Chinese suffix and ranks ahead of the longer ones.
        for (auto sort : {ResultSort::Index, ResultSort::Size, ResultSort::Mtime}) {
            std::iota(order.begin(), order.end(), size_t{0});
            const auto key = [&](size_t i) {
                if (sort == ResultSort::Index) return uint64_t(i % 3 != 0);
                return sort == ResultSort::Size ? full_result.hits[i].size : full_result.hits[i].mtime;
            };
            std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return key(a) < key(b); });
            for (bool reverse : {false, true}) {
                if (reverse) std::reverse(order.begin(), order.end());
                for (int pos : {8189, 8192, files / 2 - 4, files / 2 + 1, files - 44, files - 1}) {
                    Query page = q;
                    page.rank = sort == ResultSort::Index;
                    page.sort = sort;
                    page.sort_desc = reverse;
                    page.offset = static_cast<size_t>(pos);
                    SearchResult expected;
                    expected.total = order.size();
                    for (size_t i = page.offset; i < order.size() && expected.hits.size() < page.limit; ++i)
                        expected.hits.push_back(full_result.hits[order[i]]);
                    deep &= Same(engine.Search(page), expected);
                }
                if (sort == ResultSort::Index) break;
            }
        }
        Check(deep, "deep pages equal stable independent ranks and numeric sorts on both sides of half");
    }
    bool pages = true;
    for (auto sort : {ResultSort::Index, ResultSort::Name, ResultSort::Size, ResultSort::Mtime}) {
        for (bool descending : {false, true}) {
            q.sort = sort; q.sort_desc = descending;
            for (size_t offset : {size_t{0}, size_t{13}, static_cast<size_t>(files - 3), static_cast<size_t>(files + 5)}) {
                q.offset = offset;
                pages &= CachedEqualsCold(engine, q);
            }
        }
    }
    Check(pages, "cached page matches cold across all sort directions first middle tail beyond end");
    q.offset = 0; q.limit = 0;
    Check(CachedEqualsCold(engine, q) && engine.Search(q).total == static_cast<size_t>(files), "count-only cached query preserves exact total");
    q.limit = 17; q.rank = true; q.offset = 11;
    bool ranking = CachedEqualsCold(engine, q);
    q.needle = L"m"; ranking &= CachedEqualsCold(engine, q);
    q.needle = L"match_000"; ranking &= CachedEqualsCold(engine, q);
    Check(ranking, "ranked single-character and narrowed cached pages equal cold");
    q.needle = L"match"; q.rank = false; q.sort = ResultSort::Index; q.sort_desc = false; q.offset = 0;
    Visibility restricted; restricted.hidden = files / 2 + 2;
    Check(CachedEqualsCold(engine, q, &restricted) && engine.Search(q, nullptr, 0, &restricted).total == static_cast<size_t>(files / 2), "caller filtering excludes hidden folder");
    Check(engine.Search(q).total == static_cast<size_t>(files), "restricted caller never contaminates shared match cache");
    restricted.state = -1;
    const auto unknown = engine.Search(q, nullptr, 0, &restricted);
    Check(unknown.hits.empty() && !unknown.unchecked_dirs.empty() && CachedEqualsCold(engine, q, &restricted), "unknown permission discovery preserved on exact cache");
    q.rank = true; restricted.top = true;
    Check(CachedEqualsCold(engine, q, &restricted), "ranked TopFirst permission discovery equals cold");
    std::atomic<uint32_t> latest{2};
    Check(engine.Search(q, &latest, 1).hits.empty(), "already cancelled exact query returns no hits");
    latest.store(1); restricted.state = 1; restricted.cancel = &latest;
    Check(engine.Search(q, &latest, 1, &restricted).hits.empty(), "cancellation during caller filtering/ranking returns no hits");
    restricted.cancel = nullptr;
    Check(CachedEqualsCold(engine, q), "cancelled query does not corrupt subsequent cache");
    q.rank = false; q.path_prefix = L"C:\\Allowed";
    const auto before_move = engine.Search(q);
    EngineTestAccess::MoveFirstToHidden(engine, files / 2 + 2);
    const auto after_move = engine.Search(q);
    Check(before_move.total == after_move.total + 1 && CachedEqualsCold(engine, q), "same universe parent move invalidates cached scope");
    engine.AddForTest(L"C:\\Allowed\\match_new.txt", L"match_new.txt", false, 4321);
    Check(engine.Search(q).total == before_move.total && CachedEqualsCold(engine, q), "live appended file invalidates exact cached page");
    q.path_prefix.clear(); q.needle = L"no_such_match_xyz";
    Check(CachedEqualsCold(engine, q) && engine.Search(q).total == 0, "empty match cache");
    q.needle.clear(); q.folders_only = true;
    Check(CachedEqualsCold(engine, q), "folder-only cache scope independent from files");
}
uint64_t Hash(const SearchResult& result) {
    uint64_t hash = result.total;
    for (const auto& hit : result.hits) for (wchar_t ch : hit.path) hash = (hash ^ ch) * 1099511628211ull;
    return hash;
}
#include "index_search_properties.inl"
#include "index_result_properties.inl"

void Performance(Engine& engine, int files) {
    for (const auto* mode : {"count", "index", "index_desc", "name", "rank"}) {
        Query q; q.needle = L"match"; q.rank = std::string_view(mode) == "rank";
        q.sort = std::string_view(mode) == "name" ? ResultSort::Name : ResultSort::Index;
        q.sort_desc = std::string_view(mode) == "index_desc";
        q.limit = std::string_view(mode) == "count" ? 0 : 48;
        const auto warm = engine.Search(q);
        Check(warm.total == static_cast<size_t>(files), "performance corpus total");
        const size_t cached_bytes = EngineTestAccess::CachedBytes(engine);
        allocation_calls = allocation_bytes = 0;
        count_allocations = true;
        const auto start = std::chrono::steady_clock::now();
        uint64_t checksum = 0;
        constexpr int iterations = 40;
        for (int i = 0; i < iterations; ++i) {
            q.offset = static_cast<size_t>((i % 7) * 48);
            const auto result = engine.Search(q);
            checksum ^= Hash(result) + static_cast<uint64_t>(i);
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        count_allocations = false;
        std::printf("files=%d dense=%d cache_bytes=%zu mode=%s pages=%d ms=%.3f allocs=%zu bytes=%zu checksum=%llu\n",
            files, EngineTestAccess::Dense(engine), cached_bytes, mode, iterations, ms,
            allocation_calls, allocation_bytes, static_cast<unsigned long long>(checksum));
        Check(CachedEqualsCold(engine, q), "performance last page equals cold result");
    }
}
}
void* operator new(size_t bytes) {
    if (bytes >= 32768 && measuring_scan.load(std::memory_order_relaxed))
        large_scan_bytes.fetch_add(bytes, std::memory_order_relaxed);
    if (count_allocations) { ++allocation_calls; allocation_bytes += bytes; }
    if (void* p = std::malloc(bytes ? bytes : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](size_t bytes) { return ::operator new(bytes); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }
int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    if (argc == 3 && std::string_view(argv[1]) == "--replay-profile")
        return EngineTestAccess::ReplayProfile(argv[2]);
    const bool perf = argc > 1 && std::string_view(argv[1]) == "--perf";
    const bool matrix = argc > 1 && std::string_view(argv[1]) == "--matrix";
    const bool rows = argc > 1 && std::string_view(argv[1]) == "--rows";
    const bool cycle = argc > 1 && std::string_view(argv[1]) == "--attribute-cycle";
    const bool replay = argc > 1 && std::string_view(argv[1]) == "--attribute-replay";
    if (argc > 1 && std::string_view(argv[1]) == "--properties") {
        SearchProperties();
        CheckPatchStorage();
        std::printf("Failures: %d\n", failures);
        return failures ? 1 : 0;
    }
    const auto root = fs::absolute(fs::path(L"bench_data") /
        (L"match_cache_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64())));
    if (!fs::create_directory(root)) return 2;
    for (int files : replay ? std::vector<int>{4096} : cycle ? std::vector<int>{240000} :
                     rows ? std::vector<int>{65536} : matrix ? std::vector<int>{262144} :
                     perf ? std::vector<int>{50000, 200000} : std::vector<int>{4096, 70000}) {
        pulse::index::Engine engine;
        const auto start = std::chrono::steady_clock::now();
        const bool ready = pulse::index::EngineTestAccess::Fixture(engine, (root / (std::to_wstring(files) + L".bin")).wstring(), files);
        if (matrix) std::printf("files=%d build_map_pinyin_ms=%.3f\n", files,
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        Check(ready, "owned mapped index fixture ready with pinyin settled, no service");
        if (ready) {
            if (replay) EngineTestAccess::AttributeReplay(engine, root.wstring());
            else if (cycle) EngineTestAccess::AttributeCycle(engine, files);
            else if (rows) ResultPages(engine, files);
            else if (matrix) MeasureSearch(engine, files);
            else if (perf) Performance(engine, files);
            else Regression(engine, files);
        }
    }
    std::error_code error;
    fs::remove_all(root, error);
    Check(!error && !fs::exists(root), "owned mapped fixtures cleaned up");
    std::printf("Failures: %d\n", failures);
    return failures ? 1 : 0;
}
