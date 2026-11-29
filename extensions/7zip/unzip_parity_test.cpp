// pulse_7zip_unzip_parity_test <cases_dir> <code_zip> <big_zip> <scratch_dir>
// (<cases_dir> from `python mkcases.py <cases_dir>`; any large ZIPs will do for the other two.)
// Every case is extracted twice through engine::Extract / ExtractSelected:
// with 7-Zip (PULSE_UNZIP_ENGINE=7z) and with native/pulse_archive in front of
// it. Both must end the same way: status, message, counts and the tree on disk
// (paths, sizes, contents, read-only/hidden/system, file times). The test also
// records which engine finished each case, so a silent fallback is visible.
#include "engine.h"

#include <windows.h>
#include <fcntl.h>
#include <io.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;
int g_rust_cases = 0;

struct Node {
    bool dir = false;
    uint64_t size = 0;
    uint64_t hash = 0;
    DWORD attributes = 0;
    uint64_t mtime = 0;
};

uint64_t Fnv(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    uint64_t h = 1469598103934665603ull;
    std::vector<char> buffer(1 << 16);
    while (in) {
        in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        for (std::streamsize i = 0; i < in.gcount(); ++i) h = (h ^ static_cast<unsigned char>(buffer[static_cast<size_t>(i)])) * 1099511628211ull;
    }
    return h;
}

std::map<std::wstring, Node> Tree(const fs::path& root) {
    std::map<std::wstring, Node> out;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; it != end; it.increment(ec)) {
        Node n;
        n.dir = it->is_directory();
        WIN32_FILE_ATTRIBUTE_DATA data{};
        GetFileAttributesExW(it->path().c_str(), GetFileExInfoStandard, &data);
        n.attributes = data.dwFileAttributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
        if (!n.dir) {
            n.size = it->file_size();
            n.hash = Fnv(it->path());
            n.mtime = (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime;
        }
        std::wstring key = fs::relative(it->path(), root).wstring();
        std::transform(key.begin(), key.end(), key.begin(), towlower);
        out[key] = n;
    }
    return out;
}

void Clear(const fs::path& dir) {
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; it != end; it.increment(ec))
        SetFileAttributesW(it->path().c_str(), FILE_ATTRIBUTE_NORMAL);
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
}

struct Outcome {
    engine::ExtractResult result;
    std::map<std::wstring, Node> tree;
    double ms = 0;
    bool rust = false;  // finished by the reader (no 7-Zip run)
};

// The reader's trace goes to stderr; a pipe catches it per run.
struct TraceCatcher {
    HANDLE read = nullptr, write = nullptr, old = nullptr;
    int old_fd = -1;
    TraceCatcher() {
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        CreatePipe(&read, &write, &sa, 1 << 16);
        fflush(stderr);
        old_fd = _dup(_fileno(stderr));
        const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(write), 0);
        _dup2(fd, _fileno(stderr));
        _close(fd);
        write = nullptr;
    }
    std::string Finish() {
        fflush(stderr);
        _dup2(old_fd, _fileno(stderr));
        _close(old_fd);
        std::string text;
        char buffer[512];
        DWORD n = 0, avail = 0;
        while (PeekNamedPipe(read, nullptr, 0, nullptr, &avail, nullptr) && avail &&
               ReadFile(read, buffer, std::min<DWORD>(avail, sizeof(buffer)), &n, nullptr) && n)
            text.append(buffer, n);
        CloseHandle(read);
        return text;
    }
};

using Runner = std::function<engine::ExtractResult(const std::wstring& dest, const engine::Cancelled&)>;

Outcome Run(bool rust, const fs::path& dest, const Runner& run, const engine::Cancelled& cancelled = [] { return false; }) {
    SetEnvironmentVariableW(L"PULSE_UNZIP_ENGINE", rust ? L"rust" : L"7z");
    Clear(dest);
    Outcome o;
    TraceCatcher trace;
    const auto t0 = std::chrono::steady_clock::now();
    o.result = run(dest.wstring(), cancelled);
    o.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    o.rust = trace.Finish().find("unzip: rust") != std::string::npos;
    o.tree = Tree(dest);
    return o;
}

std::string Narrow(const std::wstring& s) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, out.data(), n, nullptr, nullptr);
    return out;
}

std::string TreeDiff(const std::map<std::wstring, Node>& a, const std::map<std::wstring, Node>& b) {
    for (const auto& [k, x] : a) {
        const auto it = b.find(k);
        if (it == b.end()) return "only with 7-Zip: " + Narrow(k);
        const Node& y = it->second;
        if (x.dir != y.dir || x.size != y.size || x.hash != y.hash) return "content differs: " + Narrow(k);
        if (x.attributes != y.attributes) return "attributes differ: " + Narrow(k);
        const uint64_t dt = x.mtime > y.mtime ? x.mtime - y.mtime : y.mtime - x.mtime;
        if (dt > 20000000ull) return "file time differs: " + Narrow(k);
    }
    for (const auto& [k, y] : b)
        if (!a.count(k)) return "only with the reader: " + Narrow(k);
    return {};
}

