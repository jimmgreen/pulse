#pragma once
#include "../index/content_task_cache_coverage.h"

namespace pulse::bench {
inline void CheckContentCacheCoverage(void (*check)(bool, const char*)) {
    using namespace pulse::index;
    using E = text::Encoding;
    ContentIndexConfig saved, live;
    saved.roots = {{LR"(D:\archive)", E::Auto}};
    live.roots = {{LR"(D:\Archive\Ansi)", E::System}, {LR"(D:\Archive)", E::Auto}, {LR"(D:\New)", E::Auto}};
    ContentSearchRequest request;
    ContentTaskCacheCoverage mixed(live, request);
    mixed.Load(saved);
    const auto old = saved.roots.front().path;
    check(mixed.Allows(LR"(d:\archive\memo.docx)", old), "a new unrelated live root does not invalidate the indexed root");
    check(!mixed.Allows(LR"(d:\new\memo.docx)", old) && !mixed.Allows(LR"(d:\archived\memo.docx)", old),
        "unindexed siblings and similarly prefixed paths cannot reuse this row");
    check(!mixed.Allows(LR"(d:\archive\ansi\memo.txt)", old), "a nested live decoder override requires a live read");
    check(!mixed.Allows(LR"(d:\archive\memo.txt)", LR"(D:\other)"), "a matching path must have a compatible producing root");

    live.roots = {{LR"(D:\Archive\Sub)", E::Auto}};
    live.default_encoding = E::Gb18030;
    ContentTaskCacheCoverage sub(live, request);
    sub.Load(saved);
    check(sub.Allows(LR"(d:\archive\sub\deep\memo.docx)", old) && !sub.Allows(LR"(d:\archive\memo.docx)", old),
        "a nested current root reuses only its own subtree and its actual encoding");
    request.recursive = false;
    request.root = live.roots.front().path;
    ContentTaskCacheCoverage shallow(live, request);
    shallow.Load(saved);
    check(shallow.Allows(LR"(d:\archive\sub\memo.docx)", old) && !shallow.Allows(LR"(d:\archive\sub\deep\memo.docx)", old),
        "nonrecursive cache scope matches directory enumeration depth");
    live.roots = saved.roots = {{LR"(D:\)", E::Auto}};
    ContentSearchRequest system;
    system.skip_system_locations = true;
    ContentTaskCacheCoverage skip(live, system);
    skip.Load(saved);
    check(!skip.Allows(LR"(d:\windows\memo.docx)", saved.roots.front().path) &&
        skip.Allows(LR"(d:\windows-notes\memo.docx)", saved.roots.front().path),
        "cached results use the same system-directory boundary as live work");
}
}
