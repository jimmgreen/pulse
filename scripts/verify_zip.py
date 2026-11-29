# verify_zip.py <zip> <source>...: every member's bytes against the sources
# (names relative to each source's parent, as 压缩 names them), CRCs via
# zipfile.testzip, and no member missing or extra. Exit 1 on any difference.
import hashlib, os, sys, zipfile

def tree(sources):
    want = {}
    for s in sources:
        s = os.path.abspath(s.rstrip('\\/'))
        base = os.path.dirname(s)
        if os.path.isdir(s):
            want[os.path.relpath(s, base).replace('\\', '/') + '/'] = None
            for root, dirs, files in os.walk(s):
                for d in dirs:
                    want[os.path.relpath(os.path.join(root, d), base).replace('\\', '/') + '/'] = None
                for f in files:
                    p = os.path.join(root, f)
                    want[os.path.relpath(p, base).replace('\\', '/')] = p
        else:
            want[os.path.basename(s)] = s
    return want

def digest_file(p):
    h = hashlib.blake2b()
    with open(p, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''):
            h.update(b)
    return h.hexdigest()

def main():
    zpath, sources = sys.argv[1], sys.argv[2:]
    want = tree(sources)
    bad = 0
    with zipfile.ZipFile(zpath) as z:
        first_bad = z.testzip()
        if first_bad:
            print('CRC FAIL', first_bad); bad += 1
        names = z.namelist()
        if len(names) != len(set(names)):
            print('DUPLICATE names'); bad += 1
        got = set(names)
        for n in sorted(set(want) - got)[:10]:
            print('MISSING', n); bad += 1
        for n in sorted(got - set(want))[:10]:
            print('EXTRA', n); bad += 1
        methods = {}
        for info in z.infolist():
            methods[info.compress_type] = methods.get(info.compress_type, 0) + 1
            p = want.get(info.filename)
            if p is None:
                continue
            h = hashlib.blake2b()
            with z.open(info) as f:
                for b in iter(lambda: f.read(1 << 20), b''):
                    h.update(b)
            if h.hexdigest() != digest_file(p):
                print('CONTENT FAIL', info.filename); bad += 1
                if bad > 20: break
    print(f'{os.path.basename(zpath)}: members={len(names)} methods={methods} problems={bad}')
    sys.exit(1 if bad else 0)

main()
