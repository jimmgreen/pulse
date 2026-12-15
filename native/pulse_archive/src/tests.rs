use super::*;
use std::io::Write;
use std::os::windows::ffi::OsStrExt;
use std::path::{Path, PathBuf};
use std::sync::atomic::Ordering;

use flate2::{Decompress, FlushDecompress};

fn wide(path: &Path) -> Vec<u16> {
    path.as_os_str().encode_wide().chain(std::iter::once(0)).collect()
}

fn wide_str(s: &str) -> Vec<u16> {
    s.encode_utf16().chain(std::iter::once(0)).collect()
}

fn dir(tag: &str) -> PathBuf {
    // PULSE_ARCHIVE_TEST_DIR: a writable place when %TEMP% is not.
    let base = std::env::var_os("PULSE_ARCHIVE_TEST_DIR").map(PathBuf::from).unwrap_or_else(std::env::temp_dir);
    let d = base.join(format!("pulse_archive_test_{}_{}", std::process::id(), tag));
    std::fs::create_dir_all(&d).unwrap();
    d
}

fn fixture(d: &Path, name: &str, bytes: &[u8]) -> PathBuf {
    let p = d.join(name);
    std::fs::File::create(&p).unwrap().write_all(bytes).unwrap();
    p
}

/// xorshift bytes: incompressible.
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

fn text(n: usize) -> Vec<u8> {
    let words = ["pulse ", "archive ", "deflate ", "piece ", "压缩 ", "window ", "\n"];
    let mut out = Vec::with_capacity(n + 16);
    let mut i = 0usize;
    while out.len() < n {
        out.extend_from_slice(words[(i * 7 + i / 3) % words.len()].as_bytes());
        i += 1;
    }
    out.truncate(n);
    out
}

struct Member {
    name: String,
    method: u16,
    data: Vec<u8>,
}

fn u16_at(b: &[u8], at: usize) -> u16 {
    u16::from_le_bytes([b[at], b[at + 1]])
}
fn u32_at(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
}
fn u64_at(b: &[u8], at: usize) -> u64 {
    u64::from_le_bytes(b[at..at + 8].try_into().unwrap())
}

/// A small independent reader: end record (ZIP64 too), central directory,
/// local headers, inflate, CRC.
fn read_zip(path: &Path) -> Vec<Member> {
    let b = std::fs::read(path).unwrap();
    let end = (0..=b.len() - 22).rev().find(|&i| u32_at(&b, i) == 0x0605_4b50).expect("end record");
    let mut count = u16_at(&b, end + 10) as u64;
    let mut cd = u32_at(&b, end + 16) as u64;
    if count == 0xFFFF || cd == u32::MAX as u64 {
        let loc = end - 20;
        assert_eq!(u32_at(&b, loc), 0x0706_4b50);
        let e64 = u64_at(&b, loc + 8) as usize;
        assert_eq!(u32_at(&b, e64), 0x0606_4b50);
        count = u64_at(&b, e64 + 32);
        cd = u64_at(&b, e64 + 48);
    }
    let mut at = cd as usize;
    let mut out = Vec::new();
    for _ in 0..count {
        assert_eq!(u32_at(&b, at), 0x0201_4b50);
        let method = u16_at(&b, at + 10);
        let crc = u32_at(&b, at + 16);
        let mut csize = u32_at(&b, at + 20) as u64;
        let mut usize_ = u32_at(&b, at + 24) as u64;
        let nlen = u16_at(&b, at + 28) as usize;
        let xlen = u16_at(&b, at + 30) as usize;
        let clen = u16_at(&b, at + 32) as usize;
        let mut offset = u32_at(&b, at + 42) as u64;
        let name = String::from_utf8(b[at + 46..at + 46 + nlen].to_vec()).unwrap();
        let mut x = at + 46 + nlen;
        let xend = x + xlen;
        while x + 4 <= xend {
            let id = u16_at(&b, x);
            let len = u16_at(&b, x + 2) as usize;
            if id == 1 {
                let mut f = x + 4;
                if usize_ == u32::MAX as u64 {
                    usize_ = u64_at(&b, f);
                    f += 8;
                }
                if csize == u32::MAX as u64 {
                    csize = u64_at(&b, f);
                    f += 8;
                }
                if offset == u32::MAX as u64 {
                    offset = u64_at(&b, f);
                }
            }
            x += 4 + len;
        }
        let lo = offset as usize;
        assert_eq!(u32_at(&b, lo), 0x0403_4b50);
        assert_eq!(u16_at(&b, lo + 8), method);
        assert_eq!(u32_at(&b, lo + 14), crc, "local CRC of {name}");
        let data_at = lo + 30 + u16_at(&b, lo + 26) as usize + u16_at(&b, lo + 28) as usize;
        let raw = &b[data_at..data_at + csize as usize];
        let data = if method == 0 {
            raw.to_vec()
        } else {
            assert_eq!(method, 8);
            let mut d = Decompress::new(false);
            let mut v = Vec::with_capacity(usize_ as usize + 1);
            d.decompress_vec(raw, &mut v, FlushDecompress::Finish).unwrap();
            assert_eq!(d.total_in(), csize, "deflate stream of {name} ends where its size says");
            v
        };
        assert_eq!(data.len() as u64, usize_, "size of {name}");
        assert_eq!(crc32fast::hash(&data), crc, "CRC of {name}");
        out.push(Member { name, method, data });
        at += 46 + nlen + xlen + clen;
    }
    out
}

