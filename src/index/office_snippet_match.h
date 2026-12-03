#pragma once
#include <array>
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::index {
// The OOXML extractor appends UTF-16 in runs. Preserve partial matches across
// runs without rescanning the previous run on every XML or formatting node.
class OfficeSnippetMatch {
public:
    OfficeSnippetMatch(std::wstring_view needle, bool case_sensitive) : case_sensitive_(case_sensitive) {
        if (needle.empty()) return; // full extraction, e.g. background indexing
        if (!case_sensitive_) {
            for (size_t i = 0; i < ascii_.size(); ++i) ascii_[i] = static_cast<wchar_t>(towlower(static_cast<wchar_t>(i)));
        }
        needle_.reserve(needle.size());
        for (wchar_t ch : needle) needle_.push_back(Fold(ch));
        prefix_.resize(needle_.size());
        for (size_t i = 1, k = 0; i < needle_.size(); ++i) {
            while (k && needle_[i] != needle_[k]) k = prefix_[k - 1];
            if (needle_[i] == needle_[k]) ++k;
            prefix_[i] = k;
        }
    }

    bool SnippetReady(std::wstring_view body) {
        if (ready_ || needle_.empty() || checked_ == body.size()) return ready_;
        size_t suffix_start = checked_;
        if (found_ == body.npos) {
            for (; checked_ < body.size(); ++checked_) {
                const wchar_t ch = Fold(body[checked_]);
                while (partial_ && ch != needle_[partial_]) partial_ = prefix_[partial_ - 1];
                if (ch == needle_[partial_]) ++partial_;
                if (partial_ == needle_.size()) {
                    found_ = checked_ + 1 - partial_;
                    // Only the preceding 80 units affect the displayed left edge.
                    const size_t left = found_ > kSnippetChars / 3 ? found_ - kSnippetChars / 3 : 0;
                    const auto newline = body.substr(left, found_ - left).rfind(L'\n');
                    snippet_start_ = newline == body.npos ? left : left + newline + 1;
                    suffix_start = found_;
                    break;
                }
            }
            if (found_ == body.npos) return false;
        }
        checked_ = body.size();
        // MakeContentHit shows at most 240 UTF-16 units and looks one unit
        // past a clipped edge to avoid splitting a surrogate pair. Do not
        // return a formatting-run boundary as if it were the end of a line.
        ready_ = body.size() - snippet_start_ > kSnippetChars || body.find(L'\n', suffix_start) != body.npos;
        return ready_;
    }

private:
    wchar_t Fold(wchar_t ch) const {
        if (case_sensitive_) return ch;
        return static_cast<unsigned>(ch) < ascii_.size() ? ascii_[ch] : static_cast<wchar_t>(towlower(ch));
    }
    static constexpr size_t kSnippetChars = 240;
    size_t snippet_start_ = 0;
    bool case_sensitive_, ready_ = false;
    std::wstring needle_;
    std::vector<size_t> prefix_;
    size_t checked_ = 0, partial_ = 0, found_ = std::wstring_view::npos;
    std::array<wchar_t, 128> ascii_{};
};
}
