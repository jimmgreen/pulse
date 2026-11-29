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
            is_dir: s.dir as u32,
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
fn layout_matches_the_header() {
    assert_eq!(std::mem::size_of::<PulseZipEntry>(), 40);
    assert_eq!(std::mem::offset_of!(PulseZipEntry, size), 16);
    assert_eq!(std::mem::offset_of!(PulseZipEntry, unix_mtime), 24);
    assert_eq!(std::mem::offset_of!(PulseZipEntry, dos_datetime), 32);
    assert_eq!(std::mem::size_of::<PulseZipOptions>(), 16);
    assert_eq!(std::mem::size_of::<PulseZipOutcome>(), 32);
    assert_eq!(std::mem::offset_of!(PulseZipOutcome, bytes_in), 8);
}
