// menu_usage.cpp — see menu_usage.h.
#include "menu_usage.h"
#include "../common/config_json.h"
#include "../common/json_utils.h"
#include "../common/utf8_file.h"
#include "../common/async_file_writer.h"
#include <algorithm>
#include <ctime>
#include <windows.h>

namespace pulse::app {

MenuUsage& MenuUsage::Instance() {
    static MenuUsage usage;
    return usage;
}

int64_t MenuUsage::Today() {
    SYSTEMTIME local{};
    GetLocalTime(&local);
    FILETIME ft{};
    SystemTimeToFileTime(&local, &ft);
    ULARGE_INTEGER t{};
    t.LowPart = ft.dwLowDateTime;
    t.HighPart = ft.dwHighDateTime;
    // 100 ns ticks since 1601 -> days since 1970.
    return static_cast<int64_t>(t.QuadPart / 864000000000ULL) - 134774;
}

void MenuUsage::SetPath(std::wstring path) {
    path_ = std::move(path);
    rows_.clear();
    std::wstring json;
    if (!path_.empty() && ReadUtf8File(path_, json)) FromJson(json);
}

void MenuUsage::Record(const std::wstring& key, int64_t day, uint64_t stamp) {
    if (key.empty()) return;
    Row& row = rows_[key];
    ++row.days[day];
    row.last = stamp;
    clock_ = (std::max)(clock_, stamp);
    Prune(day);
}

void MenuUsage::Record(const std::wstring& key) {
    if (key.empty()) return;
    Record(key, Today(), clock_ + 1);
    Save();
}

void MenuUsage::Prune(int64_t today) {
    for (auto it = rows_.begin(); it != rows_.end();) {
        auto& days = it->second.days;
        while (!days.empty() && days.begin()->first <= today - kWindowDays) days.erase(days.begin());
        it = days.empty() ? rows_.erase(it) : std::next(it);
    }
}

int MenuUsage::Count(const std::wstring& key, int64_t today, int days) const {
    const auto it = rows_.find(key);
    if (it == rows_.end()) return 0;
    int total = 0;
    for (const auto& [day, uses] : it->second.days)
        if (day > today - days && day <= today) total += uses;
    return total;
}

std::vector<std::wstring> MenuUsage::Recent(size_t limit, int64_t today) const {
    std::vector<std::pair<uint64_t, std::wstring>> used;
    for (const auto& [key, row] : rows_)
        if (Count(key, today) > 0) used.emplace_back(row.last, key);
    std::sort(used.begin(), used.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<std::wstring> out;
    for (auto& [stamp, key] : used) {
        if (out.size() >= limit) break;
        out.push_back(std::move(key));
    }
    return out;
}

std::vector<std::pair<std::wstring, int>> MenuUsage::Frequent(int min_uses, int64_t today) const {
    std::vector<std::pair<std::wstring, int>> out;
    for (const auto& [key, row] : rows_) {
        const int uses = Count(key, today);
        if (uses >= min_uses) out.emplace_back(key, uses);
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    return out;
}

// {"version":1,"rows":"<key>\t<last>\t<day>:<uses>,<day>:<uses>\n..."}
std::wstring MenuUsage::ToJson() const {
    std::wstring lines;
    for (const auto& [key, row] : rows_) {
        lines += key;
        lines += L'\t';
        lines += std::to_wstring(row.last);
        lines += L'\t';
        bool first = true;
        for (const auto& [day, uses] : row.days) {
            if (!first) lines += L',';
            lines += std::to_wstring(day) + L':' + std::to_wstring(uses);
            first = false;
        }
        lines += L'\n';
    }
    std::wstring escaped;
    pulse::json::Escape(lines, escaped);
    return L"{\n  \"version\":1,\n  \"rows\":\"" + escaped + L"\"\n}\n";
}

bool MenuUsage::FromJson(const std::wstring& json) {
    if (!pulse::json::ValidConfigObject(json)) return false;
    rows_.clear();
    const std::wstring lines = pulse::json::ExtractString(json, L"rows");
    for (size_t at = 0; at < lines.size();) {
        size_t end = lines.find(L'\n', at);
        if (end == std::wstring::npos) end = lines.size();
        const std::wstring line = lines.substr(at, end - at);
        at = end + 1;
        const size_t tab1 = line.find(L'\t');
        const size_t tab2 = tab1 == std::wstring::npos ? tab1 : line.find(L'\t', tab1 + 1);
        if (tab2 == std::wstring::npos || tab1 == 0) continue;
        Row row;
        row.last = wcstoull(line.c_str() + tab1 + 1, nullptr, 10);
        for (size_t p = tab2 + 1; p < line.size();) {
            size_t comma = line.find(L',', p);
            if (comma == std::wstring::npos) comma = line.size();
            const size_t colon = line.find(L':', p);
            if (colon != std::wstring::npos && colon < comma) {
                const int64_t day = _wcstoi64(line.c_str() + p, nullptr, 10);
                const int uses = _wtoi(line.c_str() + colon + 1);
                if (uses > 0) row.days[day] += uses;
            }
            p = comma + 1;
        }
        if (row.days.empty()) continue;
        clock_ = (std::max)(clock_, row.last);
        rows_[line.substr(0, tab1)] = std::move(row);
    }
    return true;
}

bool MenuUsage::Save() const {
    if (path_.empty()) return true;
    return GlobalAsyncFileWriter().Submit(path_, ToJson());
}

} // namespace pulse::app
