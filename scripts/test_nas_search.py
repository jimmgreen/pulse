import os
from pathlib import Path
import sqlite3
import struct


def status(data):
    return struct.unpack_from("<5Q2I", data)


def selected_index():
    return Path(os.environ["LOCALAPPDATA"]) / "Pulse/ContentIndex/folders-v1.sqlite"


def rows():
    db = selected_index()
    assert db.is_file()
    con = sqlite3.connect(db.as_uri() + "?mode=ro", uri=True)
    try:
        return dict(con.execute("SELECT path,body FROM documents"))
    finally:
        con.close()
