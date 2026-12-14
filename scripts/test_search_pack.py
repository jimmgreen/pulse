import os
import time
import uuid

from bench_content_cached_body import Q, U, S, connect, frame, parse, rpc, run_agent, send


def configure(folder):
    return Q(64 << 20) + U(1) + S(str(folder)) + U(0) + U(0)


def query(proc, token, root, generation, text, subscribe=False, cancelled=False, cached=False, partial=False,
          on_batch=None):
    flags = 5 | (64 if on_batch else 0)
    payload = (Q(generation) + U(0) + U(flags) + Q(64 << 20) + U(20) + S(str(root)) + S(text) +
               Q(0) + U(0) * 5 + S("") + U(0) + U(0) + U(1) + Q(43) + Q(512 << 20) + U(1))
    hits = []
    start = time.perf_counter()
    with connect(token, proc) as pipe:
        send(pipe, 9 if subscribe else 1, payload)
        while True:
            kind, data = frame(pipe)
            packet = parse(data)
            assert kind == 101 and packet["generation"] == generation and not packet["trailing"], packet
            for hit in packet["hits"]:
                if hit["group"] & 0x80000000:
                    assert on_batch and any(row["path"] == hit["path"] for row in hits), hit
                    hits = [row for row in hits if row["path"] != hit["path"]]
                else:
                    hits.append(hit)
            if on_batch and packet["hits"]:
                on_batch(packet["hits"])
            if packet["flags"] & 1:
                break
    print(text, round((time.perf_counter() - start) * 1000), "ms", packet["scanned"], "files",
          packet["error"], packet["flags"], [(hit["name"], hit["snippet"]) for hit in hits], flush=True)
    assert packet["flags"] == 1, packet
    if partial:
        assert packet["error"] not in (0, 1223), packet
    else:
        assert packet["error"] == (1223 if cancelled else 0), packet
    if cached:
        assert packet["bytes"] == 0, ("unexpected source reads", packet["bytes"])
    return [hit["name"] for hit in hits]


def isolate(run, build):
    for name, subdir in dict(USERPROFILE="profile", APPDATA="profile/AppData/Roaming",
                             LOCALAPPDATA="profile/AppData/Local", TMP="tmp", TEMP="tmp",
                             PROGRAMDATA="program", PULSE_TEST_DATA_DIR="test-data",
                             PULSE_DOCUMENT_ADMISSION_DIR="admission").items():
        folder = run / subdir
        folder.mkdir(parents=True, exist_ok=True)
        os.environ[name] = str(folder)
    os.environ["PULSE_INDEX_FEED_PIPE"] = r"\\.\pipe\PulseIndex.NoFeed." + uuid.uuid4().hex
    os.environ["PULSE_PDFIUM_DIR"] = str(build)
