// pulse_7zip_tar_parity_test <cases_dir> <code_tar> <code_tgz> <big_tgz> <code_dir> <big_file> <scratch_dir>
// (<cases_dir> from `python mktar.py <cases_dir>`.)
// The ABI 6 paths of native/pulse_archive against 7-Zip, all through the
// engine as the worker calls it:
//  1. extracting a .tar / .tgz: every case twice, with 7-Zip
//     (PULSE_UNZIP_ENGINE=7z) and with the reader in front of it; status,
//     message, counts and the tree on disk (paths, sizes, contents,
//     attributes, exact file times) must agree, and the engine that finished
//     must be the one expected;
//  2. 压缩为 tar / tar.gz: written by 7-Zip (PULSE_ZIP_ENGINE=7z) and by the
//     Rust writer, both read back by 7-Zip (and the Rust one by the reader
//     too): same tree, same as the source;
//  3. checksums: CRC32 / SHA-1 / SHA-256 from the C++ loop
//     (PULSE_HASH_ENGINE=cpp) and from Rust, value for value;
//  4. cancelling.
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

// \\?\ form, so trees with paths beyond MAX_PATH can be walked and removed.
fs::path Long(const fs::path& p) {
    const std::wstring a = fs::absolute(p).wstring();
    return a.rfind(L"\\\\?\\", 0) == 0 ? fs::path(a) : fs::path(L"\\\\?\\" + a);
}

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

std::map<std::wstring, Node> Tree(const fs::path& given) {
    const fs::path root = Long(given);
    std::map<std::wstring, Node> out;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; it != end; it.increment(ec)) {
        Node n;
        n.dir = it->is_directory();
        WIN32_FILE_ATTRIBUTE_DATA data{};
        GetFileAttributesExW(it->path().c_str(), GetFileExInfoStandard, &data);
        n.attributes = data.dwFileAttributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
        n.mtime = (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime;
        if (!n.dir) {
            n.size = it->file_size();
            n.hash = Fnv(it->path());
        }
        std::wstring key = fs::relative(it->path(), root).wstring();
        std::transform(key.begin(), key.end(), key.begin(), towlower);
        out[key] = n;
    }
    return out;
}

void Clear(const fs::path& given) {
    const fs::path dir = Long(given);
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; it != end; it.increment(ec))
        SetFileAttributesW(it->path().c_str(), FILE_ATTRIBUTE_NORMAL);
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
}

std::string Narrow(const std::wstring& s) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, out.data(), n, nullptr, nullptr);
    return out;
}

