#include "setup_options.h"
#include <cstdio>
int main() {
    using namespace pulse::setup;
    int failures = 0;
    auto check = [&](bool ok, const char* name) { std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name); if (!ok) ++failures; };
    Tasks t;
    check(t.global_search, "feature defaults");
    ApplyTaskList(L"globalsearch,startup", t, true);
    check(t.global_search && t.startup && !t.index_service && !t.desktop_icon, "replace tasks");
    ApplyTaskList(L"!globalsearch", t, false);
    check(!t.global_search && t.startup, "merge tasks");
    Tasks roundtrip;
    ApplyTaskList(FormatTaskList(t), roundtrip, true);
    check(FormatTaskList(t) == FormatTaskList(roundtrip), "round trip");
    const auto options = ParseOptions(L"setup.exe /TASKS=globalsearch /MERGETASKS=!globalsearch");
    Tasks parsed;
    ApplyTaskList(*options.tasks, parsed, true);
    ApplyTaskList(*options.merge_tasks, parsed, false);
    check(!parsed.global_search && !parsed.index_service, "command line");
    ApplyRememberedTaskList(L"indexservice,startup", t);
    check(t.global_search && t.startup, "legacy remembered tasks");
    ApplyRememberedTaskList(L"indexservice,!globalsearch", t);
    check(!t.global_search, "remember explicit feature opt out");
    ApplyTaskList(L"indexservice", t, true);
    check(!t.global_search, "explicit old task list replaces all");
    return failures ? 1 : 0;
}
