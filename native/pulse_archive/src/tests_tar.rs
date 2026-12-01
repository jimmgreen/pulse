//! tar / tar.gz both ways, the parallel writer, checksums.

use super::*;
use std::io::{Read, Write};
use std::os::windows::ffi::OsStrExt;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};

fn wide(path: &Path) -> Vec<u16> {
    path.as_os_str().encode_wide().chain(std::iter::once(0)).collect()
}

fn wide_str(s: &str) -> Vec<u16> {
    s.encode_utf16().chain(std::iter::once(0)).collect()
}

fn dir(tag: &str) -> PathBuf {
    let base = std::env::var_os("PULSE_ARCHIVE_TEST_DIR").map(PathBuf::from).unwrap_or_else(std::env::temp_dir);
    let d = base.join(format!("pulse_archive_tar_{}_{}", std::process::id(), tag));
    let _ = std::fs::remove_dir_all(&d);
    std::fs::create_dir_all(&d).unwrap();
    d
}

fn noise(n: usize, seed: u64) -> Vec<u8> {
    let mut x = seed | 1;
    (0..n)
        .map(|_| {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            (x >> 24) as u8
        })
        .collect()
}

fn text(n: usize, seed: usize) -> Vec<u8> {
    let words = ["pulse ", "tar ", "gzip ", "piece ", "压缩 ", "window ", "\n"];
    let mut out = Vec::with_capacity(n + 16);
    let mut i = seed;
    while out.len() < n {
        out.extend_from_slice(words[(i * 7 + i / 3) % words.len()].as_bytes());
        i += 1;
    }
    out.truncate(n);
    out
}

// ---- an independent tar reader ----------------------------------------------

#[derive(Debug, Clone, PartialEq)]
struct Member {
    name: String,
    typeflag: u8,
    size: u64,
    mtime: i64,
    mode: u32,
    data: Vec<u8>,
}

fn octal(field: &[u8]) -> i64 {
    if field[0] & 0x80 != 0 {
        let mut v: i128 = if field[0] == 0xFF { -1 } else { 0 };
        v = (v << 7) | (field[0] & 0x7F) as i128;
        for &b in &field[1..] {
            v = (v << 8) | b as i128;
        }
        return v as i64;
    }
    let s: String = field.iter().take_while(|&&b| b != 0 && b != b' ').map(|&b| b as char).collect();
    i64::from_str_radix(s.trim(), 8).unwrap_or(0)
}

fn read_tar(bytes: &[u8]) -> Vec<Member> {
    let mut out = Vec::new();
    let mut at = 0;
    let mut long: Option<String> = None;
    while at + 512 <= bytes.len() {
        let h = &bytes[at..at + 512];
        if h.iter().all(|&b| b == 0) {
            break;
        }
        let mut sum = 0u32;
        for (i, &b) in h.iter().enumerate() {
            sum += if (148..156).contains(&i) { b' ' as u32 } else { b as u32 };
        }
        assert_eq!(octal(&h[148..156]) as u32, sum, "checksum at {at}");
        assert_eq!(&h[257..265], b"ustar  \0");
        let size = octal(&h[124..136]) as u64;
        let data = bytes[at + 512..at + 512 + size as usize].to_vec();
        at += 512 + size.div_ceil(512) as usize * 512;
        if h[156] == b'L' {
            long = Some(String::from_utf8(data.split(|&b| b == 0).next().unwrap().to_vec()).unwrap());
            continue;
        }
        let short: String = String::from_utf8(h[..100].iter().take_while(|&&b| b != 0).copied().collect()).unwrap();
        out.push(Member {
            name: long.take().unwrap_or(short),
            typeflag: h[156],
            size,
            mtime: octal(&h[136..148]),
            mode: octal(&h[100..108]) as u32,
            data,
        });
    }
    out
}

// ---- writing --------------------------------------------------------------

struct Src {
    path: Vec<u16>,
    name: Vec<u16>,
    size: u64,
    mtime: i64,
    flags: u32,
}