bool Recent(uint64_t filetime) {
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const uint64_t n = (static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    return filetime + 36000000000ull > n;  // within the hour
}

// `slack`: allowed file-time difference in 100 ns ticks; folders' times
// compared only when `dirs` (the extension sets them for folder entries).
std::string TreeDiff(const std::map<std::wstring, Node>& a, const std::map<std::wstring, Node>& b, uint64_t slack,
                     bool dir_times, const char* an = "7-Zip", const char* bn = "the reader") {
    for (const auto& [k, x] : a) {
        const auto it = b.find(k);
        if (it == b.end()) return std::string("only with ") + an + ": " + Narrow(k);
        const Node& y = it->second;
        if (x.dir != y.dir || x.size != y.size || x.hash != y.hash) return "content differs: " + Narrow(k);
        if (!x.dir && x.attributes != y.attributes)
            return "attributes differ: " + Narrow(k) + " " + std::to_string(x.attributes) + "/" + std::to_string(y.attributes);
        if (x.dir && !dir_times) continue;
        if (Recent(x.mtime) && Recent(y.mtime)) continue;  // made, not stamped: both "now"
        const uint64_t dt = x.mtime > y.mtime ? x.mtime - y.mtime : y.mtime - x.mtime;
        if (dt > slack) return "time differs: " + Narrow(k) + " by " + std::to_string(dt) + " ticks";
    }
    for (const auto& [k, y] : b)
        if (!a.count(k)) return std::string("only with ") + bn + ": " + Narrow(k);
    return {};
}

// The engine's trace goes to stderr; a pipe catches it per run.
struct TraceCatcher {
    HANDLE read = nullptr, write = nullptr;
    int old_fd = -1;
    TraceCatcher() {
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        CreatePipe(&read, &write, &sa, 1 << 16);
        fflush(stderr);
        old_fd = _dup(_fileno(stderr));
        const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(write), 0);
        _dup2(fd, _fileno(stderr));
        _close(fd);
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

double Ms(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

// ---- 1. extraction ----------------------------------------------------------
using Runner = std::function<engine::ExtractResult(const std::wstring& dest, const engine::Cancelled&)>;

struct Outcome {
    engine::ExtractResult result;
    std::map<std::wstring, Node> tree;
    double ms = 0;
    bool rust = false;  // finished by the reader
    size_t reports = 0;
};

Outcome Run(bool rust, const fs::path& dest, const Runner& run, const engine::Cancelled& cancelled = [] { return false; }) {
    SetEnvironmentVariableW(L"PULSE_UNZIP_ENGINE", rust ? L"rust" : L"7z");
    Clear(dest);
    Outcome o;
    TraceCatcher trace;
    const auto t0 = std::chrono::steady_clock::now();
    o.result = run(dest.wstring(), cancelled);
    o.ms = Ms(t0);
    o.rust = trace.Finish().find("untar: rust") != std::string::npos;
    o.tree = Tree(dest);
    SetEnvironmentVariableW(L"PULSE_UNZIP_ENGINE", nullptr);
    return o;
}

void Case(const char* name, const fs::path& scratch, const Runner& run, bool expect_rust, uint64_t slack = 0) {
    const Outcome a = Run(false, scratch / L"7z", run);
    const Outcome b = Run(true, scratch / L"rust", run);
    std::string problem;
    if (a.result.status != b.result.status) problem = "status " + std::to_string(int(a.result.status)) + " vs " + std::to_string(int(b.result.status));
    else if (a.result.error != b.result.error) problem = "message \"" + a.result.error + "\" vs \"" + b.result.error + "\"";
    else if (a.result.files != b.result.files || a.result.skipped_links != b.result.skipped_links ||
             (a.result.status == engine::Status::Ok && a.result.bytes != b.result.bytes))
        problem = "counts files " + std::to_string(a.result.files) + "/" + std::to_string(b.result.files) + " links " +
                  std::to_string(a.result.skipped_links) + "/" + std::to_string(b.result.skipped_links) + " bytes " +
                  std::to_string(a.result.bytes) + "/" + std::to_string(b.result.bytes);
    else problem = TreeDiff(a.tree, b.tree, slack, true);
    if (problem.empty() && b.rust != expect_rust)
        problem = std::string("finished by ") + (b.rust ? "the reader" : "7-Zip") + ", expected the other";
    if (b.rust) ++g_rust_cases;
    if (!problem.empty()) ++g_failures;
    std::printf("[%s] %-24s status=%d files=%llu links=%llu items=%zu by=%s 7z=%.0fms rust=%.0fms \"%s\"%s%s\n",
                problem.empty() ? "PASS" : "FAIL", name, int(b.result.status), b.result.files, b.result.skipped_links,
                b.tree.size(), b.rust ? "reader" : "7-zip", a.ms, b.ms, b.result.error.c_str(),
                problem.empty() ? "" : " :: ", problem.c_str());
    std::fflush(stdout);
}

Runner Whole(const fs::path& archive, engine::Budget budget = engine::DefaultExtractBudget()) {
    return [archive, budget](const std::wstring& dest, const engine::Cancelled& cancelled) {
        return engine::Extract(archive.wstring(), dest, false, cancelled, nullptr, [](bool, std::wstring&) { return false; }, budget);
    };
}

void CancelCase(const char* name, const fs::path& archive, const fs::path& scratch, int after_ms) {
    for (bool rust : {false, true}) {
        const auto start = std::chrono::steady_clock::now();
        std::atomic<bool> flag{false};
        std::thread timer([&] { std::this_thread::sleep_for(std::chrono::milliseconds(after_ms)); flag = true; });
        const Outcome o = Run(rust, scratch / (rust ? L"rust" : L"7z"), Whole(archive), [&] { return flag.load(); });
        timer.join();
        const double stop_ms = Ms(start) - after_ms;
        const bool ok = o.result.status == engine::Status::Cancelled && o.tree.empty();
        if (!ok) ++g_failures;
        std::printf("[%s] %-24s engine=%s status=%d left=%zu stopped %.0f ms after the cancel\n", ok ? "PASS" : "FAIL", name,
                    rust ? "reader" : "7-zip", int(o.result.status), o.tree.size(), stop_ms);
        std::fflush(stdout);
    }
}

// ---- 2. creation ------------------------------------------------------------
struct Made {
    engine::CreateResult result;
    bool rust = false;
    double ms = 0;
    uint64_t size = 0;
    bool monotonic = true;
    uint64_t last_done = 0;
    std::vector<std::wstring> left;
};

Made Make(bool rust, const std::vector<std::wstring>& sources, const fs::path& dest, const std::wstring& name,
          const engine::CreateOptions& options, const engine::Cancelled& cancelled = [] { return false; }) {
    SetEnvironmentVariableW(L"PULSE_ZIP_ENGINE", rust ? L"rust" : L"7z");
    Clear(dest);
    Made m;
    TraceCatcher trace;
    const auto t0 = std::chrono::steady_clock::now();
    m.result = engine::Create(sources, dest.wstring(), name, options, cancelled, [&](const engine::Progress& p) {
        if (p.completed_bytes < m.last_done) m.monotonic = false;
        m.last_done = p.completed_bytes;
    });
    m.ms = Ms(t0);
    const std::string text = trace.Finish();
    m.rust = text.find("tar: rust") != std::string::npos || text.find("tgz: rust") != std::string::npos;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dest, ec)) m.left.push_back(e.path().filename().wstring());
    m.size = fs::file_size(dest / name, ec);
    SetEnvironmentVariableW(L"PULSE_ZIP_ENGINE", nullptr);
    return m;
}

void CreateCase(const char* label, const std::vector<std::wstring>& sources, const fs::path& source_tree, const fs::path& scratch,
                engine::Format format, unsigned level) {
    const std::wstring name = format == engine::Format::Tar ? L"out.tar" : L"out.tar.gz";
    engine::CreateOptions options;
    options.format = format;
    options.level = level;
    const Made a = Make(false, sources, scratch / L"c7z", name, options);
    const Made b = Make(true, sources, scratch / L"crust", name, options);
    std::string problem;
    if (a.result.status != engine::Status::Ok || b.result.status != engine::Status::Ok)
        problem = "create status " + std::to_string(int(a.result.status)) + "/" + std::to_string(int(b.result.status)) + " " + b.result.error;
    else if (!b.rust) problem = "the Rust writer did not run";
    else if (b.left.size() != 1 || b.left[0] != name) problem = "the destination holds more than the archive";
    else if (a.result.files != b.result.files || a.result.bytes != b.result.bytes) problem = "counts differ";
    else if (!b.monotonic) problem = "progress went backwards";
    Outcome ra, rb, rr;
    if (problem.empty()) {
        ra = Run(false, scratch / L"r7z", Whole(scratch / L"c7z" / name));
        rb = Run(false, scratch / L"rrust", Whole(scratch / L"crust" / name));
        rr = Run(true, scratch / L"rrr", Whole(scratch / L"crust" / name));
        if (ra.result.status != engine::Status::Ok || rb.result.status != engine::Status::Ok || rr.result.status != engine::Status::Ok)
            problem = "read back " + std::to_string(int(ra.result.status)) + "/" + std::to_string(int(rb.result.status)) + "/" +
                      std::to_string(int(rr.result.status));
        else if (!rr.rust) problem = "the reader did not take the Rust-written archive";
        else if (auto d = TreeDiff(ra.tree, rb.tree, 0, false, "7-Zip's archive", "the Rust archive"); !d.empty()) problem = d;
        else if (auto d2 = TreeDiff(rb.tree, rr.tree, 0, true, "7-Zip reading it", "the reader"); !d2.empty()) problem = d2;
        else if (!source_tree.empty()) {
            // The source as it should come back: attributes are not kept by a tar.
            auto want = Tree(source_tree);
            const std::wstring top = [&] { std::wstring t = source_tree.filename().wstring(); std::transform(t.begin(), t.end(), t.begin(), towlower); return t; }();
            std::map<std::wstring, Node> expect;
            expect[top] = Node{true};
            for (auto [k, n] : want) { n.attributes = 0; expect[top + L"\\" + k] = n; }
            if (auto d3 = TreeDiff(expect, rb.tree, 10000000ull, false, "the source", "the Rust archive"); !d3.empty()) problem = d3;
        }
    }
    if (!problem.empty()) ++g_failures;
    std::printf("[%s] %-24s 7z=%.0fms rust=%.0fms (%.1fx) size 7z=%llu rust=%llu (%+.2f%%) files=%llu read_back_reader=%.0fms%s%s\n",
                problem.empty() ? "PASS" : "FAIL", label, a.ms, b.ms, b.ms > 0 ? a.ms / b.ms : 0.0, a.size, b.size,
                a.size ? (double(b.size) - double(a.size)) * 100.0 / double(a.size) : 0.0, b.result.files, rr.ms,
                problem.empty() ? "" : " :: ", problem.c_str());
    std::fflush(stdout);
}

// ---- 3. checksums -----------------------------------------------------------
std::vector<engine::HashResult> HashWith(bool rust, const std::vector<std::wstring>& files, double& ms, bool& by_rust) {
    SetEnvironmentVariableW(L"PULSE_HASH_ENGINE", rust ? L"rust" : L"cpp");
    TraceCatcher trace;
    const auto t0 = std::chrono::steady_clock::now();
    auto r = engine::Hash(files, [] { return false; }, nullptr);
    ms = Ms(t0);
    by_rust = trace.Finish().find("hash: rust") != std::string::npos;
    SetEnvironmentVariableW(L"PULSE_HASH_ENGINE", nullptr);
    return r;
}

void HashCase(const char* label, const std::vector<std::wstring>& files) {
    double ma = 0, mb = 0;
    bool ra = false, rb = false;
    const auto a = HashWith(false, files, ma, ra);
    const auto b = HashWith(true, files, mb, rb);
    std::string problem;
    if (ra || !rb) problem = "wrong engine ran";
    else if (a.size() != b.size()) problem = "result counts " + std::to_string(a.size()) + "/" + std::to_string(b.size());
    else
        for (size_t i = 0; i < a.size() && problem.empty(); ++i) {
            const auto& x = a[i];
            const auto& y = b[i];
            if (x.path != y.path || x.size != y.size || x.crc32 != y.crc32 || x.sha1 != y.sha1 || x.sha256 != y.sha256 || x.error != y.error)
                problem = "differs at " + Narrow(x.path) + ": " + x.crc32 + "/" + y.crc32 + " " + x.error + "/" + y.error + " size " +
                          std::to_string(x.size) + "/" + std::to_string(y.size);
        }
    uint64_t bytes = 0;
    for (const auto& x : a) bytes += x.size;
    if (!problem.empty()) ++g_failures;
    std::printf("[%s] %-24s files=%zu bytes=%llu cpp=%.0fms rust=%.0fms (%.1fx)%s%s%s\n", problem.empty() ? "PASS" : "FAIL", label,
                files.size(), bytes, ma, mb, mb > 0 ? ma / mb : 0.0, b.empty() ? "" : (" first=" + b[0].crc32).c_str(),
                problem.empty() ? "" : " :: ", problem.c_str());
    std::fflush(stdout);
}

// ---- 5. 7-Zip's own extraction with the parallel writer ---------------------
Outcome Run7z(bool sink, const fs::path& dest, const fs::path& archive, const engine::Cancelled& cancelled = [] { return false; }) {
    SetEnvironmentVariableW(L"PULSE_7Z_SINK", sink ? L"1" : L"0");
    SetEnvironmentVariableW(L"PULSE_UNZIP_ENGINE", L"7z");
    Clear(dest);
    Outcome o;
    const auto t0 = std::chrono::steady_clock::now();
    o.result = engine::Extract(archive.wstring(), dest.wstring(), false, cancelled, nullptr, [](bool, std::wstring&) { return false; });
    o.ms = Ms(t0);
    o.tree = Tree(dest);
    SetEnvironmentVariableW(L"PULSE_7Z_SINK", nullptr);
    SetEnvironmentVariableW(L"PULSE_UNZIP_ENGINE", nullptr);
    return o;
}

double Median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v[v.size() / 2];
}

