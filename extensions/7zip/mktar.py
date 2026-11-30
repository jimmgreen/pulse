"""mktar.py <dir>: tar and tar.gz archives on the edges of what the Rust tar
reader takes, for tar_parity_test (7-Zip and the reader must end the same way)."""
import gzip, io, os, struct, sys, tarfile, time, zlib

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
P = lambda n: os.path.join(out, n)
T = 1650000000  # 2022-04-15


def member(name, data=b'', kind=tarfile.REGTYPE, mtime=T, link='', mode=0o644, pax=None):
    ti = tarfile.TarInfo(name)
    ti.type = kind
    ti.size = len(data) if kind in (tarfile.REGTYPE, tarfile.AREGTYPE, tarfile.CONTTYPE) else 0
    ti.mtime = mtime
    ti.mode = mode
    ti.linkname = link
    if pax:
        ti.pax_headers = pax
    return ti, data


def tar_bytes(members, fmt=tarfile.PAX_FORMAT, encoding='utf-8'):
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode='w', format=fmt, encoding=encoding) as t:
        for ti, data in members:
            t.addfile(ti, io.BytesIO(data) if ti.size else None)
    return buf.getvalue()


def save(name, raw):
    with open(P(name), 'wb') as f:
        f.write(raw)


def gz(raw, fname=None, mtime=0):
    buf = io.BytesIO()
    with gzip.GzipFile(filename=fname or '', mode='wb', fileobj=buf, mtime=mtime) as g:
        g.write(raw)
    return buf.getvalue()


def gz_named(raw, fname: bytes):
    """A gzip member whose FNAME is exactly `fname` (Python's gzip keeps only a basename)."""
    c = zlib.compressobj(6, zlib.DEFLATED, -15)
    data = c.compress(raw) + c.flush()
    return (b'\x1f\x8b\x08\x08' + struct.pack('<I', 0) + b'\x00\xff' + fname + b'\x00' + data +
            struct.pack('<II', zlib.crc32(raw) & 0xffffffff, len(raw) & 0xffffffff))


body = lambda tag, n=2000: (tag * n).encode()
D = tarfile.DIRTYPE

tree = [member('top/', kind=D), member('top/a.txt', body('a ')), member('top/sub/', kind=D),
        member('top/sub/b.bin', bytes(range(256)) * 300), member('top/empty.txt', b''),
        member('top/中文 名字.txt', body('zh ')), member('top/sub/deep/', kind=D),
        member('top/sub/deep/c.txt', body('c ', 50000))]
for fmt, tag in ((tarfile.PAX_FORMAT, 'pax'), (tarfile.GNU_FORMAT, 'gnu'), (tarfile.USTAR_FORMAT, 'ustar')):
    ms = tree if fmt != tarfile.USTAR_FORMAT else [m for m in tree if '中' not in m[0].name]
    save(f'tree_{tag}.tar', tar_bytes(ms, fmt))
save('tree.tgz', gz(tar_bytes(tree)))                       # no FNAME: code.tgz -> code.tar
save('tree_fname.tar.gz', gz(tar_bytes(tree), 'tree_fname.tar'))
save('fname_bin.gz', gz(tar_bytes(tree), 'payload.bin'))   # 7-Zip: one file named payload.bin
save('fname_dir.tgz', gz_named(tar_bytes(tree), b'x/y.tar'))   # a path in FNAME: not expanded
save('fname_exact.tgz', gz_named(tar_bytes(tree), b'inner.tar'))
save('multi_member.tgz', gz(tar_bytes(tree)[:10240]) + gz(tar_bytes(tree)[10240:]))
save('dotslash.tar', tar_bytes([member('./', kind=D), member('./x/', kind=D), member('./x/y.txt', body('y ')),
                                member('./z.txt', body('z '))]))
save('dirs_only.tar', tar_bytes([member('d1/', kind=D), member('d1/d2/', kind=D), member('d3/', kind=D, mtime=0)]))
long_dir = 'L' * 90 + '/' + 'M' * 90 + '/'
save('long_gnu.tar', tar_bytes([member(long_dir + 'N' * 120 + '.txt', body('long ')),
                                member('short.txt', body('s '))], tarfile.GNU_FORMAT))
save('long_pax.tar', tar_bytes([member(long_dir + 'Ü' * 80 + '.txt', body('paxlong ')),
                                member('lnk', kind=tarfile.SYMTYPE, link='x' * 150)]))
