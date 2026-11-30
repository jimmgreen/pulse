// pulse_7zip_zip_parity_test <code_dir> <big_dir> <scratch_dir>
// 压缩为 zip (engine::Create) with 7-Zip (PULSE_ZIP_ENGINE=7z) and with
// native/pulse_archive. Each archive is read back with 7-Zip (List and
// Extract with PULSE_UNZIP_ENGINE=7z, so the Rust reader does not grade the
// Rust writer); both must end the same way: status, counts, outputs, the
// listing (names, folders, sizes) and the extracted tree (paths, sizes,
// contents, file times within 2 s), which must also match the sources. The
// test records which engine wrote each archive, so a silent fallback shows,
// and checks the cases that must stay with 7-Zip, cancel and failure cleanup.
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
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;
int g_rust_cases = 0;

struct Node {
    bool dir = false;
    uint64_t size = 0, hash = 0, mtime = 0;
    DWORD attributes = 0;  // read-only, hidden, system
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

std::wstring Long(const fs::path& p) {
    std::wstring s = fs::absolute(p).wstring();
    return s.rfind(L"\\\\?\\", 0) == 0 ? s : L"\\\\?\\" + s;
}

std::map<std::wstring, Node> Tree(const fs::path& root) {
    std::map<std::wstring, Node> out;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(Long(root), ec), end; it != end; it.increment(ec)) {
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
        std::wstring key = fs::relative(it->path(), fs::path(Long(root))).wstring();
        std::transform(key.begin(), key.end(), key.begin(), towlower);
        out[key] = n;
    }
    return out;
}

void Clear(const fs::path& dir) {
    std::error_code ec;
    for (fs::recursive_directory_iterator it(Long(dir), ec), end; it != end; it.increment(ec))
        SetFileAttributesW(it->path().c_str(), FILE_ATTRIBUTE_NORMAL);
    fs::remove_all(Long(dir), ec);
    fs::create_directories(dir, ec);
}

std::string Narrow(const std::wstring& s) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, out.data(), n, nullptr, nullptr);
    return out;
}

// Times: ZIP's own stamps hold 2 s; the Rust writer stores whole seconds.
std::string TreeDiff(const std::map<std::wstring, Node>& a, const std::map<std::wstring, Node>& b, const char* an, const char* bn) {
    for (const auto& [k, x] : a) {
        const auto it = b.find(k);
        if (it == b.end()) return std::string("only in ") + an + ": " + Narrow(k);
        const Node& y = it->second;
        if (x.dir != y.dir || x.size != y.size || x.hash != y.hash) return "content differs: " + Narrow(k);
        // Folders: the extension's extraction (7-Zip's or the reader's) sets
        // no folder attributes, whoever wrote the archive.
        if (!x.dir && x.attributes != y.attributes)
            return "attributes differ: " + Narrow(k) + " " + std::to_string(x.attributes) + "/" + std::to_string(y.attributes);
        const uint64_t dt = x.mtime > y.mtime ? x.mtime - y.mtime : y.mtime - x.mtime;
        if (dt > 20000000ull) return "file time differs: " + Narrow(k) + " by " + std::to_string(dt / 10000) + " ms";
    }
    for (const auto& [k, y] : b)
        if (!a.count(k)) return std::string("only in ") + bn + ": " + Narrow(k);
    return {};
}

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

struct Made {
    engine::CreateResult result;
    bool rust = false;
    double ms = 0;
    size_t reports = 0;
    bool monotonic = true;
    uint64_t last_done = 0, total = 0;
    std::vector<std::wstring> left;  // what is in the destination afterwards
};

Made Make(bool rust, const std::vector<std::wstring>& sources, const fs::path& dest, const engine::CreateOptions& options,
          const engine::Cancelled& cancelled = [] { return false; }) {
    SetEnvironmentVariableW(L"PULSE_ZIP_ENGINE", rust ? L"rust" : L"7z");
    Clear(dest);
    Made m;
    TraceCatcher trace;
    const auto t0 = std::chrono::steady_clock::now();
    m.result = engine::Create(sources, dest.wstring(), L"out.zip", options, cancelled, [&](const engine::Progress& p) {
        ++m.reports;
        if (p.completed_bytes < m.last_done) m.monotonic = false;
        m.last_done = p.completed_bytes;
        m.total = p.total_bytes;
    });
    m.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    m.rust = trace.Finish().find("zip: rust") != std::string::npos;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dest, ec)) m.left.push_back(e.path().filename().wstring());
    SetEnvironmentVariableW(L"PULSE_ZIP_ENGINE", nullptr);
    return m;
}

struct ReadBack {
    engine::Status list_status = engine::Status::IoError, extract_status = engine::Status::IoError;
    std::map<std::wstring, std::pair<bool, uint64_t>> listing;  // lower-case path -> dir, size
    std::map<std::wstring, Node> tree;
};