struct Src {
    path: Vec<u16>,
    name: Vec<u16>,
    size: u64,
    dir: bool,
}

fn src_file(p: &Path, name: &str) -> Src {
    Src { path: wide(p), name: wide_str(name), size: std::fs::metadata(p).unwrap().len(), dir: false }
}

fn run(out: &Path, items: &[Src], threads: u32, serial: bool, cancel: Option<&AtomicBool>) -> PulseZipOutcome {
    run_with(out, items, threads, serial, cancel, 0)
}

fn run_with(
    out: &Path,
    items: &[Src],
    threads: u32,
    serial: bool,
    cancel: Option<&AtomicBool>,
    memory_mib: u32,
) -> PulseZipOutcome {
    let entries: Vec<PulseZipEntry> = items
        .iter()
        .map(|s| PulseZipEntry {
            path: if s.dir { std::ptr::null() } else { s.path.as_ptr() },
            name: s.name.as_ptr(),
            size: s.size,
            unix_mtime: 1_700_000_000,
            dos_datetime: (((2023 - 1980) << 9 | 11 << 5 | 14) << 16) | (22 << 11 | 13 << 5),
            flags: s.dir as u32,
        })
        .collect();
    let opts = PulseZipOptions { threads, level: 6, serial_reads: serial as u32, memory_mib };
    let mut outcome = PulseZipOutcome::default();
    let target = wide(out);
    unsafe {
        pulse_zip_create(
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

#[test]
fn round_trip_every_kind_of_entry() {
    let d = dir("kinds");
    let mut mixed = noise(3 << 20, 7);
    mixed.extend_from_slice(&text(4 << 20)); // noisy head, text tail: stored whole
    let cases: Vec<(&str, Vec<u8>)> = vec![
        ("empty.txt", Vec::new()),
        ("small.txt", text(1000)),
        ("exact_split.txt", text(2 << 20)),
        ("big_text.log", text((9 << 20) + 12345)),
        ("noise.bin", noise(5 << 20, 3)),
        ("small_noise.bin", noise(70_000, 5)),
        ("mixed.bin", mixed),
        ("中文 名字.txt", text(50_000)),
    ];
    let mut items = vec![Src { path: vec![0], name: wide_str("folder"), size: 0, dir: true }];
    for (name, bytes) in &cases {
        let p = fixture(&d, name, bytes);
        items.push(src_file(&p, &format!("folder/{name}")));
    }
    // (workers, serial reads, memory budget in MiB; 1 = one piece at a time)
    for (threads, serial, memory) in [(8, false, 0), (1, false, 0), (6, true, 0), (8, false, 1), (4, false, 3)] {
        let out = d.join(format!("out_{threads}_{serial}_{memory}.zip"));
        let o = run_with(&out, &items, threads, serial, None, memory);
        assert_eq!(o.status, 0, "{o:?}", o = (o.status, o.failed_entry));
        assert_eq!(o.files, cases.len() as u64);
        assert_eq!(o.bytes_out, std::fs::metadata(&out).unwrap().len());
        let members = read_zip(&out);
        assert_eq!(members.len(), items.len());
        assert_eq!(members[0].name, "folder/");
        for (m, (name, bytes)) in members[1..].iter().zip(&cases) {
            assert_eq!(m.name, format!("folder/{name}"));
            assert!(m.data == *bytes, "contents of {name}");
        }
        let method = |n: &str| members.iter().find(|m| m.name.ends_with(n)).unwrap().method;
        assert_eq!(method("big_text.log"), 8);
        assert_eq!(method("noise.bin"), 0);
        assert_eq!(method("small_noise.bin"), 0);
        assert_eq!(method("mixed.bin"), 0);
        assert_eq!(method("small.txt"), 8);
    }
}

#[test]
fn pieces_cost_little_ratio() {
    // Priming each piece with the window before it keeps a split file within
    // a fraction of a percent of one stream.
    let d = dir("ratio");
    let bytes = text(16 << 20);
    let p = fixture(&d, "t.txt", &bytes);
    let out = d.join("t.zip");
    assert_eq!(run(&out, &[src_file(&p, "t.txt")], 8, false, None).status, 0);
    let ours = std::fs::metadata(&out).unwrap().len() as f64;
    let mut z = flate2::write::DeflateEncoder::new(Vec::new(), flate2::Compression::new(6));
    z.write_all(&bytes).unwrap();
    let one = z.finish().unwrap().len() as f64;
    assert!(ours < one * 1.01 + 512.0, "split {ours} vs one stream {one}");
}

#[test]
fn many_entries_take_zip64_end_records() {
    let d = dir("many");
    let names: Vec<Vec<u16>> = (0..70_000).map(|i| wide_str(&format!("d{i}"))).collect();
    let items: Vec<Src> = names.iter().map(|n| Src { path: vec![0], name: n.clone(), size: 0, dir: true }).collect();
    let out = d.join("many.zip");
    let o = run(&out, &items, 4, false, None);
    assert_eq!(o.status, 0);
    let members = read_zip(&out);
    assert_eq!(members.len(), 70_000);
    assert_eq!(members[69_999].name, "d69999/");
}

#[test]
fn missing_file_names_its_entry_and_cancel_stops() {
    let d = dir("fail");
    let good = fixture(&d, "a.txt", &text(10));
    let missing = d.join("nope.txt");
    let items = vec![
        src_file(&good, "a.txt"),
        Src { path: wide(&missing), name: wide_str("nope.txt"), size: 5, dir: false },
    ];
    let o = run(&d.join("f.zip"), &items, 2, false, None);
    assert_eq!(o.status, 2); // ERROR_FILE_NOT_FOUND
    assert_eq!(o.failed_entry, 1);
    let cancel = AtomicBool::new(true);
    let o = run(&d.join("c.zip"), &[src_file(&good, "a.txt")], 2, false, Some(&cancel));
    assert_eq!(o.status, ERROR_CANCELLED);
    cancel.store(false, Ordering::Relaxed);
}

#[test]
fn dos_attributes_ride_in_the_central_directory() {
    let d = dir("dos_attrs");
    let ro = fixture(&d, "ro.txt", b"read only");
    let hid = fixture(&d, "hidden.txt", &text(200_000));
    let plain = fixture(&d, "plain.txt", b"plain");
    let names: Vec<Vec<u16>> = ["h/", "h/ro.txt", "h/hidden.txt", "h/plain.txt"].iter().map(|n| wide_str(n)).collect();
    let paths = [wide(&ro), wide(&hid), wide(&plain)];
    let mk = |i: usize, path: *const u16, size: u64, flags: u32| PulseZipEntry {
        path,
        name: names[i].as_ptr(),
        size,
        unix_mtime: 1_700_000_000,
        dos_datetime: (((2023 - 1980) << 9 | 11 << 5 | 14) << 16),
        flags,
    };
    let list = [
        mk(0, std::ptr::null(), 0, PULSE_ZIP_DIR | PULSE_ZIP_DOS_ATTRS | (0x12 << 16)), // hidden folder
        mk(1, paths[0].as_ptr(), 9, PULSE_ZIP_DOS_ATTRS | (0x21 << 16)),               // read-only, archive
        mk(2, paths[1].as_ptr(), 200_000, PULSE_ZIP_DOS_ATTRS | (0x2022 << 16)),       // hidden, archive, not indexed
        mk(3, paths[2].as_ptr(), 5, 0),
    ];
    let zip = d.join("attrs.zip");
    let target = wide(&zip);
    let opts = PulseZipOptions { threads: 4, level: 6, serial_reads: 0, memory_mib: 0 };
    let mut outcome = PulseZipOutcome::default();
    unsafe {
        pulse_zip_create(target.as_ptr(), list.as_ptr(), list.len(), &opts, std::ptr::null(), None, std::ptr::null_mut(), &mut outcome);
    }
    assert_eq!(outcome.status, 0);
    let h = open_zip(&zip).unwrap();
    let got: Vec<(String, u16, u32)> = entries(&h).into_iter().map(|(n, e)| (n, e.made_by >> 8, e.external_attrs)).collect();
    assert_eq!(
        got,
        vec![
            ("h/".to_string(), 0, 0x12),
            ("h/ro.txt".to_string(), 0, 0x21),
            ("h/hidden.txt".to_string(), 0, 0x2022),
            ("h/plain.txt".to_string(), 3, (0o100644 << 16) | 0x20),
        ]
    );
    let (o, targets) = unzip_all(&h, &d.join("x"), 4, None);
    assert_eq!(o.status, 0);
    assert_eq!(std::fs::read(&targets[1].1).unwrap(), text(200_000));
}

#[test]
fn layout_matches_the_header() {
    assert_eq!(std::mem::size_of::<PulseZipEntry>(), 40);
    assert_eq!(std::mem::offset_of!(PulseZipEntry, size), 16);
    assert_eq!(std::mem::offset_of!(PulseZipEntry, unix_mtime), 24);
    assert_eq!(std::mem::offset_of!(PulseZipEntry, dos_datetime), 32);
    assert_eq!(std::mem::size_of::<PulseZipOptions>(), 16);
    assert_eq!(std::mem::size_of::<PulseZipOutcome>(), 32);
    assert_eq!(std::mem::offset_of!(PulseZipOutcome, bytes_in), 8);
}

// ---- unzip ----------------------------------------------------------------

struct Opened(*mut PulseUnzip);
impl Drop for Opened {
    fn drop(&mut self) {
        unsafe { pulse_unzip_close(self.0) }
    }
}

fn open_zip(p: &Path) -> Result<Opened, u32> {
    let w = wide(p);
    let mut h = std::ptr::null_mut();
    let rc = unsafe { pulse_unzip_open(w.as_ptr(), &mut h) };
    if rc == 0 {
        Ok(Opened(h))
    } else {
        Err(rc)
    }
}

fn entries(h: &Opened) -> Vec<(String, PulseUnzipEntry)> {
    let n = unsafe { pulse_unzip_count(h.0) };
    (0..n)
        .map(|i| {
            let mut e: PulseUnzipEntry = unsafe { std::mem::zeroed() };
            assert_eq!(unsafe { pulse_unzip_entry(h.0, i, &mut e) }, 0);
            let name = unsafe { std::slice::from_raw_parts(e.name, e.name_len as usize) };
            (String::from_utf8_lossy(name).into_owned(), e)
        })
        .collect()
}

/// Every file entry into `dir`, flat (names made safe by replacing '/').
fn unzip_all(h: &Opened, dir: &Path, threads: u32, cancel: Option<&AtomicBool>) -> (PulseUnzipOutcome, Vec<(String, PathBuf)>) {
    std::fs::create_dir_all(dir).unwrap();
    let list = entries(h);
    let mut targets = Vec::new();
    let mut wides = Vec::new();
    for (i, (name, e)) in list.iter().enumerate() {
        if e.flags & 1 != 0 {
            continue;
        }
        let p = dir.join(name.replace('/', "__"));
        wides.push((i, wide(&p)));
        targets.push((name.clone(), p));
    }
    let jobs: Vec<PulseUnzipJob> =
        wides.iter().map(|(i, w)| PulseUnzipJob { entry: *i, target: w.as_ptr(), filetime: 0 }).collect();
    let mut o = PulseUnzipOutcome::default();
    let progress = unzip::Progress::default();
    unsafe {
        pulse_unzip_extract(
            h.0,
            jobs.as_ptr(),
            jobs.len(),
            threads,
            cancel.map_or(std::ptr::null(), |c| c as *const AtomicBool),
            &progress,
            &mut o,
        );
    }
    assert_eq!(progress.files.load(std::sync::atomic::Ordering::Relaxed), o.files);
    assert_eq!(progress.bytes.load(std::sync::atomic::Ordering::Relaxed) >= o.bytes, true);
    (o, targets)
}

fn kinds_fixture(d: &Path) -> (Vec<Src>, Vec<(String, Vec<u8>)>) {
    let mut mixed = noise(3 << 20, 9);
    mixed.extend_from_slice(&text(2 << 20));
    let cases: Vec<(String, Vec<u8>)> = vec![
        ("empty.txt".into(), Vec::new()),
        ("small.txt".into(), text(1000)),
        ("big_text.log".into(), text((9 << 20) + 777)),
        ("noise.bin".into(), noise(3 << 20, 4)),
        ("mixed.bin".into(), mixed),
        ("中文 名字.txt".into(), text(40_000)),
    ];
    let mut items = vec![Src { path: vec![0], name: wide_str("f"), size: 0, dir: true }];
    for (name, bytes) in &cases {
        let p = fixture(d, name, bytes);
        items.push(src_file(&p, &format!("f/{name}")));
    }
    (items, cases)
}

#[test]
fn unzip_round_trips_our_archives() {
    let d = dir("unzip_rt");
    let (items, cases) = kinds_fixture(&d);
    let zip = d.join("rt.zip");
    assert_eq!(run(&zip, &items, 8, false, None).status, 0);
    let h = open_zip(&zip).unwrap();
    let list = entries(&h);
    assert_eq!(list.len(), items.len());
    assert_eq!(list[0].0, "f/");
    assert_ne!(list[0].1.flags & 1, 0);
    let chinese = list.iter().find(|(n, _)| n.contains("中文")).unwrap();
    assert_ne!(chinese.1.flags & 2, 0, "UTF-8 flag");
    assert!(list[1..].iter().all(|(_, e)| e.flags & 8 != 0 && e.filetime != 0));
    for threads in [1, 3, 16] {
        let out = d.join(format!("x{threads}"));
        let (o, targets) = unzip_all(&h, &out, threads, None);
        assert_eq!((o.status, o.kind), (0, 0));
        assert_eq!(o.files, cases.len() as u64);
        for ((name, path), (_, bytes)) in targets.iter().zip(&cases) {
            assert!(std::fs::read(path).unwrap() == *bytes, "{name}");
        }
        // CREATE_NEW: a second run into the same folder replaces nothing.
        let (o2, _) = unzip_all(&h, &out, threads, None);
        assert_eq!((o2.status, o2.kind), (80, 2)); // ERROR_FILE_EXISTS, write
        assert!(std::fs::read(&targets[2].1).unwrap() == cases[2].1);
    }
}

#[test]
fn unzip_refuses_damage_lies_and_strangers() {
    let d = dir("unzip_bad");
    let (items, _) = kinds_fixture(&d);
    let zip = d.join("good.zip");
    assert_eq!(run(&zip, &items, 4, false, None).status, 0);
    let good = std::fs::read(&zip).unwrap();
    let h = open_zip(&zip).unwrap();
    let list = entries(&h);
    let big = list.iter().position(|(n, _)| n.ends_with("big_text.log")).unwrap();
    let offset_of = |name: &str| {
        // local header of `name`: search its bytes after a local signature
        let pat = name.as_bytes();
        (30..good.len() - pat.len()).find(|&i| &good[i..i + pat.len()] == pat && u32_at(&good, i - 30) == 0x0403_4b50).unwrap()
    };
    // 1. a flipped byte in the middle of that member's deflate data (its
    // compressed size from the listing: 9 MB of text deflates to far less)
    let mut flipped = good.clone();
    let name_at = offset_of("f/big_text.log");
    let local = name_at - 30;
    let data_at = local + 30 + u16_at(&good, local + 26) as usize + u16_at(&good, local + 28) as usize;
    let compressed = list[big].1.compressed as usize;
    assert!(compressed > 64, "member too small to damage");
    flipped[data_at + compressed / 2] ^= 0x55;
    let p1 = d.join("flipped.zip");
    std::fs::write(&p1, &flipped).unwrap();
    let h1 = open_zip(&p1).unwrap();
    let (o, targets) = unzip_all(&h1, &d.join("o1"), 4, None);
    assert_eq!((o.status, o.kind), (13, 3));
    let bad_target = &targets.iter().find(|(n, _)| n.ends_with("big_text.log")).unwrap().1;
    assert!(!bad_target.exists(), "a damaged member leaves no file");
    // 2. the central directory says the member is smaller than it inflates to
    let mut lie = good.clone();
    let cd = {
        let end = (0..=lie.len() - 22).rev().find(|&i| u32_at(&lie, i) == 0x0605_4b50).unwrap();
        u32_at(&lie, end + 16) as usize
    };
    let mut at = cd;
    for i in 0..list.len() {
        if i == big {
            let size_at = at + 24;
            let real = u32_at(&lie, size_at);
            lie[size_at..size_at + 4].copy_from_slice(&(real / 2).to_le_bytes());
        }
        at += 46 + u16_at(&lie, at + 28) as usize + u16_at(&lie, at + 30) as usize + u16_at(&lie, at + 32) as usize;
    }
    let p2 = d.join("lie.zip");
    std::fs::write(&p2, &lie).unwrap();
    let (o, _) = unzip_all(&open_zip(&p2).unwrap(), &d.join("o2"), 4, None);
    assert_eq!((o.status, o.kind), (13, 3));
    // 3. cut short, and not a zip at all
    let p3 = d.join("short.zip");
    std::fs::write(&p3, &good[..good.len() / 2]).unwrap();
    assert_eq!(open_zip(&p3).err(), Some(13));
    let p4 = d.join("text.zip");
    std::fs::write(&p4, text(5000)).unwrap();
    assert_eq!(open_zip(&p4).err(), Some(13));
    // 4. a method it does not do (12: bzip2) is not supported, not attempted
    let mut bz = good.clone();
    let mut at = cd;
    for i in 0..list.len() {
        if i == big {
            bz[at + 10..at + 12].copy_from_slice(&12u16.to_le_bytes());
        }
        at += 46 + u16_at(&bz, at + 28) as usize + u16_at(&bz, at + 30) as usize + u16_at(&bz, at + 32) as usize;
    }
    let p5 = d.join("bz.zip");
    std::fs::write(&p5, &bz).unwrap();
    let h5 = open_zip(&p5).unwrap();
    assert_eq!(entries(&h5)[big].1.flags & 8, 0);
    let (o, _) = unzip_all(&h5, &d.join("o5"), 4, None);
    assert_eq!((o.status, o.kind, o.files), (50, 5, 0));
    // 5. cancelled before it starts
    let cancel = AtomicBool::new(true);
    let (o, _) = unzip_all(&h, &d.join("o6"), 4, Some(&cancel));
    assert_eq!((o.status, o.kind), (ERROR_CANCELLED, 4));
}

#[test]
fn unzip_reads_zip64_end_records() {
    let d = dir("unzip64");
    let names: Vec<Vec<u16>> = (0..70_000).map(|i| wide_str(&format!("d{i}"))).collect();
    let items: Vec<Src> = names.iter().map(|n| Src { path: vec![0], name: n.clone(), size: 0, dir: true }).collect();
    let zip = d.join("many.zip");
    assert_eq!(run(&zip, &items, 4, false, None).status, 0);
    let h = open_zip(&zip).unwrap();
    let list = entries(&h);
    assert_eq!(list.len(), 70_000);
    assert_eq!(list[69_999].0, "d69999/");
}

#[test]
fn unzip_visit_central_windows_and_stops() {
    fn record(name: &[u8], extra: &[u8], comment: usize) -> Vec<u8> {
        let mut r = vec![0; 46];
        r[..4].copy_from_slice(b"PK\x01\x02");
        r[28..30].copy_from_slice(&(name.len() as u16).to_le_bytes());
        r[30..32].copy_from_slice(&(extra.len() as u16).to_le_bytes());
        r[32..34].copy_from_slice(&(comment as u16).to_le_bytes());
        r.extend_from_slice(name);
        r.extend_from_slice(extra);
        r.resize(r.len() + comment, 0);
        r
    }
    type Visited = Vec<(Vec<u8>, usize, u32, u64)>;
    struct State {
        stop: usize,
        seen: Visited,
    }
    unsafe extern "C" fn collect(ctx: *mut c_void, entry: *const PulseUnzipEntry) -> u32 {
        let state = &mut *ctx.cast::<State>();
        let e = &*entry;
        let name = std::slice::from_raw_parts(e.name, e.name_len as usize);
        state.seen.push((name.to_vec(), e.name as usize, e.flags, e.size));
        (state.seen.len() != state.stop) as u32
    }
    let run = |data: &[u8], max: usize, stop| {
        let mut state = State { stop, seen: Vec::new() };
        let mut used = usize::MAX;
        let status = unsafe { pulse_unzip_visit_central(data.as_ptr(), data.len(), max, Some(collect),
            (&mut state as *mut State).cast(), &mut used) };
        (status, used, state.seen)
    };
    let raw = b"legacy";
    let unicode = "資料/".as_bytes();
    let mut extra = vec![0x75, 0x70, (5 + unicode.len()) as u8, 0, 1];
    extra.extend_from_slice(&crc32fast::hash(raw).to_le_bytes());
    extra.extend_from_slice(unicode);
    extra.extend_from_slice(&[1, 0, 8, 0]);
    extra.extend_from_slice(&0x1_0000_0042u64.to_le_bytes());
    let mut a = record(raw, &extra, 0);
    a[24..28].fill(0xff);
    let b = record(b"b", &[], 65535);
    let mut both = [a.as_slice(), &b].concat();
    let (status, used, seen) = run(&both, 3, 0);
    assert_eq!((status, used, seen.len()), (PULSE_UNZIP_VISIT_OK, both.len(), 2));
    assert_eq!(seen[0], (unicode.to_vec(), both.as_ptr() as usize + 46 + raw.len() + 9,
        unzip::FLAG_DIR | unzip::FLAG_SUPPORTED | unzip::FLAG_UTF8, 0x1_0000_0042));
    assert_eq!(seen[1].0, b"b");
    for tail in [1, 4, 45, 46, b.len() - 1] {
        let (status, used, seen) = run(&both[..a.len() + tail], 3, 0);
        assert_eq!((status, used, seen.len()), (PULSE_UNZIP_VISIT_MORE, a.len(), 1));
    }
    for (limit, stop, n, bytes) in [(0, 0, 0, 0), (1, 0, 1, a.len()), (3, 1, 1, a.len()), (2, 0, 2, both.len())] {
        let (status, used, seen) = run(&both, limit, stop);
        assert_eq!((status, used, seen.len()), (PULSE_UNZIP_VISIT_STOP, bytes, n));
    }
    both[a.len()] = b'X';
    let (status, used, seen) = run(&both, 3, 0);
    assert_eq!((status, used, seen.len()), (unzip::ERROR_INVALID_DATA, a.len(), 1));
    // Truncated required ZIP64 value in an otherwise complete extra field.
    let mut broken = record(b"x", &[1, 0, 1, 0, 42], 0);
    broken[24..28].fill(0xff);
    assert_eq!(run(&broken, 1, 0), (unzip::ERROR_INVALID_DATA, 0, Vec::new()));
    a[46 + raw.len() + 5] ^= 1; // corrupt Unicode path CRC: fall back to original
    assert_eq!(run(&a, 2, 0).2[0].0, raw);
    assert_eq!(run(&[], 1, 0), (PULSE_UNZIP_VISIT_OK, 0, Vec::new()));
}

#[test]
fn unzip_layout_matches_the_header() {
    assert_eq!(std::mem::size_of::<PulseUnzipEntry>(), 56);
    assert_eq!(std::mem::offset_of!(PulseUnzipEntry, method), 16);
    assert_eq!(std::mem::offset_of!(PulseUnzipEntry, filetime), 32);
    assert_eq!(std::mem::offset_of!(PulseUnzipEntry, compressed), 48);
    assert_eq!(std::mem::size_of::<PulseUnzipJob>(), 24);
    assert_eq!(std::mem::size_of::<PulseUnzipOutcome>(), 32);
}

#[test]
fn unzip_read_member_and_stream_match_full_contents() {
    use std::os::windows::fs::OpenOptionsExt;

    let d = dir("unzip_mem");
    let big = text(180_000);
    let raw = noise(64, 0x1234_5678);
    let p_big = fixture(&d, "big.xml", &big);
    let p_raw = fixture(&d, "raw.bin", &raw);
    let entries_in = vec![
        Src { path: wide(&p_big), name: wide_str("word/document.xml"), size: big.len() as u64, dir: false },
        Src { path: wide(&p_raw), name: wide_str("word/raw.bin"), size: raw.len() as u64, dir: false },
    ];
    let zip = d.join("doc.docx");
    assert_eq!(run(&zip, &entries_in, 4, false, None).status, 0);

    // Hold a concurrent write lock (like Word/WPS keeping the file open) while reading.
    let _writer = std::fs::OpenOptions::new()
        .read(true)
        .write(true)
        .share_mode(0x1 | 0x2 | 0x4)
        .open(&zip)
        .unwrap();

    let h = open_zip(&zip).unwrap();

    unsafe extern "C" fn collect(ctx: *mut c_void, data: *const u8, len: usize) -> u32 {
        let buf = &mut *ctx.cast::<Vec<u8>>();
        buf.extend_from_slice(std::slice::from_raw_parts(data, len));
        1
    }

    for (idx, expected) in [(0usize, &big), (1usize, &raw)] {
        let mut got = Vec::new();
        let mut trunc = 99u32;
        let st = unsafe {
            pulse_unzip_read_member(h.0, idx, 1024 * 1024, 0, Some(collect), (&mut got as *mut Vec<u8>).cast(), &mut trunc)
        };
        assert_eq!((st, trunc), (0, 0));
        assert_eq!(&got, expected);

        // Streamed read in awkward chunk size (777 bytes)
        let mut stream: *mut PulseUnzipStream = std::ptr::null_mut();
        assert_eq!(unsafe { pulse_unzip_stream_open(h.0, idx, &mut stream) }, 0);
        let mut streamed = Vec::new();
        let mut tmp = [0u8; 777];
        loop {
            let mut n = 0usize;
            assert_eq!(unsafe { pulse_unzip_stream_read(stream, tmp.as_mut_ptr(), tmp.len(), &mut n) }, 0);
            if n == 0 {
                break;
            }
            streamed.extend_from_slice(&tmp[..n]);
        }
        unsafe { pulse_unzip_stream_close(stream) };
        assert_eq!(&streamed, expected);
    }

    // Prefix limit vs strict limit
    let mut prefix = Vec::new();
    let mut trunc = 0u32;
    assert_eq!(
        unsafe { pulse_unzip_read_member(h.0, 0, 1024, 1, Some(collect), (&mut prefix as *mut Vec<u8>).cast(), &mut trunc) },
        0
    );
    assert_eq!((trunc, prefix.len()), (1, 1024));
    assert_eq!(prefix, &big[..1024]);

    let mut strict = Vec::new();
    assert_eq!(
        unsafe { pulse_unzip_read_member(h.0, 0, 1024, 0, Some(collect), (&mut strict as *mut Vec<u8>).cast(), &mut trunc) },
        unzip::ERROR_INSUFFICIENT_BUFFER
    );
}
