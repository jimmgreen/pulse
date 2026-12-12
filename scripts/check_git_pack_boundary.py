"""Check the production Ninja link graph and the Git pack/host binaries.

Run after building pulse: python scripts/check_git_pack_boundary.py --build-dir build
Pass --picker-build-dir build-x86 to also check a separately built x86 picker.
"""
import argparse
from pathlib import Path


# git_status.cpp is shared with SVN; git_ui.cpp projects pack data into the
# existing file manager. Neither is the status engine or a Git window.
PACK_OBJECTS = {
    f"git_{unit}.cpp.obj" for unit in (
        "runner", "status_engine", "pack_commands", "pack_windows",
        "branches", "changes", "conflict", "history", "branch_popup",
        "window", "window_conflict", "window_history", "image_compare",
    )
}
MARKERS = ("PulseGitWindow", "PulseGitBranchPopup", "status --porcelain=v2",
           "for-each-ref --sort=-committerdate", "log --topo-order --decorate=full")
PICKER = "PulsePickerUiProof.dll"


def check_build(build: Path, binaries: list[str], errors: list[str]) -> None:
    rules = (build / "build.ninja").read_text(encoding="utf-8").splitlines()
    for binary in binaries:
        path = build / binary
        pack = binary == "Pulse.Git.dll"
        for i, rule in enumerate(rules):
            if not rule.startswith("build ") or binary not in rule.partition(": ")[0].split():
                continue
            # Pulse builds the catalog from the DLL. Order-only dependencies
            # after || are intentionally NOT inputs to the executable linker.
            direct = rule.partition(": ")[2].partition(" || ")[0]
            for j in range(i + 1, len(rules)):
                if not rules[j].startswith("  "):
                    break
                if rules[j].startswith("  LINK_LIBRARIES ="):
                    direct += " " + rules[j]
            break
        else:
            errors.append(f"{path}: no Ninja link rule")
            continue

        inputs = direct.replace("\\", "/").split()
        objects = {item.rsplit("/", 1)[-1] for item in inputs if item.endswith(".obj")}
        if not objects:
            errors.append(f"{path}: failed to read linked objects")
        if pack:
            missing = PACK_OBJECTS - objects
            if missing:
                errors.append(f"{path}: missing Git objects: {sorted(missing)}")
        else:
            leaked = (objects & PACK_OBJECTS) | {
                item for item in inputs if "/src/git_pack/" in item or "pulse.git.lib" in item.lower()
            }
            if leaked:
                errors.append(f"{path}: directly linked Git inputs: {sorted(leaked)}")

        # A picker can be configured but not built in the normal release job.
        if binary == PICKER and not path.exists() and len(binaries) > 1:
            print(f"{path}: checked link graph only (not built)")
            continue
        data = path.read_bytes()
        for marker in MARKERS:
            if (marker.encode("utf-16-le") in data) != pack:
                errors.append(f"{path}: {'missing' if pack else 'embedded'} Git marker {marker!r}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--picker-build-dir", type=Path)
    args = parser.parse_args()
    errors = []
    check_build(args.build_dir, ["pulse.exe", "Pulse.Git.dll", PICKER], errors)
    if args.picker_build_dir:
        check_build(args.picker_build_dir, [PICKER], errors)
    if errors:
        raise SystemExit("\n".join(errors))
    print("Git boundary check passed: Git engine and windows belong to the optional DLL.")


if __name__ == "__main__":
    main()