void Case(const char* name, const fs::path& scratch, const Runner& run, bool expect_rust) {
    const Outcome a = Run(false, scratch / L"7z", run);
    const Outcome b = Run(true, scratch / L"rust", run);
    std::string problem;
    if (a.result.status != b.result.status) problem = "status " + std::to_string(int(a.result.status)) + " vs " + std::to_string(int(b.result.status));
    else if (a.result.error != b.result.error) problem = "message \"" + a.result.error + "\" vs \"" + b.result.error + "\"";
    else if (a.result.files != b.result.files || a.result.skipped_links != b.result.skipped_links ||
             (a.result.status == engine::Status::Ok && a.result.bytes != b.result.bytes))
        problem = "counts " + std::to_string(a.result.files) + "/" + std::to_string(b.result.files);
    else problem = TreeDiff(a.tree, b.tree);
    if (problem.empty() && b.rust != expect_rust)
        problem = std::string("finished by ") + (b.rust ? "the reader" : "7-Zip") + ", expected the other";
    if (b.rust) ++g_rust_cases;
    if (!problem.empty()) ++g_failures;
    std::printf("[%s] %-22s status=%d files=%llu links=%llu items=%zu by=%s 7z=%.0fms rust=%.0fms \"%s\"%s%s\n",
                problem.empty() ? "PASS" : "FAIL", name, int(b.result.status), b.result.files, b.result.skipped_links,
                b.tree.size(), b.rust ? "reader" : "7-zip", a.ms, b.ms, b.result.error.c_str(),
                problem.empty() ? "" : " :: ", problem.c_str());
    std::fflush(stdout);
}

Runner Whole(const fs::path& zip, engine::Budget budget = engine::DefaultExtractBudget()) {
    return [zip, budget](const std::wstring& dest, const engine::Cancelled& cancelled) {
        return engine::Extract(zip.wstring(), dest, false, cancelled, nullptr, [](bool, std::wstring&) { return false; }, budget);
    };
}

