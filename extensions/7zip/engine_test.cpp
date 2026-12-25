// engine_test.cpp - round trips through the real 7z.dll in an isolated temp folder.
#include "engine.h"
#include <windows.h>
#include <cstdio>
#include <filesystem>
#include <set>
#include <fstream>
#include <string>
#include <thread>

namespace fs = std::filesystem;
namespace {
int failures = 0;
void Check(bool ok, const char* name) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++failures;
}
void Write(const fs::path& path, const std::string& data) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << data;
}
std::string Read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}
fs::path Fresh(const fs::path& root, const wchar_t* name) {
    auto path = root / name;
    fs::remove_all(path);
    fs::create_directories(path);
    return path;
}
engine::AskPassword Answers(std::vector<std::wstring> answers, int* asked = nullptr) {
    auto shared = std::make_shared<std::vector<std::wstring>>(std::move(answers));
    return [shared, asked](bool, std::wstring& password) {
        if (asked) ++*asked;
        if (shared->empty()) return false;
        password = shared->front();
        shared->erase(shared->begin());
        return true;
    };
}
}

static int Run();
static void CheckArchiveOutputNames(const fs::path& root) {
    const auto input = root / L"source.txt";
    const auto out = root / L"output";
    const std::string original(400 * 1024, 'a');
    Write(input, original);
    fs::create_directories(out);
    for (const auto format : {engine::Format::Zip, engine::Format::TarGz}) {
        engine::CreateOptions options;
        options.format = format;
        const auto extension = engine::FormatExtension(format);
        for (const auto length : {size_t{12}, size_t{244}, size_t{255}}) {
            const std::wstring name = std::wstring(length - extension.size(), L'a') + extension;
            const auto output_path = fs::path(L"\\\\?\\" + (out / name).wstring());
            const auto archive = engine::Create({input.wstring()}, out.wstring(), name, options, {}, {});
            const auto contents = Read(output_path);
            const std::string magic = format == engine::Format::Zip ? "PK\x03\x04" : "\x1f\x8b";
            std::printf("  format=%d output_name_length=%zu status=%d error=%s\n",
                        static_cast<int>(format), length, static_cast<int>(archive.status), archive.error.c_str());
            Check(archive.status == engine::Status::Ok && archive.outputs.size() == 1 && contents.starts_with(magic),
                  "valid archive name is accepted independently of the temporary name");
            if (archive.status == engine::Status::Ok) {
                const auto duplicate = engine::Create({input.wstring()}, out.wstring(), name, options, {}, {});
                Check(duplicate.status != engine::Status::Ok && duplicate.outputs.empty() && Read(output_path) == contents,
                      "duplicate archive creation does not overwrite the previous archive");
            }
        }
    }
    const auto unrelated = out / L".PulseZip-unrelated";
    Write(unrelated / L"keep.txt", "must remain untouched");
    const auto late = out / L"late.zip";
    const std::string other = "created by another writer";
    bool staged_beside_target = false;
    engine::CreateOptions options;
    options.format = engine::Format::Zip;
    const auto collision = engine::Create({input.wstring()}, out.wstring(), late.filename().wstring(), options, {},
        [&](const engine::Progress& progress) {
            if (progress.completed_bytes == 0 || fs::exists(late)) return;
            for (const auto& entry : fs::directory_iterator(out)) {
                const auto leaf = entry.path().filename().wstring();
                staged_beside_target |= entry.path() != unrelated &&
                    (leaf.starts_with(L".PulseZip-") || leaf.starts_with(L"late.zip.pulse-"));
            }
            Write(late, other);
        });
    Check(staged_beside_target, "archive is staged beside its target before publication");
    Check(collision.status != engine::Status::Ok && collision.outputs.empty() && Read(late) == other,
          "late name collision does not replace existing data");
    Check(std::distance(fs::directory_iterator(out), fs::directory_iterator()) == 8 &&
          Read(unrelated / L"keep.txt") == "must remain untouched" && Read(input) == original,
          "archive creation cleans only its own stage and preserves source bytes");
    Check(collision.error.find("MoveFileExW") != std::string::npos && collision.error.find("Win32") != std::string::npos,
          "late name collision reports the failed operation and Windows error");

    // A scanner can read the staged ZIP but briefly deny sharing for rename.
    const auto shared = root / L"sharing";
    fs::create_directory(shared);
    const auto lock_temp = [&]() -> HANDLE {
        for (const auto& item : fs::directory_iterator(shared)) {
            if (!item.path().filename().wstring().starts_with(L".PulseZip-")) continue;
            return CreateFileW((item.path() / L"archive.tmp").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        }
        return INVALID_HANDLE_VALUE;
    };
    std::jthread reader;
    const auto saved = engine::Create({input.wstring()}, shared.wstring(), L"附件.zip", options, {},
        [&](const engine::Progress& progress) {
            if (!progress.completed_bytes || reader.joinable()) return;
            HANDLE file = lock_temp();
            if (file != INVALID_HANDLE_VALUE) reader = std::jthread([file] { Sleep(120); CloseHandle(file); });
        });
    Check(reader.joinable(), "a real read handle denies rename while the ZIP is being written");
    if (reader.joinable()) reader.join();
    std::printf("  shared status=%d detail=%s\n", static_cast<int>(saved.status), saved.error.c_str());
    Check(saved.status == engine::Status::Ok && saved.outputs.size() == 1 &&
          std::distance(fs::directory_iterator(shared), fs::directory_iterator()) == 1,
          "short-lived sharing conflict publishes exactly one ZIP and leaves no temporary folder");
    if (saved.status == engine::Status::Ok) {
        const auto restored = root / L"restored";
        fs::create_directory(restored);
        const auto extracted = engine::Extract((shared / L"附件.zip").wstring(), restored.wstring(), false, {}, {}, {});
        Check(extracted.status == engine::Status::Ok && Read(restored / input.filename()) == original,
              "ZIP published after sharing conflict restores the original bytes");
    }
    HANDLE blocked = INVALID_HANDLE_VALUE;
    ULONGLONG stop_at = 0;
    const auto cancelled = engine::Create({input.wstring()}, shared.wstring(), L"cancel.zip", options,
        [&] {
            if (!stop_at || GetTickCount64() < stop_at) return false;
            if (blocked != INVALID_HANDLE_VALUE) {
                CloseHandle(blocked);
                blocked = INVALID_HANDLE_VALUE;
            }
            return true;
        }, [&](const engine::Progress& progress) {
            if (!progress.completed_bytes || stop_at) return;
            blocked = lock_temp();
            if (blocked != INVALID_HANDLE_VALUE) stop_at = GetTickCount64() + 40;
        });
    if (blocked != INVALID_HANDLE_VALUE) CloseHandle(blocked);
    Check(stop_at && cancelled.status == engine::Status::Cancelled && cancelled.outputs.empty() &&
          !fs::exists(shared / L"cancel.zip") &&
          std::distance(fs::directory_iterator(shared), fs::directory_iterator()) == 1,
          "cancellation during publication retry leaves no partial archive or temp folder");
}
// --fixture DIR: sample archives for trying the extension in Pulse by hand.
static int Fixture(const fs::path& dir) {
    const engine::Cancelled never = [] { return false; };
    const auto src = dir / L".fixture-source";
    fs::remove_all(src);
    Write(src / L"报告" / L"第一章.txt", "第一章\n");
    Write(src / L"报告" / L"图片" / L"a.bin", std::string(3000, 'x'));
    Write(src / L"说明.txt", "说明\n");
    Write(src / L"清单.csv", "a,b\n");
    engine::CreateOptions encrypted;
    encrypted.password = L"pulse";
    encrypted.encrypt_names = true;
    engine::Create({(src / L"报告").wstring()}, dir.wstring(), L"加密-密码pulse.7z", encrypted, never, {});
    engine::CreateOptions zip;
    zip.format = engine::Format::Zip;
    engine::Create({(src / L"说明.txt").wstring(), (src / L"清单.csv").wstring(), (src / L"报告").wstring()}, dir.wstring(),
                   L"多个顶层项.zip", zip, never, {});
    engine::CreateOptions tgz;
    tgz.format = engine::Format::TarGz;
    engine::Create({(src / L"报告").wstring()}, dir.wstring(), L"单个文件夹.tar.gz", tgz, never, {});
    fs::remove_all(src);
    std::printf("fixture written\n");
    return 0;
}
static void CheckExtractPlan(const fs::path& root) {
    const auto src = root / L"src";
    const auto out = root / L"out";
    fs::create_directories(out);
    Write(src / L"first", "one");
    Write(src / L"spare", "two");
    Write(src / L"other" / L"inside", "three");
    engine::CreateOptions zip;
    zip.format = engine::Format::Zip;
    const auto made = engine::Create({(src / L"first").wstring(), (src / L"spare").wstring(), (src / L"other").wstring()},
        out.wstring(), L"good.zip", zip, {}, {});
    Check(made.status == engine::Status::Ok, "preflight fixture uses the real ZIP writer");
    if (made.status != engine::Status::Ok) return;
    const auto good = out / L"good.zip";
    for (const auto* original : {"spare", "other"}) {
        auto bytes = Read(good);
        // Same length keeps local and central offsets intact.
        for (size_t at = 0; (at = bytes.find(original, at)) != std::string::npos; at += 5)
            bytes.replace(at, 5, "FIRST");
        const auto collision = out / L"collision.zip";
        Write(collision, bytes);
        for (uint32_t page : {0u, 936u}) {
            engine::Budget budget;
            budget.zip_code_page = page;
            auto dest = Fresh(root, L"dest");
            auto result = engine::Extract(collision.wstring(), dest.wstring(), false, {}, {}, {}, budget);
            Check(result.status == engine::Status::InvalidInput && result.error.starts_with("Conflicting archive paths: ") &&
                  fs::is_empty(dest), "case-insensitive file/file and file/subtree conflicts fail before writes");
            const std::wstring safe = *original == 's' ? L"other\\inside" : L"spare";
            result = engine::ExtractSelected(collision.wstring(), {safe}, {}, dest.wstring(), {}, {}, {}, budget);
            Check(result.status == engine::Status::Ok && Read(dest / safe) == (*original == 's' ? "three" : "two"),
                  "conflicts outside the selection do not prevent extracting the chosen file");
        }
    }
    for (uint32_t page : {0u, 936u}) {
        auto dest = Fresh(root, L"disk");
        engine::Budget budget;
        budget.zip_code_page = page;
        budget.min_free_disk_bytes = UINT64_MAX / 2;
        const auto result = engine::Extract(good.wstring(), dest.wstring(), false, {}, {}, {}, budget);
        Check(result.status == engine::Status::LimitReached && result.error.starts_with("Insufficient free disk space: ") &&
              fs::is_empty(dest), "insufficient free disk space reports shortfall with no output");
    }
    for (bool rar : {false, true}) {
        auto first = root / (rar ? L"示例.part01.rar" : L"示例.7z.001");
        auto last = root / (rar ? L"示例.part03.rar" : L"示例.7z.003");
        Write(first, "a");
        Write(last, "b");
        const auto cancelled = engine::Extract(first.wstring(), {}, true, [] { return true; }, {}, {});
        Check(cancelled.status == engine::Status::Cancelled, "cancellation wins over missing volume diagnostics");
        const auto gap = engine::Extract(first.wstring(), {}, true, {}, {}, {});
        Check(gap.status == engine::Status::InvalidInput &&
              gap.error == (rar ? "Missing archive volume: 示例.part02.rar" : "Missing archive volume: 示例.7z.002"),
              "gaps in numbered sets preserve the width, name and extension");
        Write(root / (rar ? L"示例.part02.rar" : L"示例.7z.002"), "c");
        const auto complete = engine::Extract(first.wstring(), {}, true, {}, {}, {});
        Check(!complete.error.starts_with("Missing archive volume: "), "a damaged set with no gap is not labelled incomplete");
    }
}
int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 3 && std::wstring(argv[1]) == L"--fixture") return Fixture(argv[2]);
    try {
        if (argc == 2 && std::wstring_view(argv[1]) == L"--extract-plan") {
            const auto root = fs::temp_directory_path() /
                (L"pulse-extract-plan-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
            if (!fs::create_directory(root)) return 2;
            CheckExtractPlan(root);
            return failures ? 1 : 0;
        }
        if (argc == 2 && std::wstring_view(argv[1]) == L"--archive-output-names") {
            const auto root = fs::temp_directory_path() /
                (L"pulse-archive-names-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
            if (!fs::create_directory(root)) return 2;
            CheckArchiveOutputNames(root);
            return failures ? 1 : 0;
        }
        return Run();
    } catch (const std::exception& e) { std::printf("exception: %s\n", e.what()); return 2; }
}
static int Run() {
    // Beside the executable: isolated from user files, and writable in sandboxed runs.
    wchar_t module[MAX_PATH]{};
    GetModuleFileNameW(nullptr, module, MAX_PATH);
    const fs::path root = fs::path(module).parent_path() / L"engine-test-data";
    SetEnvironmentVariableW(L"PULSE_7ZIP_TEMP", (root / L"tmp").c_str());
    fs::create_directories(root / L"tmp");
    fs::remove_all(root);
    fs::create_directories(root / L"tmp");
    const auto source = root / L"源文件";
    Write(source / L"文档.txt", std::string(200000, 'a') + "end");
    Write(source / L"子目录" / L"数据.bin", std::string(5000, '\x7f'));
    Write(root / L"single.txt", "single file\n");
    const engine::Cancelled never = [] { return false; };
    const engine::Report quiet = [](const engine::Progress&) {};

    CheckArchiveOutputNames(root / L"output-names");
    CheckExtractPlan(root / L"extract-plan");
    Check(!engine::SupportedFormats().empty(), "7z.dll lists its formats");
    Check(engine::ArchiveExtensions().size() <= 32, "context menu extension list fits the SDK limit");

    // 7z with encrypted names.
    {
        auto out = Fresh(root, L"out7z");
        engine::CreateOptions options;
        options.password = L"秘密123";
        options.encrypt_names = true;
        const auto created = engine::Create({source.wstring()}, out.wstring(), L"测试.7z", options, never, quiet);
        Check(created.status == engine::Status::Ok && created.outputs.size() == 1 && created.files == 2, "7z with password is created");
        const auto archive = out / L"测试.7z";
        int asked = 0;
        const auto refused = engine::List(archive.wstring(), never, Answers({}, &asked));
        Check(refused.status == engine::Status::NeedPassword && asked == 1, "encrypted names ask for a password to list");
        const auto wrong = engine::List(archive.wstring(), never, Answers({L"nope"}));
        Check(wrong.status == engine::Status::WrongPassword, "a wrong header password is reported as wrong");
        const auto listed = engine::List(archive.wstring(), never, Answers({L"秘密123"}));
        Check(listed.status == engine::Status::Ok && listed.entries.size() == 4 && listed.format == L"7z", "the right password lists 4 entries");
        auto dest = Fresh(root, L"x7z");
        const auto extracted = engine::Extract(archive.wstring(), dest.wstring(), false, never, quiet, Answers({L"秘密123"}));
        Check(extracted.status == engine::Status::Ok && extracted.files == 2, "7z extracts with the password");
        Check(Read(dest / L"源文件" / L"文档.txt").size() == 200003, "extracted content matches");
        const auto tested = engine::Extract(archive.wstring(), {}, true, never, quiet, Answers({L"秘密123"}));
        Check(tested.status == engine::Status::Ok, "test mode passes");
    }
    // zip AES with names visible: wrong password detected during extraction.
    {
        auto out = Fresh(root, L"outzip");
        engine::CreateOptions options;
        options.format = engine::Format::Zip;
        options.password = L"pw";
        const auto created = engine::Create({source.wstring(), (root / L"single.txt").wstring()}, out.wstring(), L"a.zip", options, never, quiet);
        Check(created.status == engine::Status::Ok, "zip AES-256 is created");
        const auto listed = engine::List((out / L"a.zip").wstring(), never, Answers({}));
        Check(listed.status == engine::Status::Ok && listed.entries.size() >= 4, "zip names list without a password");
        auto dest = Fresh(root, L"xzipwrong");
        const auto wrong = engine::Extract((out / L"a.zip").wstring(), dest.wstring(), false, never, quiet, Answers({L"bad"}));
        Check(wrong.status == engine::Status::WrongPassword, "a wrong zip password is reported as wrong");
        dest = Fresh(root, L"xzip");
        const auto right = engine::Extract((out / L"a.zip").wstring(), dest.wstring(), false, never, quiet, Answers({L"pw"}));
        Check(right.status == engine::Status::Ok && Read(dest / L"single.txt") == "single file\n", "zip extracts with the password");
    }
    // tar.gz opens through to the tar.
    {
        auto out = Fresh(root, L"outtgz");
        engine::CreateOptions options;
        options.format = engine::Format::TarGz;
        const auto created = engine::Create({source.wstring()}, out.wstring(), L"src.tar.gz", options, never, quiet);
        std::printf("  tar.gz: status=%d error=%s outputs=%zu\n", static_cast<int>(created.status), created.error.c_str(), created.outputs.size());
        Check(created.status == engine::Status::Ok && fs::exists(out / L"src.tar.gz") && fs::directory_iterator(out) != fs::directory_iterator(),
              "tar.gz is created without leaving the tar behind");
        Check(std::distance(fs::directory_iterator(out), fs::directory_iterator()) == 1, "only the .tar.gz is in the output folder");
        const auto listed = engine::List((out / L"src.tar.gz").wstring(), never, {});
        Check(listed.status == engine::Status::Ok && listed.nested && listed.format == L"tar", "tar.gz lists the inner tar");
        auto dest = Fresh(root, L"xtgz");
        const auto extracted = engine::Extract((out / L"src.tar.gz").wstring(), dest.wstring(), false, never, quiet, {});
        Check(extracted.status == engine::Status::Ok && fs::exists(dest / L"源文件" / L"子目录" / L"数据.bin"), "tar.gz extracts its files directly");
        // Security software can refuse %TEMP%; the inner tar then goes next to the archive.
        SetEnvironmentVariableW(L"PULSE_7ZIP_TEMP", (root / L"missing" / L"tmp").c_str());
        auto fallback = Fresh(root, L"xtgz-fallback");
        const auto refused = engine::Extract((out / L"src.tar.gz").wstring(), fallback.wstring(), false, never, quiet, {});
        SetEnvironmentVariableW(L"PULSE_7ZIP_TEMP", (root / L"tmp").c_str());
        Check(refused.status == engine::Status::Ok && fs::exists(fallback / L"源文件" / L"子目录" / L"数据.bin"),
              "tar.gz extracts when the temporary folder is refused");
        Check(std::distance(fs::directory_iterator(out), fs::directory_iterator()) == 1,
              "the fallback temporary folder is removed");
    }
    // Split volumes.
    {
        auto out = Fresh(root, L"outvol");
        engine::CreateOptions options;
        options.level = 0;
        options.volume_size = 64 * 1024;
        const auto created = engine::Create({source.wstring()}, out.wstring(), L"v.7z", options, never, quiet);
        Check(created.status == engine::Status::Ok && created.outputs.size() >= 3, "store-level 7z splits into volumes");
        auto dest = Fresh(root, L"xvol");
        const auto extracted = engine::Extract((out / L"v.7z.001").wstring(), dest.wstring(), false, never, quiet, {});
        std::printf("  volumes: status=%d error=%s\n", static_cast<int>(extracted.status), extracted.error.c_str());
        Check(extracted.status == engine::Status::Ok && Read(dest / L"源文件" / L"文档.txt").size() == 200003, "volumes extract from .001");
    }
    // Damage, safety and hashes.
    {
        auto out = Fresh(root, L"outbad");
        Write(out / L"bad.zip", "PK\x03\x04 not really a zip");
        auto dest = Fresh(root, L"xbad");
        const auto bad = engine::Extract((out / L"bad.zip").wstring(), dest.wstring(), false, never, quiet, {});
        Check(bad.status != engine::Status::Ok, "a damaged archive fails cleanly");
        Check(!engine::SafeRelativePath(L"..\\evil") && !engine::SafeRelativePath(L"C:\\x") && !engine::SafeRelativePath(L"a\\con.txt") &&
              engine::SafeRelativePath(L"目录\\文件.txt"), "unsafe archive paths are rejected");
        const auto hashes = engine::Hash({(root / L"single.txt").wstring()}, never, quiet);
        Check(hashes.size() == 1 && hashes[0].crc32 == "441c4824" &&
              hashes[0].sha256 == "f23f43097568948e84d241ad1fa1c556ac2df1967a85195df1b2305cbae0c4da", "CRC32 and SHA-256 are computed");
        std::printf("  crc32=%s sha256=%s\n", hashes.empty() ? "" : hashes[0].crc32.c_str(), hashes.empty() ? "" : hashes[0].sha256.c_str());
    }
    // Names prefixed with "./" (written by Unix zip/tar) are ordinary relative paths.
    {
        auto out = Fresh(root, L"outdot");
        static const char kDotZip[] =
            "\x50\x4b\x03\x04\x14\x00\x00\x00\x00\x00\x00\x00\x74\x5d\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
            "\x00\x00\x02\x00\x00\x00\x2e\x2f\x50\x4b\x03\x04\x14\x00\x00\x00\x00\x00\x00\x00\x74\x5d\x00\x00"
            "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x0c\x00\x00\x00\x2e\x2f\x61\x72\x74\x69\x66\x61\x63\x74"
            "\x73\x2f\x50\x4b\x03\x04\x14\x00\x00\x00\x00\x00\x00\x00\x74\x5d\xac\x2a\x93\xd8\x02\x00\x00\x00"
            "\x02\x00\x00\x00\x11\x00\x00\x00\x2e\x2f\x61\x72\x74\x69\x66\x61\x63\x74\x73\x2f\x61\x2e\x74\x78"
            "\x74\x68\x69\x50\x4b\x03\x04\x14\x00\x00\x00\x00\x00\x00\x00\x74\x5d\xa3\x78\x92\x05\x03\x00\x00"
            "\x00\x03\x00\x00\x00\x07\x00\x00\x00\x2e\x2f\x62\x2e\x74\x78\x74\x64\x6f\x74\x50\x4b\x01\x02\x14"
            "\x03\x14\x00\x00\x00\x00\x00\x00\x00\x74\x5d\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x02"
            "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x80\x01\x00\x00\x00\x00\x2e\x2f\x50\x4b\x01\x02\x14"
            "\x03\x14\x00\x00\x00\x00\x00\x00\x00\x74\x5d\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x0c"
            "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x80\x01\x20\x00\x00\x00\x2e\x2f\x61\x72\x74\x69\x66"
            "\x61\x63\x74\x73\x2f\x50\x4b\x01\x02\x14\x03\x14\x00\x00\x00\x00\x00\x00\x00\x74\x5d\xac\x2a\x93"
            "\xd8\x02\x00\x00\x00\x02\x00\x00\x00\x11\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x80\x01\x4a"
            "\x00\x00\x00\x2e\x2f\x61\x72\x74\x69\x66\x61\x63\x74\x73\x2f\x61\x2e\x74\x78\x74\x50\x4b\x01\x02"
            "\x14\x03\x14\x00\x00\x00\x00\x00\x00\x00\x74\x5d\xa3\x78\x92\x05\x03\x00\x00\x00\x03\x00\x00\x00"
            "\x07\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x80\x01\x7b\x00\x00\x00\x2e\x2f\x62\x2e\x74\x78"
            "\x74\x50\x4b\x05\x06\x00\x00\x00\x00\x04\x00\x04\x00\xde\x00\x00\x00\xa3\x00\x00\x00\x00\x00";
        Write(out / L"dot.zip", std::string(kDotZip, sizeof(kDotZip) - 1));
        const auto listed = engine::List((out / L"dot.zip").wstring(), never, Answers({}));
        bool clean = listed.status == engine::Status::Ok && listed.entries.size() == 3;
        for (const auto& e : listed.entries) clean = clean && engine::SafeRelativePath(e.path);
        Check(clean, "\"./\" names list as plain relative paths");
        auto dest = Fresh(root, L"xdot");
        const auto extracted = engine::Extract((out / L"dot.zip").wstring(), dest.wstring(), false, never, quiet, {});
        std::printf("  dot names: status=%d error=%s\n", static_cast<int>(extracted.status), extracted.error.c_str());
        Check(extracted.status == engine::Status::Ok && Read(dest / L"artifacts" / L"a.txt") == "hi" && Read(dest / L"b.txt") == "dot",
              "\"./\" names extract");
        const auto tested = engine::Extract((out / L"dot.zip").wstring(), {}, true, never, quiet, {});
        Check(tested.status == engine::Status::Ok, "\"./\" archive tests clean");
    }
    // Cancellation.
    {
        auto out = Fresh(root, L"outcancel");
        const auto cancelled = engine::Create({source.wstring()}, out.wstring(), L"c.7z", {}, [] { return true; }, quiet);
        Check(cancelled.status == engine::Status::Cancelled && fs::is_empty(out), "cancelled creation leaves nothing behind");
    }
    // Streaming budgets: high-expansion nested preview, cross-layer totals, entry/path caps, and disk reserve.
    {
        auto out = Fresh(root, L"outbudget");
        const auto bomb_src = Fresh(root, L"bomb-src");
        Write(bomb_src / L"zeros.bin", std::string(34u << 20, '\0'));
        engine::CreateOptions tgz;
        tgz.format = engine::Format::TarGz;
        tgz.level = 1;
        const auto bomb_created = engine::Create({(bomb_src / L"zeros.bin").wstring()}, out.wstring(), L"bomb.tar.gz", tgz, never, quiet);
        fs::remove_all(bomb_src);
        Check(bomb_created.status == engine::Status::Ok && fs::file_size(out / L"bomb.tar.gz") < (1u << 20),
              "high-expansion tar.gz fixture is compact on disk");

        Fresh(root, L"tmp");
        auto preview_budget = engine::PreviewBudget();
        preview_budget.min_free_disk_bytes = 0;
        const auto bomb_list = engine::List((out / L"bomb.tar.gz").wstring(), never, {}, 4096, preview_budget);
        Check(bomb_list.status == engine::Status::LimitReached,
              "preview List stops high-expansion tar.gz at PreviewBudget.max_total_bytes");
        Check(fs::is_empty(root / L"tmp") && std::distance(fs::directory_iterator(out), fs::directory_iterator()) == 1,
              "aborted nested preview leaves no .PulseZip-* or inner tar behind");

        auto no_wrap = preview_budget;
        no_wrap.expand_wrappers = false;
        const auto outer_only = engine::List((out / L"bomb.tar.gz").wstring(), never, {}, 4096, no_wrap);
        Check(outer_only.status == engine::Status::Ok && !outer_only.nested && outer_only.entries.size() == 1,
              "expand_wrappers=false lists outer stream without extracting inner tar");

        engine::CreateOptions plain_zip;
        plain_zip.format = engine::Format::Zip;
        const auto plain_created = engine::Create({source.wstring(), (root / L"single.txt").wstring()}, out.wstring(), L"plain.zip", plain_zip, never, quiet);
        Check(plain_created.status == engine::Status::Ok, "unencrypted zip fixture is created for budget checks");
        const auto zip_path = (out / L"plain.zip").wstring();
        const auto tgz_path = (root / L"outtgz" / L"src.tar.gz").wstring();

        auto dest = Fresh(root, L"xbudget-total");
        auto small_total = engine::DefaultExtractBudget();
        small_total.min_free_disk_bytes = 0;
        small_total.max_total_bytes = 64 * 1024;
        const auto total_hit = engine::Extract(zip_path, dest.wstring(), false, never, quiet, {}, small_total);
        Check(total_hit.status == engine::Status::LimitReached && fs::is_empty(dest),
              "Extract stops at small max_total_bytes and cleans partial output");

        // src.tar.gz unpacks ~210 KiB inner tar + ~205 KiB final files (> 300 KiB across layers, < 300 KiB per layer).
        dest = Fresh(root, L"xbudget-cross");
        Fresh(root, L"tmp");
        auto cross_layer = engine::DefaultExtractBudget();
        cross_layer.min_free_disk_bytes = 0;
        cross_layer.max_total_bytes = 300 * 1024;
        // 7-Zip writes the inner tar to a temporary file first and charges both layers;
        // a time budget keeps the archive with 7-Zip.
        auto seven_zip = cross_layer;
        seven_zip.max_duration_ms = 10 * 60 * 1000;
        const auto cross_hit = engine::Extract(tgz_path, dest.wstring(), false, never, quiet, {}, seven_zip);
        Check(cross_hit.status == engine::Status::LimitReached && fs::is_empty(dest) && fs::is_empty(root / L"tmp"),
              "Extract shares max_total_bytes across outer wrapper temp and final files");
        // The tar reader of native/pulse_archive (when built in) streams through the
        // gzip with no temporary tar: only the final files count, and are still capped.
        dest = Fresh(root, L"xbudget-stream");
        const auto streamed = engine::Extract(tgz_path, dest.wstring(), false, never, quiet, {}, cross_layer);
        Check(streamed.status == engine::Status::Ok || streamed.status == engine::Status::LimitReached,
              "a tar.gz within max_total_bytes for its final files extracts (streamed) or stops (7-Zip's layers)");
        dest = Fresh(root, L"xbudget-final");
        auto final_cap = cross_layer;
        final_cap.max_total_bytes = 150 * 1024;
        const auto final_hit = engine::Extract(tgz_path, dest.wstring(), false, never, quiet, {}, final_cap);
        Check(final_hit.status == engine::Status::LimitReached && fs::is_empty(dest) && fs::is_empty(root / L"tmp"),
              "Extract stops a tar.gz whose final files exceed max_total_bytes and cleans partial output");

        dest = Fresh(root, L"xbudget-single");
        auto small_single = engine::DefaultExtractBudget();
        small_single.min_free_disk_bytes = 0;
        small_single.max_single_bytes = 64 * 1024;
        const auto single_hit = engine::Extract(zip_path, dest.wstring(), false, never, quiet, {}, small_single);
        Check(single_hit.status == engine::Status::LimitReached && fs::is_empty(dest),
              "Extract enforces max_single_bytes on individual files");

        dest = Fresh(root, L"xbudget-entries");
        auto small_entries = engine::DefaultExtractBudget();
        small_entries.min_free_disk_bytes = 0;
        small_entries.max_entries = 2;
        const auto entries_hit = engine::Extract(zip_path, dest.wstring(), false, never, quiet, {}, small_entries);
        const auto list_entries_hit = engine::List(zip_path, never, {}, SIZE_MAX, small_entries);
        const auto list_truncated = engine::List(zip_path, never, {}, 2, small_entries);
        Check(entries_hit.status == engine::Status::LimitReached && fs::is_empty(dest) &&
              list_entries_hit.status == engine::Status::LimitReached &&
              list_truncated.status == engine::Status::Ok && list_truncated.truncated && list_truncated.entries.size() == 2,
              "max_entries limits untrusted item counts while preserving explicit List truncation");

        dest = Fresh(root, L"xbudget-paths");
        auto small_paths = engine::DefaultExtractBudget();
        small_paths.min_free_disk_bytes = 0;
        small_paths.max_path_bytes = 8;
        const auto paths_hit = engine::Extract(zip_path, dest.wstring(), false, never, quiet, {}, small_paths);
        Check(paths_hit.status == engine::Status::LimitReached && fs::is_empty(dest),
              "Extract enforces cumulative max_path_bytes budget");

        dest = Fresh(root, L"xbudget-disk");
        Fresh(root, L"tmp");
        auto low_disk = engine::DefaultExtractBudget();
        low_disk.min_free_disk_bytes = UINT64_MAX - 1;
        const auto disk_extract = engine::Extract(zip_path, dest.wstring(), false, never, quiet, {}, low_disk);
        const auto disk_list = engine::List(tgz_path, never, {}, 4096, low_disk);
        Check(disk_extract.status == engine::Status::LimitReached && fs::is_empty(dest) &&
              disk_list.status == engine::Status::LimitReached && fs::is_empty(root / L"tmp"),
              "min_free_disk_bytes aborts Extract and wrapper List cleanly without touching disk reserve");
    }
    // Single-entry ExtractEntry (direct in-process engine).
    {
        auto out = Fresh(root, L"outentry");
        engine::CreateOptions options;
        options.format = engine::Format::Zip;
        const auto created = engine::Create({source.wstring(), (root / L"single.txt").wstring()},
                                            out.wstring(), L"entry.zip", options, never, quiet);
        Check(created.status == engine::Status::Ok, "entry.zip created for direct ExtractEntry");
        const auto entry_dest = root / L"entry_out" / L"doc.txt";
        fs::remove_all(entry_dest.parent_path());
        const auto ext_doc = engine::ExtractEntry(
            (out / L"entry.zip").wstring(), L"源文件/文档.txt", entry_dest.wstring(), never, quiet, {});
        Check(ext_doc.status == engine::Status::Ok && Read(entry_dest).size() == 200003,
              "direct engine::ExtractEntry extracts nested Unicode file");
        const auto ext_existing = engine::ExtractEntry(
            (out / L"entry.zip").wstring(), L"single.txt", entry_dest.wstring(), never, quiet, {});
        Check(ext_existing.status == engine::Status::InvalidInput,
              "direct engine::ExtractEntry rejects existing destination");
    }
    // Selected items and in-place edits.
    {
        auto out = Fresh(root, L"outedit");
        engine::CreateOptions zip_options;
        zip_options.format = engine::Format::Zip;
        const auto created = engine::Create({source.wstring(), (root / L"single.txt").wstring()},
                                            out.wstring(), L"edit.zip", zip_options, never, quiet);
        Check(created.status == engine::Status::Ok, "edit.zip created");
        const auto zip = (out / L"edit.zip").wstring();
        const auto names = [&](const std::wstring& archive, const engine::AskPassword& ask = {}) {
            std::set<std::wstring> set;
            for (const auto& entry : engine::List(archive, never, ask, 4096).entries) set.insert(entry.path);
            return set;
        };

        auto picked = Fresh(root, L"picked1");
        const auto folder = engine::ExtractSelected(zip, {L"源文件/子目录"}, L"源文件", picked.wstring(), never, quiet, {});
        Check(folder.status == engine::Status::Ok && folder.files == 1 && fs::exists(picked / L"子目录" / L"数据.bin") &&
              !fs::exists(picked / L"文档.txt") && !fs::exists(picked / L"源文件"),
              "ExtractSelected writes a picked folder relative to its base");
        picked = Fresh(root, L"picked2");
        const auto two = engine::ExtractSelected(zip, {L"源文件\\文档.txt", L"源文件\\子目录\\数据.bin"}, L"源文件",
                                                 picked.wstring(), never, quiet, {});
        Check(two.status == engine::Status::Ok && two.files == 2 && Read(picked / L"文档.txt").size() == 200003 &&
              Read(picked / L"子目录" / L"数据.bin").size() == 5000, "ExtractSelected takes several items in one pass");
        picked = Fresh(root, L"picked3");
        const auto rooted = engine::ExtractSelected(zip, {L"single.txt"}, L"", picked.wstring(), never, quiet, {});
        Check(rooted.status == engine::Status::Ok && Read(picked / L"single.txt") == "single file\n" &&
              std::distance(fs::directory_iterator(picked), fs::directory_iterator()) == 1,
              "ExtractSelected at the archive root writes only the pick");
        const auto outside = engine::ExtractSelected(zip, {L"single.txt"}, L"源文件", Fresh(root, L"picked4").wstring(), never, quiet, {});
        const auto escape = engine::ExtractSelected(zip, {L"..\\x"}, L"", Fresh(root, L"picked5").wstring(), never, quiet, {});
        Check(outside.status == engine::Status::InvalidInput && escape.status == engine::Status::InvalidInput,
              "ExtractSelected rejects picks outside the base folder");

        Write(root / L"edited.txt", "edited content");
        const auto backups = root / L"backups";
        const auto put = engine::Modify(zip, {{engine::Change::Kind::Put, L"single.txt", (root / L"edited.txt").wstring(), {}}},
                                        backups.wstring(), never, quiet, {});
        const auto edited_out = root / L"edited_out" / L"single.txt";
        fs::remove_all(edited_out.parent_path());
        engine::ExtractEntry(zip, L"single.txt", edited_out.wstring(), never, quiet, {});
        Check(put.status == engine::Status::Ok && put.added == 1 && Read(edited_out) == "edited content" &&
              names(zip).count(L"源文件\\文档.txt") == 1, "Modify Put replaces one file and keeps the rest");
        Check(!put.backup.empty() && fs::exists(put.backup) && fs::path(put.backup).parent_path() == backups &&
              names(put.backup).count(L"single.txt") == 1 && fs::file_size(put.backup) != fs::file_size(zip),
              "Modify keeps the previous archive as a backup");
        bool stray = false;
        for (const auto& item : fs::directory_iterator(out)) stray = stray || item.path().filename() != L"edit.zip";
        Check(!stray, "Modify leaves no temporary file beside the archive");

        const auto removed = engine::Modify(zip, {{engine::Change::Kind::Delete, L"源文件/子目录", {}, {}}}, {}, never, quiet, {});
        const auto after_delete = names(zip);
        Check(removed.status == engine::Status::Ok && removed.removed == 1 && after_delete.count(L"源文件\\子目录\\数据.bin") == 0 &&
              after_delete.count(L"源文件\\文档.txt") == 1, "Modify Delete removes a folder with its contents");
        const auto renamed = engine::Modify(zip, {{engine::Change::Kind::Rename, L"源文件", {}, L"资料"}}, {}, never, quiet, {});
        const auto after_rename = names(zip);
        Check(renamed.status == engine::Status::Ok && renamed.renamed == 1 && after_rename.count(L"资料\\文档.txt") == 1 &&
              after_rename.count(L"源文件\\文档.txt") == 0, "Modify Rename moves a folder and what is inside");
        Write(root / L"新增" / L"图.png", "png");
        const auto added = engine::Modify(zip, {{engine::Change::Kind::Put, L"资料\\新增", (root / L"新增").wstring(), {}}},
                                          {}, never, quiet, {});
        Check(added.status == engine::Status::Ok && names(zip).count(L"资料\\新增\\图.png") == 1, "Modify Put adds a folder from disk");
        const auto clash = engine::Modify(zip, {{engine::Change::Kind::Rename, L"single.txt", {}, L"资料\\文档.txt"}}, {}, never, quiet, {});
        const auto missing = engine::Modify(zip, {{engine::Change::Kind::Rename, L"nope.txt", {}, L"x.txt"}}, {}, never, quiet, {});
        const auto into_self = engine::Modify(zip, {{engine::Change::Kind::Rename, L"资料", {}, L"资料\\内"}}, {}, never, quiet, {});
        Check(clash.status == engine::Status::InvalidInput && missing.status == engine::Status::InvalidInput &&
              into_self.status == engine::Status::InvalidInput && names(zip).count(L"single.txt") == 1,
              "Modify refuses a name clash, a missing item and a folder into itself, leaving the archive as is");

        // Solid 7z with a password: new data is encrypted with it and the rest survives the repack.
        engine::CreateOptions sz_options;
        sz_options.password = L"pw-7z";
        const auto sz_created = engine::Create({source.wstring()}, out.wstring(), L"edit.7z", sz_options, never, quiet);
        const auto sz = (out / L"edit.7z").wstring();
        const auto sz_put = engine::Modify(sz, {{engine::Change::Kind::Put, L"源文件\\子目录\\数据.bin", (root / L"edited.txt").wstring(), {}}},
                                           {}, never, quiet, Answers({L"pw-7z"}));
        picked = Fresh(root, L"picked7z");
        int asked = 0;
        const auto sz_read = engine::ExtractSelected(sz, {L"源文件"}, L"", picked.wstring(), never, quiet, Answers({L"pw-7z"}, &asked));
        Check(sz_created.status == engine::Status::Ok && sz_put.status == engine::Status::Ok && sz_read.status == engine::Status::Ok &&
              Read(picked / L"源文件" / L"子目录" / L"数据.bin") == "edited content" &&
              Read(picked / L"源文件" / L"文档.txt").size() == 200003 && asked == 1,
              "Modify updates a solid encrypted 7z and keeps it encrypted");
        const auto sz_wrong = engine::Modify(sz, {{engine::Change::Kind::Put, L"x.txt", (root / L"edited.txt").wstring(), {}}},
                                             {}, never, quiet, Answers({L"wrong"}));
        Check(sz_wrong.status == engine::Status::WrongPassword && names(sz, Answers({L"pw-7z"})).count(L"x.txt") == 0,
              "Modify checks the password before writing anything");
        const auto sz_refused = engine::Modify(sz, {{engine::Change::Kind::Delete, L"源文件\\文档.txt", {}, {}}}, {}, never, quiet, {});
        Check(sz_refused.status == engine::Status::NeedPassword && names(sz, Answers({L"pw-7z"})).count(L"源文件\\文档.txt") == 1,
              "Modify of an encrypted 7z without a password changes nothing");

        engine::CreateOptions tar_options;
        tar_options.format = engine::Format::Tar;
        engine::Create({source.wstring()}, out.wstring(), L"edit.tar", tar_options, never, quiet);
        const auto tar = (out / L"edit.tar").wstring();
        const auto tar_rename = engine::Modify(tar, {{engine::Change::Kind::Rename, L"源文件\\文档.txt", {}, L"源文件\\改名.txt"}},
                                               {}, never, quiet, {});
        Check(tar_rename.status == engine::Status::Ok && names(tar).count(L"源文件\\改名.txt") == 1, "Modify renames inside a tar");
        tar_options.format = engine::Format::TarGz;
        engine::Create({source.wstring()}, out.wstring(), L"edit.tar.gz", tar_options, never, quiet);
        const auto tgz = engine::Modify((out / L"edit.tar.gz").wstring(), {{engine::Change::Kind::Delete, L"源文件", {}, {}}},
                                        {}, never, quiet, {});
        Check(tgz.status == engine::Status::Unsupported && engine::WritableFormat(L"7z") && engine::WritableFormat(L"ZIP") &&
              !engine::WritableFormat(L"Rar5"), "wrapped archives and other formats stay read-only");
    }
    {
        // A locked source must name the file and the Windows error, not just the HRESULT.
        const auto locked_root = Fresh(root, L"locked-source");
        const auto locked_file = locked_root / L"locked.bin";
        Write(locked_file, std::string(64 * 1024, 'x'));
        const auto locked_out = Fresh(root, L"locked-out");
        HANDLE exclusive = CreateFileW(locked_file.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        engine::CreateOptions locked_options;
        locked_options.format = engine::Format::SevenZip;
        const auto blocked = engine::Create({locked_file.wstring()}, locked_out.wstring(), L"blocked.7z", locked_options, {}, {});
        if (exclusive != INVALID_HANDLE_VALUE) CloseHandle(exclusive);
        std::printf("  locked status=%d detail=%s\n", static_cast<int>(blocked.status), blocked.error.c_str());
        Check(exclusive != INVALID_HANDLE_VALUE && blocked.status == engine::Status::IoError &&
              blocked.error.find("UpdateItems (HRESULT 0x") != std::string::npos &&
              blocked.error.find("cannot read ") != std::string::npos && blocked.error.find("locked.bin") != std::string::npos &&
              blocked.error.find("Win32 error 32") != std::string::npos,
              "a locked source names the file and Windows error");
    }
    fs::remove_all(root);
    std::printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
