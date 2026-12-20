"""Run V5 queue permission and cancellation probes in temporary Pulse profiles."""
import argparse
import json
import os
from pathlib import Path
import subprocess


def run_case(root, pulse, plugin, mode):
    source = root / "source"
    target = root / "target"
    source.mkdir(parents=True, exist_ok=False)
    target.mkdir()
    content = b"isolated copy source"
    sample = source / "queue-test-001.txt"
    sample.write_bytes(content)
    resources = ["context.read", "context.events", "files.readCurrentDirectory", "files.readDirectory",
                 "files.transferToDirectory"]
    if mode == "observe":
        resources.append("operations.own")
    manifest = root / "manifest.json"
    manifest.write_text(json.dumps({"apiVersion": 1, "id": "probe.queue", "name": "File queue test",
                                    "resources": resources}), encoding="utf-8")
    env = {key: value for key, value in os.environ.items() if not key.upper().startswith("PULSE_")}
    env.update(PULSE_TEST_DATA_DIR=str(root), LOCALAPPDATA=str(root / "local"), PULSE_TEST_HIDDEN_SHOT="1",
               PULSE_TEST_SHOT_SETTLE_MS="6000", PULSE_TEST_QUEUE_MODE=mode)
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = 0
    run = subprocess.run([pulse, "--test-instance", "--extension-manifest", manifest, "--extension-native", plugin,
                          "--shot", root / "frame.png", source], env=env, startupinfo=startup, timeout=45)
    report = root / "queue-report.txt"
    text = report.read_text(encoding="utf-8") if report.is_file() else "missing report"
    print(mode, run.returncode, text, sep="\n")
    if run.returncode or "[FAIL]" in text or not text.endswith("\ncomplete\n"):
        raise SystemExit("File queue host probe failed")
    if list(source.iterdir()) != [sample] or sample.read_bytes() != content or any(target.iterdir()):
        raise SystemExit("Cancellation did not preserve the isolated fixture")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pulse", type=Path, required=True)
    parser.add_argument("--plugin", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args()
    root = args.work.resolve()
    root.mkdir(parents=True, exist_ok=False)
    for mode in ("denied", "observe"):
        run_case(root / mode, args.pulse.resolve(), args.plugin.resolve(), mode)


if __name__ == "__main__":
    main()
