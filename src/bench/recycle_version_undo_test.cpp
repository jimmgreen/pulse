// Focused live OpsManager regression. Only matching indices under this run's
// freshly created directory may be removed; never empty the user's bin.
#include "../ops/ops_manager.h"
#include "../ops/native_recycle.h"
#include "../common/current_user_security.h"
#include "../common/recycle_index.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace pulse;
namespace {
int failures = 0;

bool Check(bool ok, const char* what) {
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++failures;
    return ok;
}

constexpr char older[] = "older contents\n";
constexpr char newer[] = "newer contents; distinct size\n";
constexpr char occupant[] = "separately created occupant\n";

fs::path Leaf(const fs::path& root, bool directory) {
    return directory ? root / L"leaf.bin" : root;
}

void Create(const fs::path& path, bool directory, const std::string& contents) {
    if (fs::exists(path) || (directory && !fs::create_directory(path)))
        throw std::runtime_error("fixture path already in use");
    std::ofstream out(Leaf(path, directory), std::ios::binary);
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out << contents;
    out.close();
}

bool Is(const fs::path& path, bool directory, const std::string& contents) {
    if (directory && !fs::is_directory(path)) return false;
    std::ifstream in(Leaf(path, directory), std::ios::binary);
    return in && std::string(std::istreambuf_iterator<char>(in), {}) == contents;
}

using Pair = std::pair<fs::path, fs::path>;  // index, payload
std::vector<Pair> Pairs(const fs::path& original) {
    const auto sid = CurrentUserSidString();
    if (sid.empty()) throw std::runtime_error("missing current user SID");
    const auto bin = original.root_path() / L"$Recycle.Bin" / sid;
    std::vector<Pair> result;
    for (const auto& item : fs::directory_iterator(bin)) {
        auto name = item.path().filename().wstring();
        if (name.rfind(L"$I", 0) != 0) continue;
        recycle::IndexRecord rec;
        if (!recycle::ReadIndex(item.path().wstring(), rec) ||
            CompareStringOrdinal(rec.original_path.c_str(), -1, original.c_str(), -1, TRUE) != CSTR_EQUAL) continue;
        name[1] = L'R';
        result.emplace_back(item.path(), bin / name);
    }
    return result;
}

int Count(const fs::path& path, bool dir, const char* contents) {
    int n = 0;
    for (const auto& p : Pairs(path)) if (Is(p.second, dir, contents)) ++n;
    return n;
}

void Remove(const fs::path& path, bool dir) {
    if (dir) fs::remove(Leaf(path, true));
    fs::remove(path); // Non-recursive even for an unexpectedly non-empty directory.
}

void Cleanup(const fs::path& path, bool dir) {
    for (const auto& p : Pairs(path)) {
        Remove(p.second, dir);
        fs::remove(p.first);
    }
    Remove(path, dir);
}

bool Idle(ops::OpsManager& manager) {
    const auto end = GetTickCount64() + 20000;
    while (manager.HistoryProgress().busy && GetTickCount64() < end) Sleep(5);
    if (manager.HistoryProgress().busy) throw std::runtime_error("operation timed out");
    return true;
}

bool Undo(ops::OpsManager& manager) {
    if (!manager.CanUndo()) return false;
    const auto sequence = manager.HistoryProgress().completed_sequence;
    manager.Undo();
    if (!Idle(manager)) return false;
    const auto progress = manager.HistoryProgress();
    return progress.completed_sequence > sequence && progress.completed_success;
}

std::wstring LegacyHistory(const fs::path& path) {
    std::wstring escaped;
    for (wchar_t c : path.wstring()) {
        if (c == L'\\' || c == L'"') escaped += L'\\';
        escaped += c;
    }
    return L"[{\"type\":" + std::to_wstring(static_cast<int>(ops::OpType::RecycleDelete)) +
        L",\"sup\":true,\"dest\":\"\",\"name\":\"\",\"src\":[\"" + escaped + L"\"]}]";
}

void Scenario(const fs::path& root, const std::string& name) {
    const bool dir = name == "collision-directory";
    const bool collision = name.starts_with("collision");
    const auto path = root / (dir ? L"item" : L"item.bin");
    const auto sibling = root / (dir ? L"item (2)" : L"item (2).bin");
    const auto restored = collision ? sibling : path;
    ops::OpsManager manager;
    manager.Start([] {}, false);
    ops::native_recycle::EnableBackgroundQuotaCompaction(false);
    auto del = [&](const char* bytes) {
        Create(path, dir, bytes);
        ops::OpRequest req;
        req.type = ops::OpType::RecycleDelete;
        req.sources = {path.wstring()};
        const auto task = manager.Submit(std::move(req));
        return task && Idle(manager) && manager.Status().phase == ops::OpPhase::Completed &&
               !fs::exists(path) && Count(path, dir, bytes) == 1;
    };
    auto undo = [&] { return Undo(manager); };
    auto redo = [&] { return manager.Redo() && Idle(manager) && manager.HistoryProgress().completed_success; };
    try {
        if (Check(del(older), "first delete removed original and stored older bytes") &&
            (name == "legacy-single" || Check(del(newer), "second delete stored newer bytes at same original path"))) {
            if (name == "persisted" || name.starts_with("legacy-")) {
                const auto history = name == "persisted" ? manager.UndoToJson() : LegacyHistory(path);
                manager.Stop();
                ops::OpsManager reloaded;
                reloaded.Start([] {}, false);
                ops::native_recycle::EnableBackgroundQuotaCompaction(false);
                if (Check(reloaded.UndoFromJson(history) && reloaded.CanUndo(), "fresh manager loads undo history")) {
                    if (name == "persisted") {
                        Check(Undo(reloaded) && Is(path, dir, newer) && Count(path, dir, older) == 1,
                              "serialized receipt restores newer bytes and preserves older entry");
                    } else if (name == "legacy-single") {
                        Check(Undo(reloaded) && Is(path, dir, older) && Pairs(path).empty(),
                              "legacy undo restores a unique matching payload");
                    } else {
                        Check(!Undo(reloaded) && !fs::exists(path) && Count(path, dir, older) == 1 &&
                              Count(path, dir, newer) == 1, "ambiguous legacy undo preserves both recycle entries");
                    }
                }
                reloaded.Stop();
            } else if (name == "missing") {
                for (const auto& p : Pairs(path)) if (Is(p.second, dir, newer)) {
                    Remove(p.second, dir);
                    fs::remove(p.first);
                }
                Check(!undo() && !fs::exists(path) && Count(path, dir, older) == 1,
                      "missing target version fails undo without consuming older entry");
            } else {
                if (collision) Create(path, dir, occupant);
                if (Check(undo() && Is(restored, dir, newer) && Count(path, dir, older) == 1 &&
                          (!collision || Is(path, dir, occupant)), "undo restores newer bytes; older entry and occupant survive")) {
                    if (Check(redo() && !fs::exists(restored) &&
                              (!collision || Is(path, dir, occupant)) && Count(path, dir, older) == 1,
                              "redo removes only restored item; occupant and older entry survive")) {
                        Check(undo() && Is(restored, dir, newer) && Count(path, dir, older) == 1 &&
                              (!collision || Is(path, dir, occupant)), "second undo restores exact redone bytes");
                    }
                }
            }
        }
    } catch (const std::exception& e) {
        fprintf(stderr, "scenario exception: %s\n", e.what());
        ++failures;
    }
    manager.Stop();
    Cleanup(path, dir);
    Cleanup(sibling, dir);
    Check(Pairs(path).empty() && Pairs(sibling).empty() && fs::remove(root),
          "test-owned pairs and source directory cleaned");
}
} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 2;
    GUID id{};
    wchar_t name[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, 40)) return 2;
    const auto parent = fs::current_path() / L"bench_data" / L"undo_version_live";
    fs::create_directories(parent);
    const auto base = parent / name;
    if (!fs::create_directory(base)) return 2;
    for (const auto* label : {"file", "collision-file", "collision-directory", "missing",
                              "persisted", "legacy-ambiguous", "legacy-single"}) {
        printf("CASE %s\n", label);
        const auto root = base / label;
        if (!fs::create_directory(root)) return 2;
        Scenario(root, label);
    }
    Check(fs::remove(base), "unique run directory removed");
    CoUninitialize();
    printf("FAILURES=%d\n", failures);
    return failures ? 1 : 0;
}
