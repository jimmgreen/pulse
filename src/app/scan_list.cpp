#include "scan_list.h"

#include "../fs/fs_enum.h"
#include "../fs/fs_recycle.h"
#include "../ops/elevated_delete.h"

#include <cwctype>
#include <map>
#include <utility>

namespace pulse::app::scan {

BinState ReadBin(wchar_t drive) {
    BinState b;
    const std::wstring root = std::wstring(1, static_cast<wchar_t>(std::towupper(drive))) + L":\\";
    DWORD err = 0;
    b.available = ops::RecycleBinAvailable(root, &err) && !err;
    const ops::RecycleBinLimits limits = ops::ReadRecycleBinLimits(root, &err);
    b.max_bytes = limits.disabled ? 0 : limits.max_bytes;
    std::vector<fs::DirEntry> items;
    fs::EnumerateRecycleBinAtRoot(root + L"$Recycle.Bin", items);
    for (const fs::DirEntry& e : items) b.used_bytes += e.size;
    b.items = items.size();
    return b;
}

namespace {
struct StoredList {
    std::wstring title;
    std::vector<ListRow> rows;
    std::wstring column;
};
std::map<uint32_t, StoredList>& Lists() {
    static std::map<uint32_t, StoredList> lists;
    return lists;
}
}  // namespace

void PutList(uint32_t id, std::wstring title, std::vector<ListRow> rows, std::wstring column) {
    auto& lists = Lists();
    // A long session keeps only the latest few.
    while (lists.size() >= 16 && !lists.contains(id)) lists.erase(lists.begin());
    lists[id] = {std::move(title), std::move(rows), std::move(column)};
}

std::wstring ListColumn(uint32_t id) {
    const auto& lists = Lists();
    const auto it = lists.find(id);
    return it == lists.end() ? std::wstring() : it->second.column;
}

bool GetList(uint32_t id, std::wstring& title, std::vector<ListRow>& rows) {
    const auto& lists = Lists();
    const auto it = lists.find(id);
    if (it == lists.end()) return false;
    title = it->second.title;
    rows = it->second.rows;
    return true;
}

}  // namespace pulse::app::scan
