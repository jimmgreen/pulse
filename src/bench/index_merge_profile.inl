// Prepare the snapshot separately so its creation doesn't affect process peaks.
// Each measurement gets a fresh directory under bench_data, never a live cache.
bool EngineTestAccess::MergeProfile(std::string_view mode) {
    namespace fs = std::filesystem;
    const auto root = fs::absolute("bench_data");
    const auto source = root / "merge-source";
    constexpr int files = 120000, extra = 80000;
    constexpr uint64_t generation = 0x100000000ull; // deterministic next generation
    const auto replacement = source / "replacement.txt";
    SetMachineIndexScope(false);
    if (mode == "prepare") {
        if (!fs::create_directory(source)) return false;
        std::ofstream(replacement) << "replacement";
        SetActiveIndexDirectory(source.wstring());
        Engine e;
        Engine::Store store;
        std::vector<Engine::VolState> volumes(3);
        for (int v = 0; v < 3; ++v) {
            auto& vol = volumes[v];
            vol.letter = static_cast<wchar_t>(L'Q' + v);
            vol.volume_id = std::wstring(L"merge-volume-") + vol.letter;
            vol.root_idx = e.AddNodeLocked(store, -1, std::wstring(1, vol.letter) + L":", Engine::kFlagDir);
            vol.first_idx = vol.root_idx;
            vol.item_count = files + 1;
            for (int i = 0; i < files; ++i) {
                wchar_t name[48]{};
                swprintf_s(name, L"entry_%06d_中文.txt", i);
                const int id = e.AddNodeLocked(store, vol.root_idx, name, 0);
                store.attrs[id] = {123, (1ull << 40) + i};
                // Include hard links, out-of-order references and a long equal-key run.
                vol.frn_build.emplace_back(i < 64 ? 99ull : 100ull + files - i, id);
            }
        }
        const auto path = CacheFilePath();
        if (!e.WriteIndexFile(path, store, volumes, generation) ||
            !MoveFileW((path + L".tmp").c_str(), path.c_str())) return false;
        DeltaLog log;
        if (!log.Open(DeltaFilePathForVolume(volumes[2].volume_id), generation)) return false;
        for (int i = 0; i < extra; ++i) {
            const auto id = static_cast<int32_t>(store.nodes.size()) + i;
            log.QueueAdd(id, volumes[2].root_idx, 0, 100, i, L"new_" + std::to_wstring(i), 200000 + i);
            if (i % 4 == 0) log.QueueTomb(id);
        }
        return log.Flush();
    }
    const auto dir = root / ("merge-run-" + std::to_string(GetCurrentProcessId()) +
        "-" + std::to_string(GetTickCount64()));
    if (!fs::create_directory(dir)) return false;
    SetActiveIndexDirectory(source.wstring());
    const auto base = CacheFilePath();
    const auto delta = DeltaFilePathForVolume(L"merge-volume-S");
    SetActiveIndexDirectory(dir.wstring());
    fs::copy_file(base, CacheFilePath());
    fs::copy_file(delta, DeltaFilePathForVolume(L"merge-volume-S"));
    const bool merge = mode == "merge", cancel = mode == "cancel";
    const bool block_write = mode == "write-failure", block_publish = mode == "publish-failure";
    const bool failed = cancel || block_write || block_publish;
    const int target = mode == "first" ? 0 : mode == "last" ? 2 : mode == "append" ? 3 : 1;
    auto verify = [&](Engine& e) {
        if (e.vols_.size() != (target == 3 ? 4u : 3u)) return false;
        for (const auto& v : e.vols_) {
            if (v.root_idx < 0 || v.first_idx != v.root_idx || e.NodeAt(v.root_idx).parent != -1) return false;
            if (!merge && !failed && v.letter == L'Q' + target) {
                if (v.item_count != 2 || e.FindChildLiveLocked(v.root_idx, L"replacement.txt") < 0) return false;
                continue;
            }
            std::vector<int32_t> links;
            e.CollectFrnLocked(v, 99, links);
            const int32_t id = e.FindByFrnLocked(v, 101);
            if (links.size() != 64 || id < 0 || e.NodeAt(id).parent != v.root_idx ||
                e.NameOf(id) != L"entry_119999_中文.txt" || e.AttrAt(id).size != (1ull << 40) + files - 1) return false;
            if (v.letter == L'S' && (e.FindChildLiveLocked(v.root_idx, L"new_79999") < 0 ||
                                    e.FindChildLiveLocked(v.root_idx, L"new_4") >= 0)) return false;
        }
        return true;
    };
    {
        Engine e;
        if (!e.TryLoadCache() || e.LiveCount() != 3 * (files + 1) + extra) return false;
        for (int i = 0; i < 600 && !e.pinyin_ready_; ++i) Sleep(50);
        if (!e.pinyin_ready_) return false;
        if (mode == "duplicate") {
            // Two descriptors for the same old span must leave one replacement.
            auto duplicate = e.vols_.at(1);
            e.vols_.push_back(std::move(duplicate));
        }
        VolumeInfo volume;
        const auto letter = static_cast<wchar_t>(L'Q' + target);
        volume.id = std::wstring(L"merge-volume-") + letter;
        volume.mount_point = std::wstring(1, letter) + L":\\";
        volume.file_system = L"FAT32";
        volume.kind = VolumeKind::Removable;
        volume.backend = VolumeBackend::DirectoryWalk;
        volume.supported = true;
        const auto walk = dir / "walk";
        fs::create_directory(walk);
        fs::copy_file(replacement, walk / "replacement.txt");
        fs::last_write_time(walk / "replacement.txt", fs::last_write_time(replacement));
        e.test_walk_roots_[NormalizeVolumeId(volume.id)] = walk.wstring();
        e.running_ = !cancel;
        const auto old_count = e.indexed_.load();
        HANDLE hold = INVALID_HANDLE_VALUE;
        if (block_write || block_publish) {
            const auto file = CacheFilePath() + (block_write ? L".tmp" : L"");
            hold = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               block_write ? CREATE_NEW : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hold == INVALID_HANDLE_VALUE) return false;
        }
        const auto begin = std::chrono::steady_clock::now();
        if (merge) e.MergeBase(true, "profile");
        const bool rebuilt = !merge && e.RebuildVolume(volume);
        const auto elapsed = std::chrono::steady_clock::now() - begin;
        if (hold != INVALID_HANDLE_VALUE) CloseHandle(hold);
        if (!merge && rebuilt == failed) return false;
        PROCESS_MEMORY_COUNTERS_EX mem{};
        if (!K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem),
                                      sizeof(mem))) return false;
        std::cout << "wall_us=" << std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()
                  << " peak=" << mem.PeakPagefileUsage << " private=" << mem.PrivateUsage
                  << " ws=" << mem.WorkingSetSize << " build_capacity=" << e.build_.nodes.capacity()
                  << " nodes=" << e.LiveCount() << "\n";
        if (e.built_unix_ != generation + !failed || e.merge_failures_ || !verify(e)) return false;
        if (e.building_ || !e.build_vols_.empty() || e.build_.nodes.capacity() ||
            e.build_.pool.capacity() || e.build_.attrs.capacity() || (failed && e.indexed_ != old_count)) return false;
        e.Stop();
    }
    Engine reopened;
    if (!reopened.TryLoadCache() || !verify(reopened)) return false;
    reopened.Stop();
    std::cout << "[PASS] verified live and reopened snapshot in " << dir.filename().string() << "\n";
    return true;
}
