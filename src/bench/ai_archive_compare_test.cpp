// ai_archive_compare_test.cpp - Tests for Batch 6: archive inspect, Zip-Slip
// guarded non-overwriting extract (System32 archiveint.dll), and folder compare.
#include "../app/ai_archive_tools.h"
#include "../app/zip_compress.h"
#include "../common/utf8_file.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void Check(bool ok, const char* name) {
    if (ok) ++g_pass;
    else {
        ++g_fail;
        std::fprintf(stderr, "[FAIL] %s\n", name);
    }
}

// A hand-made ZIP (stored entries) for names and kinds no writer of ours
// produces: Zip-Slip, device names, duplicates, a Unix symlink, encryption.
struct RawEntry {
    std::string name;
    std::string data;
    uint16_t flags = 0;          // bit 0: encrypted
    uint16_t made_by = 20;       // host in the high byte (3: Unix)
    uint32_t external = 0;
};

uint32_t Crc32(const std::string& d) {
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char b : d) {
        c ^= b;
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

void Put16(std::string& o, uint32_t v) { o.push_back(char(v & 0xFF)); o.push_back(char((v >> 8) & 0xFF)); }
void Put32(std::string& o, uint32_t v) { Put16(o, v & 0xFFFF); Put16(o, v >> 16); }

constexpr uint32_t kDosTime = (3u << 11) | (4u << 5) | 3u;                 // 03:04:06
constexpr uint32_t kDosDate = ((2024u - 1980u) << 9) | (1u << 5) | 2u;    // 2024-01-02

bool WriteRawZip(const std::wstring& path, const std::vector<RawEntry>& entries) {
    std::string out, cd;
    for (const RawEntry& e : entries) {
        const uint32_t offset = static_cast<uint32_t>(out.size());
        const uint32_t crc = Crc32(e.data), size = static_cast<uint32_t>(e.data.size());
        Put32(out, 0x04034b50); Put16(out, 20); Put16(out, e.flags); Put16(out, 0);
        Put16(out, kDosTime); Put16(out, kDosDate); Put32(out, crc); Put32(out, size); Put32(out, size);
        Put16(out, static_cast<uint32_t>(e.name.size())); Put16(out, 0);
        out += e.name;
        out += e.data;
        Put32(cd, 0x02014b50); Put16(cd, e.made_by); Put16(cd, 20); Put16(cd, e.flags); Put16(cd, 0);
        Put16(cd, kDosTime); Put16(cd, kDosDate); Put32(cd, crc); Put32(cd, size); Put32(cd, size);
        Put16(cd, static_cast<uint32_t>(e.name.size())); Put16(cd, 0); Put16(cd, 0); Put16(cd, 0); Put16(cd, 0);
        Put32(cd, e.external); Put32(cd, offset);
        cd += e.name;
    }
    const uint32_t cd_offset = static_cast<uint32_t>(out.size());
    out += cd;
    Put32(out, 0x06054b50); Put16(out, 0); Put16(out, 0);
    Put16(out, static_cast<uint32_t>(entries.size())); Put16(out, static_cast<uint32_t>(entries.size()));
    Put32(out, static_cast<uint32_t>(cd.size())); Put32(out, cd_offset); Put16(out, 0);
    std::ofstream f(path, std::ios::binary);
    f.write(out.data(), static_cast<std::streamsize>(out.size()));
    return static_cast<bool>(f);
}

std::string ReadBytes(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

bool HasDosStamp(const std::filesystem::path& p) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    SYSTEMTIME utc{}, local{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d) || !FileTimeToSystemTime(&d.ftLastWriteTime, &utc) ||
        !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local))
        return false;
    return local.wYear == 2024 && local.wMonth == 1 && local.wDay == 2 && local.wHour == 3 && local.wMinute == 4 &&
           local.wSecond == 6;
}

void SetFileTimeOffsetSeconds(const std::wstring& path, int64_t delta_sec) {
    HANDLE h = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u{ft.dwLowDateTime, ft.dwHighDateTime};
    u.QuadPart = static_cast<ULONGLONG>(static_cast<int64_t>(u.QuadPart) + delta_sec * 10000000ll);
    FILETIME out{u.LowPart, u.HighPart};
    SetFileTime(h, nullptr, nullptr, &out);
    CloseHandle(h);
}

} // namespace