fn tar_create(out: &Path, items: &[Src], level: u32, threads: u32, cancel: Option<&AtomicBool>) -> PulseZipOutcome {
    let entries: Vec<PulseZipEntry> = items
        .iter()
        .map(|s| PulseZipEntry {
            path: if s.flags & PULSE_ZIP_DIR != 0 { std::ptr::null() } else { s.path.as_ptr() },
            name: s.name.as_ptr(),
            size: s.size,
            unix_mtime: s.mtime,
            dos_datetime: 0,
            flags: s.flags,
        })
        .collect();
    let opts = PulseTarOptions { threads, level, serial_reads: 0, memory_mib: 0 };
    let mut outcome = PulseZipOutcome::default();
    let target = wide(out);
    unsafe {
        pulse_tar_create(
            target.as_ptr(),
            entries.as_ptr(),
            entries.len(),
            &opts,
            cancel.map_or(std::ptr::null(), |c| c as *const AtomicBool),
            None,
            std::ptr::null_mut(),
            &mut outcome,
        );
    }
    outcome
}

/// Name in the archive, bytes (None: a folder), mtime.
type Listed = (String, Option<Vec<u8>>, i64);

fn fixture(d: &Path) -> (Vec<Src>, Vec<Listed>) {
    let long_dir = "a-rather-long-folder-name-that-goes-on/".repeat(3);
    let list: Vec<Listed> = vec![
        ("root/".into(), None, 1_700_000_000),
        ("root/empty.txt".into(), Some(Vec::new()), 1_700_000_001),
        ("root/small.txt".into(), Some(text(1000, 1)), 1_700_000_002),
        ("root/压缩/文件 一.txt".into(), Some(text(70_000, 2)), 1_600_000_000),
        (format!("root/{long_dir}deep name.bin"), Some(noise(5000, 3)), 1_700_000_003),
        ("root/big.bin".into(), Some([text(3 << 20, 4), noise(1 << 20, 5)].concat()), 1_700_000_004),
        ("root/old.txt".into(), Some(text(600, 6)), -86_400 * 365),
        ("root/empty folder/".into(), None, 1_700_000_005),
        ("root/exact.bin".into(), Some(noise(1 << 20, 7)), 1_700_000_006),
    ];
    let mut items = Vec::new();
    for (i, (name, data, mtime)) in list.iter().enumerate() {
        let flags = if data.is_none() { PULSE_ZIP_DIR } else { 0 };
        let path = match data {
            Some(bytes) => {
                let p = d.join(format!("src{i}"));
                std::fs::write(&p, bytes).unwrap();
                wide(&p)
            }
            None => vec![0],
        };
        let mut n = name.clone();
        if n.ends_with('/') {
            n.pop();
        }
        items.push(Src { path, name: wide_str(&n), size: data.as_ref().map_or(0, |b| b.len() as u64), mtime: *mtime, flags });
    }
    (items, list)
}

fn check_members(members: &[Member], list: &[Listed]) {
    assert_eq!(members.len(), list.len());
    for (m, (name, data, mtime)) in members.iter().zip(list) {
        assert_eq!(&m.name, name);
        assert_eq!(m.mtime, *mtime, "{name}");
        match data {
            None => {
                assert_eq!((m.typeflag, m.size, m.mode), (b'5', 0, 0o755), "{name}");
            }
            Some(bytes) => {
                assert_eq!((m.typeflag, m.mode), (b'0', 0o644), "{name}");
                assert!(m.data == *bytes, "{name}");
            }
        }
    }
}

