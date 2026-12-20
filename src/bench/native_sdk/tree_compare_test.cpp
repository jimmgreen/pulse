#include <pulse/tree_compare.hpp>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace pulse::sdk;
using enum TreeDifference;

static int failures;
static void Check(bool ok, const char* name) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++failures;
}
static void Write(const fs::path& path, std::string_view data) {
    fs::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary);
    stream.exceptions(std::ios::badbit | std::ios::failbit);
    stream << data;
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 2;
    const auto root = fs::absolute(argv[1]);
    if (!fs::create_directory(root)) return 2;
    const auto a = root / L"左", b = root / L"右";
    fs::create_directory(a); fs::create_directory(b);
    TreeCompareOptions options;
    std::map<std::wstring, TreeDifference> results;
    options.visit = [&](const TreeEntry& item) { results[item.relative] = item.difference; };
    auto scan = [&] { results.clear(); return CompareTrees(a.native(), b.native(), options); };
    Check(scan().Equal(), "empty trees");
    Write(a / L"子目录/1.txt", "abc");
    Write(b / L"子目录/1.txt", "xyz");
    fs::last_write_time(a / L"子目录/1.txt", fs::last_write_time(b / L"子目录/1.txt"));
    options.contents = false;
    Check(scan().Equal(), "metadata mode ignores same-sized edits with matching timestamps");
    options.contents = true;
    Check(scan().different == 1 && results.at(L"子目录\\1.txt") == Content, "recursive byte comparison detects same-size edits");
    options.recursive = false;
    Check(scan().Equal(), "non-recursive mode");
    options.recursive = true;
    Write(a / L"子目录/1.txt", "xyz");
    Write(a / "Case", "value"); Write(b / "case", "value");
    Check(scan().Equal(), "same bytes compare equal regardless of last write time");
    options.caseSensitive = true;
    Check(scan().different == 2 && results.at(L"Case") == LeftOnly && results.at(L"case") == RightOnly, "case-sensitive names");
    options.caseSensitive = false;
    Write(a / "only/x", "data"); Write(b / "other", "x");
    Write(a / "type", "file"); fs::create_directory(b / "type");
    auto r = scan();
    Check(r.Complete() && !r.Equal() && r.different == 4 && results.at(L"only\\x") == LeftOnly &&
        results.at(L"other") == RightOnly && results.at(L"type") == Type, "unpaired subtrees and type mismatches");
    options.maxEntries = 2;
    Check(!scan().Complete(), "entry budget cannot truncate into success");
    options.maxEntries = 1000000;
    options.maxDepth = 0;
    Check(!scan().Complete(), "depth budget cannot truncate into success");
    options.maxDepth = 128;
    HANDLE lock = CreateFileW((a / "Case").c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    Check(lock != INVALID_HANDLE_VALUE && !scan().Complete() && results.at(L"Case") == ReadError, "locked file is unresolved");
    CloseHandle(lock);
    std::string data(1024 * 1024 + 37, 'x');
    Write(a / "large", data); data.back() = 'z'; Write(b / "large", data);
    r = scan();
    Check(r.bytesRead >= 2 * data.size() && results.at(L"large") == Content, "tail of multi-block files");
    options.cancel = [](const TreeProgress& p) { return p.bytesRead >= 524288; };
    r = scan();
    Check(r.cancelled && !r.Complete() && r.bytesRead < data.size(), "cancel during file");
    options.cancel = {};
    Check(!CompareTrees(a.native(), (b/L"..").native()).Complete() &&
        !CompareTrees(L"relative", b.native()).Complete() &&
        !CompareTrees(L"\\\\.\\C:", b.native()).Complete(), "reject relative, parent and device paths");
    Check(!CompareTrees((root/L"missing").native(), b.native()).Complete(), "unreadable root");
    const fs::path segment(std::wstring(120, L'长'));
    for (const auto& dir : {a, b}) Write(fs::path(L"\\\\?\\" + dir.native()) / segment / segment / L"零.txt", "");
    Check(scan().Complete() && results.at((segment / segment / L"零.txt").native()) == Same, "extended length Unicode path");
    options.visit = [](const TreeEntry&) { throw std::runtime_error("test"); };
    try { (void)scan(); Check(false, "callback abort"); }
    catch (const std::runtime_error&) {
        fs::rename(a, root / "new"); fs::rename(root / "new", a);
        Check(true, "callback exception releases handles");
    }
    options.visit = {};
    options.cancel = [&](const TreeProgress& p) {
        if (p.visited > 0 && !fs::exists(a / "added")) Write(a / "added", "new");
        return false;
    };
    Check(!scan().Complete(), "tree changed while scanning");
    options.cancel = {};
    bool mutation = false;
    options.cancel = [&](const TreeProgress& p) {
        if (!mutation && p.bytesRead >= 524288) {
            const HANDLE writer = CreateFileW((a / "large").c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr, OPEN_EXISTING, 0, nullptr);
            mutation = writer == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION;
            if (writer != INVALID_HANDLE_VALUE) CloseHandle(writer);
        }
        return false;
    };
    Check(scan().Complete() && mutation, "concurrent write excluded during comparison");
    return failures ? 1 : 0;
}
