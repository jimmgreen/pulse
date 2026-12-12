// Included in index_match_cache_test.cpp. Exercise the same owned mmap fixture
// as --matrix, with half the files carrying a metadata overlay.
bool CheckResultPaths() {
    std::vector<std::wstring> parts;
    const auto build = [&](int32_t end_parent = -1) {
        const auto n = static_cast<int32_t>(parts.size());
        return BuildCompleteIndexPath(n - 1, n, [&](int32_t id) { return id ? id - 1 : end_parent; },
            [&](int32_t id) -> std::wstring_view { return parts[id]; });
    };
    for (const auto* root : {L"C:", L"\\\\host\\share", L"\\\\host\\share\\"}) {
        parts.assign(1, root);
        std::wstring expected = root;
        if (expected == L"C:") expected += L'\\';
        for (size_t i = 0; i < 80; ++i) {
            if (build() != expected || !build(0).empty() || !build(1000).empty()) return false;
            parts.push_back(L"中文-" + std::to_wstring(i));
            if (expected.back() != L'\\') expected.push_back(L'\\');
            expected += parts.back();
        }
        parts[8].clear();
        if (!build().empty()) return false;
    }
    parts = {L"Q:", std::wstring(32763, L'x')};
    if (build().size() != 32766) return false;
    parts.back().push_back(L'x');
    return build().empty();
}

bool CheckAttributePages() {
    AttributePages<Attr> pages;
    std::unordered_map<uint32_t, Attr> expected;
    auto matches = [&](uint32_t id) {
        const auto* actual = pages.Find(id);
        const auto it = expected.find(id);
        return pages.size() == expected.size() && (it == expected.end() ? !actual :
            actual && actual->size == it->second.size && actual->mtime == it->second.mtime);
    };
    std::mt19937 rng(0xb117u);
    for (uint32_t step = 0; step < 40000; ++step) {
        const uint32_t id = step < 128 ? 4159 - step :
            (step % 7 ? rng() % 8192 : (rng() % 4096) * 4096 + 63);
        if (step >= 128 && rng() % 3 == 0) {
            pages.Erase(id);
            expected.erase(id);
        } else {
            const Attr value{rng(), (uint64_t{rng()} << 32) | rng()};
            pages.Set(id, value);
            expected[id] = value;
        }
        if (!matches(id) || !matches(id ^ 1) || !matches(id ^ 63)) return false;
    }
    while (!expected.empty()) {
        const auto id = expected.begin()->first;
        if (!matches(id)) return false;
        pages.Erase(id);
        expected.erase(id);
        if (!matches(id)) return false;
    }
    return pages.empty() && pages.CapacityBytes() == 0;
}

void CheckPatchStorage() {
    Check(CheckAttributePages(), "attribute page ranks match a map across boundaries, overwrites, erasure and reuse");
    // Striding by 65536 once put 4096 keys in only eight MSVC buckets.
    OverlayMap<int>::Map table;
    table.max_load_factor(2.0f);
    table.rehash(2048);
    for (int i = 0; i < 4096; ++i) table[i * 65536] = i;
    size_t longest = 0;
    for (size_t b = 0; b < table.bucket_count(); ++b)
        longest = (std::max)(longest, table.bucket_size(b));
    std::printf("strided keys=%zu buckets=%zu longest=%zu\n", table.size(), table.bucket_count(), longest);
    Check(longest < 64, "widely separated IDs do not collapse into long bucket chains");

    OverlayMap<int> patches;
    for (int round = 0; round < 5; ++round) {
        auto& first = patches[-7];
        first = round;
        for (int i = 0; i < 8192; ++i) patches[i] = i;
        for (int i = 0; i < 8192; i += 2) patches.erase(i);
        bool fresh = true;
        for (int i = 0; i < 8192; i += 2) fresh &= patches[i] == 0;
        const auto& view = patches;
        const auto it = view.find(-7);
        Check(fresh && it != view.end() && &it->second == &first && first == round,
              "rehash keeps live references and erased slots restart with default values");
        patches.clear();
        Check(view.empty() && view.begin() == view.end() && !view.contains(-7), "reset drops the previous generation");
    }
}

