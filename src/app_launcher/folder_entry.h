#pragma once
#include "../common/explorer_launch_request.h"
#include "../common/reveal_item_entry.h"
#include "../common/shell_open_entry.h"

namespace pulse::launcher {
// Keep native fallback authorization tied to the caller's original
// --shell-open command. Only the argument tail sent to the host is rewritten.
inline browse::Match PrepareFolderEntry(std::wstring_view command, int argc, const wchar_t* const* argv,
                                        std::wstring& tail) {
    using browse::Match;
    if (!argv || argc < 2 || !argv[1]) return Match::Unrelated;
    const std::wstring_view first(argv[1]);
    if (argc == 3 && first == reveal_item_entry::kArgument)
        return argv[2] && reveal_item_entry::ValidTarget(argv[2]) ? Match::Supported : Match::Unsupported;
    if (argc == 2 && (first.starts_with(L"\\\\") ||
        (first.size() >= 3 && first[1] == L':' && (first[2] == L'\\' || first[2] == L'/'))))
        return Match::Supported;

    browse::Request request;
    const auto match = explorer_launch::ClassifyManagerArguments(command, argc, argv, request);
    if (match != Match::Supported) return match;
    if (request.intent == browse::Intent::Reveal) {
        if (!reveal_item_entry::ValidTarget(request.path)) return Match::Unsupported;
        tail = reveal_item_entry::kArgument;
    } else {
        tail = shell_open_entry::kArgument;
    }
    tail += L" " + shell_open_entry::Quote(request.path);
    return Match::Supported;
}
}
