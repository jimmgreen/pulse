// Standalone C++20 check for the folder-size lookup and aggregation invariants.
#include "../index/folder_size_index.h"
#include <array>
#include <cstdio>
#include <utility>

namespace {
using Index = pulse::index::FolderSizeIndex;
using Item = Index::Item;

// Independent oracle: walk upwards from each file, without indexing directories.
bool Matches(const Index& index, const std::vector<Item>& items) {
    if (!index.Valid() || index.Get(-1) || index.Get(INT32_MAX)) return false;
    std::vector<uint64_t> totals(items.size());
    for (const auto& n : items) {
        if (!n.alive || n.directory) continue;
        for (int32_t p = n.parent; p >= 0 && items[p].alive; p = items[p].parent)
            totals[p] += n.bytes;
    }
    for (size_t i = 0; i < items.size(); ++i) {
        const auto got = index.Get(static_cast<int32_t>(i));
        if (got.has_value() != (items[i].alive && items[i].directory) || got.value_or(0) != totals[i])
            return false;
    }
    return true;
}

bool ExerciseLayouts() {
    Index published;
    uint32_t seed = 0x61845u;
    auto next = [&] { seed = seed * 1664525u + 1013904223u; return seed; };
    for (const int count : {31, 32, 63, 64, 65, 255, 256, 257, 8193, 65539}) {
        for (const int stride : {1, 2, 10, 21, 22, 64, 1024, 65536}) {
            std::vector<Item> items(count);
            // Parents follow their children. Leave empty blocks and exercise
            // both sides of each word boundary, including the sign bit.
            std::vector<int32_t> dirs;
            for (int32_t i = count - 1; i >= 0; --i) {
                const bool dir = (count - 1 - i) % stride == 0;
                const int32_t parent = dirs.empty() ? -1 : dirs[next() % dirs.size()];
                items[i] = {parent, dir ? 0u : next(), dir, true};
                if (dir) dirs.push_back(i);
            }
            const auto read = [&](int32_t id) { return items[id]; };
            Index built;
            if (!built.Build(count, read)) return false;
            published.Adopt(std::move(built));
            if (!Matches(published, items)) return false;
            auto replace = [&](int32_t id, Item after) {
                const auto before = std::exchange(items[id], after);
                published.Replace(id, before, after, read);
            };
            items.resize(static_cast<size_t>(count) + 2);
            replace(count, {dirs.back(), 0, true, true});
            replace(count + 1, {count, UINT64_C(1) << 40, false, true});
            if (!Matches(published, items)) return false;
            replace(count, {dirs.front(), 0, true, true});
            if (!Matches(published, items)) return false;
            replace(count + 1, {});
            replace(count, {});
            if (!Matches(published, items)) return false;
        }
    }
    return true;
}

bool ValidateParents() {
    Index index;
    std::array<Item, 3> items{};
    const auto read = [&](int32_t id) { return items.at(id); };
    items[0] = {1, 123, false, true};
    items[1] = {-1, 0, false, true};
    if (index.Build(3, read) || index.Valid()) return false;
    items[1].alive = false;
    if (!index.Build(3, read) || index.Get(1)) return false;
    items[1] = {2, 0, true, true};
    items[2] = {1, 0, true, true};
    if (index.Build(3, read) || index.Valid()) return false;
    items[2].parent = -1;
    return index.Build(3, read) && index.Get(2) == 123 && index.Build(0, read) && !index.Get(2);
}
}

int main() {
    const bool layouts = ExerciseLayouts(), parents = ValidateParents();
    std::printf("[%s] 80 directory layouts match independent ancestor walks through moves and removals\n",
                layouts ? "PASS" : "FAIL");
    std::printf("[%s] empty, invalid, dead and cyclic parents remain distinct through rebuilds\n",
                parents ? "PASS" : "FAIL");
    return layouts && parents ? 0 : 1;
}