#[test]
fn tar_and_tar_gz_round_trip() {
    let d = dir("round");
    let (items, list) = fixture(&d);
    for threads in [1, 6] {
        let plain = d.join(format!("plain{threads}.tar"));
        let o = tar_create(&plain, &items, 0, threads, None);
        assert_eq!(o.status, 0);
        assert_eq!(o.files, 7);
        let bytes = std::fs::read(&plain).unwrap();
        assert_eq!(o.bytes_out, bytes.len() as u64);
        assert_eq!(bytes.len() % 512, 0);
        check_members(&read_tar(&bytes), &list);
        for level in [1, 6, 9] {
            let gz = d.join(format!("t{threads}_{level}.tar.gz"));
            let o = tar_create(&gz, &items, level, threads, None);
            assert_eq!(o.status, 0);
            let packed = std::fs::read(&gz).unwrap();
            assert_eq!(&packed[..3], &[0x1f, 0x8b, 8]);
            // flate2's own decoder checks the gzip CRC and length.
            let mut inflated = Vec::new();
            flate2::read::GzDecoder::new(&packed[..]).read_to_end(&mut inflated).unwrap();
            assert!(inflated == bytes, "level {level}: the same tar inside");
            assert!(packed.len() < bytes.len() * 2 / 3);
        }
    }
    // A read-only source gets a read-only mode; a file that shrank fails.
    let ro = Src { path: items[2].path.clone(), name: wide_str("ro.txt"), size: 1000, mtime: 5, flags: PULSE_ZIP_DOS_ATTRS | (1 << 16) };
    let o = tar_create(&d.join("ro.tar"), &[ro], 0, 2, None);
    assert_eq!(o.status, 0);
    let m = read_tar(&std::fs::read(d.join("ro.tar")).unwrap());
    assert_eq!(m[0].mode, 0o444);
    let short = Src { path: items[2].path.clone(), name: wide_str("x"), size: 5000, mtime: 5, flags: 0 };
    let o = tar_create(&d.join("short.tar.gz"), &[short], 6, 2, None);
    assert_eq!((o.status, o.failed_entry), (38, 0));
    let missing = Src { path: wide(&d.join("nope")), name: wide_str("x"), size: 1, mtime: 5, flags: 0 };
    assert_eq!(tar_create(&d.join("m.tar"), &[missing], 0, 2, None).failed_entry, 0);
    let cancel = AtomicBool::new(true);
    assert_eq!(tar_create(&d.join("c.tar.gz"), &items, 6, 4, Some(&cancel)).status, ERROR_CANCELLED);
}

// ---- reading --------------------------------------------------------------

struct Seen {
    name: String,
    typeflag: u8,
    dir: bool,
    mtime: Option<(i64, u32)>,
    link: String,
}

struct Visit {
    root: PathBuf,
    seen: Vec<Seen>,
    stop_at: Option<String>,
    target: Vec<u16>,
}

unsafe extern "C" fn visit(ctx: *mut std::ffi::c_void, e: *const PulseTarEntry, action: *mut PulseTarAction) -> u32 {
    let v = &mut *(ctx as *mut Visit);
    let e = &*e;
    let name = String::from_utf8_lossy(std::slice::from_raw_parts(e.name, e.name_len as usize)).into_owned();
    let link = String::from_utf8_lossy(std::slice::from_raw_parts(e.link, e.link_len as usize)).into_owned();
    let dir = e.flags & PULSE_TAR_DIR != 0;
    v.seen.push(Seen {
        name: name.clone(),
        typeflag: e.typeflag as u8,
        dir,
        mtime: (e.flags & PULSE_TAR_MTIME != 0).then_some((e.mtime, e.mtime_ns)),
        link,
    });
    if v.stop_at.as_deref() == Some(name.as_str()) {
        (*action).stop_status = 4242;
        return PULSE_TAR_STOP;
    }
    let rel = name.trim_end_matches('/').replace('/', "\\");
    let path = v.root.join(&rel);
    if dir {
        std::fs::create_dir_all(&path).unwrap();
        return PULSE_TAR_SKIP;
    }
    if e.typeflag == b'1' as u32 || e.typeflag == b'2' as u32 {
        return PULSE_TAR_SKIP;
    }
    std::fs::create_dir_all(path.parent().unwrap()).unwrap();
    v.target = wide(&path);
    (*action).target = v.target.as_ptr();
    (*action).filetime = 0;
    PULSE_TAR_WRITE
}

