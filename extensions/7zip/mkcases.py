"""mkcases.py <dir>: ZIP archives on the edges of what the Rust reader takes,
for unzip_parity_test (7-Zip and the reader must end the same way)."""
import os, struct, sys, zipfile, zlib

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
P = lambda n: os.path.join(out, n)

def write(name, members, **kw):
    with zipfile.ZipFile(P(name), 'w', **kw) as z:
        for m in members:
            info, data = m
            z.writestr(info, data)

def zi(name, system=0, external=0x20, method=zipfile.ZIP_DEFLATED):
    z = zipfile.ZipInfo(name, date_time=(2022, 2, 3, 4, 5, 6))
    z.create_system = system
    z.external_attr = external
    z.compress_type = method
    return z

body = lambda tag, n=2000: (tag * n).encode()

import warnings; warnings.simplefilter('ignore')  # duplicate names on purpose
write('dup.zip', [(zi('a.txt'), body('first ')), (zi('b.txt'), body('b ')), (zi('a.txt'), body('second '))])
write('case_dup.zip', [(zi('Readme.TXT'), body('upper ')), (zi('readme.txt'), body('lower '))])
write('dir_file_clash.zip', [(zi('x/'), b''), (zi('x/in.txt'), body('in ')), (zi('x'), body('file named like the folder '))])
write('bzip2.zip', [(zi('plain.txt'), body('p ')), (zi('bz.txt', method=zipfile.ZIP_BZIP2), body('bz '))])
write('lzma.zip', [(zi('lz.txt', method=zipfile.ZIP_LZMA), body('lz '))])
write('symlink.zip', [(zi('target.txt', 3, 0o100644 << 16), body('t ')),
                      (zi('link', 3, (0o120777 << 16), method=zipfile.ZIP_STORED), b'target.txt'),
                      (zi('dir/', 3, (0o040755 << 16) | 0x10), b''),
                      (zi('dir/file.txt', 3, 0o100644 << 16), body('f '))])
write('unsafe_dotdot.zip', [(zi('ok.txt'), body('ok ')), (zi('../evil.txt'), body('evil '))])
write('unsafe_abs.zip', [(zi('ok.txt'), body('ok ')), (zi('C:/evil.txt'), body('evil '))])
write('unsafe_inner.zip', [(zi('ok.txt'), body('ok ')), (zi('a/../../evil.txt'), body('evil '))])
write('unsafe_device.zip', [(zi('ok.txt'), body('ok ')), (zi('dir/CON'), body('con '))])
write('empty.zip', [])
write('dirs_only.zip', [(zi('a/'), b''), (zi('a/b/'), b''), (zi('c/'), b'')])
write('dotslash.zip', [(zi('./'), b''), (zi('./top.txt', 3, 0o100644 << 16), body('top ')), (zi('./d/./e.txt', 3, 0o100644 << 16), body('e '))])
write('many.zip', [(zi(f'm/{i:05}.txt'), f'{i}\n'.encode()) for i in range(3000)])
write('big_single.zip', [(zi('big.bin'), os.urandom(1 << 20) * 48)])

# Damaged deflate data in the middle member (CRC or data error).
write('damaged.zip', [(zi('one.txt'), body('one ', 50000)), (zi('two.txt'), os.urandom(300000)), (zi('three.txt'), body('three ', 50000))])
d = bytearray(open(P('damaged.zip'), 'rb').read())
i = d.find(b'two.txt') + len(b'two.txt') + 150000
for k in range(64): d[i + k] ^= 0x5A
open(P('damaged.zip'), 'wb').write(d)

# Truncated: the central directory is gone.
d = open(P('many.zip'), 'rb').read()
open(P('truncated.zip'), 'wb').write(d[: len(d) // 2])

# A stored member whose listed size is larger than its data (central and local).
write('lying_size.zip', [(zi('ok.txt'), body('ok ')), (zi('liar.bin', method=zipfile.ZIP_STORED), b'0123456789' * 100)])
d = bytearray(open(P('lying_size.zip'), 'rb').read())
c = d.find(b'PK\x01\x02', d.find(b'PK\x01\x02') + 1)       # second central header
struct.pack_into('<I', d, c + 24, 100000)                   # uncompressed size
open(P('lying_size.zip'), 'wb').write(d)

# Bad CRC in the central directory only (the data is fine).
write('bad_crc.zip', [(zi('ok.txt'), body('ok ')), (zi('crc.txt'), body('crc '))])
d = bytearray(open(P('bad_crc.zip'), 'rb').read())
c = d.find(b'PK\x01\x02', d.find(b'PK\x01\x02') + 1)
struct.pack_into('<I', d, c + 16, 0x12345678)
l = d.find(b'PK\x03\x04', 1)
struct.pack_into('<I', d, l + 14, 0x12345678)
open(P('bad_crc.zip'), 'wb').write(d)

# A Unix-made name in GBK, without the UTF-8 flag: 7-Zip escapes the bytes
# that are not UTF-8; the reader reads them in the OEM code page.
class Raw(zipfile.ZipInfo):
    def _encodeFilenameFlags(self):
        return self._raw, self.flag_bits & ~0x800
r = Raw('unix_gbk.txt', date_time=(2022, 2, 3, 4, 5, 6)); r._raw = '名字_gbk.txt'.encode('gbk')
r.create_system = 3; r.external_attr = 0o100644 << 16; r.compress_type = zipfile.ZIP_DEFLATED
write('unix_gbk.zip', [(r, b'gbk name from a unix host\n')])

# Not a ZIP, though named one.
open(P('not_zip.zip'), 'wb').write(b'this is not an archive\n' * 100)
# Names, attributes and times that depend on the host system and flags.
import runpy
sys.argv = [sys.argv[0], P('odd.zip')]
runpy.run_path(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'mkodd.py'))
print('cases written to', out)
