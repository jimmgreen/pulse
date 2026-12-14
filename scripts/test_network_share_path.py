"""Build the synthetic SMB tests in an isolated directory from an x64 MSVC prompt."""

import argparse
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=ROOT / "build",
                        help="configured Release tree with pulse_localization and pulse_runtime_log")
    parser.add_argument("--out", type=Path, default=ROOT / "bench_data/network-share-path")
    parser.add_argument("--related", action="store_true", help="include network worker and agent checks")
    parser.add_argument("--loopback", action="store_true", help="also test a private local fixture over localhost D$")
    args = parser.parse_args()
    build, out = args.build.resolve(), args.out.resolve()
    if not out.is_relative_to(ROOT / "bench_data") or out == build:
        parser.error("use a dedicated output directory in bench_data")
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8")
    source = next(line.partition("=")[2] for line in cache.splitlines()
                  if line.startswith("CMAKE_HOME_DIRECTORY:"))
    if Path(source).resolve() != ROOT:
        parser.error("the dependency build must use this checkout")
    out.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, TEMP=str(out), TMP=str(out))

    def run(*command):
        subprocess.run(command, cwd=out, env=env, check=True, timeout=180)

    compile_flags = [
        "/nologo", "/std:c++20", "/MT", "/O2", "/EHsc", "/utf-8", "/W4", "/permissive-",
        "/DUNICODE", "/D_UNICODE", "/DNOMINMAX", "/DWIN32_LEAN_AND_MEAN", "/DNDEBUG",
        "/DWINVER=0x0603", "/D_WIN32_WINNT=0x0603", "/D_WIN32_IE=0x0A00",
        "/DNTDDI_VERSION=NTDDI_WIN10_NI", f"/I{build / 'generated'}",
    ]
    common = ["index_config", "index_query", "search_kinds", "change_tracking", "filename_pinyin"]
    run("cl.exe", *compile_flags, "/c", *(ROOT / f"src/index/{name}.cpp" for name in common))
    libraries = [build / "pulse_localization.lib", build / "pulse_runtime_log.lib",
                 "shell32.lib", "mpr.lib", "advapi32.lib", "shlwapi.lib", "user32.lib",
                 "psapi.lib", "ole32.lib", "uuid.lib", "gdi32.lib"]
    tests = ["share_path"]
    if args.related:
        tests.extend(["walk_failure", "overlay_race", "overlap_query", "worker_audit",
                      "config_integrity", "agent_client"])
    for test in tests:
        stem = f"network_{test}_test"
        sources = [f"{name}.obj" for name in common]
        if test == "agent_client":
            sources = [ROOT / "src/index/network_agent_client.cpp"]
        exe = out / f"{stem}.exe"
        run("cl.exe", *compile_flags, ROOT / f"src/bench/{stem}.cpp", *sources,
            f"/Fe:{exe}", "/link", "/INCREMENTAL:NO", *libraries)
        run(exe)
        if test == "share_path":
            run(exe, "--mounts")
        if test == "share_path" and args.loopback:
            run(exe, "--loopback")
        if test == "walk_failure":
            run(exe, "--mapped-scope")
            run(exe, "--snapshot-banner")


if __name__ == "__main__":
    main()
