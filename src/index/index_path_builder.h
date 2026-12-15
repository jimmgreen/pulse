#pragma once
#include "index_parent_chain.h"
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::index {

// Return an entire absolute path or an empty failure; never a truncated suffix.
template<class Parent, class Name>
std::wstring BuildCompleteIndexPath(int32_t id, int32_t count, Parent parent, Name name) {
    constexpr size_t max_chars = 32766;
    ParentChainGuard guard(count);
    // Most result rows have only a few ancestors. Keep the first 16 views
    // on the stack and spill once for deeper directory trees.
    std::wstring_view local[16];
    std::vector<std::wstring_view> deep;
    size_t depth = 0;
    size_t chars = 0;
    int32_t current = id;
    while (guard.Visit(current)) {
        const std::wstring_view part = name(current);
        if (part.empty() || part.size() > max_chars - chars) return {};
        chars += part.size();
        if (depth) {
            if (chars == max_chars) return {};
            ++chars;
        }
        if (depth < std::size(local)) local[depth] = part;
        else {
            if (deep.empty()) {
                deep.reserve(2 * std::size(local));
                deep.assign(std::begin(local), std::end(local));
            }
            deep.push_back(part);
        }
        ++depth;
        current = parent(current);
        if (current == -1) break;
    }
    if (!depth || current != -1) return {};
    const std::span<const std::wstring_view> parts(deep.empty() ? local : deep.data(), depth);
    const auto root = parts.back();
    const bool drive = root.size() == 2 && root[1] == L':' &&
        ((root[0] >= L'A' && root[0] <= L'Z') || (root[0] >= L'a' && root[0] <= L'z'));
    const bool unc = root.size() > 2 && root[0] == L'\\' && root[1] == L'\\';
    if (!drive && !unc) return {};
    std::wstring result;
    result.reserve(chars + 1);
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
        if (!result.empty() && result.back() != L'\\') result += L'\\';
        result.append(*it);
        if (it == parts.rbegin() && drive) result += L'\\';
    }
    return result.size() <= max_chars ? result : std::wstring();
}

} // namespace pulse::index