void ResultPages(Engine& engine, int files) {
    using Clock = std::chrono::steady_clock;
    Check(CheckResultPaths(), "complete drive and UNC paths across depths, length limits, holes and cycles");
    EngineTestAccess::PatchRows(engine, files);
    Query q;
    q.needle = L"match";
    q.rank = false;
    q.limit = 0;
    Check(engine.Search(q).total == static_cast<size_t>(files), "all patched and unpatched rows remain visible");
    for (auto sort : {ResultSort::Index, ResultSort::Size, ResultSort::Mtime, ResultSort::Name}) {
        for (size_t limit : {48u, 2048u}) {
            q.limit = limit;
            q.offset = 0;
            q.sort = sort;
            q.sort_desc = limit == 2048;
            for (int phase = 0; phase < 3; ++phase) {
                uint64_t hash = 0;
                const int pages = phase == 0 ? 1 : phase == 1 ? 3 : 4;
                bool ok = true;
                allocation_calls = allocation_bytes = 0;
                count_allocations = true;
                const auto start = Clock::now();
                for (int page = 0; page < pages; ++page) {
                    q.offset = (page + (phase == 1)) * limit;
                    const auto rows = engine.Search(q);
                    ok &= rows.total == static_cast<size_t>(files) && rows.hits.size() == limit;
                    hash = hash * 31 + Hash(rows);
                    for (const auto& hit : rows.hits)
                        hash = hash * 31 + hit.size + 13 * hit.mtime + hit.is_dir;
                }
                const auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
                count_allocations = false;
                std::printf("sort=%d limit=%zu phase=%d us=%lld allocs=%zu bytes=%zu hash=%llu\n",
                    static_cast<int>(sort), limit, phase, us, allocation_calls, allocation_bytes,
                    static_cast<unsigned long long>(hash));
                if (!ok) { Check(false, "all requested pages contain the expected results"); return; }
            }
        }
    }
    Check(true, "all requested pages contain the expected results");
    // Reference generated independently of NodeAt/AttrAt, including >32-bit sizes.
    std::vector<Hit> original;
    for (int i = 0; i < files; ++i) {
        Hit h;
        wchar_t name[64]{};
        swprintf_s(name, L"match_%06d_%ls.txt", i, i % 3 ? L"file" : L"中文");
        h.name = name;
        h.path = (i < files / 2 ? L"C:\\Allowed\\" : L"C:\\Hidden\\") + h.name;
        h.size = i % 2 ? (i * 31) % 9991 : (uint64_t{1} << 48) + (i * 71) % 211;
        h.mtime = (11644473600ull + (i % 2 ? 1700000000u + (i * 17) % 7651 : 1800000000u + i % 173)) * 10000000;
        original.push_back(std::move(h));
    }
    for (auto sort : {ResultSort::Size, ResultSort::Mtime}) {
        for (bool descending : {false, true}) {
            q.sort = sort;
            q.sort_desc = descending;
            auto rows = original;
            std::sort(rows.begin(), rows.end(), [&](const Hit& a, const Hit& b) {
                const auto x = sort == ResultSort::Size ? a.size : a.mtime;
                const auto y = sort == ResultSort::Size ? b.size : b.mtime;
                if (x != y) return descending ? x > y : x < y;
                const int cmp = StrCmpLogicalW(a.name.c_str(), b.name.c_str());
                return descending ? cmp > 0 : cmp < 0;
            });
            bool correct = true;
            q.limit = 97;
            for (const size_t offset : {size_t{0}, size_t{211}, size_t{8150}, rows.size() / 2, rows.size() - 33}) {
                q.offset = offset;
                SearchResult expected;
                expected.total = rows.size();
                expected.hits.assign(rows.begin() + offset, rows.begin() + (std::min)(offset + q.limit, rows.size()));
                correct &= Same(engine.Search(q), expected);
            }
            Check(correct, "cached, boundary, middle and tail pages agree with a full independent sort");
        }
    }
    Check(EngineTestAccess::Trim(engine), "idle trim drops cached sort positions after overlay navigation");
}
