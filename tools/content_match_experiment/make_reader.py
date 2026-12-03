"""Emit a candidate TU from the current production reader; never edit that source."""
import argparse
from pathlib import Path

p = argparse.ArgumentParser()
p.add_argument("output", type=Path)
args = p.parse_args()
here = Path(__file__).resolve().parent
src = here.parents[1] / "src/index/text_task_reader.cpp"
out = args.output.resolve()
if src.resolve() == out:
    p.error("output must not be production reader")
s = src.read_text(encoding="utf-8")
for inc in ["text_task_reader.h", "../fs/cloud_state.h"]:
    old = f'#include "{inc}"'
    assert s.count(old) == 1, old
    s = s.replace(old, f'#include "{(src.parent / inc).resolve().as_posix()}"')
anchor = '        if (pattern.case_sensitive) found = std::search('
assert s.count(anchor) == 1
s = s.replace(anchor, '''#if PULSE_MATCH_VARIANT != 0
        using namespace pulse::match_experiment;
        const auto* fold = pattern.case_sensitive ? nullptr : pattern.folded_ascii.data();
        const size_t result =
#if PULSE_MATCH_VARIANT == 3 || PULSE_MATCH_VARIANT == 4
            GuardedFind(
#if PULSE_MATCH_VARIANT == 4
                pulse_rs_find,
#else
                CppFind,
#endif
                tail.data(), tail.size(), needle.data(), needle.size(), fold);
#else
#if PULSE_MATCH_VARIANT == 2
            pulse_rs_find
#elif PULSE_MATCH_VARIANT == 1
            CppFind
#else
#error Unknown experiment variant
#endif
            (tail.data(), tail.size(), needle.data(), needle.size(), fold);
#endif
        if (result != fallback) {
            if (result != miss) found = tail.begin() + result;
        } else
#endif
''' + anchor)
s = f'#include "{(here/"match_kernel.h").as_posix()}"\n#if PULSE_MATCH_VARIANT >= 3\n#include "{(here/"guard_v2.h").as_posix()}"\n#endif\n' + s
out.parent.mkdir(parents=True, exist_ok=True)
out.write_text(s, encoding="utf-8")