fn extract(archive: &Path, out: &Path, threads: u32, stop_at: Option<&str>, cancel: Option<&AtomicBool>) -> (PulseTarOutcome, Vec<Seen>) {
    std::fs::create_dir_all(out).unwrap();
    let mut v = Visit { root: out.to_path_buf(), seen: Vec::new(), stop_at: stop_at.map(String::from), target: Vec::new() };
    let progress = tar::Progress::default();
    let mut outcome = PulseTarOutcome::default();
    let path = wide(archive);
    unsafe {
        pulse_tar_extract(
            path.as_ptr(),
            threads,
            cancel.map_or(std::ptr::null(), |c| c as *const AtomicBool),
            &progress,
            Some(visit),
            &mut v as *mut Visit as *mut std::ffi::c_void,
            &mut outcome,
        );
    }
    if outcome.status == 0 {
        assert_eq!(progress.bytes.load(Ordering::Relaxed), outcome.bytes);
        assert_eq!(progress.input.load(Ordering::Relaxed), std::fs::metadata(archive).unwrap().len());
    }
    (outcome, v.seen)
}

#[test]
fn reader_extracts_what_the_writer_wrote() {
    let d = dir("read");
    let (items, list) = fixture(&d);
    for (k, level) in [0u32, 6].iter().enumerate() {
        let archive = d.join(format!("a{k}.tar"));
        assert_eq!(tar_create(&archive, &items, *level, 4, None).status, 0);
        for threads in [1, 8] {
            let out = d.join(format!("out{k}_{threads}"));
            let (o, seen) = extract(&archive, &out, threads, None, None);
            assert_eq!((o.status, o.kind, o.files, o.entries), (0, 0, 7, 9), "level {level}");
            assert_eq!(seen.len(), list.len());
            for (s, (name, data, mtime)) in seen.iter().zip(&list) {
                assert_eq!(&s.name, name);
                assert_eq!(s.dir, data.is_none());
                assert_eq!(s.mtime, Some((*mtime, 0)));
                if let Some(bytes) = data {
                    let rel = name.replace('/', "\\");
                    assert!(std::fs::read(out.join(rel)).unwrap() == *bytes, "{name}");
                }
            }
        }
    }
}

/// Hand-made header: magic 0 v7, 1 POSIX ustar, 2 GNU.
fn block(name: &[u8], typeflag: u8, size: u64, mtime: i64, magic: u8, prefix: &[u8], link: &[u8]) -> Vec<u8> {
    let mut h = vec![0u8; 512];
    h[..name.len()].copy_from_slice(name);
    h[100..108].copy_from_slice(b"0000644\0");
    h[108..116].copy_from_slice(b"0000000\0");
    h[116..124].copy_from_slice(b"0000000\0");
    h[124..136].copy_from_slice(format!("{size:011o}\0").as_bytes());
    h[136..148].copy_from_slice(format!("{mtime:011o}\0").as_bytes());
    h[156] = typeflag;
    h[157..157 + link.len()].copy_from_slice(link);
    match magic {
        1 => {
            h[257..263].copy_from_slice(b"ustar\0");
            h[263..265].copy_from_slice(b"00");
            h[345..345 + prefix.len()].copy_from_slice(prefix);
        }
        2 => h[257..265].copy_from_slice(b"ustar  \0"),
        _ => {}
    }
    h[148..156].fill(b' ');
    let sum: u32 = h.iter().map(|&b| b as u32).sum();
    h[148..156].copy_from_slice(format!("{sum:06o}\0 ").as_bytes());
    h
}

fn with_data(mut h: Vec<u8>, data: &[u8]) -> Vec<u8> {
    h.extend_from_slice(data);
    h.resize(h.len() + (512 - data.len() % 512) % 512, 0);
    h
}

