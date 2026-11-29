# Static analysis: clang-tidy and MSVC /analyze (2026-11-26)

The third C++ hardening step, after splitting `app_input.cpp` and adding the
ASan build. Both tools only report; they are not part of the release build.

## How to run

All analysis builds live in their own build directories next to the normal
ones (`build-rel`, `build-asan`, `build-analyze`).

### clang-tidy

Uses Visual Studio's own clang-tidy (`VC\Tools\Llvm\x64\bin`) and the checks
in `.clang-tidy` at the repo root.

```bat
call scripts\vcvars.bat
cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -S . -B build-rel
powershell -File scripts\run_clang_tidy.ps1 -BuildDir build-rel ^
    -Filter "[\\/]src[\\/](index|preview_host|fs|common|ipc)[\\/]"
```

One log per file goes to `build-rel\clang-tidy-logs`, plus `findings.txt`
(one line per file/line/check) and `summary.txt` (count per check).
`src\bench` and `third_party` are skipped by default. The 140 parsing-side
files take about 25 minutes with 8 jobs.

### MSVC /analyze

```bat
call scripts\vcvars.bat
cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DPULSE_ANALYZE=ON -S . -B build-analyze
ninja -C build-analyze -k 0 pulse pulse_preview pulse_document pulse_index pulse_content > analyze.log 2>&1
python scripts\summarize_msvc_warnings.py analyze.log --list analyze_list.txt
```

`PULSE_ANALYZE` adds `/analyze /analyze:external- /external:anglebrackets
/external:W0`, so SDK and third-party headers are not analyzed. The five
executables (914 steps) build in about 15 minutes.

## First run

### clang-tidy (src/index, preview_host, fs, common, ipc: 140 files)

With the broad first check set: 240 findings. Nearly all are deliberate code,
and those checks are now off in `.clang-tidy` (the file lists why):

| Check | Count | Why it is off |
|---|---|---|
| cert-err33-c | 53 | snprintf/fclose results not needed |
| bugprone-exception-escape | 44 | noexcept functions whose only throw is std::bad_alloc |
| bugprone-empty-catch | 31 | deliberate best-effort paths |
| bugprone-incorrect-roundings | 23 | `+ 0.5` on sizes that are never negative |
| bugprone-suspicious-stringview-data-usage | 19 | `data()` always passed with an explicit length |
| inc-dec-in-conditions, throwing-static-initialization, multi-level-implicit-pointer-conversion, sizeof-container | 27 | intended |
| suspicious-string-compare, unused-return-value, invalid-enum-default-initialization, signed-char-misuse, not-null-terminated-result, bool-pointer-implicit-conversion, unchecked-string-to-number-conversion | 25 | intended (`!_wcsicmp`, `release()` after a handoff, PackBits counts, optional out-parameters) |

After the fixes below, the remaining checks report **16 findings**, all read
and judged to be false positives. That is the baseline:

- use-after-move ×5: `descend ? full : std::move(full)` (only moved when it is
  not used again); `old_path` and `shape` are reassigned before the next use;
  the final batch flush in `content_index.cpp`.
- DeadStores ×5: values read through a reference or a lambda capture.
- misplaced-widening-cast ×3, too-small-loop-variable ×1: ranges are bounded
  (26×26 pinyin pairs, Huffman tables, at most 256 icon entries).
- CallAndMessage ×1 (`DecodeApngFrame`): analyzer path through a lambda.
- throw-by-value ×1: `diagnostics_archive.cpp` throws a DWORD error code by name; caught by value.

### /analyze (pulse, pulse_preview, pulse_document, pulse_index, pulse_content)

415 C6xxx warnings after de-duplication:

| Code | Count | Notes |
|---|---|---|
| C6262 | 223 | functions with more than 16 KB of stack (64 KB read buffers); intended |
| C6387 / C6011 | 59 / 23 | possible NULL; mostly SAL noise (GetProcAddress results checked, `hwnd` that cannot be null) |
| C6031 | 56 | ignored return values (CoInitializeEx, SetThreadToken) |
| C6320 / C6322 | 12 / 4 | `__except(EXCEPTION_EXECUTE_HANDLER)` in crash guards |
| others | 38 | read one by one, see below |

The reported buffer overrun in `NameSortKey` is a false positive:
LCMapStringEx takes the size in bytes when LCMAP_SORTKEY is set. So are the
palette reads (`% 7`), `page_scroll_` (bounds checked) and the
GIF/TIFF/DIB row copies.

## Fixed

- `content_search.cpp` `SampleHash` (duplicate finder): when the head read
  returned fewer than 64 KB, the hash covered the wrong bytes, a gap of zeros
  instead of the tail sample. It now hashes the two ranges that were actually
  filled. (clang-tidy misplaced-widening-cast)
- `drag_drop.cpp`: five `GlobalLock` results were used without a check
  (DROPFILES, CIDA, DWORD formats, FileNameW). On failure the handle is now
  freed and the format is not offered. (C6011/C6387)
- `crash_reporter.cpp`: `recoverable ? EXCEPTION_EXECUTE_HANDLER :
  EXCEPTION_EXECUTE_HANDLER` simplified; every path already returns
  EXECUTE_HANDLER. (misc-redundant-expression)
- `dialog_adaptive_attach.cpp`: `id == 100 || id == 0x0064` tested the same
  value twice. (C6287)
- `content_index.cpp`: the final flush tests `ok` before it looks at the
  moved-from batch. (bugprone-use-after-move; harmless before)

## Next

- Run clang-tidy over `src/app` and `src/ui` (about 600 files, roughly two
  hours with 8 jobs).
- Keep the current `.clang-tidy` set at zero new findings in the parsing code.
