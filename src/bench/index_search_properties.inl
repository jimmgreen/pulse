// Compare each page to a full stable sort of independently constructed records.
// Reuse a single engine across queries to exercise cache keys, not just cold results.
void SearchProperties() {
    for (unsigned seed : {17u, 199u, 20261211u}) {
        std::mt19937 rng(seed);
        Engine engine;
        std::vector<Hit> rows;
        const int population = seed == 199 ? 641 : 113;
        for (int i = 0; i < population; ++i) {
            Hit row;
            row.name = std::wstring(i % 3 ? L"match" : L"中文.match") +
                       std::to_wstring(rng() % 13) + L".txt";
            row.path = L"C:\\p" + std::to_wstring(i) + L"\\" + row.name;
            row.size = 1 + rng() % 5;
            row.mtime = (11644473600ull + 1700000000 + rng() % 7) * 10000000;
            row.is_dir = i % 9 == 0;
            engine.AddForTest(row.path, row.name, row.is_dir, row.size, row.mtime);
            rows.push_back(std::move(row));
        }
        const auto compiled = ParseQuery(L"match");
        bool slices = true;
        for (unsigned trial = 0; trial < 384 && slices; ++trial) {
            Query q;
            q.needle = L"match";
            q.rank = (rng() % 5) == 0;
            q.folders_only = (rng() % 7) == 0;
            q.sort = static_cast<ResultSort>(rng() % 4);
            q.sort_desc = rng() % 2 != 0;
            q.offset = trial % 19 ? rng() % (rows.size() + 15) : SIZE_MAX;
            q.limit = rng() % 59;
            auto order = rows;
            if (q.folders_only) std::erase_if(order, [](const Hit& h) { return !h.is_dir; });
            if (q.sort_desc && !q.rank) std::reverse(order.begin(), order.end());
            const auto score = [&](const Hit& h) {
                return RankName(h.name.data(), static_cast<uint32_t>(h.name.size()), h.is_dir, compiled);
            };
            std::stable_sort(order.begin(), order.end(), [&](const Hit& a, const Hit& b) {
                if (q.rank) return score(a) > score(b);
                if (q.sort == ResultSort::Index) return false;
                if (q.sort != ResultSort::Name) {
                    if (a.is_dir != b.is_dir) return a.is_dir;
                    const auto x = q.sort == ResultSort::Size ? a.size : a.mtime;
                    const auto y = q.sort == ResultSort::Size ? b.size : b.mtime;
                    if (x != y) return q.sort_desc ? x > y : x < y;
                }
                const int cmp = StrCmpLogicalW(a.name.c_str(), b.name.c_str());
                return q.sort_desc ? cmp > 0 : cmp < 0;
            });
            SearchResult expected;
            expected.total = order.size();
            const size_t begin = (std::min)(q.offset, expected.total);
            const size_t end = begin + (std::min)(q.limit, expected.total - begin);
            expected.hits.assign(order.begin() + begin, order.begin() + end);
            const auto actual = engine.Search(q);
            slices = Same(actual, expected);
            if (!slices) std::printf("seed=%u trial=%u sort=%u desc=%d rank=%d folders=%d offset=%zu limit=%zu total=%zu/%zu\n",
                seed, trial, static_cast<unsigned>(q.sort), q.sort_desc, q.rank, q.folders_only, q.offset, q.limit,
                actual.total, expected.total);
        }
        Check(slices, "generated pages equal independent stable slices with ties, folders, rank and changing sort");
        Query q;
        q.needle = L"match";
        bool safe = true;
        for (int mode = 0; mode < 4; ++mode) {
            q.rank = mode == 0;
            q.sort = static_cast<ResultSort>(mode);
            q.offset = 2;
            q.limit = rows.size();
            const auto expected = engine.Search(q);
            q.limit = SIZE_MAX;
            safe &= Same(expected, engine.Search(q));
        }
        Check(safe, "SIZE_MAX limit after a nonzero offset never wraps the requested page");
        // Reuse a complete cached order across clients. Polling only the first
        // 256 parents would leak the last row of the larger fixture.
        Visibility changed;
        changed.hidden = EngineTestAccess::Resolve(engine, L"C:\\p" + std::to_wstring(population - 1));
        changed.state = 1;
        q.offset = 0;
        q.limit = 48;
        const auto full = engine.Search(q, nullptr, 0, &changed);
        changed.state = 0;
        const auto denied = engine.Search(q, nullptr, 0, &changed);
        changed.state = -1;
        const auto unknown = engine.Search(q, nullptr, 0, &changed);
        Check(changed.hidden >= 0 && denied.total + 1 == full.total && unknown.hits.empty() &&
              unknown.unchecked_dirs.size() == 1 && unknown.unchecked_dirs.front().first == changed.hidden &&
              Same(engine.Search(q), full), "allowed, denied, unchecked and unrestricted callers cannot share decisions");
        q.rank = true;
        q.limit = 1;
        changed.top = true;
        const auto leader = engine.Search(q);
        bool decisions = leader.hits.size() == 1;
        for (int i = 0; i < population && decisions; i += 17) {
            changed.hidden = EngineTestAccess::Resolve(engine, L"C:\\p" + std::to_wstring(i));
            const auto result = engine.Search(q, nullptr, 0, &changed);
            if (leader.hits.front().path == rows[i].path)
                decisions = result.hits.empty() && result.unchecked_dirs.size() == 1 &&
                            result.unchecked_dirs.front().first == changed.hidden;
            else
                decisions = result.partial && result.total + 1 == rows.size() && result.hits.size() == 1 &&
                            result.hits.front().path == leader.hits.front().path;
        }
        Check(decisions, "TopFirst checks deciding parents and counts only confirmed names");
        q.offset = 1;
        q.limit = SIZE_MAX;
        const auto pending = engine.Search(q, nullptr, 0, &changed);
        Check(pending.hits.empty() && pending.unchecked_dirs.size() == 1 &&
              pending.unchecked_dirs.front().first == changed.hidden,
              "maximum TopFirst window requests each unknown parent without wrapping");
        q.rank = false;
        std::atomic<uint32_t> latest{1};
        Visibility vis;
        vis.cancel = &latest;
        q.limit = 12;
        q.offset = 0;
        const auto cancelled = engine.Search(q, &latest, 1, &vis);
        Check(cancelled.hits.empty() && !cancelled.total && cancelled.unchecked_dirs.empty(),
              "cancellation during unranked permission checks returns no partial answer");
        const auto previous = engine.Search(q);
        Check(EngineTestAccess::Trim(engine) && Same(previous, engine.Search(q)),
              "idle eviction frees the match set and preserves the next page");
        q.sort = ResultSort::Size;
        q.sort_desc = true;
        q.limit = rows.size();
        (void)engine.Search(q);
        engine.AddForTest(rows[1].path, rows[1].name, false, 987654);
        const auto updated = engine.Search(q);
        const auto largest = std::find_if(updated.hits.begin(), updated.hits.end(), [](const Hit& h) { return !h.is_dir; });
        Check(largest != updated.hits.end() && largest->path == rows[1].path && largest->size == 987654 &&
              CachedEqualsCold(engine, q), "same-size universe metadata update invalidates cached ordering");
        // Incomplete filters, exclusions and alternation can broaden as text is typed.
        bool typed = true;
        q.limit = 17;
        for (const auto* pattern : {L"match12", L"!match11", L"size:<10", L"ext:txt;pdf", L"中文 | match2",
                                    L"match*1.txt", L"\"match12.txt\"", L"match size:>2", L"中文.match"}) {
            q.needle.clear();
            for (const wchar_t ch : std::wstring_view(pattern)) {
                q.needle.push_back(ch);
                q.offset = rng() % 11;
                q.rank = rng() % 2 != 0;
                q.path_prefix = rng() % 4 ? L"" : L"C:\\p1";
                typed &= CachedEqualsCold(engine, q);
            }
        }
        Check(typed, "generated typing transitions and scope changes agree with a fresh search");
    }
}