fn pax(records: &[(&str, &str)]) -> Vec<u8> {
    let mut out = Vec::new();
    for (k, v) in records {
        let body = format!(" {k}={v}\n");
        let mut len = body.len() + 1;
        while format!("{len}{body}").len() != len {
            len += 1;
        }
        out.extend_from_slice(format!("{len}{body}").as_bytes());
    }
    out
}

fn gzip(bytes: &[u8]) -> Vec<u8> {
    let mut e = flate2::write::GzEncoder::new(Vec::new(), flate2::Compression::new(6));
    e.write_all(bytes).unwrap();
    e.finish().unwrap()
}

#[test]
fn reader_takes_pax_prefix_links_and_refuses_strangers() {
    let d = dir("odd");
    let p = pax(&[("path", "pax/名前 long.txt"), ("mtime", "1700000000.25"), ("SCHILY.fflags", "x")]);
    let mut t = with_data(block(b"PaxHeader/x", b'x', p.len() as u64, 0, 1, b"", b""), &p);
    t.extend(with_data(block(b"short", b'0', 3, 1_600_000_000, 1, b"", b""), b"abc"));
    t.extend(with_data(block(b"file.txt", b'0', 2, 1_600_000_001, 1, b"pre/fix", b""), b"hi"));
    t.extend(block(b"pre/fix/sub/", b'0', 0, 1_600_000_002, 1, b"", b""));
    t.extend(block(b"link", b'2', 0, 1_600_000_003, 2, b"", b"short"));
    t.extend(block(b"hard", b'1', 0, 1_600_000_004, 2, b"", b"short"));
    t.extend(with_data(block(b"notime.txt", b'0', 1, 0, 2, b"", b""), b"z"));
    t.extend(vec![0u8; 1024]);
    let tar = d.join("odd.tar");
    std::fs::write(&tar, &t).unwrap();
    std::fs::write(d.join("odd.tgz"), gzip(&t)).unwrap();
    for name in ["odd.tar", "odd.tgz"] {
        let (o, seen) = extract(&d.join(name), &d.join(format!("o_{name}")), 4, None, None);
        assert_eq!((o.status, o.files, o.entries), (0, 3, 6), "{name}");
        let names: Vec<&str> = seen.iter().map(|s| s.name.as_str()).collect();
        assert_eq!(names, ["pax/名前 long.txt", "pre/fix/file.txt", "pre/fix/sub/", "link", "hard", "notime.txt"]);
        assert_eq!(seen[0].mtime, Some((1_700_000_000, 250_000_000)));
        assert!(seen[2].dir && seen[2].typeflag == b'0');
        assert_eq!((seen[3].typeflag, seen[3].link.as_str()), (b'2', "short"));
        assert_eq!(seen[4].typeflag, b'1');
        assert_eq!(seen[5].mtime, None);
        assert_eq!(std::fs::read(d.join(format!("o_{name}")).join("pax\\名前 long.txt")).unwrap(), b"abc");
    }
    // No end blocks: what was there stands.
    std::fs::write(d.join("noend.tar"), &t[..t.len() - 1024]).unwrap();
    assert_eq!(extract(&d.join("noend.tar"), &d.join("o_noend"), 2, None, None).0.status, 0);

    let kinds = |bytes: &[u8], tag: &str| -> (u32, u32) {
        let p = d.join(format!("{tag}.tar"));
        std::fs::write(&p, bytes).unwrap();
        let (o, _) = extract(&p, &d.join(format!("o_{tag}")), 2, None, None);
        (o.status, o.kind)
    };
    let end = vec![0u8; 1024];
    // v7 (no magic), pax global header, a device, sparse: 7-Zip's
    assert_eq!(kinds(&[with_data(block(b"v7", b'0', 1, 5, 0, b"", b""), b"x"), end.clone()].concat(), "v7"), (50, 5));
    let g = pax(&[("comment", "abc")]);
    assert_eq!(kinds(&[with_data(block(b"g", b'g', g.len() as u64, 5, 1, b"", b""), &g), end.clone()].concat(), "g"), (50, 5));
    assert_eq!(kinds(&[block(b"dev", b'3', 0, 5, 1, b"", b""), end.clone()].concat(), "dev"), (50, 5));
    let sp = pax(&[("GNU.sparse.major", "1")]);
    let sparse = [with_data(block(b"s", b'x', sp.len() as u64, 5, 1, b"", b""), &sp), block(b"f", b'0', 0, 5, 1, b"", b""), end.clone()].concat();
    assert_eq!(kinds(&sparse, "sparse"), (50, 5));
    assert_eq!(kinds(b"", "empty"), (50, 5));
    assert_eq!(kinds(&noise(4096, 9), "noise"), (50, 5));
    // damage after a good header: KIND_DATA
    let mut bad = t.clone();
    bad[1024 + 5] ^= 0xFF; // the second header's name
    assert_eq!(kinds(&bad, "badsum"), (13, 3));
    assert_eq!(kinds(&t[..1024 + 512 + 100], "cut"), (13, 3));
    let mut gz = gzip(&t);
    let n = gz.len();
    gz[n - 8] ^= 1; // gzip CRC
    std::fs::write(d.join("badcrc.tgz"), &gz).unwrap();
    assert_eq!(extract(&d.join("badcrc.tgz"), &d.join("o_badcrc"), 2, None, None).0.kind, 3);
    // the visit stops it; cancel stops it
    let (o, seen) = extract(&tar, &d.join("o_stop"), 2, Some("pre/fix/file.txt"), None);
    assert_eq!((o.status, o.kind, o.failed_entry, seen.len()), (4242, 6, 1, 2));
    let cancel = AtomicBool::new(true);
    assert_eq!(extract(&tar, &d.join("o_cancel"), 2, None, Some(&cancel)).0.kind, 4);
    // a name taken twice: the second create fails, the write error is reported
    let dup = [with_data(block(b"same", b'0', 1, 5, 2, b"", b""), b"a"), with_data(block(b"same", b'0', 1, 5, 2, b"", b""), b"b"), end.clone()].concat();
    assert_eq!(kinds(&dup, "dup"), (80, 2));
}

