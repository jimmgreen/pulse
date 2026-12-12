#pragma once

#include "preview_file_stamp.h"
#include "request_cancel.h"
#include <list>
#include <string>

namespace pulse::preview {

// Only keep completed responses, never a reader bound to a file. First
// pages have their own budget so a long scroll cannot evict all first views.
class OfficePageCache {
public:
    explicit OfficePageCache(size_t entries = 8, size_t bytes = 8u << 20)
        : max_entries_(entries), max_chars_(bytes / sizeof(wchar_t)) {}

    bool Get(const std::wstring& path, const PreviewFileStamp& stamp, uint64_t key,
             std::wstring& payload, uint32_t& bytes_read, bool& more) {
        if (!stamp.valid || IsCurrentRequestCancelled()) return false;
        for (auto it = pages_.begin(); it != pages_.end();) {
            if (it->path != path) { ++it; continue; }
            if (it->stamp != stamp) {
                chars_ -= it->payload.size();
                it = pages_.erase(it);
                continue;
            }
            if (it->key != key) { ++it; continue; }
            pages_.splice(pages_.begin(), pages_, it);
            payload = it->payload;
            bytes_read = it->bytes_read;
            more = it->more;
            return true;
        }
        return false;
    }

    void Put(const std::wstring& path, const PreviewFileStamp& stamp, uint64_t key,
             const std::wstring& payload, uint32_t bytes_read, bool more) {
        // Pictures can be pruned independently of the original file. Let the
        // renderer republish them rather than replaying a dangling cache path.
        if (!stamp.valid || !max_entries_ || IsCurrentRequestCancelled() || payload.empty() || payload.size() > max_chars_ ||
            payload.find(L"QuickLook") != payload.npos) return;
        while (!pages_.empty() && (pages_.size() >= max_entries_ || chars_ + payload.size() > max_chars_)) {
            chars_ -= pages_.back().payload.size();
            pages_.pop_back();
        }
        pages_.push_front({path, stamp, key, payload, bytes_read, more});
        chars_ += payload.size();
    }

private:
    const size_t max_entries_, max_chars_;
    struct Page {
        std::wstring path;
        PreviewFileStamp stamp;
        uint64_t key;
        std::wstring payload;
        uint32_t bytes_read;
        bool more;
    };
    std::list<Page> pages_;
    size_t chars_ = 0;
};

} // namespace pulse::preview
