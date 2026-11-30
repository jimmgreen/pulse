"""Counts MSVC warnings in a build log, by code and by source folder.

    python scripts/summarize_msvc_warnings.py build.log [--codes C6,C26] [--list out.txt]

Each (file, line, code) counts once, however many targets compiled it.
"""
import argparse, collections, io, re

# "file(12): warning C6011: ..." or "file(12) : warning C6011: ..." (/analyze);
# searched in the whole log since ninja can glue two compiler lines together.
WARN = re.compile(r"(?P<file>[A-Za-z]:\\[^()\r\n:*?\"<>|]+?)\((?P<line>\d+)(?:,\d+)?\)\s?:\s?warning (?P<code>C\d+):\s?(?P<text>[^\r\n]*?)(?=[A-Za-z]:\\|\r|\n|$)")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--codes", default="C6,C26", help="comma-separated code prefixes to keep ('' = all)")
    ap.add_argument("--list", help="write every kept warning to this file")
    ap.add_argument("--top", type=int, default=25)
    ap.add_argument("--encoding", default="utf-8", help="log encoding (mbcs for a non-English VS)")
    a = ap.parse_args()
    prefixes = tuple(p for p in a.codes.split(",") if p)
    seen = {}
    text = io.open(a.log, encoding=a.encoding, errors="replace").read()
    for m in WARN.finditer(text):
        if prefixes and not m["code"].startswith(prefixes):
            continue
        f = m["file"].replace("/", "\\")
        if "\\third_party\\" in f.lower() or "\\windows kits\\" in f.lower() or "\\microsoft visual studio\\" in f.lower():
            continue
        seen.setdefault((f.lower(), int(m["line"]), m["code"]), (f, m["line"], m["code"], m["text"]))
    by_code = collections.Counter(k[2] for k in seen)
    by_dir = collections.Counter()
    for f, _, _, _ in seen.values():
        rel = re.split(r"\\src\\", f, maxsplit=1, flags=re.I)
        by_dir[rel[1].split("\\")[0] if len(rel) == 2 else "(other)"] += 1
    texts = {}
    for f, ln, code, text in seen.values():
        texts.setdefault(code, re.sub(r"'[^']*'", "'…'", text)[:90])
    print(f"{len(seen)} warnings")
    print("\nby code:")
    for code, n in by_code.most_common(a.top):
        print(f"{n:6}  {code}  {texts[code]}")
    print("\nby folder under src:")
    for d, n in by_dir.most_common():
        print(f"{n:6}  {d}")
    if a.list:
        with io.open(a.list, "w", encoding="utf-8") as out:
            for f, ln, code, text in sorted(seen.values()):
                out.write(f"{f}({ln}): {code}: {text}\n")

if __name__ == "__main__":
    main()
