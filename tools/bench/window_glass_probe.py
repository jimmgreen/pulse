"""Hidden test-instance, identical wallpaper + directory, alternating order; requires selftest build."""
import csv
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys
import time

from PIL import Image, ImageDraw, ImageChops, ImageStat
import win32pdh as pdh
import win32process
import win32event
import win32service
import uuid


class PrivateProcess:
    def __init__(self, argv, env, desktop):
        startup = win32process.STARTUPINFO()
        startup.lpDesktop = desktop
        self.handle, thread, self.pid, _ = win32process.CreateProcess(
            str(argv[0]), subprocess.list2cmdline(list(map(str, argv))), None, None,
            False, 0, env, str(Path(argv[0]).parent), startup)
        thread.Close()

    def poll(self):
        return None if win32event.WaitForSingleObject(self.handle, 0) else win32process.GetExitCodeProcess(self.handle)

    def wait(self, timeout):
        if win32event.WaitForSingleObject(self.handle, timeout * 1000):
            win32process.TerminateProcess(self.handle, 3)
            raise TimeoutError("isolated fixture timed out")
        return win32process.GetExitCodeProcess(self.handle)



def idle_gpu(pid):
    _, names = pdh.EnumObjectItems(None, None, "GPU Engine", pdh.PERF_DETAIL_WIZARD)
    names = {name for name in names if name.startswith(f"pid_{pid}_")}
    if not names:
        return None
    query = pdh.OpenQuery()
    try:
        counters = [pdh.AddCounter(query, rf"\GPU Engine({name})\Utilization Percentage") for name in names]
        pdh.CollectQueryData(query)
        time.sleep(1)
        pdh.CollectQueryData(query)
        return sum(pdh.GetFormattedCounterValue(c, pdh.PDH_FMT_DOUBLE)[1] for c in counters)
    finally:
        pdh.CloseQuery(query)


def main():
    exe, root = map(lambda path: Path(path).resolve(), sys.argv[1:3])
    root.mkdir(parents=True, exist_ok=False)
    sample = root / "sample"
    sample.mkdir()
    (sample / "Pulse window material.txt").write_text("fixture")
    wallpaper = root / "stripes.png"
    img = Image.new("RGB", (1920, 1080))
    draw = ImageDraw.Draw(img)
    for x in range(0, 1920, 32):
        draw.rectangle((x, 0, x + 31, 1079), fill=("#1689ba", "#dc7543", "#435187", "#e6d08a")[x // 32 % 4])
    img.save(wallpaper)
    desktop = "PulseGlass-" + uuid.uuid4().hex
    handle = win32service.CreateDesktop(desktop, 0, 0x1ff, None)
    results = []
    for index, mode in enumerate(["none","liquid-glass","liquid-glass","none","none","liquid-glass"]):
        data = root / f"{index}-{mode}"
        data.mkdir()
        (data / "app.json").write_text(json.dumps({"window_effect": mode, "background_image": str(wallpaper)}))
        shot = data / "frame.png"
        log = data / "frame.png.csv"
        env = dict(os.environ, PULSE_TEST_DATA_DIR=str(data), PULSE_TEST_WINDOW_GLASS="1")
        env.pop("PULSE_TEST_HIDDEN_SHOT", None)
        proc = PrivateProcess([exe, "--test-instance", "--shot", shot, sample], env, desktop)
        deadline = time.monotonic() + 100
        gpu = None
        while proc.poll() is None and time.monotonic() < deadline:
            if Path(str(shot) + ".moved.png").exists():
                time.sleep(.7)
                gpu = idle_gpu(proc.pid)
                break
            time.sleep(.05)
        if proc.wait(timeout=90) != 0:
            raise RuntimeError(f"{mode}: window probe failed; see {log}")
        rows = list(csv.DictReader(log.read_text().splitlines()))
        summary = {"mode": mode, "idle_gpu_engine_sum_pct": gpu}
        for phase in ("stationary","moving"):
            times = sorted(float(r["elapsed_ms"]) for r in rows if r["phase"] == phase and int(r["sample"]) >= 4)
            assert len(times) == 32
            summary[phase] = {"median_ms": statistics.median(times), "p95_ms":times[30]}
        summary["idle_presents"] = int(next(r for r in rows if r["phase"] == "idle")["presents"])
        box = (650,10,950,50)
        a = Image.open(shot).convert("RGB").crop(box)
        b = Image.open(str(shot)+".moved.png").convert("RGB").crop(box)
        summary["title_motion_rgb_delta"] = statistics.mean(ImageStat.Stat(ImageChops.difference(a,b)).mean)
        print(summary, flush=True)
        results.append(summary)
        (root/"results.json").write_text(json.dumps(results,indent=2))
    assert all(r["title_motion_rgb_delta"] > 5 for r in results if r["mode"] == "liquid-glass")
    assert all(r["title_motion_rgb_delta"] < 2 for r in results if r["mode"] == "none")


if __name__ == "__main__":
    main()