void SinkCase(const char* name, const fs::path& archive, const fs::path& scratch, int rounds) {
    std::vector<double> ta, tb;
    Outcome a, b;
    for (int i = 0; i < rounds; ++i) {
        for (int k = 0; k < 2; ++k) {
            const bool sink = (i + k) % 2 == 1;
            Outcome o = Run7z(sink, scratch / (sink ? L"sink" : L"direct"), archive);
            (sink ? tb : ta).push_back(o.ms);
            (sink ? b : a) = std::move(o);
        }
    }
    std::string problem;
    if (a.result.status != b.result.status) problem = "status " + std::to_string(int(a.result.status)) + " vs " + std::to_string(int(b.result.status));
    else if (a.result.error != b.result.error) problem = "message \"" + a.result.error + "\" vs \"" + b.result.error + "\"";
    else if (a.result.files != b.result.files || a.result.bytes != b.result.bytes) problem = "counts differ";
    else problem = TreeDiff(a.tree, b.tree, 0, true, "direct", "the parallel writer");
    if (!problem.empty()) ++g_failures;
    const double ma = Median(ta), mb = Median(tb);
    std::printf("[%s] %-24s status=%d files=%llu items=%zu direct=%.0fms parallel=%.0fms (%.2fx) \"%s\"%s%s\n",
                problem.empty() ? "PASS" : "FAIL", name, int(b.result.status), b.result.files, b.tree.size(), ma, mb,
                mb > 0 ? ma / mb : 0.0, b.result.error.c_str(), problem.empty() ? "" : " :: ", problem.c_str());
    std::fflush(stdout);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 8) {
        std::fprintf(stderr, "usage: pulse_7zip_tar_parity_test <cases> <code_tar> <code_tgz> <big_tgz> <code_dir> <big_file> <scratch>\n");
        return 2;
    }
    SetEnvironmentVariableW(L"PULSE_UNZIP_TRACE", L"1");
    const fs::path cases = argv[1], code_tar = argv[2], code_tgz = argv[3], big_tgz = argv[4], code_dir = argv[5], big_file = argv[6],
                   scratch = argv[7];
    const auto c = [&](const wchar_t* n) { return cases / n; };
    std::printf("== extraction\n");
    // The reader takes these.
    Case("code.tar (bsdtar)", scratch, Whole(code_tar), true);
    Case("code.tgz (bsdtar)", scratch, Whole(code_tgz), true);
    Case("big.tgz", scratch, Whole(big_tgz), true);
    for (const wchar_t* n : {L"tree_pax.tar", L"tree_gnu.tar", L"tree_ustar.tar", L"tree.tgz", L"tree_fname.tar.gz",
                             L"multi_member.tgz", L"fname_exact.tgz", L"dotslash.tar", L"dirs_only.tar", L"long_gnu.tar", L"long_pax.tar",
                             L"links.tar", L"times.tar", L"readonly_mode.tar", L"many.tar", L"big_single.tar",
                             L"trailing_garbage.tar"})
        Case(Narrow(n).c_str(), scratch, Whole(c(n)), true);
    // 7-Zip's: not a tar the way 7-Zip opens it, refused or damaged.
    for (const wchar_t* n : {L"fname_bin.gz", L"fname_dir.tgz", L"latin1_name.tar", L"backslash_name.tar", L"unsafe_dotdot.tar",
                             L"unsafe_abs.tar", L"unsafe_inner.tar", L"unsafe_device.tar", L"dup.tar", L"case_dup.tar",
                             L"dir_file_clash.tar", L"fifo.tar", L"chardev.tar", L"empty.tar", L"not_tar.tar", L"gzip_in_tar.tar",
                             L"v7.tar", L"bad_header.tar", L"truncated.tar", L"bad_crc.tgz", L"truncated.tgz"})
        Case(Narrow(n).c_str(), scratch, Whole(c(n)), false);
    {
        engine::Budget b = engine::DefaultExtractBudget();
        b.max_entries = 1000;
        Case("budget entries", scratch, Whole(c(L"many.tar"), b), false);
        b = engine::DefaultExtractBudget();
        b.max_total_bytes = 20u << 20;
        Case("budget total", scratch, Whole(code_tar, b), false);
        b = engine::DefaultExtractBudget();
        b.max_single_bytes = 1u << 20;
        Case("budget single", scratch, Whole(c(L"big_single.tar"), b), false);
        b = engine::DefaultExtractBudget();
        b.max_path_bytes = 4096;
        Case("budget path bytes", scratch, Whole(code_tar, b), false);
        b = engine::DefaultExtractBudget();
        b.expand_wrappers = false;
        Case("wrappers not expanded", scratch, Whole(c(L"tree.tgz"), b), false);
    }
    {
        const Runner busy = [&](const std::wstring& dest, const engine::Cancelled& cancelled) {
            std::ofstream(fs::path(dest) / L"already.txt") << "x";
            return engine::Extract(c(L"tree_pax.tar").wstring(), dest, false, cancelled, nullptr, [](bool, std::wstring&) { return false; });
        };
        Case("destination not empty", scratch, busy, false, 10000000ull);
    }
    {
        const auto picked = [&](const fs::path& archive, std::vector<std::wstring> items, std::wstring base) {
            return Runner([=](const std::wstring& dest, const engine::Cancelled& cancelled) {
                return engine::ExtractSelected(archive.wstring(), items, base, dest, cancelled, nullptr,
                                               [](bool, std::wstring&) { return false; });
            });
        };
        Case("selected at root", scratch, picked(code_tar, {L"code\\docs"}, L""), true);
        Case("selected two in base", scratch, picked(code_tgz, {L"code\\docs", L"code\\extensions\\7zip"}, L"code"), true);
        Case("selected nested", scratch, picked(c(L"tree_pax.tar"), {L"top/sub/deep"}, L"top/sub"), true);
        Case("selected missing", scratch, picked(code_tar, {L"code\\nope"}, L"code"), true);
    }
    CancelCase("cancel big.tgz at 300 ms", big_tgz, scratch, 300);
    CancelCase("cancel code.tar at 150 ms", code_tar, scratch, 150);

    std::printf("== creation\n");
    {
        // An odd little tree: unicode, long and deep names, empty file and folder, read-only and hidden files.
        const fs::path odd = scratch / L"odd_src" / L"odd";
        Clear(odd);
        const fs::path lo = Long(odd);
        fs::create_directories(lo / L"空 文件夹");
        fs::create_directories(lo / std::wstring(120, L'd') / L"深" / L"更深");
        std::ofstream(lo / L"empty.txt");
        std::ofstream(lo / std::wstring(120, L'd') / L"深" / L"更深" / (std::wstring(150, L'n') + L".txt")) << std::string(70000, 'n');
        std::ofstream(lo / L"中文.txt") << "zh";
        std::ofstream(lo / L"ro.txt") << "read only";
        std::ofstream(lo / L"hidden.txt") << "hidden";
        std::ofstream(lo / L"emoji 😀.txt") << "emoji";
        SetFileAttributesW((lo / L"ro.txt").c_str(), FILE_ATTRIBUTE_READONLY);
        SetFileAttributesW((lo / L"hidden.txt").c_str(), FILE_ATTRIBUTE_HIDDEN);
        CreateCase("odd tar", {odd.wstring()}, odd, scratch, engine::Format::Tar, 5);
        CreateCase("odd tgz L5", {odd.wstring()}, odd, scratch, engine::Format::TarGz, 5);
        SetFileAttributesW((Long(odd) / L"ro.txt").c_str(), FILE_ATTRIBUTE_NORMAL);
    }
    CreateCase("code tar", {code_dir.wstring()}, code_dir, scratch, engine::Format::Tar, 5);
    CreateCase("code tgz L0", {code_dir.wstring()}, code_dir, scratch, engine::Format::TarGz, 0);
    CreateCase("code tgz L1", {code_dir.wstring()}, code_dir, scratch, engine::Format::TarGz, 1);
    CreateCase("code tgz L5", {code_dir.wstring()}, code_dir, scratch, engine::Format::TarGz, 5);
    CreateCase("code tgz L9", {code_dir.wstring()}, code_dir, scratch, engine::Format::TarGz, 9);
    CreateCase("big file tgz L5", {big_file.wstring()}, {}, scratch, engine::Format::TarGz, 5);
    {
        // Cancelled while writing: nothing left behind.
        std::atomic<bool> flag{false};
        std::thread timer([&] { std::this_thread::sleep_for(std::chrono::milliseconds(150)); flag = true; });
        engine::CreateOptions o;
        o.format = engine::Format::TarGz;
        o.level = 9;
        const Made m = Make(true, {big_file.wstring()}, scratch / L"ccancel", L"out.tar.gz", o, [&] { return flag.load(); });
        timer.join();
        const bool ok = m.result.status == engine::Status::Cancelled && m.left.empty();
        if (!ok) ++g_failures;
        std::printf("[%s] %-24s status=%d left=%zu %.0fms\n", ok ? "PASS" : "FAIL", "cancel tgz create", int(m.result.status), m.left.size(), m.ms);
    }

    std::printf("== checksums\n");
    {
        const fs::path h = scratch / L"hash_src";
        Clear(h);
        std::ofstream(h / L"empty.bin");
        std::ofstream(h / L"abc.txt") << "abc";
        std::ofstream(h / L"exact4m.bin", std::ios::binary) << std::string(4u << 20, 'x');
        std::ofstream(h / L"just_under.bin", std::ios::binary) << std::string((4u << 20) - 1, 'y');
        fs::create_directories(h / L"folder");
        HashCase("small and edges", {(h / L"empty.bin").wstring(), (h / L"abc.txt").wstring(), (h / L"exact4m.bin").wstring(),
                                     (h / L"just_under.bin").wstring(), (h / L"folder").wstring(), (h / L"missing.bin").wstring()});
        std::vector<std::wstring> many;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(code_dir, ec), end; it != end && many.size() < 500; it.increment(ec))
            if (it->is_regular_file()) many.push_back(it->path().wstring());
        HashCase("500 code files", many);
        HashCase("big file", {big_file.wstring()});
        HashCase("big + tgz + tar", {big_file.wstring(), big_tgz.wstring(), code_tar.wstring()});
    }

    std::printf("== 7-Zip extraction, files written directly or by the parallel writer\n");
    {
        for (bool solid : {true, false}) {
            engine::CreateOptions o;
            o.format = engine::Format::SevenZip;
            o.level = 5;
            o.solid = solid;
            const fs::path dir = scratch / (solid ? L"sz_solid" : L"sz_plain");
            Clear(dir);
            const auto made = engine::Create({code_dir.wstring()}, dir.wstring(), L"code.7z", o, [] { return false; }, nullptr);
            if (made.status != engine::Status::Ok) { std::printf("[FAIL] cannot create code.7z\n"); ++g_failures; continue; }
            SinkCase(solid ? "code.7z solid" : "code.7z non-solid", dir / L"code.7z", scratch, 3);
        }
        SinkCase("code.tar via 7-Zip", code_tar, scratch, 3);
        SinkCase("code.tgz via 7-Zip", code_tgz, scratch, 1);
        SinkCase("big.tgz via 7-Zip", big_tgz, scratch, 1);
        SinkCase("many.tar via 7-Zip", c(L"many.tar"), scratch, 3);
        SinkCase("odd attrs/times tar", c(L"times.tar"), scratch, 1);
        SinkCase("dup.tar via 7-Zip", c(L"dup.tar"), scratch, 1);
        SinkCase("case_dup.tar via 7-Zip", c(L"case_dup.tar"), scratch, 1);
        SinkCase("dir_file_clash via 7-Zip", c(L"dir_file_clash.tar"), scratch, 1);
        SinkCase("truncated.tar via 7-Zip", c(L"truncated.tar"), scratch, 1);
        {
            // A 7z whose data is damaged halfway.
            const fs::path src = scratch / L"sz_plain" / L"code.7z";
            const fs::path bad = scratch / L"sz_bad" / L"bad.7z";
            Clear(bad.parent_path());
            std::error_code ec;
            fs::copy_file(src, bad, ec);
            {
                std::fstream f(bad, std::ios::in | std::ios::out | std::ios::binary);
                const auto size = static_cast<std::streamoff>(fs::file_size(bad, ec));
                f.seekp(size / 2);
                const std::string junk(4096, '\x5a');
                f.write(junk.data(), static_cast<std::streamsize>(junk.size()));
            }
            SinkCase("damaged code.7z", bad, scratch, 1);
        }
        // Cancelled: nothing left with either.
        for (bool sink : {false, true}) {
            std::atomic<bool> flag{false};
            std::thread timer([&] { std::this_thread::sleep_for(std::chrono::milliseconds(200)); flag = true; });
            const Outcome o = Run7z(sink, scratch / L"sinkcancel", scratch / L"sz_plain" / L"code.7z", [&] { return flag.load(); });
            timer.join();
            const bool ok = o.result.status == engine::Status::Cancelled && o.tree.empty();
            if (!ok) ++g_failures;
            std::printf("[%s] %-24s writer=%s status=%d left=%zu\n", ok ? "PASS" : "FAIL", "cancel code.7z", sink ? "parallel" : "direct",
                        int(o.result.status), o.tree.size());
        }
    }

    std::printf("RESULT failures=%d reader_cases=%d\n", g_failures, g_rust_cases);
    return g_failures ? 1 : 0;
}