int main() {
    using namespace pulse::app::ai;
    namespace fs = std::filesystem;

    // 1. Zip-Slip & unsafe filename sanitization
    std::wstring rel;
    Check(SanitizeArchiveRelativePath(L"docs/report.txt", rel) && rel == L"docs\\report.txt",
          "Sanitize normal nested path");
    Check(SanitizeArchiveRelativePath(L"./docs/2026/\xE6\x8A\xA5\xE4\xBB\xB7.pdf", rel) &&
              rel.rfind(L"docs\\2026\\", 0) == 0,
          "Sanitize dot-prefix relative path");
    Check(!SanitizeArchiveRelativePath(L"../evil.txt", rel), "Reject parent traversal ../");
    Check(!SanitizeArchiveRelativePath(L"docs/../../evil.txt", rel), "Reject nested traversal");
    Check(!SanitizeArchiveRelativePath(L"/etc/passwd", rel), "Reject leading /");
    Check(!SanitizeArchiveRelativePath(L"\\Windows\\System32\\x.dll", rel), "Reject leading backslash");
    Check(!SanitizeArchiveRelativePath(L"C:\\Windows\\evil.txt", rel), "Reject drive letter");
    Check(!SanitizeArchiveRelativePath(L"\\\\server\\share\\x.txt", rel), "Reject UNC");
    Check(!SanitizeArchiveRelativePath(L"docs/CON.txt", rel), "Reject Windows reserved device CON");
    Check(!SanitizeArchiveRelativePath(L"docs/bad:name.txt", rel), "Reject colon in filename");
    Check(!SanitizeArchiveRelativePath(L"", rel), "Reject empty path");

    // Create isolated workspace in TEMP
    wchar_t tmp_buf[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp_buf);
    const fs::path root = fs::path(tmp_buf) / (L"pulse_archive_compare_test_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / L"src" / L"sub", ec);

    // 2. Real ZIP creation -> InspectArchive -> ExtractArchive (all, collision non-overwrite, selective)
    const fs::path f1 = root / L"src" / L"readme.txt";
    const fs::path f2 = root / L"src" / L"sub" / L"\x62A5\x4EF7.md";
    Check(pulse::WriteUtf8FileAtomic(f1.wstring(), L"Hello Pulse Archive!"), "Write readme.txt");
    Check(pulse::WriteUtf8FileAtomic(f2.wstring(), L"# \x62A5\x4EF7\x5355\n128500"), "Write Chinese markdown");

    const fs::path zip_path = root / L"sample.zip";
    Check(pulse::app::ZipCompressAvailable(), "System32 archiveint.dll available");
    const auto zr = pulse::app::CompressToZip({f1.wstring(), (root / L"src" / L"sub").wstring()}, zip_path.wstring(),
                                              nullptr, nullptr);
    Check(zr.ok && zr.files >= 2, "CompressToZip creates real sample.zip");

    std::atomic<bool> cancelled{false};
    {
        const ArchiveInspectResult ins = InspectArchive(zip_path.wstring(), 100, cancelled);
        Check(ins.ok, "InspectArchive succeeds");
        Check(ins.file_count == 2, "InspectArchive sees 2 files");
        Check(ins.total_uncompressed > 20, "InspectArchive reports uncompressed size");
        bool saw_readme = false, saw_cn = false;
        for (const auto& e : ins.entries) {
            if (e.path == L"readme.txt") saw_readme = true;
            if (e.path.find(L"\x62A5\x4EF7.md") != std::wstring::npos) saw_cn = true;
        }
        Check(saw_readme && saw_cn, "InspectArchive lists ASCII & Chinese paths accurately");
    }

    const fs::path ext_dir = root / L"out_all";
    {
        const ArchiveExtractResult er = ExtractArchive(zip_path.wstring(), ext_dir.wstring(), {}, cancelled);
        Check(er.ok && er.extracted_files == 2 && er.skipped_unsafe == 0, "ExtractArchive full succeeds");
        std::wstring read_back;
        Check(pulse::ReadUtf8File((ext_dir / L"readme.txt").wstring(), read_back) &&
                  read_back == L"Hello Pulse Archive!",
              "Extracted readme.txt contents match");
        Check(pulse::ReadUtf8File((ext_dir / L"sub" / L"\x62A5\x4EF7.md").wstring(), read_back) &&
                  read_back.find(L"128500") != std::wstring::npos,
              "Extracted Chinese file contents match");
    }

    // Re-extract into the same folder -> must NOT overwrite readme.txt, must create readme (2).txt!
    Check(pulse::WriteUtf8FileAtomic((ext_dir / L"readme.txt").wstring(), L"KEEP EXISTING"), "Modify existing file");
    {
        const ArchiveExtractResult er2 = ExtractArchive(zip_path.wstring(), ext_dir.wstring(), {}, cancelled);
        Check(er2.ok && er2.extracted_files == 2, "Second extract into non-empty folder succeeds");
        std::wstring orig, copy2;
        Check(pulse::ReadUtf8File((ext_dir / L"readme.txt").wstring(), orig) && orig == L"KEEP EXISTING",
              "Existing file NOT overwritten");
        Check(pulse::ReadUtf8File((ext_dir / L"readme (2).txt").wstring(), copy2) && copy2 == L"Hello Pulse Archive!",
              "Collision auto-renamed to readme (2).txt");
    }

    // Selective extract of 1 file
    const fs::path sel_dir = root / L"out_sel";
    {
        const ArchiveExtractResult er3 =
            ExtractArchive(zip_path.wstring(), sel_dir.wstring(), {L"readme.txt"}, cancelled);
        Check(er3.ok && er3.extracted_files == 1, "Selective extract writes only requested entry");
        Check(fs::exists(sel_dir / L"readme.txt") && !fs::exists(sel_dir / L"sub"),
              "Selective extract skips unselected entries");
    }

    // 2b. Hostile and odd entries: the same answers from either engine
    // (PULSE_UNZIP_ENGINE=cpp runs this whole test on libarchive).
    {
        const fs::path odd_zip = root / L"odd.zip";
        const std::vector<RawEntry> odd = {
            {"ok.txt", "hello", 0, 20, 0},
            {"../evil.txt", "escape", 0, 20, 0},
            {"a/CON.txt", "device", 0, 20, 0},
            {"dup.txt", "one", 0, 20, 0},
            {"Dup.txt", "two", 0, 20, 0},
            {"link", "ok.txt", 0, 0x0314, 0120777u << 16},
            {"dir/", "", 0, 20, 0x10},
            {"dir/in.txt", "inside", 0, 20, 0},
        };
        Check(WriteRawZip(odd_zip.wstring(), odd), "Write hand-made odd.zip");
        const fs::path odd_dir = root / L"out_odd";
        const ArchiveExtractResult r = ExtractArchive(odd_zip.wstring(), odd_dir.wstring(), {}, cancelled);
        Check(r.ok && r.extracted_files == 4 && r.extracted_dirs == 1 && r.skipped_unsafe == 3,
              "Odd zip: 4 files, 1 folder, Zip-Slip + device name + symlink skipped");
        Check(ReadBytes(odd_dir / L"ok.txt") == "hello" && ReadBytes(odd_dir / L"dup.txt") == "one" &&
                  ReadBytes(odd_dir / L"Dup (2).txt") == "two" && ReadBytes(odd_dir / L"dir" / L"in.txt") == "inside",
              "Odd zip: contents; a name differing only in case becomes (2)");
        Check(!fs::exists(root / L"evil.txt") && !fs::exists(odd_dir / L"link") && !fs::exists(odd_dir / L"a"),
              "Odd zip: nothing outside the destination, no symlink, no device-name file");
        Check(HasDosStamp(odd_dir / L"ok.txt") && HasDosStamp(odd_dir / L"dir" / L"in.txt"),
              "Odd zip: MS-DOS time stamps read as local time");
        const std::vector<std::wstring> tops = {L"ok.txt", L"dup.txt", L"Dup (2).txt", L"dir"};
        Check(r.top_level_created == tops, "Odd zip: top-level names as created, in order");

        // An encrypted member: the Rust reader hands the archive to libarchive.
        const fs::path enc_zip = root / L"enc.zip";
        Check(WriteRawZip(enc_zip.wstring(), {{"plain.txt", "plain", 0, 20, 0},
                                              {"secret.txt", std::string(12, '\x5a') + "cipher", 1, 20, 0}}),
              "Write hand-made enc.zip");
        const fs::path enc_dir = root / L"out_enc";
        const ArchiveExtractResult re = ExtractArchive(enc_zip.wstring(), enc_dir.wstring(), {}, cancelled);
        Check(!re.ok && re.error_code == "encrypted" && !fs::exists(enc_dir / L"secret.txt"),
              "Encrypted member -> encrypted, no partial file");

        // A damaged member (CRC no longer matches) fails and leaves no file.
        const fs::path bad_zip = root / L"bad.zip";
        Check(WriteRawZip(bad_zip.wstring(), {{"good.txt", "fine", 0, 20, 0}}), "Write bad.zip");
        {
            std::string bytes = ReadBytes(bad_zip);
            const size_t at = bytes.find("fine");
            if (at != std::string::npos) bytes[at] = 'F';
            std::ofstream(bad_zip, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }
        const fs::path bad_dir = root / L"out_bad";
        const ArchiveExtractResult rb = ExtractArchive(bad_zip.wstring(), bad_dir.wstring(), {}, cancelled);
        Check(!rb.ok && !fs::exists(bad_dir / L"good.txt"), "CRC mismatch -> failure, no file left");

        // A cancelled extraction writes nothing.
        std::atomic<bool> stop{true};
        const fs::path cancel_dir = root / L"out_cancel";
        const ArchiveExtractResult rc = ExtractArchive(odd_zip.wstring(), cancel_dir.wstring(), {}, stop);
        Check(!rc.ok && rc.error_code == "cancelled" && !fs::exists(cancel_dir / L"ok.txt"),
              "Cancelled before start -> cancelled, nothing written");
    }

    // 3. Folder compare covering all 6 categories
    const fs::path left = root / L"left";
    const fs::path right = root / L"right";
    fs::create_directories(left, ec);
    fs::create_directories(right, ec);

    pulse::WriteUtf8FileAtomic((left / L"same.txt").wstring(), L"identical");
    pulse::WriteUtf8FileAtomic((right / L"same.txt").wstring(), L"identical");
    SetFileTimeOffsetSeconds((left / L"same.txt").wstring(), 0);
    SetFileTimeOffsetSeconds((right / L"same.txt").wstring(), 0);

    pulse::WriteUtf8FileAtomic((left / L"only_l.txt").wstring(), L"L");
    pulse::WriteUtf8FileAtomic((right / L"only_r.txt").wstring(), L"R");

    pulse::WriteUtf8FileAtomic((left / L"newer_l.txt").wstring(), L"new");
    pulse::WriteUtf8FileAtomic((right / L"newer_l.txt").wstring(), L"old");
    SetFileTimeOffsetSeconds((left / L"newer_l.txt").wstring(), 0);
    SetFileTimeOffsetSeconds((right / L"newer_l.txt").wstring(), -60);

    pulse::WriteUtf8FileAtomic((left / L"newer_r.txt").wstring(), L"old");
    pulse::WriteUtf8FileAtomic((right / L"newer_r.txt").wstring(), L"new");
    SetFileTimeOffsetSeconds((left / L"newer_r.txt").wstring(), -60);
    SetFileTimeOffsetSeconds((right / L"newer_r.txt").wstring(), 0);

    pulse::WriteUtf8FileAtomic((left / L"diff_sz.txt").wstring(), L"short");
    pulse::WriteUtf8FileAtomic((right / L"diff_sz.txt").wstring(), L"much longer content");
    SetFileTimeOffsetSeconds((left / L"diff_sz.txt").wstring(), -10);
    SetFileTimeOffsetSeconds((right / L"diff_sz.txt").wstring(), -10);

    {
        const FolderCompareSummary cmp = CompareFolderPaths(left.wstring(), right.wstring(), cancelled);
        Check(cmp.ok, "CompareFolderPaths succeeds");
        Check(cmp.same_count == 1, "CompareFolderPaths same_count == 1");
        Check(cmp.only_left.size() == 1 && cmp.only_left[0].name == L"only_l.txt", "CompareFolderPaths only_left");
        Check(cmp.only_right.size() == 1 && cmp.only_right[0].name == L"only_r.txt", "CompareFolderPaths only_right");
        Check(cmp.newer_left.size() == 1 && cmp.newer_left[0].name == L"newer_l.txt", "CompareFolderPaths newer_left");
        Check(cmp.newer_right.size() == 1 && cmp.newer_right[0].name == L"newer_r.txt",
              "CompareFolderPaths newer_right");
        Check(cmp.different_size.size() == 1 && cmp.different_size[0].name == L"diff_sz.txt",
              "CompareFolderPaths different_size");
    }

    fs::remove_all(root, ec);
    std::printf("[SUMMARY] ai_archive_compare_test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
