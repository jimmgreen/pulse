"""Check the primary Pulse checkout and coordinate cooperating local agents."""

import argparse
from contextlib import closing
from datetime import datetime, timezone
from pathlib import Path
import re
import sqlite3
import subprocess
import sys


def git(*args):
    result = subprocess.run(["git", "--no-optional-locks", *args], capture_output=True)
    if result.returncode:
        raise ValueError(result.stderr.decode("utf-8", "replace").strip())
    return result.stdout.decode("utf-8").rstrip("\n")


def overlap(a, b):
    return a == b or a.startswith(b + "/") or b.startswith(a + "/")


def scope(root, name):
    path = Path(name)
    if path.anchor or ".." in path.parts or ":" in name:
        raise ValueError(f"Use a repository-relative path: {name}")
    relative = (root / path).resolve().relative_to(root)
    if not relative.parts or relative.parts[0].lower() == ".git":
        raise ValueError(f"Invalid scope: {name}")
    return relative.as_posix().casefold()


def run(args):
    root = Path(git("rev-parse", "--show-toplevel")).resolve()
    common = Path(git("rev-parse", "--path-format=absolute", "--git-common-dir"))
    primary = Path(git("worktree", "list", "--porcelain", "-z").split("\0")[0][9:]).resolve()
    branch = git("branch", "--show-current")
    head = git("rev-parse", "--short", "HEAD")
    version = (root / "version.txt").read_text(encoding="utf-8-sig").strip()
    print(f"{root}  {branch or 'DETACHED'}  {head}  v{version}")
    errors = []
    if root != primary or branch != "main" or root != Path(__file__).resolve().parents[1]:
        errors.append(f"Use main in {primary}. Do not switch branches automatically.")
    gitdir = Path(git("rev-parse", "--absolute-git-dir"))
    for marker in ("index.lock", "MERGE_HEAD", "CHERRY_PICK_HEAD", "REVERT_HEAD",
                   "rebase-merge", "rebase-apply", "sequencer"):
        if (gitdir / marker).exists():
            errors.append(f"Git operation or lock present: {marker}")
    if git("ls-files", "--unmerged"):
        errors.append("Unresolved index entries")
    if errors and args.action != "status":
        raise ValueError("\n".join(errors))

    db = common / "pulse-workspace.sqlite3"
    if args.action == "status":
        print(git("status", "--short", "--untracked-files=normal") or "Clean")
        if db.exists():
            with closing(sqlite3.connect(db)) as conn:
                for row in conn.execute("SELECT task, path, head, started FROM claims ORDER BY task, path"):
                    print("  ".join(row))
        if errors:
            raise ValueError("\n".join(errors))
        return

    if not re.fullmatch(r"[a-z0-9][a-z0-9_-]{2,63}", args.task):
        raise ValueError("Use a unique lowercase task id (3-64 letters, digits, - or _).")
    paths = {scope(root, p) for p in args.paths} if args.action == "claim" else set()
    with closing(sqlite3.connect(db)) as conn, conn:
        conn.execute("BEGIN IMMEDIATE")
        conn.execute("CREATE TABLE IF NOT EXISTS claims "
                     "(task TEXT, path TEXT PRIMARY KEY, head TEXT, started TEXT)")
        if args.action == "release":
            if not conn.execute("DELETE FROM claims WHERE task = ?", (args.task,)).rowcount:
                raise ValueError(f"No claim for {args.task}")
            print(f"Released {args.task}")
            return
        for task, held in conn.execute("SELECT task, path FROM claims"):
            if task == args.task or any(overlap(p, held) for p in paths):
                raise ValueError(f"Already claimed by {task}: {held}")
        dirty = git("status", "--porcelain=v1", "--no-renames", "-z", "-uall")
        for item in dirty.split("\0"):
            if item and any(overlap(p, item[3:].casefold()) for p in paths):
                raise ValueError(f"Existing work in scope: {item}")
        now = datetime.now(timezone.utc).isoformat(timespec="seconds")
        conn.executemany("INSERT INTO claims VALUES (?, ?, ?, ?)",
                         [(args.task, p, head, now) for p in sorted(paths)])
        print(f"Claimed {args.task}: {', '.join(sorted(paths))}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    commands.add_parser("status")
    claim = commands.add_parser("claim")
    claim.add_argument("task")
    claim.add_argument("paths", nargs="+")
    commands.add_parser("release").add_argument("task")
    try:
        run(parser.parse_args())
    except (ValueError, OSError, sqlite3.Error) as error:
        print(error, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