ReadBack Read(const fs::path& zip, const fs::path& dest) {
    SetEnvironmentVariableW(L"PULSE_UNZIP_ENGINE", L"7z");
    ReadBack r;
    const auto none = [](bool, std::wstring&) { return false; };
    const engine::Listing l = engine::List(zip.wstring(), [] { return false; }, none, SIZE_MAX, engine::DefaultExtractBudget());
    r.list_status = l.status;
    for (const auto& e : l.entries) {
        std::wstring k = e.path;
        while (!k.empty() && (k.back() == L'\\' || k.back() == L'/')) k.pop_back();
        std::transform(k.begin(), k.end(), k.begin(), towlower);
        r.listing[k] = {e.dir, e.size};
    }
    Clear(dest);
    r.extract_status = engine::Extract(zip.wstring(), dest.wstring(), false, [] { return false; }, nullptr, none).status;
    r.tree = Tree(dest);
    SetEnvironmentVariableW(L"PULSE_UNZIP_ENGINE", nullptr);
    return r;
}

// `source_root`: the folder whose tree an extraction must reproduce, for
// the one-folder cases ("" skips that check).
void Case(const char* name, const std::vector<std::wstring>& sources, const fs::path& scratch, engine::CreateOptions options,
          bool expect_rust, const fs::path& source_tree = {}) {
    const Made a = Make(false, sources, scratch / L"7z", options);
    const Made b = Make(true, sources, scratch / L"rust", options);
    std::string problem;
    if (a.result.status != b.result.status) problem = "status " + std::to_string(int(a.result.status)) + " vs " + std::to_string(int(b.result.status));
    else if (a.result.files != b.result.files || a.result.bytes != b.result.bytes || a.result.skipped != b.result.skipped)
        problem = "counts " + std::to_string(a.result.files) + "/" + std::to_string(b.result.files) + " bytes " +
                  std::to_string(a.result.bytes) + "/" + std::to_string(b.result.bytes);
    else if (a.result.outputs.size() != b.result.outputs.size()) problem = "outputs differ";
    else if (a.left != b.left) problem = "destination contents differ";
    else if (b.rust != expect_rust) problem = std::string("written by ") + (b.rust ? "Rust" : "7-Zip") + ", expected the other";
    else if (!b.monotonic || (b.result.status == engine::Status::Ok && b.reports && b.last_done != b.total)) problem = "progress";
    double ratio = 0;
    if (problem.empty() && a.result.status == engine::Status::Ok && expect_rust) {
        const ReadBack x = Read(scratch / L"7z" / L"out.zip", scratch / L"x7z");
        const ReadBack y = Read(scratch / L"rust" / L"out.zip", scratch / L"xrust");
        std::error_code ec;
        const double sa = double(fs::file_size(scratch / L"7z" / L"out.zip", ec)), sb = double(fs::file_size(scratch / L"rust" / L"out.zip", ec));
        ratio = sa > 0 ? (sb - sa) * 100.0 / sa : 0;
        if (x.list_status != engine::Status::Ok || y.list_status != engine::Status::Ok ||
            x.extract_status != engine::Status::Ok || y.extract_status != engine::Status::Ok)
            problem = "read back: list " + std::to_string(int(x.list_status)) + "/" + std::to_string(int(y.list_status)) + " extract " +
                      std::to_string(int(x.extract_status)) + "/" + std::to_string(int(y.extract_status));
        else if (x.listing != y.listing) {
            problem = "listing differs";
            for (const auto& [k, v] : x.listing)
                if (!y.listing.count(k) || y.listing.at(k) != v) { problem += ": " + Narrow(k); break; }
            if (problem == "listing differs")
                for (const auto& [k, v] : y.listing)
                    if (!x.listing.count(k)) { problem += ": only Rust " + Narrow(k); break; }
        } else problem = TreeDiff(x.tree, y.tree, "7-Zip's", "Rust's");
        if (problem.empty() && !source_tree.empty()) {
            std::map<std::wstring, Node> src;
            const std::wstring top = [&] { std::wstring t = source_tree.filename().wstring(); std::transform(t.begin(), t.end(), t.begin(), towlower); return t; }();
            for (const auto& [k, v] : Tree(source_tree)) src[top + L"\\" + k] = v;
            src[top] = Node{true};
            problem = TreeDiff(src, y.tree, "the source", "Rust's");
        }
    }
    if (b.rust) ++g_rust_cases;
    if (!problem.empty()) ++g_failures;
    std::printf("[%s] %-26s status=%d files=%llu bytes=%llu by=%s 7z=%.0fms rust=%.0fms size%+.2f%% reports=%zu \"%s\"%s%s\n",
                problem.empty() ? "PASS" : "FAIL", name, int(b.result.status), b.result.files, b.result.bytes, b.rust ? "rust" : "7-zip",
                a.ms, b.ms, ratio, b.reports, b.result.error.c_str(), problem.empty() ? "" : " :: ", problem.c_str());
    if (a.result.error != b.result.error) std::printf("       messages: 7-Zip \"%s\" / Rust \"%s\"\n", a.result.error.c_str(), b.result.error.c_str());
    std::fflush(stdout);
}

