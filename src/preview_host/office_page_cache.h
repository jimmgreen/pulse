#pragma once

#include "preview_file_stamp.h"
#include "request_cancel.h"
#include <list>
#include <string>

namespace pulse::preview {

// Only keep completed first responses. A cached table or text page is a value,
// never a reader bound to a file. Continuations still validate their own cursor.
class OfficePageCache {
public:
    bool Get(const std::wstring& path, const PreviewFileStamp& stamp, uint32_t sheet,
             std::wstring& payload, uint32_t& bytes_read, bool& more) {
        if (!stamp.valid || IsCurrentRequestCancelled()) return false;
        for (auto it = pages_.begin(); it != pages_.end();) {
            if (it->path != path) { ++it; continue; }
            if (it->stamp != stamp) {
                chars_ -= it->payload.size();
                it = pages_.erase(it);
                continue;
            }
            if (it->sheet != sheet) { ++it; continue; }
            pages_.splice(pages_.begin(), pages_, it);
            payload = it->payload;
            bytes_read = it->bytes_read;
            more = it->more;
            return true;
        }
        return false;
    }

    void Put(const std::wstring& path, const PreviewFileStamp& stamp, uint32_t sheet,
             const std::wstring& payload, uint32_t bytes_read, bool more) {
        // Pictures can be pruned independently of the original file. Let the
        // renderer republish them rather than replaying a dangling cache path.
        if (!stamp.valid || IsCurrentRequestCancelled() || payload.empty() || payload.size() > kChars ||
            payload.find(L"QuickLook") != payload.npos) return;
        while (!pages_.empty() && (pages_.size() >= 8 || chars_ + payload.size() > kChars)) {
            chars_ -= pages_.back().payload.size();
            pages_.pop_back();
        }
        pages_.push_front({path, stamp, sheet, payload, bytes_read, more});
        chars_ += payload.size();
    }

private:
    static constexpr size_t kChars = (8u << 20) / sizeof(wchar_t);
    struct Page {
        std::wstring path;
        PreviewFileStamp stamp;
        uint32_t sheet;
        std::wstring payload;
        uint32_t bytes_read;
        bool more;
    };
    std::list<Page> pages_;
    size_t chars_ = 0;
};

} // namespace pulse::preview
