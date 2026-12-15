// menu_usage.h — how often each context-menu row was used (#ctx-pin-plus).
//
// Feeds the folded menu: 「最近用过」 at the top of 「更多」, the lit 📌 with
// "常用 · N 次" and the settings suggestions. Counts live in day buckets and
// only the last 30 days count; menu_usage.json sits next to context_menu.json.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace pulse::app {

class MenuUsage {
public:
    static constexpr int kWindowDays = 30;
    static constexpr int kFrequentUses = 3;

    // The process-wide store the menu records into (in-memory until SetPath).
    static MenuUsage& Instance();
    // Days since 1970-01-01 in local time.
    static int64_t Today();

    // Loads `path` (missing: empty) and saves there from now on.
    void SetPath(std::wstring path);
    void Record(const std::wstring& key, int64_t day, uint64_t stamp);
    void Record(const std::wstring& key);  // today, now; saves
    int Count(const std::wstring& key, int64_t today, int days = kWindowDays) const;
    int Count(const std::wstring& key) const { return Count(key, Today()); }
    // Most recently used keys first (used within the window).
    std::vector<std::wstring> Recent(size_t limit, int64_t today) const;
    // Keys used at least `min_uses` times in the window, most used first.
    std::vector<std::pair<std::wstring, int>> Frequent(int min_uses, int64_t today) const;
    void Clear() { rows_.clear(); }

    std::wstring ToJson() const;
    bool FromJson(const std::wstring& json);
    bool Save() const;

private:
    struct Row {
        uint64_t last = 0;              // monotonic stamp of the last use
        std::map<int64_t, int> days;    // day -> uses
    };
    void Prune(int64_t today);
    std::unordered_map<std::wstring, Row> rows_;
    std::wstring path_;
    uint64_t clock_ = 0;
};

} // namespace pulse::app
