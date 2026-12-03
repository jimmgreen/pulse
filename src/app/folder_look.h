// folder_look.h — 文件夹外观: a folder's own card cover under the folder card
// style, chosen from its context menu (文件夹外观 ▸): a texture, a colour, or
// a picture (封面图片, also 设为文件夹封面 on a picture). Header-only like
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
                if (!key.empty() && ValidFolderLook(look)) loaded[Key(key)] = Entry{key, look, {}};
            });
            // A cover picture replaces any look the same folder had.
            json::ForEachMember(json::ExtractObject(text, L"covers"), [&](const std::wstring& key, const std::wstring& raw) {
                std::wstring picture;
                if (raw.size() >= 2 && raw.front() == L'"') { size_t at = 1; picture = json::UnescapeString(raw, at); }
                if (!key.empty() && ValidCoverPath(picture)) loaded[Key(key)] = Entry{key, 0, std::move(picture)};
            });
        }
        std::lock_guard<std::mutex> lock(mu_);
        file_ = file;
        map_ = std::move(loaded);
        count_.store(map_.size(), std::memory_order_relaxed);
    }

    // The look of `path` (0 = follow Settings, or a cover picture).
    int Find(std::wstring_view path) const {
        if (path.empty() || count_.load(std::memory_order_relaxed) == 0) return 0;
        const std::wstring key = Key(path);
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = map_.find(key);
        return it == map_.end() ? 0 : it->second.look;
    }

    // The picture chosen as `path`'s cover, or empty.
    std::wstring Cover(std::wstring_view path) const {
        if (path.empty() || count_.load(std::memory_order_relaxed) == 0) return {};
        const std::wstring key = Key(path);
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = map_.find(key);
        return it == map_.end() ? std::wstring{} : it->second.cover;
    }

    // A cover picture as stored: a local path without the \\?\ prefix tabs may carry.
    static std::wstring PlainCoverPath(std::wstring picture) {
        if (picture.starts_with(L"\\\\?\\") && !picture.starts_with(L"\\\\?\\UNC\\")) picture.erase(0, 4);
        return picture;
    }

    // A local absolute file path ('|' would split the preview request).
    static bool ValidCoverPath(const std::wstring& picture) {
        return picture.size() > 3 && picture.size() < 32768 && picture[1] == L':' && picture[2] == L'\\' &&
               picture.find(L'|') == std::wstring::npos;
    }

    // Makes `picture` the cover of `path` (replacing its look) and saves; an
    // empty picture removes the cover. False when nothing changed.
    bool SetCover(const std::wstring& path, const std::wstring& chosen) {
        const std::wstring picture = PlainCoverPath(chosen);
        if (path.empty() || (!picture.empty() && !ValidCoverPath(picture))) return false;
        const std::wstring key = Key(path);
        std::wstring file, json;
        {
            std::lock_guard<std::mutex> lock(mu_);
            const auto it = map_.find(key);
            if (picture.empty()) {
                if (it == map_.end() || it->second.cover.empty()) return false;
                map_.erase(it);
            } else {
                if (it != map_.end() && it->second.cover == picture) return false;
                map_[key] = Entry{path, 0, picture};
            }
            count_.store(map_.size(), std::memory_order_relaxed);
            file = file_;
            json = SerializeLocked();
        }
        if (!file.empty()) GlobalAsyncFileWriter().Submit(std::move(file), std::move(json));
        return true;
    }

    // Sets (or, with 0, clears) the look of `path` and saves; either replaces a
    // cover picture. False when nothing changed.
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
                if (it != map_.end() && it->second.look == look && it->second.cover.empty()) return false;
                map_[key] = Entry{path, look, {}};
            }
            count_.store(map_.size(), std::memory_order_relaxed);
            file = file_;
            json = SerializeLocked();
        }
        if (!file.empty()) GlobalAsyncFileWriter().Submit(std::move(file), std::move(json));
        return true;
    }

    // A rename or move took `from` to `to`: its look, and those under it, follow;
    // so does a cover picture that was renamed or moved, or lives under it.
    void Move(const std::wstring& from, const std::wstring& to) {
        if (from.empty() || to.empty() || count_.load(std::memory_order_relaxed) == 0) return;
        const std::wstring from_key = Key(from);
        const auto inside = [&](const std::wstring& k) {
            return k == from_key || (k.size() > from_key.size() && k.compare(0, from_key.size(), from_key) == 0 &&
                                     k[from_key.size()] == L'\\');
        };
        std::wstring file, json;
        {
            std::lock_guard<std::mutex> lock(mu_);
            bool covers = false;
            const std::wstring plain_from = PlainCoverPath(from), plain_to = PlainCoverPath(to);
            for (auto& [k, e] : map_)
                if (!e.cover.empty() && inside(Key(e.cover))) {
                    e.cover = plain_to + e.cover.substr(std::min(e.cover.size(), plain_from.size()));
                    covers = true;
                }
            std::unordered_map<std::wstring, Entry> moved;
            for (auto it = map_.begin(); it != map_.end();) {
                if (!inside(it->first)) { ++it; continue; }
                Entry e = it->second;
                e.path = to + e.path.substr(std::min(e.path.size(), from.size()));
                moved[Key(e.path)] = e;
                it = map_.erase(it);
            }
            if (moved.empty() && !covers) return;
            for (auto& [k, e] : moved) map_[k] = e;
            count_.store(map_.size(), std::memory_order_relaxed);
            file = file_;
            json = SerializeLocked();
        }
        if (!file.empty()) GlobalAsyncFileWriter().Submit(std::move(file), std::move(json));
    }

private:
    struct Entry {
        std::wstring path;   // as given (original case)
        int look = 0;
        std::wstring cover;  // a cover picture (then look is 0)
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
            if (e.look == 0) continue;
            out += first ? L"\n    \"" : L",\n    \"";
            first = false;
            json::Escape(e.path, out);
            out += L"\": " + std::to_wstring(e.look);
        }
        out += first ? L"},\n  \"covers\": {" : L"\n  },\n  \"covers\": {";
        first = true;
        for (const auto& [k, e] : map_) {
            if (e.cover.empty()) continue;
            out += first ? L"\n    \"" : L",\n    \"";
            first = false;
            json::Escape(e.path, out);
            out += L"\": \"";
            json::Escape(e.cover, out);
            out += L"\"";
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
