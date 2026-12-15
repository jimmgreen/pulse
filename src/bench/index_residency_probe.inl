// Included after EngineTestAccess in index_capacity_test.cpp. No service, MFT,
// user paths or working-set trimming. Run make and each query in separate processes.
namespace pulse::index {
bool EngineTestAccess::Residency(const std::string& mode, const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    constexpr uint32_t count = 160000;
    const auto file = (dir / L"synthetic-residency.bin").wstring();
    const bool ledger = mode == "broad" || mode == "compound" || mode == "size";
    if (!ledger && mode != "make" && mode != "rare" && mode != "absent" && mode != "map-only") return false;
    if (mode == "make" && !fs::create_directory(dir)) return false;  // exclusive fixture
    if (!fs::is_directory(dir)) return false;
    SetEnvironmentVariableW(L"LOCALAPPDATA", dir.c_str());
    SetMachineIndexScope(false);
    SetActiveIndexDirectory(dir.wstring());
    Engine engine;
    if (mode == "make") {
        Engine::Store store;
        for (uint32_t i = 0; i <= count; ++i) {
            const auto name = !i ? std::wstring(L"Q:") :
                (i == 80008 ? L"wqz-" : i % 8 ? L"ledger-" : L"other-") + std::to_wstring(i) + L".txt";
            auto& n = store.nodes.emplace_back();
            n.parent = i ? 0 : -1;
            n.flags = i ? 0 : Engine::kFlagDir;
            n.off = static_cast<uint32_t>(store.pool.size());
            n.len = static_cast<uint16_t>(name.size());
            n.unused = i ? i + 1 : count + 1;
            store.pool.insert(store.pool.end(), name.begin(), name.end());
            store.attrs.emplace_back();
        }
        return engine.WriteIndexFile(file, store, {}, 123456) && MoveFileW((file + L".tmp").c_str(), file.c_str());
    }
    std::unique_ptr<Engine::MappedFile> mapped;
    const auto map_start = std::chrono::steady_clock::now();
    if (!engine.MapIndexFile(file, mapped)) { printf("map=rejected\n"); return false; }
    const auto micros = [](auto start) {
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
    };
    printf("map=accepted map_us=%lld\n", micros(map_start));
    if (mode == "map-only") return true;
    if (mapped->n != count + 1) return false;
    const auto& m = *mapped;
    engine.AdoptMappedLocked(std::move(mapped));
    engine.ready_ = true;
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    if (!si.dwPageSize) return false;
    enum Section { Other, Nodes, Names, Attributes, Prefix1, Prefix2, Count };
    // Charge a page by its first byte. Unaligned section edges (and padding) are
    // approximate; total resident pages for the view are counted exactly once.
    const auto section = [&](const uint8_t* addr) {
        const auto offset = static_cast<size_t>(addr - m.view);
        const auto in = [&](uint64_t off, uint64_t size) {
            return offset >= off && offset - off < size;
        };
        if (in(m.hdr->nodes_off, uint64_t(m.n) * sizeof(Node))) return Nodes;
        if (in(m.hdr->pool_off, m.hdr->pool_chars * sizeof(wchar_t))) return Names;
        if (in(m.hdr->attrs_off, uint64_t(m.n) * sizeof(Attr))) return Attributes;
        // Don't dereference any view page just to determine the posting lengths.
        const auto p1 = reinterpret_cast<const uint8_t*>(m.prefix1_start);
        const auto p2 = reinterpret_cast<const uint8_t*>(m.prefix2_start);
        if (p1 && p2 && p1 < p2) {
            if (addr >= p2 && offset < m.hdr->vols_off) return Prefix2;
            if (addr >= p1 && addr < p2) return Prefix1;
        }
        return Other;
    };
    const auto snapshot = [&](const char* phase) {
        uint64_t pages[Count]{};
        PSAPI_WORKING_SET_EX_INFORMATION chunk[256]{};
        const size_t step = si.dwPageSize;
        const size_t n = (m.size + step - 1) / step;
        for (size_t i = 0; i < n;) {
            const size_t batch = (std::min)(std::size(chunk), n - i);
            for (size_t j = 0; j < batch; ++j)
                chunk[j].VirtualAddress = const_cast<uint8_t*>(m.view + (i + j) * step);
            if (!K32QueryWorkingSetEx(GetCurrentProcess(), chunk, static_cast<DWORD>(batch * sizeof(chunk[0]))))
                return false;
            for (size_t j = 0; j < batch; ++j) if (chunk[j].VirtualAttributes.Valid)
                ++pages[section(m.view + (i + j) * step)];
            i += batch;
        }
        PROCESS_MEMORY_COUNTERS_EX mem{};
        if (!K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem), sizeof(mem))) return false;
        printf("phase=%s view=%zu step=%lu other=%llu nodes=%llu names=%llu attrs=%llu prefix1=%llu prefix2=%llu ws=%zu private_commit=%zu\n",
               phase, m.size, si.dwPageSize, pages[Other], pages[Nodes], pages[Names], pages[Attributes],
               pages[Prefix1], pages[Prefix2], mem.WorkingSetSize, mem.PrivateUsage);
        return true;
    };
    if (!snapshot("mapped") || !snapshot("control")) return false;
    Query q;
    const std::wstring token = ledger ? L"ledger" : mode == "rare" ? L"wqz" : L"zzqzx";
    q.needle = token;
    if (mode == "compound") q.needle += L" ext:txt";
    if (mode == "size") q.needle += L" size:<1";
    q.limit = 16;
    q.rank = false;
    const uint32_t expected = ledger ? count * 7 / 8 : mode == "rare" ? 1u : 0u;
    for (int pass = 0; pass < 2; ++pass) {
        const auto search_start = std::chrono::steady_clock::now();
        const auto result = engine.Search(q);
        printf("search_us=%lld\n", micros(search_start));
        printf("pass=%d total=%zu hits=%zu\n", pass, size_t(result.total), result.hits.size());
        if (result.total != expected || result.hits.size() != (std::min)(uint32_t(q.limit), expected)) return false;
        for (const auto& hit : result.hits) if (hit.path.find(token) == std::wstring::npos) return false;
        if (!snapshot(pass ? "repeat" : "searched")) return false;
    }
    return true;
}
} // namespace pulse::index