save('links.tar', tar_bytes([member('t.txt', body('t ')), member('sym', kind=tarfile.SYMTYPE, link='t.txt'),
                             member('hard', kind=tarfile.LNKTYPE, link='t.txt'),
                             member('dir/', kind=D), member('dir/sym2', kind=tarfile.SYMTYPE, link='../t.txt')]))
save('times.tar', tar_bytes([member('zero.txt', body('0 '), mtime=0), member('old.txt', body('o '), mtime=86400 * 400),
                             member('future.txt', body('f '), mtime=4102444800),
                             member('frac.txt', body('fr '), pax={'mtime': '1650000000.123456789'}),
                             member('d/', kind=D, mtime=1600000000), member('d/in.txt', body('in '))]))
save('readonly_mode.tar', tar_bytes([member('ro.txt', body('ro '), mode=0o444), member('x.sh', body('#! '), mode=0o755)]))
save('many.tar', tar_bytes([member(f'm/{i // 100:02d}/f{i:05d}.txt', f'file {i}\n'.encode() * (i % 7 + 1))
                            for i in range(3000)]))
save('big_single.tar', tar_bytes([member('big.bin', os.urandom(1 << 16) * 48)]))  # 3 MiB
save('latin1_name.tar', tar_bytes([member('caf\xe9.txt', body('l '))], tarfile.GNU_FORMAT, encoding='latin-1'))
save('backslash_name.tar', tar_bytes([member('a\\b.txt', body('bs '))]))
save('unsafe_dotdot.tar', tar_bytes([member('ok.txt', body('ok ')), member('../evil.txt', body('e '))]))
save('unsafe_abs.tar', tar_bytes([member('/abs.txt', body('a '))]))
save('unsafe_inner.tar', tar_bytes([member('a/../../x.txt', body('x '))]))
save('unsafe_device.tar', tar_bytes([member('dir/CON.txt', body('c '))]))
save('dup.tar', tar_bytes([member('a.txt', body('first ')), member('a.txt', body('second '))]))
save('case_dup.tar', tar_bytes([member('Readme.TXT', body('upper ')), member('readme.txt', body('lower '))]))
save('dir_file_clash.tar', tar_bytes([member('x/', kind=D), member('x/in.txt', body('in ')), member('x', body('file '))]))
save('fifo.tar', tar_bytes([member('a.txt', body('a ')), member('pipe', kind=tarfile.FIFOTYPE)]))
save('chardev.tar', tar_bytes([member('dev', kind=tarfile.CHRTYPE)]))
save('empty.tar', b'\0' * 10240)
save('not_tar.tar', b'this is not a tar archive at all\n' * 100)
save('gzip_in_tar.tar', gz(tar_bytes(tree)))  # gzip data under a .tar name

# v7 (pre-POSIX) header: no "ustar" magic.
v7 = bytearray(tar_bytes([member('v7.txt', body('v '))], tarfile.USTAR_FORMAT))
v7[257:265] = b'\0' * 8
v7[148:156] = b' ' * 8
v7[148:156] = ('%06o\0 ' % sum(v7[:512])).encode()
save('v7.tar', bytes(v7))

# Damage: a header checksum broken in the middle, data cut short, a gzip CRC wrong.
raw = bytearray(tar_bytes(tree))
second = 512 * 2  # top/ then top/a.txt header at 512? find the third header instead
offsets, at = [], 0
while at + 512 <= len(raw) and any(raw[at:at + 512]):
    offsets.append(at)
    size = int(raw[at + 124:at + 136].strip(b'\0 ') or b'0', 8)
    at += 512 + (size + 511) // 512 * 512
bad = bytearray(raw)
bad[offsets[3] + 5] ^= 0xFF
save('bad_header.tar', bytes(bad))
save('truncated.tar', bytes(raw[:offsets[4] + 700]))
tz = bytearray(gz(bytes(raw)))
tz[-6] ^= 0xFF  # CRC32 of the gzip trailer
save('bad_crc.tgz', bytes(tz))
save('truncated.tgz', gz(bytes(raw))[: len(gz(bytes(raw))) // 2])
save('trailing_garbage.tar', bytes(raw) + b'garbage after the end\n' * 50)
print('cases written to', out)
