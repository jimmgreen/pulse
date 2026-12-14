#pragma once
#include "../content_task_search.h"

namespace pulse::index::enhanced {
std::shared_ptr<Session> NewSession();
inline std::wstring_view SemanticText(const ContentSearchRequest& request) {
    if (request.mode != ContentSearchMode::Content || request.case_sensitive || request.whole_word ||
        !request.excluded_needles.empty() || request.needles.size() > 1 ||
        (!request.needles.empty() && request.needles.front() != request.needle)) return {};
    std::wstring_view text = request.needle;
    if ((text.starts_with(L"语义") || text.starts_with(L"語義") || text.starts_with(L"語意")) &&
        text.size() > 2 && (text[2] == L':' || text[2] == L'：')) text.remove_prefix(3);
    else if (text.starts_with(L"semantic:")) text.remove_prefix(9);
    else return {};
    const auto first = text.find_first_not_of(L" \t\r\n");
    if (first == text.npos) return {};
    return text.substr(first, text.find_last_not_of(L" \t\r\n") - first + 1);
}

bool Search(const ContentIndexConfig&, ContentSearchRequest, std::wstring_view question,
            const std::atomic<bool>&, ContentTaskCache, ContentBatchCallback, ContentSessionOfficeCache*, Session*);
} // namespace pulse::index::enhanced