void MeasureSearch(Engine& engine, int files) {
    using Clock = std::chrono::steady_clock;
    Query q;
    q.rank = false;
    q.limit = 0;
    q.needle = L"ext:txt";
    large_scan_bytes = 0;
    measuring_scan = true;
    const auto start = Clock::now();
    const auto count = engine.Search(q);
    const double scan_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    measuring_scan = false;
    std::printf("scan_ms=%.3f large_alloc_bytes=%zu count=%zu\n", scan_ms, large_scan_bytes.load(), count.total);
    Check(count.total == static_cast<size_t>(files), "parallel filter count includes the partial final word");
    q.path_prefix = L"C:\\Hidden";
    const auto scoped = engine.Search(q);
    Check(scoped.total == static_cast<size_t>(files / 2), "unaligned scoped span covers exactly one subtree");
    q.path_prefix.clear();
    q.needle = L"match_119999_";
    q.limit = 3;
    const auto sparse = engine.Search(q);
    std::printf("sparse_bytes=%zu\n", EngineTestAccess::CachedBytes(engine));
    Check(sparse.total == 1 && sparse.hits.size() == 1 && EngineTestAccess::CachedBytes(engine) == sizeof(int32_t) &&
          CachedEqualsCold(engine, q), "rare match retains a single id");
    q.needle = L"match";
    q.limit = 48;
    Visibility allowed;
    for (auto mode : {"name", "size", "mtime", "rank", "index", "caller_rank", "caller_name", "desc_name"}) {
        const std::string_view label(mode);
        q.sort = label.ends_with("name") ? ResultSort::Name : label == "size" ? ResultSort::Size :
                 label == "mtime" ? ResultSort::Mtime : ResultSort::Index;
        q.rank = label.ends_with("rank");
        q.sort_desc = label.starts_with("desc");
        auto* caller = label.starts_with("caller") ? &allowed : nullptr;
        EngineTestAccess::Cold(engine);
        q.offset = 0;
        const auto cold_start = Clock::now();
        const auto first = engine.Search(q, nullptr, 0, caller);
        const auto cold_ms = std::chrono::duration<double, std::milli>(Clock::now() - cold_start).count();
        uint64_t hash = Hash(first);
        bool ok = first.total == static_cast<size_t>(files) && first.hits.size() == q.limit;
        allocation_calls = allocation_bytes = 0;
        count_allocations = true;
        const auto warm_start = Clock::now();
        for (int page = 0; page < 14; ++page) {
            q.offset = (page % 7) * q.limit;
            const auto result = engine.Search(q, nullptr, 0, caller);
            ok &= result.total == first.total && result.hits.size() == q.limit;
            hash = hash * 31 + Hash(result);
        }
        const double warm_ms = std::chrono::duration<double, std::milli>(Clock::now() - warm_start).count();
        count_allocations = false;
        std::printf("mode=%s cold_ms=%.3f pages=14 warm_ms=%.3f bytes=%zu hash=%llu\n",
            mode, cold_ms, warm_ms, allocation_bytes, static_cast<unsigned long long>(hash));
        Check(ok, "all measured pages contain the expected number of rows");
        if (label == "desc_name") {
            q.offset = static_cast<size_t>(files) - 2;
            const auto last = engine.Search(q);
            Check(!first.hits.empty() && first.hits.front().name.starts_with(L"match_262143_") && last.hits.size() == 2 &&
                  last.hits.front().name.starts_with(L"match_000001_") &&
                  last.hits.back().name.starts_with(L"match_000000_"), "descending deep page is the reversed head");
        }
    }
}
