// scan_list.h - The rows a pulse:ai-list:<id> tab shows (the duplicate finder's
// results), and the state of a drive's Recycle Bin.
#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace pulse::app::scan {

// The current user's Recycle Bin on one drive.
struct BinState {
    bool available = false;               // local fixed disk with the bin on
    uint64_t max_bytes = 0, used_bytes = 0, items = 0;
};
BinState ReadBin(wchar_t drive);

// A row of the list (the reason in the 类型 column; checked rows open
// selected). UI thread only.
struct ListRow {
    std::wstring path, reason;
    uint64_t bytes = 0;
    FILETIME mtime{};
    bool dir = false;
    bool on = true;
    // Duplicates (flow E): rows of one group share `group` (1..254) and its
    // header `group_label`; 0 lists flat.
    uint8_t group = 0;
    std::wstring group_label;
};
// `column` names the 类型 column (empty: 原因).
void PutList(uint32_t id, std::wstring title, std::vector<ListRow> rows, std::wstring column = {});
bool GetList(uint32_t id, std::wstring& title, std::vector<ListRow>& rows);
std::wstring ListColumn(uint32_t id);

}  // namespace pulse::app::scan
