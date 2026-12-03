"""Summarize numeric Office slow-read samples from explicit runtime JSONL files."""
import argparse
import json
from pathlib import Path


EVENTS = ("document_office_slow", "document_office_phases", "document_office_returns")
# Wire IDs are append-only, NOT chronological.
STAGES = ("unknown", "main", "com", "ready", "open", "package", "partset", "enumerator",
          "walk", "parse", "reply", "cleanup", "completion_start", "parts_done", "extracted")
# Adjacent boundaries only: missing endpoints must not assign time to a different call.
INTERVALS = (("resume_at_us", "main"), ("main", "com"), ("com", "ready"),
             ("open", "package"), ("package", "partset"), ("partset", "enumerator"),
             ("enumerator", "walk"), ("walk", "parse"), ("parse", "parts_done"),
             ("parts_done", "extracted"), ("extracted", "reply"), ("reply", "cleanup"),
             ("cleanup", "completion_start"), ("completion_start", "completion_received"))


def number(value):
    return type(value) is int and value >= 0


def samples(lines):
    groups = {}
    for line in lines:
        if '"document_office_' not in line:
            continue
        try:
            row = json.loads(line)
        except ValueError:
            continue  # A capture can end mid-write.
        if not isinstance(row, dict) or row.get("component") != "content-agent":
            continue
        event = row.get("event")
        data = row.get("data")
        if event not in EVENTS or not isinstance(data, dict):
            continue
        key = (row.get("session"), row.get("pid"), data.get("sample"))
        if not all(map(number, key)):
            continue
        groups.setdefault(key, {})[event] = {k: v for k, v in data.items() if number(v)}
    for (session, pid, sample), events in sorted(groups.items()):
        fields = {k: v for dat in events.values() for k, v in dat.items()}
        intervals = [(fields[b] - fields[a], a, b) for a, b in INTERVALS
                     if 0 < fields.get(a, 0) <= fields.get(b, 0)]
        stage = fields.get("last_stage", 0)
        result = {"session": session, "pid": pid, "sample": sample,
                  "missing_events": [e for e in EVENTS if e not in events],
                  "last_stage": STAGES[stage] if stage < len(STAGES) else "unknown",
                  "longest_measured_interval": None}
        if intervals:
            us, a, b = max(intervals)
            result["longest_measured_interval"] = {"from": a, "to": b, "us": us}
        for name in ("error", "cold", "elapsed_us", "stage_age_us", "child_cpu_us", "ipc_wait_us"):
            if name in fields:
                result[name] = fields[name]
        if fields.get("system_sampled") == 1 and "system_busy_permille" in fields:
            result["system_busy_permille"] = fields["system_busy_permille"]
        yield result


def records(paths):
    for path in paths:
        with path.open(encoding="utf-8-sig", errors="replace") as stream:
            yield from stream


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path, nargs="+", help="content-agent JSONL file(s)")
    for result in samples(records(parser.parse_args().log)):
        print(json.dumps(result, separators=(",", ":")))