#[test]
fn sink_writes_in_parallel_and_reports_the_first_failure() {
    let d = dir("sink");
    let s = pulse_sink_open(4, 8);
    assert!(!s.is_null());
    let mut expect = Vec::new();
    for i in 0..200u64 {
        let p = d.join(format!("f{i}.bin"));
        let data = noise(i as usize * 37, i);
        let t = wide(&p);
        let ft = 133_000_000_000_000_000u64 + i * 10_000_000;
        assert_eq!(unsafe { pulse_sink_write(s, i, t.as_ptr(), data.as_ptr(), data.len(), ft, if i == 7 { 1 } else { 0 }) }, 0);
        expect.push((p, data, ft));
    }
    let mut o = PulseSinkOutcome::default();
    assert_eq!(unsafe { pulse_sink_close(s, &mut o) }, 0);
    assert_eq!(o.files, 200);
    for (i, (p, data, ft)) in expect.iter().enumerate() {
        assert!(std::fs::read(p).unwrap() == *data);
        let m = std::fs::metadata(p).unwrap();
        let got = m.modified().unwrap().duration_since(std::time::UNIX_EPOCH).unwrap().as_nanos() as u64 / 100 + 116_444_736_000_000_000;
        assert_eq!(got, *ft);
        assert_eq!(m.permissions().readonly(), i == 7);
    }
    let mut p = std::fs::metadata(&expect[7].0).unwrap().permissions();
    #[allow(clippy::permissions_set_readonly_false)]
    p.set_readonly(false);
    std::fs::set_permissions(&expect[7].0, p).unwrap();
    // an existing target: 80 (ERROR_FILE_EXISTS), named by its tag
    let s = pulse_sink_open(2, 2);
    let t = wide(&expect[3].0);
    unsafe { pulse_sink_write(s, 99, t.as_ptr(), b"x".as_ptr(), 1, 0, 0) };
    let mut o = PulseSinkOutcome::default();
    assert_eq!(unsafe { pulse_sink_close(s, &mut o) }, 80);
    assert_eq!(o.failed_tag, 99);
    assert!(std::fs::read(&expect[3].0).unwrap() == expect[3].1, "never replaced");
}

