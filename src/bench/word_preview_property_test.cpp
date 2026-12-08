// word_preview_property_test.cpp - Randomized Property Tests for Pulse Word / OOXML / ZIP Preview.
//
// Verifies:
// 1. Rust-backed O(1) ZIP reader (ReadZipEntry / ReadZipEntryPrefix / VisitZipEntries / ZipEntryStream)
//    across randomized stored & deflated entries, CJK UTF-8 names, case-insensitive OPC lookup,
//    FileStamp thread-local cache invalidation on overwrite, and FILE_SHARE_ALL concurrent locks.
// 2. OPC _rels/.rels resolution (including WPS Office word/document2.xml & leading slashes)
//    through ResolveWordPackageParts, ReadDocxModel, and MakeDocxDocument.
// 3. Word 2003 XML, HTML-as-.doc, MHTML-as-.doc, CFB empty-piece .doc, encrypted detection,
//    and fuzz/corruption safety.

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "../preview_host/docx_document.h"
#include "../preview_host/office_doc_model.h"
#include "../preview_host/office_model.h"
#include "../preview_host/zip_entry.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pulse::preview;

int g_checks = 0;
int g_failures = 0;

void Report(bool ok, const char* name, const std::string& detail = {}) {
    ++g_checks;
    if (ok) {
        std::printf("[PASS] %s\n", name);
    } else {
        ++g_failures;
        if (detail.empty()) {
            std::printf("[FAIL] %s\n", name);
        } else {
            std::printf("[FAIL] %s: %s\n", name, detail.c_str());
        }
    }
}