// Cancels `after_ms` into the run; reports how long the engine took to stop.
void CancelCase(const char* name, const fs::path& zip, const fs::path& scratch, int after_ms) {
    for (bool rust : {false, true}) {
        const auto start = std::chrono::steady_clock::now();
        std::atomic<bool> flag{false};
        std::thread timer([&] { std::this_thread::sleep_for(std::chrono::milliseconds(after_ms)); flag = true; });
        const Outcome o = Run(rust, scratch / (rust ? L"rust" : L"7z"), Whole(zip), [&] { return flag.load(); });
        timer.join();
        const double stop_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() - after_ms;
        const bool ok = o.result.status == engine::Status::Cancelled && o.tree.empty();
        if (!ok) ++g_failures;
        std::printf("[%s] %-22s engine=%s status=%d left=%zu stopped %.0f ms after the cancel\n", ok ? "PASS" : "FAIL", name,
                    rust ? "reader" : "7-zip", int(o.result.status), o.tree.size(), stop_ms);
        std::fflush(stdout);
    }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 5) {
        std::fprintf(stderr, "usage: pulse_7zip_unzip_parity_test <cases_dir> <code_zip> <big_zip> <scratch_dir>\n");
        return 2;
    }
    SetEnvironmentVariableW(L"PULSE_UNZIP_TRACE", L"1");
    const fs::path cases = argv[1], code = argv[2], big = argv[3], scratch = argv[4];
    const auto c = [&](const wchar_t* n) { return cases / n; };

    // The reader takes these.
    Case("code", scratch, Whole(code), true);
    // The code tree zipped by Python's zipfile and by Compress-Archive, when present.
    if (fs::exists(c(L"code_py.zip"))) Case("python zipfile", scratch, Whole(c(L"code_py.zip")), true);
    if (fs::exists(c(L"code_ps.zip"))) Case("Compress-Archive", scratch, Whole(c(L"code_ps.zip")), true);
    Case("odd names/attrs/times", scratch, Whole(c(L"odd.zip")), true);
    Case("symlink skipped", scratch, Whole(c(L"symlink.zip")), true);
    Case("empty", scratch, Whole(c(L"empty.zip")), true);
    Case("dirs only", scratch, Whole(c(L"dirs_only.zip")), true);
    Case("dot slash", scratch, Whole(c(L"dotslash.zip")), true);
    Case("3000 small files", scratch, Whole(c(L"many.zip")), true);
    // Refused while listing, before anything is written: same verdicts.
    Case("unsafe ..", scratch, Whole(c(L"unsafe_dotdot.zip")), true);
    Case("unsafe C:", scratch, Whole(c(L"unsafe_abs.zip")), true);
    Case("unsafe a/../..", scratch, Whole(c(L"unsafe_inner.zip")), true);
    Case("device name", scratch, Whole(c(L"unsafe_device.zip")), true);
    {
        engine::Budget b; b.max_entries = 100;
        Case("budget entries", scratch, Whole(c(L"many.zip"), b), true);
    }
    {
        engine::Budget b; b.max_total_bytes = 1 << 20;
        Case("budget total", scratch, Whole(code, b), true);
    }
    {
        engine::Budget b; b.max_single_bytes = 4 << 20;
        Case("budget single", scratch, Whole(c(L"big_single.zip"), b), true);
    }
    {
        engine::Budget b; b.max_path_bytes = 4096;
        Case("budget path bytes", scratch, Whole(code, b), true);
    }
    // 7-Zip's: methods, damage, names the reader cannot write.
    Case("bzip2 member", scratch, Whole(c(L"bzip2.zip")), false);
    Case("lzma member", scratch, Whole(c(L"lzma.zip")), false);
    Case("damaged data", scratch, Whole(c(L"damaged.zip")), false);
    Case("bad crc", scratch, Whole(c(L"bad_crc.zip")), false);
    Case("lying size", scratch, Whole(c(L"lying_size.zip")), false);
    Case("truncated", scratch, Whole(c(L"truncated.zip")), false);
    Case("not a zip", scratch, Whole(c(L"not_zip.zip")), false);
    Case("duplicate name", scratch, Whole(c(L"dup.zip")), false);
    Case("names differ in case", scratch, Whole(c(L"case_dup.zip")), false);
    Case("file over folder", scratch, Whole(c(L"dir_file_clash.zip")), false);
    {
        // ZipCrypto and AES archives made by 7-Zip itself.
        const fs::path src = scratch / L"enc_src";
        Clear(src);
        std::ofstream(src / L"secret.txt") << std::string(10000, 's');
        for (bool aes : {false, true}) {
            const fs::path out = scratch / (aes ? L"enc_aes" : L"enc_zc");
            Clear(out);
            engine::CreateOptions o; o.format = engine::Format::Zip; o.password = L"pw"; o.zip_aes = aes;
            const auto made = engine::Create({(src / L"secret.txt").wstring()}, out.wstring(), L"enc.zip", o, [] { return false; }, nullptr);
            if (made.status != engine::Status::Ok) { std::printf("[FAIL] cannot create the encrypted zip\n"); ++g_failures; continue; }
            Case(aes ? "encrypted AES" : "encrypted ZipCrypto", scratch, Whole(out / L"enc.zip"), false);
        }
    }
    // A destination that is not empty.
    {
        const Runner busy = [&](const std::wstring& dest, const engine::Cancelled& cancelled) {
            std::ofstream(fs::path(dest) / L"already.txt") << "x";
            return engine::Extract(c(L"odd.zip").wstring(), dest, false, cancelled, nullptr, [](bool, std::wstring&) { return false; });
        };
        Case("destination not empty", scratch, busy, true);
    }
    // Picked items (the archive window's 解压所选).
    {
        const auto picked = [&](std::vector<std::wstring> items, std::wstring base) {
            return Runner([=](const std::wstring& dest, const engine::Cancelled& cancelled) {
                return engine::ExtractSelected(code.wstring(), items, base, dest, cancelled, nullptr,
                                               [](bool, std::wstring&) { return false; });
            });
        };
        Case("selected at root", scratch, picked({L"code\\docs\\ai"}, L""), true);
        Case("selected two in base", scratch, picked({L"code\\docs", L"code\\extensions\\7zip"}, L"code"), true);
        Case("selected nested", scratch, picked({L"code/extensions/desktop/host"}, L"code/extensions/desktop"), true);
        Case("selected missing", scratch, picked({L"code\\nope"}, L"code"), true);
    }
    {
        // The one deliberate difference: a Unix-made GBK name without the UTF-8 flag.
        const Outcome a = Run(false, scratch / L"7z", Whole(c(L"unix_gbk.zip")));
        const Outcome b = Run(true, scratch / L"rust", Whole(c(L"unix_gbk.zip")));
        const std::wstring want = L"名字_gbk.txt";
        const bool ok = a.result.status == engine::Status::Ok && b.result.status == engine::Status::Ok && b.rust &&
                        b.tree.size() == 1 && b.tree.begin()->first == want;
        if (!ok) ++g_failures;
        std::printf("[%s] %-22s 7-Zip wrote \"%s\", the reader \"%s\"\n", ok ? "PASS" : "FAIL", "unix GBK name",
                    a.tree.empty() ? "" : Narrow(a.tree.begin()->first).c_str(),
                    b.tree.empty() ? "" : Narrow(b.tree.begin()->first).c_str());
    }
    CancelCase("cancel big at 300 ms", big, scratch, 300);
    CancelCase("cancel code at 150 ms", code, scratch, 150);

    std::printf("RESULT failures=%d reader_cases=%d\n", g_failures, g_rust_cases);
    return g_failures ? 1 : 0;
}
