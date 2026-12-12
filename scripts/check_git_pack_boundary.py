"""Check the production Ninja link graph and the Git pack/host binaries.

Run after building pulse: python scripts/check_git_pack_boundary.py --build-dir build
Pass --picker-build-dir build-x86 to also check a separately built x86 picker.
"""
import argparse
import hashlib
import json
import lzma
import struct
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


def check_installer(installer: Path, host: Path, errors: list[str]) -> None:
    """Check the actual setup payload, not just the files in the build tree."""
    binary = installer.read_bytes()
    trailer = struct.Struct("<8sQQ32s")
    marker = binary.rfind(b"PULSEPK1")
    if marker < 0 or marker + trailer.size > len(binary):
        errors.append(f"{installer}: missing setup trailer")
        return
    _, start, size, digest = trailer.unpack_from(binary, marker)
    payload = binary[start:start + size]
    if not size or start + size > marker or hashlib.sha256(payload).digest() != digest:
        errors.append(f"{installer}: invalid setup payload bounds or hash")
        return
    try:
        decoder = lzma.LZMADecompressor(memlimit=256 * 1024 * 1024)
        raw = decoder.decompress(payload, max_length=384 * 1024 * 1024)
        if not decoder.eof or len(raw) < 8 or raw[:4] not in (b"PPKM", b"PPK2"):
            raise ValueError("invalid or oversized setup payload")
        length = struct.unpack_from("<I", raw, 4)[0]
        if length > len(raw) - 8:
            raise ValueError("invalid setup manifest bounds")
        files = json.loads(raw[8:8 + length])["files"]
        expected_host = hashlib.sha256(host.read_bytes()).hexdigest()
        offset, hosts = 8 + length, 0
        spans = []
        for entry in files:
            parts = entry["path"].replace("\\", "/").lower().split("/")
            if (parts[-1] == "pulse.git.dll" or parts[-1].startswith("git-") and parts[-1].endswith(".lzms")
                    or any(a == "packs" and b == "git" for a, b in zip(parts, parts[1:]))):
                errors.append(f"{installer}: bundled Git pack file {entry['path']}")
            link = entry.get("link_to")
            size = entry["size"]
            if type(size) is not int or size < 0:
                raise ValueError("invalid setup entry size")
            if link is None:
                at = offset
                offset += size
            else:
                if raw[:4] != b"PPK2" or type(link) is not int or not 0 <= link < len(spans):
                    raise ValueError("invalid setup entry reference")
                at, linked_size, linked_hash = spans[link]
                if size != linked_size or entry["sha256"] != linked_hash:
                    raise ValueError("invalid setup entry identity")
            if at + size > len(raw):
                raise ValueError("setup entry exceeds payload")
            spans.append((at, size, entry["sha256"]))
            if len(parts) == 3 and parts[0] == "appruntime" and parts[-1] == "pulse.exe":
                hosts += 1
                if (entry["sha256"] != expected_host or
                        hashlib.sha256(memoryview(raw)[at:at + size]).hexdigest() != expected_host):
                    errors.append(f"{installer}: embedded main program is not the checked build")
        if offset != len(raw) or hosts != 1:
            raise ValueError(f"expected one AppRuntime main program; found {hosts}")
    except (KeyError, TypeError, ValueError, lzma.LZMAError) as error:
        errors.append(f"{installer}: {error}")

def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--picker-build-dir", type=Path)
    parser.add_argument("--installer", type=Path)
    args = parser.parse_args()
    errors = []
    check_build(args.build_dir, ["pulse.exe", "Pulse.Git.dll", PICKER], errors)
    if args.picker_build_dir:
        check_build(args.picker_build_dir, [PICKER], errors)
    if args.installer:
        check_installer(args.installer, args.build_dir / "pulse.exe", errors)
    if errors:
        raise SystemExit("\n".join(errors))
    print("Git boundary check passed: Git engine and windows belong to the optional DLL.")
    if args.installer:
        print("Setup payload verified: matching main program and no bundled Git pack.")


if __name__ == "__main__":
    main()