#[test]
fn checksums_match_known_vectors_and_each_other() {
    let d = dir("sum");
    let abc = d.join("abc");
    std::fs::write(&abc, b"abc").unwrap();
    let big_bytes = [text(5 << 20, 3), noise(777, 1)].concat();
    let big = d.join("big");
    std::fs::write(&big, &big_bytes).unwrap();
    let empty = d.join("empty");
    std::fs::write(&empty, b"").unwrap();
    let paths = [wide(&abc), wide(&big), wide(&empty), wide(&d.join("missing"))];
    let mut items: Vec<PulseChecksumItem> = paths
        .iter()
        .map(|p| PulseChecksumItem { path: p.as_ptr(), size: 0, crc32: 0, status: 9, sha1: [0; 20], sha256: [0; 32] })
        .collect();
    let done = AtomicU64::new(0);
    for threads in [1, 4] {
        assert_eq!(unsafe { pulse_checksum_files(items.as_mut_ptr(), items.len(), threads, std::ptr::null(), &done) }, 0);
        let hex = |b: &[u8]| b.iter().map(|x| format!("{x:02x}")).collect::<String>();
        assert_eq!((items[0].status, items[0].size, items[0].crc32), (0, 3, 0x3524_41c2));
        assert_eq!(hex(&items[0].sha1), "a9993e364706816aba3e25717850c26c9cd0d89d");
        assert_eq!(hex(&items[0].sha256), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        use sha1::Digest;
        assert_eq!((items[1].status, items[1].size), (0, big_bytes.len() as u64));
        assert_eq!(items[1].crc32, crc32fast::hash(&big_bytes));
        assert_eq!(items[1].sha1, <[u8; 20]>::from(sha1::Sha1::digest(&big_bytes)));
        assert_eq!(items[1].sha256, <[u8; 32]>::from(sha2::Sha256::digest(&big_bytes)));
        assert_eq!((items[2].status, items[2].crc32), (0, 0));
        assert_eq!(hex(&items[2].sha1), "da39a3ee5e6b4b0d3255bfef95601890afd80709");
        assert_eq!(items[3].status, 1);
    }
    assert_eq!(done.load(Ordering::Relaxed), 2 * (3 + big_bytes.len() as u64));
    let cancel = AtomicBool::new(true);
    unsafe { pulse_checksum_files(items.as_mut_ptr(), items.len(), 2, &cancel, std::ptr::null()) };
    assert!(items.iter().all(|i| i.status == 3));
}

#[test]
fn tar_layouts_match_the_header() {
    use std::mem::{offset_of, size_of};
    assert_eq!(size_of::<PulseTarEntry>(), 64);
    assert_eq!(offset_of!(PulseTarEntry, link), 16);
    assert_eq!(offset_of!(PulseTarEntry, flags), 28);
    assert_eq!(offset_of!(PulseTarEntry, size), 32);
    assert_eq!(offset_of!(PulseTarEntry, mtime_ns), 48);
    assert_eq!(offset_of!(PulseTarEntry, index), 56);
    assert_eq!(size_of::<PulseTarAction>(), 24);
    assert_eq!(offset_of!(PulseTarAction, stop_status), 20);
    assert_eq!(size_of::<PulseTarOutcome>(), 40);
    assert_eq!(size_of::<PulseTarOptions>(), 16);
    assert_eq!(size_of::<tar::Progress>(), 24);
    assert_eq!(size_of::<PulseSinkOutcome>(), 32);
    assert_eq!(size_of::<PulseChecksumItem>(), 80);
    assert_eq!(offset_of!(PulseChecksumItem, sha1), 24);
    assert_eq!(offset_of!(PulseChecksumItem, sha256), 44);
}
