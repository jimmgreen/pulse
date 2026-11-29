"""mkodd.py <out zip>: entries whose names, attributes and times depend on the
host system and flags, to compare how 7-Zip and the Rust reader take them."""
import sys, zipfile

class RawName(zipfile.ZipInfo):
    """Writes `raw` as the name bytes with the flag bits given (no UTF-8 flag added)."""
    def __init__(self, name, raw, **kw):
        super().__init__(name, **kw)
        self._raw = raw
    def _encodeFilenameFlags(self):
        return self._raw, self.flag_bits & ~0x800

def info(name, system, external, when=(2021, 3, 4, 5, 6, 8), raw=None, compress=zipfile.ZIP_DEFLATED):
    z = RawName(name, raw, date_time=when) if raw is not None else zipfile.ZipInfo(name, date_time=when)
    z.create_system = system
    z.external_attr = external
    z.compress_type = compress
    return z

def unicode_path(plain, real):
    import struct, zlib
    z = info(plain, 0, 0x20)
    u = real.encode('utf-8')
    body = b'\x01' + struct.pack('<I', zlib.crc32(plain.encode('ascii'))) + u
    z.extra = struct.pack('<HH', 0x7075, len(body)) + body
    return z

def ntfs_extra(ticks):
    import struct
    body = b'\0\0\0\0' + struct.pack('<HH', 1, 24) + struct.pack('<QQQ', ticks, ticks, ticks)
    return struct.pack('<HH', 0x000a, len(body)) + body

entries = [
    (info('readonly.txt', 0, 0x21), b'read only\n' * 50),
    (info('hidden.txt', 0, 0x22), b'hidden\n' * 50),
    (info('system_ro.txt', 0, 0x05, compress=zipfile.ZIP_STORED), b'system\n'),
    (info('ntfs_host_ro.txt', 11, 0x01), b'host 11\n' * 10),
    (info('host10_ro.txt', 10, 0x01), b'host 10\n' * 10),
    (info('unix_exec.sh', 3, (0o100755 << 16)), b'#!/bin/sh\necho hi\n'),
    (info('unix_ro.txt', 3, (0o100444 << 16)), b'unix read only\n'),
    (info('unix_utf8_名字.txt', 3, (0o100644 << 16), raw='unix_utf8_名字.txt'.encode('utf-8')), b'utf8 no flag\n'),
    (info('oem_中文.txt', 0, 0x20, raw='oem_中文.txt'.encode('gbk')), b'oem name\n'),
    (info('flagged_日本.txt', 0, 0x20), b'utf8 flagged\n'),
    (info('folder/', 0, 0x10, when=(2020, 5, 6, 7, 8, 10)), b''),
    (info('folder/sub/', 3, (0o040755 << 16) | 0x10, when=(2019, 1, 2, 3, 4, 6)), b''),
    (info('folder/sub/inner.txt', 0, 0x20, when=(2018, 7, 8, 9, 10, 12)), b'inner\n' * 1000),
    (info('summer.txt', 0, 0x20, when=(2024, 7, 1, 12, 0, 0)), b'summer time stamp\n'),
    (info('./dot/start.txt', 3, (0o100644 << 16)), b'dot slash\n'),
    (info('empty.bin', 0, 0x20, compress=zipfile.ZIP_STORED), b''),
    (unicode_path('izu_plain.txt', 'izu_统一.txt'), b'info-zip unicode path\n'),
    (info('winback\\', 0, 0x10, raw=b'winback\\', compress=zipfile.ZIP_STORED), b''),
    (info('mtime_ntfs.txt', 0, 0x20, when=(2001, 1, 1, 0, 0, 0)), b'ntfs extra time\n'),
]
entries[-1][0].extra = ntfs_extra(132223104000000000)  # 2020-01-01 00:00:00 UTC
with zipfile.ZipFile(sys.argv[1], 'w') as z:
    for zi, data in entries:
        z.writestr(zi, data)
