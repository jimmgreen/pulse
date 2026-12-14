// Includes the codec implementation to verify persisted version boundaries directly.
#include "../ui/thumbnail_disk_cache.cpp"
#include <atomic>
#include <cstdio>
#include <fstream>
#include <latch>
#include <thread>

void pulse::ui::ThumbnailCache::SetGridStore(pulse::ui::ThumbnailStore*) {}

static int CheckCompaction(const std::filesystem::path& root) {
    using namespace pulse::ui;
    if (!std::filesystem::create_directories(root)) return 2;
    auto check = [](bool ok, const char* what) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
        return ok;
    };
    MicroThumbPack pack;
    if (!pack.Open(root, false)) return 2;
    std::vector<MicroThumbPack::PendingRecord> batch(256);
    for (auto& rec : batch) {
        rec.mtime = 1;
        rec.file_size = 123;
        rec.thumb.width = rec.thumb.height = rec.thumb.content_width = rec.thumb.content_height = 64;
        rec.thumb.format = kMicroThumbFormatBc3;
        rec.thumb.blocks.resize(4096);
    }
    uint64_t id = 0;
    auto append = [&](int batches) {
        while (batches--) {
            for (auto& rec : batch) {
                rec.identity_hash = ++id;
                std::memcpy(rec.thumb.blocks.data(), &id, sizeof(id));
            }
            if (pack.AppendBatch(batch) != batch.size()) return false;
        }
        return true;
    };
    if (!append(64)) return 2;
    const auto newest = batch.back();
    auto replacement = batch.front();
    replacement.mtime = 2;
    replacement.thumb.blocks.back() = 77;
    if (pack.AppendBatch({replacement}) != 1) return 2;
    const auto before = pack.FileBytes();
    auto valid = [&] {
        MicroThumbData hit;
        return pack.Read(newest.identity_hash, 1, 123, hit) && hit.blocks == newest.thumb.blocks &&
               pack.Read(replacement.identity_hash, 2, 123, hit) && hit.blocks == replacement.thumb.blocks &&
               !pack.Contains(replacement.identity_hash, 1, 123);
    };
    bool pending = false;
    if (!check(before > (64u << 20) && pack.Open(root, false, &pending) && pending &&
               pack.FileBytes() == before && valid(), "large pack serves hits before maintenance")) return 1;

    HANDLE pin = CreateFileW((root / L"micro_v2.pack").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             nullptr, OPEN_EXISTING, 0, nullptr);
    if (pin == INVALID_HANDLE_VALUE) return 2;
    const bool preserved = pack.Compact() && pack.FileBytes() == before && valid();
    CloseHandle(pin);
    if (!check(preserved, "blocked replacement leaves the original offsets readable")) return 1;

    std::latch started(1);
    std::atomic<bool> consistent{true};
    std::jthread reader([&](std::stop_token stop) {
        if (!valid()) consistent = false;
        started.count_down();
        while (!stop.stop_requested() && consistent) {
            if (!valid()) consistent = false;
        }
    });
    started.wait();
    const bool compacted = pack.Compact();
    reader.request_stop();
    reader.join();
    if (!check(compacted && consistent && valid() && !pack.Contains(1, 1, 123) &&
               pack.FileBytes() <= (40u << 20), "concurrent reads never mix offsets across replacement")) return 1;
    if (!check(pack.Open(root, true) && valid() && !pack.AppendBatch(batch),
               "compacted records reopen read-only with the latest payload")) return 1;
    if (!check(pack.Open(root, false) && append(26) && pack.Open(root, false) && valid() &&
               pack.FileBytes() <= (40u << 20), "second compaction preserves append order and recent hits")) return 1;
    return check(pack.Clear() && !pack.EntryCount() && !std::filesystem::exists(root / L"micro_v2.pack"),
                 "clear releases the compacted pack") ? 0 : 1;
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && std::wstring_view(argv[1]) == L"--pack-compaction") return CheckCompaction(argv[2]);
    if (argc != 2) return 2;
    using namespace pulse::ui;
    int failures = 0;
    auto check = [&](bool ok, const char* message) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", message);
        failures += !ok;
    };
    const std::wstring path = L"fixture.png";
    ThumbnailStoreKey key{path, 0, 4, 123, 456};
    StoredThumbnail thumb{};
    thumb.width = thumb.height = 4;
    thumb.pixels.resize(64, 255);
    std::vector<uint8_t> payload;
    check(Encode(thumb, true, payload), "encode current thumbnail");
    EntryHeader header{};
    header.magic = kMagic;
    header.version = 1;
    header.codec = kCodecPng;
    header.width = header.height = 4;
    header.pixels = 4;
    header.modified = 123;
    header.size = 456;
    header.path_chars = static_cast<uint32_t>(key.path.size());
    header.payload_bytes = static_cast<uint32_t>(payload.size());
    const size_t path_bytes = key.path.size() * sizeof(wchar_t);
    std::vector<uint8_t> entry(sizeof(header) + path_bytes + payload.size());
    std::memcpy(entry.data(), &header, sizeof(header));
    std::memcpy(entry.data() + sizeof(header), key.path.data(), path_bytes);
    std::memcpy(entry.data() + sizeof(header) + path_bytes, payload.data(), payload.size());
    StoredThumbnail decoded;
    check(!Decode(entry, key, decoded), "reject version 1 pixel cache");
    header.version = 2;
    std::memcpy(entry.data(), &header, sizeof(header));
    check(Decode(entry, key, decoded) && decoded.pixels == thumb.pixels, "read version 2 pixel cache");

    const std::filesystem::path root = argv[1];
    std::filesystem::create_directories(root);
    MicroThumbPack pack;
    check(pack.Open(root, false), "open new micro pack");
    MicroThumbData micro;
    check(EncodeMicroThumb(thumb.pixels.data(), 4, 4, 16, 4, 4, 4, micro), "encode micro");
    MicroThumbPack::PendingRecord record{};
    record.identity_hash = 7;
    record.mtime = 123;
    record.file_size = 456;
    record.thumb = micro;
    check(pack.AppendBatch({record}) == 1, "write version 2 micro cache");
    pack.Close();
    check(pack.Open(root, true) && pack.Read(7, 123, 456, micro), "reopen version 2 micro cache");
    pack.Close();
    const auto current = root / L"micro_v2.pack";
    {
        std::fstream file(current, std::ios::binary | std::ios::in | std::ios::out);
        uint32_t old_version = 1;
        file.seekp(4);
        file.write(reinterpret_cast<char*>(&old_version), sizeof(old_version));
    }
    check(pack.Open(root, true) && !pack.Read(7, 123, 456, micro), "reject version 1 micro header");
    pack.Close();
    std::printf("failures=%d\n", failures);
    return failures ? 1 : 0;
}