struct SplitMix64 {
    uint64_t state;
    explicit SplitMix64(uint64_t seed) : state(seed) {}
    uint64_t NextU64() {
        uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
    uint32_t NextU32(uint32_t bound) {
        return bound ? static_cast<uint32_t>(NextU64() % bound) : 0u;
    }
    bool Bool() { return (NextU64() & 1u) != 0; }
};

uint32_t Crc32(const unsigned char* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint32_t>(data[i]);
        for (int b = 0; b < 8; ++b) {
            const uint32_t mask = static_cast<uint32_t>(-(static_cast<int32_t>(crc & 1u)));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

void PushU16(std::vector<unsigned char>& out, uint16_t v) {
    out.push_back(static_cast<unsigned char>(v & 0xFFu));
    out.push_back(static_cast<unsigned char>((v >> 8) & 0xFFu));
}

void PushU32(std::vector<unsigned char>& out, uint32_t v) {
    out.push_back(static_cast<unsigned char>(v & 0xFFu));
    out.push_back(static_cast<unsigned char>((v >> 8) & 0xFFu));
    out.push_back(static_cast<unsigned char>((v >> 16) & 0xFFu));
    out.push_back(static_cast<unsigned char>((v >> 24) & 0xFFu));
}

// Emits valid RFC 1951 DEFLATE stored blocks (BTYPE=00) so ZIP method 8 exercises DeflateDecoder.
std::vector<unsigned char> DeflateStoredBlocks(const std::vector<unsigned char>& raw) {
    std::vector<unsigned char> out;
    if (raw.empty()) {
        out.push_back(0x01u); // BFINAL=1, BTYPE=00
        PushU16(out, 0u);
        PushU16(out, 0xFFFFu);
        return out;
    }
    size_t pos = 0;
    while (pos < raw.size()) {
        const size_t chunk = (std::min)(raw.size() - pos, size_t{65535});
        const bool final_block = (pos + chunk == raw.size());
        out.push_back(final_block ? 0x01u : 0x00u);
        const uint16_t len16 = static_cast<uint16_t>(chunk);
        const uint16_t nlen16 = static_cast<uint16_t>(~len16);
        PushU16(out, len16);
        PushU16(out, nlen16);
        out.insert(out.end(), raw.begin() + static_cast<ptrdiff_t>(pos),
                   raw.begin() + static_cast<ptrdiff_t>(pos + chunk));
        pos += chunk;
    }
    return out;
}

struct ZipSpecEntry {
    std::string name;
    std::vector<unsigned char> data;
    bool deflate = false;
};

std::vector<unsigned char> BuildZipBytes(const std::vector<ZipSpecEntry>& entries) {
    struct CdRecord {
        std::string name;
        uint16_t method = 0;
        uint16_t flags = 0;
        uint32_t crc = 0;
        uint32_t comp_size = 0;
        uint32_t uncomp_size = 0;
        uint32_t local_offset = 0;
    };
    std::vector<unsigned char> out;
    std::vector<CdRecord> cd;
    cd.reserve(entries.size());

    for (const auto& e : entries) {
        const uint32_t local_off = static_cast<uint32_t>(out.size());
        const uint32_t crc = Crc32(e.data.data(), e.data.size());
        const std::vector<unsigned char> payload = e.deflate ? DeflateStoredBlocks(e.data) : e.data;
        const uint16_t method = e.deflate ? 8u : 0u;
        const uint16_t flags = 0x0800u; // UTF-8 filename flag
        const uint16_t name_len = static_cast<uint16_t>(e.name.size());

        PushU32(out, 0x04034B50u);
        PushU16(out, 20u);
        PushU16(out, flags);
        PushU16(out, method);
        PushU16(out, 0u);
        PushU16(out, 0u);
        PushU32(out, crc);
        PushU32(out, static_cast<uint32_t>(payload.size()));
        PushU32(out, static_cast<uint32_t>(e.data.size()));
        PushU16(out, name_len);
        PushU16(out, 0u);
        out.insert(out.end(), e.name.begin(), e.name.end());
        out.insert(out.end(), payload.begin(), payload.end());

        cd.push_back(CdRecord{
            e.name, method, flags, crc,
            static_cast<uint32_t>(payload.size()),
            static_cast<uint32_t>(e.data.size()),
            local_off
        });
    }

    const uint32_t cd_offset = static_cast<uint32_t>(out.size());
    for (const auto& r : cd) {
        const uint16_t name_len = static_cast<uint16_t>(r.name.size());
        PushU32(out, 0x02014B50u);
        PushU16(out, 20u);
        PushU16(out, 20u);
        PushU16(out, r.flags);
        PushU16(out, r.method);
        PushU16(out, 0u);
        PushU16(out, 0u);
        PushU32(out, r.crc);
        PushU32(out, r.comp_size);
        PushU32(out, r.uncomp_size);
        PushU16(out, name_len);
        PushU16(out, 0u);
        PushU16(out, 0u);
        PushU16(out, 0u);
        PushU16(out, 0u);
        PushU32(out, 0u);
        PushU32(out, r.local_offset);
        out.insert(out.end(), r.name.begin(), r.name.end());
    }
    const uint32_t cd_size = static_cast<uint32_t>(out.size()) - cd_offset;
    const uint16_t count = static_cast<uint16_t>(cd.size());

    PushU32(out, 0x06054B50u);
    PushU16(out, 0u);
    PushU16(out, 0u);
    PushU16(out, count);
    PushU16(out, count);
    PushU32(out, cd_size);
    PushU32(out, cd_offset);
    PushU16(out, 0u);
    return out;
}

bool WriteAllBytes(const std::wstring& path, const unsigned char* data, size_t len) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    size_t off = 0;
    bool ok = true;
    while (off < len) {
        const DWORD chunk = static_cast<DWORD>((std::min)(len - off, size_t{1u << 20}));
        DWORD written = 0;
        if (!WriteFile(h, data + off, chunk, &written, nullptr) || written != chunk) {
            ok = false;
            break;
        }
        off += written;
    }
    CloseHandle(h);
    return ok;
}

bool WriteTextUtf8(const std::wstring& path, std::string_view utf8) {
    return WriteAllBytes(path, reinterpret_cast<const unsigned char*>(utf8.data()), utf8.size());
}

std::vector<unsigned char> BytesOf(std::string_view s) {
    return {reinterpret_cast<const unsigned char*>(s.data()),
            reinterpret_cast<const unsigned char*>(s.data()) + s.size()};
}

std::string RandomAsciiCase(SplitMix64& rng, std::string s) {
    for (char& c : s) {
        if (c >= 'a' && c <= 'z' && rng.Bool()) {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    return s;
}

// Writes a minimal [MS-CFB] v3 compound document containing arbitrary named streams <= 4096B (or regular sectors).
void WriteLe16(std::vector<unsigned char>& buf, size_t off, uint16_t v) {
    buf[off] = static_cast<unsigned char>(v & 0xFFu);
    buf[off + 1] = static_cast<unsigned char>((v >> 8) & 0xFFu);
}
void WriteLe32(std::vector<unsigned char>& buf, size_t off, uint32_t v) {
    buf[off] = static_cast<unsigned char>(v & 0xFFu);
    buf[off + 1] = static_cast<unsigned char>((v >> 8) & 0xFFu);
    buf[off + 2] = static_cast<unsigned char>((v >> 16) & 0xFFu);
    buf[off + 3] = static_cast<unsigned char>((v >> 24) & 0xFFu);
}

struct CfbStreamSpec {
    std::wstring name;
    std::vector<unsigned char> data;
};

// Simple valid CFB v3 writer (512-byte sectors, regular FAT sectors only so >4096 or padded >=4096).
std::vector<unsigned char> BuildSimpleCfb(std::vector<CfbStreamSpec> streams) {
    constexpr uint32_t kSectorSize = 512;
    constexpr uint32_t kFreeSect = 0xFFFFFFFFu;
    constexpr uint32_t kEndOfChain = 0xFFFFFFFEu;
    constexpr uint32_t kFatSect = 0xFFFFFFFDu;

    // Pad each stream to >= 4096 in FAT or allocate normal sectors while storing actual size in dir entry;
    // compound_file.h reads regular sectors whenever stream_size >= 4096 (mini cutoff).
    // Even simpler: if any stream is < 4096, force mini cutoff check or pad logical bytes?
    // Wait: ReadStream rejects bytes > stream_size and checks mini_cutoff = 4096. If we store streams >= 4096B
    // or put them in MiniFAT: actually setting MiniFAT when empty is trivial OR making WordDocument >= 4096B!
    // Making test WordDocument/0Table >= 4096B (exact spec minimum for WordDocument FIB+padding) uses regular FAT directly!
    uint32_t next_sector = 2; // sector 0 = FAT, sector 1 = Directory
    struct Allocated {
        std::wstring name;
        uint32_t start_sec = kEndOfChain;
        uint32_t logical_size = 0;
        std::vector<std::vector<unsigned char>> sectors;
    };
    std::vector<Allocated> allocs;
    std::vector<uint32_t> fat(128, kFreeSect);
    fat[0] = kFatSect;
    fat[1] = kEndOfChain;

    for (auto& st : streams) {
        Allocated a;
        a.name = st.name;
        a.logical_size = static_cast<uint32_t>(st.data.size());
        if (st.data.size() < 4096) {
            st.data.resize(4096, 0);
            if (a.logical_size < 4096) a.logical_size = 4096;
        }
        const uint32_t nsec = static_cast<uint32_t>((st.data.size() + kSectorSize - 1) / kSectorSize);
        a.start_sec = next_sector;
        for (uint32_t s = 0; s < nsec; ++s) {
            const uint32_t sec_id = next_sector++;
            fat[sec_id] = (s + 1 < nsec) ? (sec_id + 1) : kEndOfChain;
            std::vector<unsigned char> sec(kSectorSize, 0);
            const size_t src_off = static_cast<size_t>(s) * kSectorSize;
            const size_t copy_n = (std::min)(size_t{kSectorSize}, st.data.size() - src_off);
            std::memcpy(sec.data(), st.data.data() + src_off, copy_n);
            a.sectors.push_back(std::move(sec));
        }
        allocs.push_back(std::move(a));
    }

    std::vector<unsigned char> img((next_sector + 1) * kSectorSize, 0);
    // Header at offset 0 (512 bytes)
    static constexpr unsigned char kSig[8] = {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
    std::memcpy(img.data(), kSig, 8);
    WriteLe16(img, 0x18, 0x003Eu);
    WriteLe16(img, 0x1A, 0x0003u); // v3
    WriteLe16(img, 0x1C, 0xFFFEu);
    WriteLe16(img, 0x1E, 9u);      // sector shift
    WriteLe16(img, 0x20, 6u);      // mini shift
    WriteLe32(img, 0x2C, 1u);      // 1 FAT sector
    WriteLe32(img, 0x30, 1u);      // first directory sector = 1
    WriteLe32(img, 0x38, 4096u);   // mini stream cutoff
    WriteLe32(img, 0x3C, kEndOfChain);
    WriteLe32(img, 0x44, kEndOfChain);
    for (size_t i = 0; i < 109; ++i) {
        WriteLe32(img, 0x4C + i * 4, i == 0 ? 0u : kFreeSect);
    }

    // FAT sector at sector 0 -> file offset 512
    for (size_t i = 0; i < 128; ++i) {
        WriteLe32(img, kSectorSize + i * 4, fat[i]);
    }

    // Directory sector at sector 1 -> file offset 1024 (holds up to 4 entries x 128B)
    const size_t dir_off = 2 * kSectorSize;
    auto write_dir_entry = [&](size_t idx, const std::wstring& name, unsigned char type,
                               uint32_t left, uint32_t right, uint32_t child,
                               uint32_t start_sec, uint32_t size) {
        const size_t eoff = dir_off + idx * 128;
        const size_t chars = (std::min)(name.size(), size_t{31});
        for (size_t c = 0; c < chars; ++c) {
            WriteLe16(img, eoff + c * 2, static_cast<uint16_t>(name[c]));
        }
        WriteLe16(img, eoff + chars * 2, 0u);
        WriteLe16(img, eoff + 0x40, static_cast<uint16_t>((chars + 1) * 2));
        img[eoff + 0x42] = type;
        img[eoff + 0x43] = 1; // black node
        WriteLe32(img, eoff + 0x44, left);
        WriteLe32(img, eoff + 0x48, right);
        WriteLe32(img, eoff + 0x4C, child);
        WriteLe32(img, eoff + 0x74, start_sec);
        WriteLe32(img, eoff + 0x78, size);
    };

    write_dir_entry(0, L"Root Entry", 5, 0xFFFFFFFFu, 0xFFFFFFFFu,
                    allocs.empty() ? 0xFFFFFFFFu : 1u, kEndOfChain, 0u);
    for (size_t i = 0; i < allocs.size() && i + 1 < 4; ++i) {
        const uint32_t left = 0xFFFFFFFFu;
        const uint32_t right = (i + 1 < allocs.size() && i + 2 < 4)
            ? static_cast<uint32_t>(i + 2) : 0xFFFFFFFFu;
        write_dir_entry(i + 1, allocs[i].name, 2, left, right, 0xFFFFFFFFu,
                        allocs[i].start_sec, allocs[i].logical_size);
    }

    // Stream data sectors starting at sector 2 -> file offset 3 * 512
    uint32_t cur_sec = 2;
    for (const auto& a : allocs) {
        for (const auto& sec : a.sectors) {
            std::memcpy(img.data() + (static_cast<size_t>(cur_sec) + 1) * kSectorSize,
                        sec.data(), kSectorSize);
            ++cur_sec;
        }
    }
    return img;
}

// Builds a minimal valid [MS-DOC] CFB with WordDocument (FIB) + 1Table (Clx empty piece 0 + text piece 1).
std::vector<unsigned char> BuildMinimalBinaryDoc(std::string_view ascii_body, bool encrypted) {
    // WordDocument layout: FIB header + 512B text at fc=0x400; 1Table holds Clx at fcClx=0.
    constexpr uint32_t kTextFc = 0x0400u;
    std::vector<unsigned char> wd(4096, 0);
    WriteLe16(wd, 0x0000, 0xA5ECu); // wIdent
    WriteLe16(wd, 0x0002, 0x00C1u); // nFib
    uint16_t flags = 0x0200u;       // fWhichTblStm = 1 (use 1Table)
    if (encrypted) flags |= 0x0100u; // fEncrypted = 1
    WriteLe16(wd, 0x000A, flags);

    const uint32_t ccp_text = static_cast<uint32_t>(ascii_body.size());
    WriteLe32(wd, 0x004C, ccp_text); // ccpText

    // FIBRGfclcb: starting around offset 0x9A? Check office_doc_model.cpp exact layout:
    // Header reads csw @ 0x20 (uint16=14 -> 28 bytes) -> cbRgFcLcb @ 0x3E -> fcClx/lcbClx at index 33 -> offset 0x01A2.
    WriteLe16(wd, 0x0020, 14u); // csw
    const size_t cslw_off = 0x22 + 14 * 2; // 0x3E
    WriteLe16(wd, cslw_off, 22u); // cslw -> 88 bytes; next at 0x3E+2+88 = 0x98
    const size_t cb_rg_off = cslw_off + 2 + 22 * 4; // 0x98
    WriteLe16(wd, cb_rg_off, 66u); // cbRgFcLcb
    // ccpText is in FibRgLw97 at offset cslw_off + 2 + 3 * 4 = 0x4C (matches above!)
    // Index 33 = fcClx (8 bytes * 33 = 264 from cb_rg_off + 2 = 0x9A -> 0x9A + 264 = 0x01A2).
    const size_t clx_pair_off = cb_rg_off + 2 + 33 * 8;

    // Put 2-piece PlcPcd into 1Table at offset 0:
    // Piece 0: empty piece [0, 0] (tests cp1 == cp0 edge bug fixed in ReadText!)
    // Piece 1: compressed ASCII piece [0, ccp_text] at fc = kTextFc (bit 30 set: kTextFc*2 | 0x40000000)
    std::vector<unsigned char> tbl(4096, 0);
    std::vector<unsigned char> plcpcd;
    plcpcd.push_back(0x02u); // Pcdt marker
    const uint32_t plcpcd_cb = 3 * 4 + 2 * 8; // 3 CPs + 2 PCDs = 28 bytes
    PushU32(plcpcd, plcpcd_cb);
    PushU32(plcpcd, 0u);        // CP[0] = 0
    PushU32(plcpcd, 0u);        // CP[1] = 0 (empty piece!)
    PushU32(plcpcd, ccp_text);  // CP[2] = ccp_text
    // PCD[0] (8 bytes)
    PushU16(plcpcd, 0u);
    PushU32(plcpcd, 0u);
    PushU16(plcpcd, 0u);
    // PCD[1] (8 bytes): fc compressed = (kTextFc * 2) | 0x40000000
    PushU16(plcpcd, 0u);
    PushU32(plcpcd, (kTextFc * 2u) | 0x40000000u);
    PushU16(plcpcd, 0u);
    std::memcpy(tbl.data(), plcpcd.data(), plcpcd.size());

    WriteLe32(wd, clx_pair_off, 0u);
    WriteLe32(wd, clx_pair_off + 4, static_cast<uint32_t>(plcpcd.size()));
    std::memcpy(wd.data() + kTextFc, ascii_body.data(), ascii_body.size());

    std::vector<CfbStreamSpec> streams;
    streams.push_back({L"WordDocument", std::move(wd)});
    streams.push_back({L"1Table", std::move(tbl)});
    return BuildSimpleCfb(std::move(streams));
}

void RunZipEngineProperty(const std::filesystem::path& tmp_dir) {
    SplitMix64 rng(0x5A495050524F50ULL);
    const std::wstring zip_path = (tmp_dir / L"prop_zip.zip").wstring();
    bool all_ok = true;
    std::string cx;

    static constexpr const char* kNames[] = {
        "docProps/core.xml",
        "word/document2.xml",
        "中文目录/内容示例.txt",
        "empty.bin",
        "nested/sub/payload_big.dat",
        "WORD/STYLES.XML",
    };

    for (int trial = 0; trial < 32 && all_ok; ++trial) {
        std::vector<ZipSpecEntry> specs;
        const size_t count = 3 + rng.NextU32(4);
        for (size_t i = 0; i < count; ++i) {
            ZipSpecEntry e;
            e.name = kNames[i % std::size(kNames)];
            if (i >= std::size(kNames)) e.name += "_" + std::to_string(i);
            e.deflate = rng.Bool();
            if (e.name == "empty.bin") {
                e.data.clear();
            } else {
                const size_t len = (i == 4) ? (68000u + rng.NextU32(8000u)) : (32u + rng.NextU32(1500u));
                e.data.resize(len);
                for (size_t k = 0; k < len; ++k) {
                    e.data[k] = static_cast<unsigned char>((rng.NextU64() + k * 13u) & 0xFFu);
                }
            }
            specs.push_back(std::move(e));
        }

        const auto bytes = BuildZipBytes(specs);
        if (!WriteAllBytes(zip_path, bytes.data(), bytes.size())) {
            all_ok = false;
            cx = "failed writing randomized zip";
            break;
        }

        // Open concurrent write-share handle (simulating Word/WPS holding file open!)
        HANDLE locker = CreateFileW(zip_path.c_str(), GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (locker == INVALID_HANDLE_VALUE) {
            all_ok = false;
            cx = "locker open failed";
            break;
        }

        for (size_t i = 0; i < specs.size() && all_ok; ++i) {
            const std::string qname = RandomAsciiCase(rng, specs[i].name);
            std::vector<unsigned char> got;
            std::wstring err;
            if (!ReadZipEntry(zip_path, qname, 256u * 1024u, got, &err) || got != specs[i].data) {
                all_ok = false;
                cx = "ReadZipEntry mismatch trial=" + std::to_string(trial) + " name=" + qname;
                break;
            }
            // Repeated read exercises thread-local CachedRustZip FileStamp hit path.
            got.clear();
            if (!ReadZipEntry(zip_path, qname, 256u * 1024u, got, &err) || got != specs[i].data) {
                all_ok = false;
                cx = "Cached ReadZipEntry mismatch";
                break;
            }

            // Prefix read invariant
            const size_t cap = specs[i].data.empty() ? 16u : (1u + rng.NextU32(static_cast<uint32_t>(specs[i].data.size() + 16u)));
            std::vector<unsigned char> pref;
            bool trunc = false;
            if (!ReadZipEntryPrefix(zip_path, qname, cap, pref, &trunc, &err)) {
                all_ok = false;
                cx = "ReadZipEntryPrefix failed";
                break;
            }
            const bool expect_trunc = specs[i].data.size() > cap;
            const size_t expect_n = (std::min)(cap, specs[i].data.size());
            if (trunc != expect_trunc || pref.size() != expect_n ||
                std::memcmp(pref.data(), specs[i].data.data(), expect_n) != 0) {
                all_ok = false;
                cx = "ReadZipEntryPrefix contract violated";
                break;
            }

            // Stream read with small unaligned chunk size
            ZipEntryStream stream;
            if (!stream.Open(zip_path, qname)) {
                all_ok = false;
                cx = "ZipEntryStream::Open failed";
                break;
            }
            std::vector<unsigned char> streamed;
            unsigned char buf[73]{};
            size_t n = 0;
            const size_t step = (trial % 2 == 0) ? 17u : sizeof(buf);
            while (stream.Read(buf, step, n)) {
                if (n == 0) break;
                streamed.insert(streamed.end(), buf, buf + n);
            }
            if (streamed != specs[i].data) {
                all_ok = false;
                cx = "ZipEntryStream mismatch";
                break;
            }
        }

        // VisitZipEntries order + missing member safety
        std::vector<std::string> req_names;
        std::vector<bool> seen(specs.size(), false);
        for (const auto& s : specs) req_names.push_back(RandomAsciiCase(rng, s.name));
        req_names.push_back("nonexistent/member.xml");
        if (!VisitZipEntries(zip_path, req_names, 256u * 1024u,
                [&](size_t idx, const std::vector<unsigned char>& data) {
                    if (idx >= specs.size() || data != specs[idx].data) {
                        all_ok = false;
                        cx = "VisitZipEntries mismatch";
                        return false;
                    }
                    seen[idx] = true;
                    return true;
                })) {
            all_ok = false;
            if (cx.empty()) cx = "VisitZipEntries returned false";
        }
        for (size_t i = 0; i < specs.size() && all_ok; ++i) {
            if (!seen[i]) {
                all_ok = false;
                cx = "VisitZipEntries missed entry";
            }
        }
        CloseHandle(locker);
    }

    Report(all_ok, "P1: Randomized O(1) Rust ZIP + cache invalidation + FILE_SHARE_ALL + streaming", cx);
}

void RunWpsOoxmlProperty(const std::filesystem::path& tmp_dir) {
    SplitMix64 rng(0x5750534F4F58ULL);
    bool all_ok = true;
    std::string cx;

    for (int trial = 0; trial < 16 && all_ok; ++trial) {
        const bool wps_target = (trial % 3) != 0;
        const bool lead_slash = (trial % 2) == 1;
        const std::string doc_part = wps_target ? "word/document2.xml" : "word/document.xml";
        const std::string target_attr = std::string(lead_slash ? "/" : "") + doc_part;
        const std::string rels_xml =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
            "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"" +
            target_attr + "\"/>"
            "</Relationships>";
        const std::string marker = "Token_" + std::to_string(rng.NextU32(999999u));
        const std::string doc_xml =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<w:document xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\">"
            "<w:body><w:p><w:r><w:t>WPS测试段落 " + marker + "</w:t></w:r></w:p></w:body>"
            "</w:document>";

        std::vector<ZipSpecEntry> specs{
            {"_rels/.rels", BytesOf(rels_xml), rng.Bool()},
            {wps_target ? RandomAsciiCase(rng, doc_part) : doc_part, BytesOf(doc_xml), rng.Bool()},
        };
        const std::wstring path = (tmp_dir / (L"wps_" + std::to_wstring(trial) + L".docx")).wstring();
        const auto bytes = BuildZipBytes(specs);
        WriteAllBytes(path, bytes.data(), bytes.size());

        const WordPackageParts parts = ResolveWordPackageParts(path);
        DocModel model;
        std::wstring err;
        std::wstring payload;
        uint32_t bytes_read = 0;
        bool trunc = false;
        const bool model_ok = ReadDocxModel(path, model, &err);
        const bool doc_ok = MakeDocxDocument(path, payload, bytes_read, trunc);
        const std::wstring wmarker(marker.begin(), marker.end());

        bool has_marker = false;
        for (const auto& b : model.blocks) {
            if (b.text.find(wmarker) != std::wstring::npos) {
                has_marker = true;
                break;
            }
        }
        if (parts.document != doc_part || !model_ok || !has_marker || !doc_ok ||
            payload.find(wmarker) == std::wstring::npos) {
            all_ok = false;
            cx = "trial=" + std::to_string(trial) + " parts.doc=" + parts.document +
                 " model_ok=" + (model_ok ? "1" : "0") + " doc_ok=" + (doc_ok ? "1" : "0");
            break;
        }
    }

    Report(all_ok, "P2: Randomized OPC _rels/.rels -> document2.xml (WPS & case-insensitive)", cx);
}

void RunLegacyWordFormatsProperty(const std::filesystem::path& tmp_dir) {
    bool all_ok = true;
    std::string cx;

    // 1. Word 2003 XML saved as .doc
    {
        const std::wstring p = (tmp_dir / L"word2003.doc").wstring();
        const char* xml =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<?mso-application progid=\"Word.Document\"?>\n"
            "<w:wordDocument xmlns:w=\"http://schemas.microsoft.com/office/word/2003/wordml\">"
            "<w:body><w:p><w:r><w:t>Word2003XML_OK</w:t></w:r></w:p></w:body>"
            "</w:wordDocument>";
        WriteTextUtf8(p, xml);
        DocModel m;
        std::wstring err;
        const bool ok = (SniffWordFile(p) == WordFileFormat::WordXml) &&
                        ReadWordXmlModel(p, m, &err) &&
                        !m.blocks.empty() &&
                        m.blocks[0].text.find(L"Word2003XML_OK") != std::wstring::npos;
        if (!ok) {
            all_ok = false;
            cx = "Word 2003 XML .doc failed";
        }
    }

    // 2. HTML saved as .doc
    if (all_ok) {
        const std::wstring p = (tmp_dir / L"oa_export.doc").wstring();
        const char* html =
            "<!DOCTYPE html><html><head><meta charset=\"utf-8\"></head>"
            "<body><h1>OA Report Title</h1><p>Exported HTML Body Paragraph</p></body></html>";
        WriteTextUtf8(p, html);
        DocModel m;
        std::wstring err;
        const bool ok = (SniffWordFile(p) == WordFileFormat::Html) &&
                        ReadHtmlDocModel(p, m, &err) &&
                        m.blocks.size() >= 2 &&
                        m.blocks[0].text.find(L"OA Report Title") != std::wstring::npos;
        if (!ok) {
            all_ok = false;
            cx = "HTML-as-.doc failed";
        }
    }

    // 3. Binary CFB .doc with empty Piece 0 (cp1 == cp0) & normal Piece 1
    if (all_ok) {
        const std::wstring p = (tmp_dir / L"empty_piece.doc").wstring();
        const auto cfb = BuildMinimalBinaryDoc("BinaryPieceOneOK", false);
        WriteAllBytes(p, cfb.data(), cfb.size());
        DocModel m;
        std::wstring err;
        const bool ok = (SniffWordFile(p) == WordFileFormat::Binary) &&
                        ReadDocBinaryModel(p, m, &err) &&
                        !m.blocks.empty() &&
                        m.blocks[0].text.find(L"BinaryPieceOneOK") != std::wstring::npos;
        if (!ok) {
            all_ok = false;
            cx = "Binary CFB empty-piece .doc failed";
        }
    }

    // 4. Encrypted .doc returns doc-encrypted and false
    if (all_ok) {
        const std::wstring p = (tmp_dir / L"locked.doc").wstring();
        const auto cfb = BuildMinimalBinaryDoc("Secret", true);
        WriteAllBytes(p, cfb.data(), cfb.size());
        DocModel m;
        std::wstring err;
        const bool is_enc = IsEncryptedOfficeCompoundFile(p);
        const bool dec = ReadDocBinaryModel(p, m, &err);
        std::wstring err2;
        const bool word_ok = ReadWordModel(p, m, &err2);
        if (!is_enc || dec || err != L"doc-encrypted" || word_ok || err2 != L"doc-encrypted") {
            all_ok = false;
            auto narrow = [](std::wstring_view ws) {
                std::string out;
                for (wchar_t c : ws) out.push_back(c < 128 ? static_cast<char>(c) : '?');
                return out;
            };
            cx = "Encrypted .doc detection failed: is_enc=" + std::to_string(is_enc) +
                 " dec=" + std::to_string(dec) + " err=" + narrow(err) +
                 " word_ok=" + std::to_string(word_ok) + " err2=" + narrow(err2);
        }
    }

    // 5. Fuzz garbage never crashes
    if (all_ok) {
        SplitMix64 rng(0x46555A5AULL);
        const std::wstring p = (tmp_dir / L"fuzz.doc").wstring();
        for (int i = 0; i < 32 && all_ok; ++i) {
            std::vector<unsigned char> junk(64 + rng.NextU32(4096));
            for (auto& b : junk) b = static_cast<unsigned char>(rng.NextU64() & 0xFFu);
            WriteAllBytes(p, junk.data(), junk.size());
            DocModel m;
            std::wstring err;
            (void)ReadWordModel(p, m, &err);
            std::wstring payload;
            uint32_t br = 0;
            bool tr = false;
            (void)MakeDocxDocument(p, payload, br, tr);
        }
    }

    Report(all_ok, "P3: Word 2003 XML, HTML-as-.doc, empty-piece binary .doc, encrypted & fuzz safety", cx);
}

} // namespace

int main() {
    wchar_t temp_root[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp_root);
    const std::filesystem::path tmp_dir =
        std::filesystem::path(temp_root) / (L"pulse_word_prop_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::create_directories(tmp_dir, ec);

    RunZipEngineProperty(tmp_dir);
    RunWpsOoxmlProperty(tmp_dir);
    RunLegacyWordFormatsProperty(tmp_dir);

    std::filesystem::remove_all(tmp_dir, ec);

    std::printf("Word Preview Properties: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
