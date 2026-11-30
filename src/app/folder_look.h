// folder_look.h — 文件夹外观: a folder's own card cover under the folder card
// style, chosen from its context menu (文件夹外观 ▸). Header-only like
// folder_alias.h: the renderer asks it for every card it draws, so a lookup on
// an empty store is one atomic load.
// Stored in <Pulse data dir>\folder_looks.json, keyed by full path.
#pragma once
#include "../common/json_utils.h"
#include "../common/utf8_file.h"
#include "../common/async_file_writer.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cwchar>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace pulse::app {

// Values: 0 follow Settings; 1..7 a texture (silver, champagne, violet,
// crimson, jade, mist, plum); 11..16 a colour of kFolderLookColors.
inline constexpr int kFolderLookTextureFirst = 1;
inline constexpr int kFolderLookTextureLast = 7;
inline constexpr int kFolderLookColorFirst = 11;
inline constexpr int kFolderLookColorCount = 6;
inline constexpr uint32_t kFolderLookColors[kFolderLookColorCount] = {
    0xE8833A, 0x3FA66B, 0x3D7FD9, 0x8A63D2, 0xD9578A, 0x8A9099};  // orange green blue purple pink grey
inline bool ValidFolderLook(int v) {
    return (v >= kFolderLookTextureFirst && v <= kFolderLookTextureLast) ||
           (v >= kFolderLookColorFirst && v < kFolderLookColorFirst + kFolderLookColorCount);
}

class FolderLookStore {
public:
    static FolderLookStore& Instance() {
        static FolderLookStore store;
        return store;
    }

    // Reads `file` (a missing file is an empty store). Called once at start.
    void Load(const std::wstring& file) {
        std::wstring text;
        std::unordered_map<std::wstring, Entry> loaded;
        if (ReadUtf8File(file, text)) {
            const std::wstring object = json::ExtractObject(text, L"looks");
            json::ForEachMember(object, [&](const std::wstring& key, const std::wstring& raw) {
                const int look = static_cast<int>(std::wcstol(raw.c_str(), nullptr, 10));
                if (!key.empty() && ValidFolderLook(look)) loaded[Key(key)] = Entry{key, look};
            });
        }
        std::lock_guard<std::mutex> lock(mu_);
        file_ = file;
        map_ = std::move(loaded);
        count_.store(map_.size(), std::memory_order_relaxed);
    }

    // The look of `path` (0 = follow Settings).
    int Find(std::wstring_view path) const {
        if (path.empty() || count_.load(std::memory_order_relaxed) == 0) return 0;
        const std::wstring key = Key(path);
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = map_.find(key);
        return it == map_.end() ? 0 : it->second.look;
    }

    // Sets (or, with 0, clears) the look of `path` and saves. False when nothing changed.
    bool Set(const std::wstring& path, int look) {
        if (path.empty() || (look != 0 && !ValidFolderLook(look))) return false;
        const std::wstring key = Key(path);
        std::wstring file, json;
        {
            std::lock_guard<std::mutex> lock(mu_);
            const auto it = map_.find(key);
            if (look == 0) {
                if (it == map_.end()) return false;
                map_.erase(it);
            } else {
                if (it != map_.end() && it->second.look == look) return false;
                map_[key] = Entry{path, look};
            }
            count_.store(map_.size(), std::memory_order_relaxed);
            file = file_;
            json = SerializeLocked();
        }
        if (!file.empty()) GlobalAsyncFileWriter().Submit(std::move(file), std::move(json));
        return true;
    }

    // A rename or move took `from` to `to`: its look, and those under it, follow.
    void Move(const std::wstring& from, const std::wstring& to) {
        if (from.empty() || to.empty() || count_.load(std::memory_order_relaxed) == 0) return;
        const std::wstring from_key = Key(from);
        std::wstring file, json;
        {
            std::lock_guard<std::mutex> lock(mu_);
            std::unordered_map<std::wstring, Entry> moved;
            for (auto it = map_.begin(); it != map_.end();) {
                const std::wstring& k = it->first;
                const bool same = k == from_key;
                const bool under = k.size() > from_key.size() && k.compare(0, from_key.size(), from_key) == 0 &&
                                   k[from_key.size()] == L'\\';
                if (!same && !under) { ++it; continue; }
                Entry e = it->second;
                e.path = to + e.path.substr(std::min(e.path.size(), from.size()));
                moved[Key(e.path)] = e;
                it = map_.erase(it);
            }
            if (moved.empty()) return;
            for (auto& [k, e] : moved) map_[k] = e;
            count_.store(map_.size(), std::memory_order_relaxed);
            file = file_;
            json = SerializeLocked();
        }
        if (!file.empty()) GlobalAsyncFileWriter().Submit(std::move(file), std::move(json));
    }

private:
    struct Entry {
        std::wstring path;  // as given (original case)
        int look = 0;
    };
    static std::wstring Key(std::wstring_view path) {
        if (path.starts_with(L"\\\\?\\UNC\\")) return Key(L"\\\\" + std::wstring(path.substr(8)));
        if (path.starts_with(L"\\\\?\\")) path.remove_prefix(4);
        std::wstring p(path);
        for (auto& c : p) if (c == L'/') c = L'\\';
        while (p.size() > 3 && p.back() == L'\\') p.pop_back();
        if (!p.empty())
            LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, p.c_str(), static_cast<int>(p.size()), p.data(),
                          static_cast<int>(p.size()), nullptr, nullptr, 0);
        return p;
    }
    std::wstring SerializeLocked() const {
        std::wstring out = L"{\n  \"version\": 1,\n  \"looks\": {";
        bool first = true;
        for (const auto& [k, e] : map_) {
            out += first ? L"\n    \"" : L",\n    \"";
            first = false;
            json::Escape(e.path, out);
            out += L"\": " + std::to_wstring(e.look);
        }
        out += first ? L"}\n}\n" : L"\n  }\n}\n";
        return out;
    }
    mutable std::mutex mu_;
    std::wstring file_;
    std::unordered_map<std::wstring, Entry> map_;
    std::atomic<size_t> count_{0};
};

}  // namespace pulse::app
