"""Verify messaging between two real DLLs in a disposable Pulse profile."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    build = args.build.resolve()
    pulse = build / "pulse.exe"
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    profile = work / "profile"
    profile.mkdir()
    folder = work / "fixture"
    folder.mkdir()
    store = profile / "extensions"
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("PULSE_")}
    env.update(PULSE_TEST_DATA_DIR=str(profile), PULSE_TEST_HIDDEN_SHOT="1", PULSE_TEST_MESSAGING="1",
               PULSE_TEST_SHOT_SETTLE_MS="1200",
               LOCALAPPDATA=str(profile / "local"))
    cli = [sys.executable, str(Path(__file__).with_name("pulse_ext.py")), "--pulse", str(pulse), "--json"]

    def run(*parts):
        result = subprocess.run(cli + list(parts), env=env, capture_output=True, timeout=60)
        if result.returncode:
            raise SystemExit((result.stderr + result.stdout).decode("utf-8", errors="replace"))

    for role in ("provider", "requester"):
        package = work / role
        package.mkdir()
        dll = package / f"pulse_native_messaging_{role}.dll"
        shutil.copyfile(build / dll.name, dll)
        template = package / "template.json"
        package_id = "probe." + role
        template.write_text(json.dumps({"apiVersion": 1, "id": package_id, "name": role,
                                        "activation": "startup"}), encoding="utf-8")
        manifest = package / "manifest.json"
        run("native-manifest", template, "--library", dll, "--output", manifest)
        run("install", manifest, "--store", store, "--allow-native", "--accept-capabilities")
        run("enable", package_id, "--store", store, "--allow-native")

    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = 0
    subprocess.run([pulse, "--test-instance", "--extension-store", store, "--shot", work / "host.png", folder],
                   env=env, startupinfo=startup, timeout=60, check=True)
    if (profile / "cancelled.txt").exists():
        raise SystemExit("Cancelled call delivered a result")
    for role, expected in (("requester", "0/0/1/probe.requester/例子.txt"),
                           ("async", "0/1/0/probe.requester/异步.csv"),
                           ("provider", "probe.requester/probe.requester/例子.txt")):
        report = profile / (role + ".txt")
        actual = report.read_text(encoding="utf-8") if report.is_file() else "missing report"
        if actual != expected:
            raise SystemExit(f"{role}: expected {expected!r}, got {actual!r}")
        print(f"[PASS] {role} payload and sender matched")


if __name__ == "__main__":
    main()