void Write(const fs::path& file, const std::string& data) {
    std::error_code ec;
    fs::create_directories(fs::path(Long(file)).parent_path(), ec);
    std::ofstream(Long(file), std::ios::binary) << data;
}

void Stamp(const fs::path& file, int year) {
    SYSTEMTIME st{};
    st.wYear = static_cast<WORD>(year); st.wMonth = 6; st.wDay = 15; st.wHour = 12; st.wMinute = 34; st.wSecond = 57;
    FILETIME ft{};
    SystemTimeToFileTime(&st, &ft);
    HANDLE h = CreateFileW(Long(file).c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h != INVALID_HANDLE_VALUE) { SetFileTime(h, nullptr, nullptr, &ft); CloseHandle(h); }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: pulse_7zip_zip_parity_test <code_dir> <big_dir> <scratch_dir>\n");
        return 2;
    }
    SetEnvironmentVariableW(L"PULSE_UNZIP_TRACE", L"1");
    const fs::path code = argv[1], big = argv[2], scratch = argv[3];
    engine::CreateOptions zip;
    zip.format = engine::Format::Zip;

    // An awkward tree.
    const fs::path odd = scratch / L"src" / L"odd";
    Clear(odd);
    Write(odd / L"empty.txt", "");
    fs::create_directories(odd / L"empty dir" / L"inner empty");
    Write(odd / L"中文 名字" / L"文件 ünïcödé 😀.txt", "hello 你好\n");
    Write(odd / L"spaces and.dots" / L"x.y.z", std::string(5000, 'z'));
    fs::path longdir = odd;
    for (int i = 0; i < 12; ++i) longdir /= L"a_rather_long_folder_name_" + std::to_wstring(i);  // > 260 chars
    Write(longdir / L"leaf.txt", "leaf");
    {
        std::mt19937_64 rng(42);
        std::string random(3 << 20, '\0');
        for (auto& ch : random) ch = static_cast<char>(rng());
        Write(odd / L"random.bin", random);  // stored by both
        Write(odd / L"one_mib.bin", std::string(1 << 20, 'm'));
        Write(odd / L"one_mib_plus.bin", std::string((1 << 20) + 1, 'n'));
        std::string text;
        while (text.size() < (9u << 20)) text += "line " + std::to_string(rng() % 100000) + " of some fairly compressible text\n";
        Write(odd / L"text_9mib.txt", text);
    }
    Write(odd / L"old_1975.txt", "old");
    Stamp(odd / L"old_1975.txt", 1975);
    Write(odd / L"y2100.txt", "future");
    Stamp(odd / L"y2100.txt", 2100);
    Write(odd / L"odd_second.txt", "odd second");
    Stamp(odd / L"odd_second.txt", 2024);

    // The Rust writer takes these.
    Case("code tree", {code.wstring()}, scratch, zip, true, code);
    Case("odd tree", {odd.wstring()}, scratch, zip, true, odd);
    for (unsigned level : {1u, 3u}) {
        engine::CreateOptions o = zip; o.level = level;
        Case(level == 1 ? "odd tree fastest" : "odd tree fast", {odd.wstring()}, scratch, o, true, odd);
    }
    for (unsigned level : {7u, 9u}) {
        engine::CreateOptions o = zip; o.level = level;
        Case(level == 7 ? "code tree maximum" : "code tree ultra", {code.wstring()}, scratch, o, true, code);
        Case(level == 7 ? "odd tree maximum" : "odd tree ultra", {odd.wstring()}, scratch, o, true, odd);
    }
    Case("big files", {big.wstring()}, scratch, zip, true, big);
    Case("file + folder", {(odd / L"empty.txt").wstring(), (odd / L"中文 名字").wstring(), (odd / L"random.bin").wstring()}, scratch, zip, true);
    Case("one empty file", {(odd / L"empty.txt").wstring()}, scratch, zip, true);
    Case("one empty folder", {(odd / L"empty dir").wstring()}, scratch, zip, true);

    // 7-Zip keeps these.
    {
        engine::CreateOptions o = zip; o.level = 0;
        Case("store (level 0)", {odd.wstring()}, scratch, o, false);
        o = zip; o.password = L"pw";
        Case("password", {(odd / L"中文 名字").wstring()}, scratch, o, false);
        o = zip; o.volume_size = 4 << 20;
        Case("volumes", {(odd / L"text_9mib.txt").wstring()}, scratch, o, false);
    }
    {
        const fs::path attrs = scratch / L"src" / L"attrs";
        Clear(attrs);
        Write(attrs / L"plain.txt", "plain");
        Write(attrs / L"hidden.txt", "hidden");
        Write(attrs / L"readonly.txt", "readonly");
        Write(attrs / L"system.txt", "system");
        Write(attrs / L"hidden dir" / L"inside.txt", std::string(300000, 'h'));
        Write(attrs / L"ro hidden.txt", "both");
        SetFileAttributesW(Long(attrs / L"hidden.txt").c_str(), FILE_ATTRIBUTE_HIDDEN);
        SetFileAttributesW(Long(attrs / L"readonly.txt").c_str(), FILE_ATTRIBUTE_READONLY);
        SetFileAttributesW(Long(attrs / L"system.txt").c_str(), FILE_ATTRIBUTE_SYSTEM);
        SetFileAttributesW(Long(attrs / L"hidden dir").c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_DIRECTORY);
        SetFileAttributesW(Long(attrs / L"ro hidden.txt").c_str(), FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN);
        Case("read-only/hidden/system", {attrs.wstring()}, scratch, zip, true, attrs);
        Case("hidden file picked alone", {(attrs / L"ro hidden.txt").wstring()}, scratch, zip, true);
        for (const auto* name : {L"hidden.txt", L"readonly.txt", L"system.txt", L"hidden dir", L"ro hidden.txt"})
            SetFileAttributesW(Long(attrs / name).c_str(), FILE_ATTRIBUTE_NORMAL);
    }
    {
        SetEnvironmentVariableW(L"PULSE_ZIP_ENGINE", L"7z");
        // Case() sets the variable itself, so this one checks the switch directly.
        TraceCatcher trace;
        Clear(scratch / L"envoff");
        const auto r = engine::Create({odd.wstring()}, (scratch / L"envoff").wstring(), L"out.zip", zip, [] { return false; }, nullptr);
        const bool rust = trace.Finish().find("zip: rust") != std::string::npos;
        const bool ok = r.status == engine::Status::Ok && !rust;
        if (!ok) ++g_failures;
        std::printf("[%s] PULSE_ZIP_ENGINE=7z        status=%d by=%s\n", ok ? "PASS" : "FAIL", int(r.status), rust ? "rust" : "7-zip");
        SetEnvironmentVariableW(L"PULSE_ZIP_ENGINE", nullptr);
    }
    // A source another program holds open without sharing: both fail, nothing is left behind.
    {
        const fs::path locked = scratch / L"src" / L"locked";
        Clear(locked);
        Write(locked / L"a.txt", "a");
        Write(locked / L"b.txt", std::string(100000, 'b'));
        HANDLE h = CreateFileW(Long(locked / L"b.txt").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        const Made a = Make(false, {locked.wstring()}, scratch / L"7z", zip);
        const Made b = Make(true, {locked.wstring()}, scratch / L"rust", zip);
        CloseHandle(h);
        const bool ok = a.result.status != engine::Status::Ok && b.result.status == a.result.status && b.left.empty() && b.rust;
        if (!ok) ++g_failures;
        std::printf("[%s] locked source              status=%d/%d left=%zu/%zu by=%s \"%s\" / \"%s\"\n", ok ? "PASS" : "FAIL",
                    int(a.result.status), int(b.result.status), a.left.size(), b.left.size(), b.rust ? "rust" : "7-zip",
                    a.result.error.c_str(), b.result.error.c_str());
    }
    // Cancel: status Cancelled, nothing left, and how fast each engine stops.
    for (int after : {150, 400}) {
        for (bool rust : {false, true}) {
            std::atomic<bool> flag{false};
            std::chrono::steady_clock::time_point fired;
            std::thread timer([&] { std::this_thread::sleep_for(std::chrono::milliseconds(after)); fired = std::chrono::steady_clock::now(); flag = true; });
            const Made m = Make(rust, {big.wstring()}, scratch / (rust ? L"rust" : L"7z"), zip, [&] { return flag.load(); });
            timer.join();
            const double stop = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - fired).count();
            const bool ok = m.result.status == engine::Status::Cancelled && m.left.empty() && m.rust == rust;
            if (!ok) ++g_failures;
            std::printf("[%s] cancel at %d ms            engine=%s status=%d left=%zu stopped %.0f ms after the cancel\n", ok ? "PASS" : "FAIL",
                        after, rust ? "rust" : "7-zip", int(m.result.status), m.left.size(), stop);
        }
    }
    std::printf("zip parity: failures=%d rust_cases=%d\n", g_failures, g_rust_cases);
    return g_failures ? 1 : 0;
}
