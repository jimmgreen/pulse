//! The tar reader, plain or gzip-compressed (.tar, .tar.gz, .tgz): one pass
//! over the stream. Each entry is shown to the caller, who sanitizes its name
//! and picks the target (nothing in an archive name reaches the file system
//! here); the files' bytes go to the sink, whose workers create and close
//! them in parallel while this thread reads and inflates on.
//!
//! Everything read is untrusted. Only what 7-Zip reads the same way is taken:
//! POSIX ustar and GNU headers with checksums that match, pax path / linkpath
//! / size / mtime, GNU long names; files, folders, hard and symbolic links.
//! Anything else (old v7 headers, sparse or multi-volume members, devices,
//! pax global headers, binary pax names) stops with KIND_UNSUPPORTED, damage
//! with KIND_DATA: the caller then leaves the archive to 7-Zip.

use std::fs::{File, OpenOptions};
use std::io::{self, BufReader, ErrorKind, Read, Seek, SeekFrom};
use std::os::windows::ffi::OsStringExt;
use std::os::windows::fs::OpenOptionsExt;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::mpsc::sync_channel;

use flate2::bufread::MultiGzDecoder;

use crate::sink::{Data, Job, Sink};
use crate::{ERROR_CANCELLED, ERROR_INTERNAL_ERROR};

const FILE_SHARE_READ: u32 = 0x1;
/// ERROR_INVALID_DATA: damaged.
pub const ERROR_INVALID_DATA: u32 = 13;
/// ERROR_NOT_SUPPORTED: a kind of tar left to 7-Zip.
pub const ERROR_NOT_SUPPORTED: u32 = 50;
const BLOCK: usize = 512;
const IO_CHUNK: usize = 1 << 20;
/// Files up to this size are read whole and handed to the sink; larger ones
/// are streamed to it in IO_CHUNK pieces.
const WHOLE_MAX: u64 = 512 * 1024;
/// Files waiting for a sink worker (at most WHOLE_MAX each).
const QUEUE: usize = 64;
const MAX_PAX: u64 = 1 << 20;
const MAX_LONG_NAME: u64 = 1 << 16;

pub const KIND_NONE: u32 = 0;
pub const KIND_READ: u32 = 1;
pub const KIND_WRITE: u32 = 2;
pub const KIND_DATA: u32 = 3;
pub const KIND_CANCELLED: u32 = 4;
pub const KIND_UNSUPPORTED: u32 = 5;
/// The caller's visit asked to stop (status: its code).
pub const KIND_STOPPED: u32 = 6;
/// Internal: the sink stopped; its own failure is the one to report.
const KIND_SINK: u32 = 100;
pub const NO_ENTRY: u64 = u64::MAX;

/// Live counters a caller may poll (C: three std::atomic<uint64_t>).
#[repr(C)]
#[derive(Default)]
pub struct Progress {
    /// Bytes of the archive file read so far.
    pub input: AtomicU64,
    /// Bytes written to targets.
    pub bytes: AtomicU64,
    /// Files finished.
    pub files: AtomicU64,
}

pub struct Entry<'a> {
    /// As stored: pax path, GNU long name, or ustar prefix "/" name.
    pub name: &'a [u8],
    pub link: &'a [u8],
    /// The header's type flag ('0', '5', '1', '2' ...; NUL for old files).
    pub typeflag: u8,
    pub dir: bool,
    pub size: u64,
    pub mtime: i64,
    pub mtime_ns: u32,
    /// false: the header carries no time (0) and no pax mtime.
    pub has_mtime: bool,
    pub mode: u32,
    pub index: u64,
}

pub enum Verdict {
    Skip,
    Write { target: Vec<u16>, filetime: u64, attributes: u32 },
    Stop(u32),
}

#[derive(Default, Debug, PartialEq, Eq)]
pub struct Outcome {
    pub status: u32,
    pub kind: u32,
    pub failed_entry: u64,
    pub bytes: u64,
    pub files: u64,
    pub entries: u64,
}

#[derive(Clone, Copy, Debug)]
struct Fail {
    status: u32,
    kind: u32,
    entry: u64,
}

fn fail(status: u32, kind: u32) -> Fail {
    Fail { status, kind, entry: NO_ENTRY }
}

fn data_error() -> Fail {
    fail(ERROR_INVALID_DATA, KIND_DATA)
}

fn unsupported() -> Fail {
    fail(ERROR_NOT_SUPPORTED, KIND_UNSUPPORTED)
}

/// An OS error reading the file, or (no OS code) damaged gzip data.
fn read_error(e: &io::Error) -> Fail {
    match e.raw_os_error() {
        Some(code) => fail(code as u32, KIND_READ),
        None => data_error(),
    }
}

struct Counting<'a> {
    file: File,
    progress: Option<&'a Progress>,
}

impl Read for Counting<'_> {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        let n = self.file.read(buf)?;
        if let Some(p) = self.progress {
            p.input.fetch_add(n as u64, Ordering::Relaxed);
        }
        Ok(n)
    }
}

/// Fills `buf`. Ok(false): the stream ended before its first byte; ending
/// inside it is damage.
fn fill(r: &mut dyn Read, buf: &mut [u8]) -> Result<bool, Fail> {
    let mut got = 0;
    while got < buf.len() {
        match r.read(&mut buf[got..]) {
            Ok(0) => break,
            Ok(n) => got += n,
            Err(e) if e.kind() == ErrorKind::Interrupted => continue,
            Err(e) => return Err(read_error(&e)),
        }
    }
    if got == 0 && !buf.is_empty() {
        return Ok(false);
    }
    if got < buf.len() {
        return Err(data_error());
    }
    Ok(true)
}

fn fill_exact(r: &mut dyn Read, buf: &mut [u8]) -> Result<(), Fail> {
    if buf.is_empty() || fill(r, buf)? {
        Ok(())
    } else {
        Err(data_error())
    }
}

fn padding(size: u64) -> u64 {
    (BLOCK as u64 - size % BLOCK as u64) % BLOCK as u64
}

fn skip(r: &mut dyn Read, mut n: u64, scratch: &mut [u8]) -> Result<(), Fail> {
    while n > 0 {
        let k = n.min(scratch.len() as u64) as usize;
        fill_exact(r, &mut scratch[..k])?;
        n -= k as u64;
    }
    Ok(())
}

fn read_padded(r: &mut dyn Read, size: u64) -> Result<Vec<u8>, Fail> {
    let mut data = vec![0u8; (size + padding(size)) as usize];
    fill_exact(r, &mut data)?;
    data.truncate(size as usize);
    Ok(data)
}

fn cstr(field: &[u8]) -> &[u8] {
    match field.iter().position(|&b| b == 0) {
        Some(end) => &field[..end],
        None => field,
    }
}

/// A numeric header field: octal digits (leading spaces allowed, ended by a
/// space or NUL), or GNU base-256 (high bit of the first byte set).
pub(crate) fn numeric(field: &[u8]) -> Option<i64> {
    if field.is_empty() {
        return Some(0);
    }
    if field[0] & 0x80 != 0 {
        let mut v: i128 = if field[0] & 0x40 != 0 { -1 } else { 0 };
        v = (v << 7) | (field[0] & 0x7F) as i128;
        // At most 12 bytes (95 bits): no overflow in i128.
        for &b in field[1..].iter().take(15) {
            v = (v << 8) | b as i128;
        }
        return i64::try_from(v).ok();
    }
    let mut i = 0;
    while i < field.len() && field[i] == b' ' {
        i += 1;
    }
    let mut v: i64 = 0;
    while i < field.len() {
        match field[i] {
            d @ b'0'..=b'7' => v = v.checked_mul(8)?.checked_add((d - b'0') as i64)?,
            b' ' | 0 => break,
            _ => return None,
        }
        i += 1;
    }
    Some(v)
}

pub(crate) fn checksum_ok(block: &[u8]) -> bool {
    let Some(stored) = numeric(&block[148..156]) else { return false };
    let (mut unsigned, mut signed) = (0i64, 0i64);
    for (i, &b) in block.iter().enumerate() {
        let b = if (148..156).contains(&i) { b' ' } else { b };
        unsigned += b as i64;
        signed += b as i8 as i64;
    }
    stored == unsigned || stored == signed
}

#[derive(Default)]
struct Pax {
    path: Option<Vec<u8>>,
    linkpath: Option<Vec<u8>>,
    size: Option<u64>,
    mtime: Option<(i64, u32)>,
}

fn decimal(text: &[u8]) -> Option<u64> {
    if text.is_empty() || text.len() > 19 || !text.iter().all(u8::is_ascii_digit) {
        return None;
    }
    std::str::from_utf8(text).ok()?.parse().ok()
}

/// "[-]seconds[.fraction]" -> (seconds, nanoseconds), floor-based.
fn pax_time(text: &[u8]) -> Option<(i64, u32)> {
    let (negative, text) = match text.first() {
        Some(b'-') => (true, &text[1..]),
        _ => (false, text),
    };
    let (whole, fraction) = match text.iter().position(|&b| b == b'.') {
        Some(dot) => (&text[..dot], &text[dot + 1..]),
        None => (text, &[][..]),
    };
    let seconds = decimal(whole)? as i64;
    if !fraction.iter().all(u8::is_ascii_digit) {
        return None;
    }
    let mut ns: u32 = 0;
    for k in 0..9 {
        ns = ns * 10 + fraction.get(k).map_or(0, |d| (d - b'0') as u32);
    }
    if !negative {
        return Some((seconds, ns));
    }
    if ns == 0 {
        Some((-seconds, 0))
    } else {
        Some((-seconds - 1, 1_000_000_000 - ns))
    }
}

fn parse_pax(data: &[u8]) -> Result<Pax, Fail> {
    let mut pax = Pax::default();
    let mut at = 0;
    while at < data.len() {
        if data[at] == 0 {
            break; // NUL padding after the records
        }
        let rest = &data[at..];
        let space = rest.iter().position(|&b| b == b' ').ok_or_else(data_error)?;
        let len = decimal(&rest[..space]).ok_or_else(data_error)? as usize;
        if len < space + 3 || len > rest.len() || rest[len - 1] != b'\n' {
            return Err(data_error());
        }
        let record = &rest[space + 1..len - 1];
        let eq = record.iter().position(|&b| b == b'=').ok_or_else(data_error)?;
        let (key, value) = (&record[..eq], &record[eq + 1..]);
        match key {
            b"path" => pax.path = Some(value.to_vec()),
            b"linkpath" => pax.linkpath = Some(value.to_vec()),
            b"size" => pax.size = Some(decimal(value).ok_or_else(data_error)?),
            b"mtime" => pax.mtime = Some(pax_time(value).ok_or_else(data_error)?),
            b"hdrcharset" if value != b"ISO-IR 10646 2000 UTF-8" => return Err(unsupported()),
            k if k.starts_with(b"GNU.sparse") => return Err(unsupported()),
            _ => {}
        }
        at += len;
    }
    Ok(pax)
}

struct Run<'a, 'v> {
    sink: &'a Sink,
    cancel: Option<&'a AtomicBool>,
    progress: Option<&'a Progress>,
    visit: &'a mut (dyn FnMut(&Entry) -> Verdict + 'v),
    entries: u64,
}

impl Run<'_, '_> {
    fn cancelled(&self) -> bool {
        self.cancel.is_some_and(|c| c.load(Ordering::Relaxed))
    }

    fn report(&self) {
        if let Some(p) = self.progress {
            p.bytes.store(self.sink.bytes(), Ordering::Relaxed);
            p.files.store(self.sink.files(), Ordering::Relaxed);
        }
    }

    fn entries(&mut self, src: &mut dyn Read) -> Result<(), Fail> {
        let mut block = [0u8; BLOCK];
        let mut scratch = vec![0u8; IO_CHUNK];
        let mut pax: Option<Pax> = None;
        let mut long_name: Option<Vec<u8>> = None;
        let mut long_link: Option<Vec<u8>> = None;
        let mut first = true;
        loop {
            if self.cancelled() {
                return Err(fail(ERROR_CANCELLED, KIND_CANCELLED));
            }
            if self.sink.stopped() {
                return Err(fail(0, KIND_SINK));
            }
            self.report();
            if !fill(src, &mut block)? {
                // The end without the zero blocks: what came before stands.
                return if first { Err(unsupported()) } else { Ok(()) };
            }
            if block.iter().all(|&b| b == 0) {
                return if first { Err(unsupported()) } else { Ok(()) };
            }
            if !checksum_ok(&block) {
                return Err(if first { unsupported() } else { data_error() });
            }
            let ustar = &block[257..263] == b"ustar\0";
            let gnu = &block[257..265] == b"ustar  \0";
            if !ustar && !gnu {
                return Err(unsupported()); // pre-POSIX tar
            }
            first = false;
            let flag = block[156];
            let header_size = numeric(&block[124..136]).filter(|&v| v >= 0).ok_or_else(data_error)? as u64;
            match flag {
                b'x' => {
                    if header_size > MAX_PAX {
                        return Err(unsupported());
                    }
                    let data = read_padded(src, header_size)?;
                    pax = Some(parse_pax(&data)?);
                    continue;
                }
                b'L' | b'K' => {
                    if header_size > MAX_LONG_NAME {
                        return Err(unsupported());
                    }
                    let data = read_padded(src, header_size)?;
                    let text = cstr(&data).to_vec();
                    if flag == b'L' {
                        long_name = Some(text);
                    } else {
                        long_link = Some(text);
                    }
                    continue;
                }
                b'0' | 0 | b'7' | b'5' | b'1' | b'2' => {}
                _ => return Err(unsupported()),
            }
            let p = pax.take().unwrap_or_default();
            let gnu_name = long_name.take();
            let gnu_link = long_link.take();
            let name: Vec<u8> = match (p.path, gnu_name) {
                (Some(n), _) | (None, Some(n)) => n,
                (None, None) => {
                    let base = cstr(&block[0..100]);
                    let prefix = if ustar { cstr(&block[345..500]) } else { &[][..] };
                    if prefix.is_empty() {
                        base.to_vec()
                    } else {
                        [prefix, b"/", base].concat()
                    }
                }
            };
            let link: Vec<u8> = match (p.linkpath, gnu_link) {
                (Some(l), _) | (None, Some(l)) => l,
                (None, None) => cstr(&block[157..257]).to_vec(),
            };
            let size = p.size.unwrap_or(header_size);
            let (mtime, mtime_ns, has_mtime) = match p.mtime {
                Some((s, ns)) => (s, ns, true),
                None => {
                    let m = numeric(&block[136..148]).ok_or_else(data_error)?;
                    (m, 0, m != 0)
                }
            };
            let mode = numeric(&block[100..108]).unwrap_or(0) as u32 & 0o7777;
            let dir = flag == b'5' || (matches!(flag, b'0' | 0 | b'7') && name.last() == Some(&b'/'));
            let link_kind = flag == b'1' || flag == b'2';
            if (dir || link_kind) && size != 0 {
                return Err(unsupported());
            }
            if name.is_empty() {
                return Err(unsupported());
            }
            let index = self.entries;
            self.entries += 1;
            let entry = Entry { name: &name, link: &link, typeflag: flag, dir, size, mtime, mtime_ns, has_mtime, mode, index };
            let verdict = (self.visit)(&entry);
            let at = |mut f: Fail| {
                f.entry = index;
                f
            };
            match verdict {
                Verdict::Stop(code) => return Err(at(fail(code, KIND_STOPPED))),
                Verdict::Skip => skip(src, size + padding(size), &mut scratch).map_err(at)?,
                Verdict::Write { target, filetime, attributes } => {
                    if dir || link_kind {
                        return Err(at(fail(ERROR_INTERNAL_ERROR, KIND_UNSUPPORTED)));
                    }
                    if size <= WHOLE_MAX {
                        let mut data = vec![0u8; size as usize];
                        fill_exact(src, &mut data).map_err(at)?;
                        skip(src, padding(size), &mut scratch).map_err(at)?;
                        let job = Job { tag: index, target, data: Data::Whole(data), size, filetime, attributes };
                        self.sink.submit(job).map_err(|_| at(fail(0, KIND_SINK)))?;
                    } else {
                        let (tx, rx) = sync_channel::<Vec<u8>>(4);
                        let job = Job { tag: index, target, data: Data::Stream(rx), size, filetime, attributes };
                        self.sink.submit(job).map_err(|_| at(fail(0, KIND_SINK)))?;
                        let mut left = size;
                        while left > 0 {
                            if self.cancelled() {
                                return Err(at(fail(ERROR_CANCELLED, KIND_CANCELLED)));
                            }
                            let n = left.min(IO_CHUNK as u64) as usize;
                            let mut piece = vec![0u8; n];
                            fill_exact(src, &mut piece).map_err(at)?;
                            if tx.send(piece).is_err() {
                                return Err(at(fail(0, KIND_SINK)));
                            }
                            left -= n as u64;
                            self.report();
                        }
                        drop(tx);
                        skip(src, padding(size), &mut scratch).map_err(at)?;
                    }
                }
            }
        }
    }
}

/// Extracts the tar at `path` (gzip-compressed when it starts with the gzip
/// magic). `visit` runs on this thread for every entry, in archive order;
/// for a file it may answer Write with a target the sink creates new.
pub fn extract(
    path: &[u16],
    threads: u32,
    cancel: Option<&AtomicBool>,
    progress: Option<&Progress>,
    visit: &mut dyn FnMut(&Entry) -> Verdict,
) -> Outcome {
    let failed = |f: Fail| Outcome { status: f.status, kind: f.kind, failed_entry: f.entry, ..Default::default() };
    let mut file = match OpenOptions::new()
        .read(true)
        .share_mode(FILE_SHARE_READ)
        .open(std::ffi::OsString::from_wide(path))
    {
        Ok(f) => f,
        Err(e) => return failed(read_error(&e)),
    };
    let mut magic = [0u8; 2];
    let peeked = file.read(&mut magic).unwrap_or(0);
    if file.seek(SeekFrom::Start(0)).is_err() {
        return failed(fail(ERROR_INTERNAL_ERROR, KIND_READ));
    }
    let gzip = peeked == 2 && magic == [0x1f, 0x8b];
    let buffered = BufReader::with_capacity(IO_CHUNK, Counting { file, progress });
    let mut source: Box<dyn Read> = if gzip { Box::new(MultiGzDecoder::new(buffered)) } else { Box::new(buffered) };

    let sink = Sink::new(threads, QUEUE);
    let mut run = Run { sink: &sink, cancel, progress, visit, entries: 0 };
    let mut result = run.entries(&mut *source);
    let entries = run.entries;
    if result.is_ok() && gzip {
        // The rest of the stream (the record padding) still has to inflate
        // and match the gzip CRC: a damaged archive is not taken as whole.
        let mut scratch = vec![0u8; IO_CHUNK];
        loop {
            match source.read(&mut scratch) {
                Ok(0) => break,
                Ok(_) => {
                    if cancel.is_some_and(|c| c.load(Ordering::Relaxed)) {
                        result = Err(fail(ERROR_CANCELLED, KIND_CANCELLED));
                        break;
                    }
                }
                Err(e) if e.kind() == ErrorKind::Interrupted => continue,
                Err(e) => {
                    result = Err(read_error(&e));
                    break;
                }
            }
        }
    }
    if result.is_err() {
        sink.stop();
    }
    let (sink_failure, bytes, files) = sink.finish();
    if let Some(p) = progress {
        p.bytes.store(bytes, Ordering::Relaxed);
        p.files.store(files, Ordering::Relaxed);
    }
    let cancelled = cancel.is_some_and(|c| c.load(Ordering::Relaxed));
    let (status, kind, failed_entry) = match (result, sink_failure) {
        (Err(f), _) if f.kind != KIND_SINK => (f.status, f.kind, f.entry),
        (_, Some(s)) if s.status == ERROR_CANCELLED => (ERROR_CANCELLED, KIND_CANCELLED, s.tag),
        (_, Some(s)) => (s.status, KIND_WRITE, s.tag),
        (Err(f), None) => (ERROR_INTERNAL_ERROR, KIND_WRITE, f.entry),
        (Ok(()), None) if cancelled => (ERROR_CANCELLED, KIND_CANCELLED, NO_ENTRY),
        (Ok(()), None) => (0, KIND_NONE, NO_ENTRY),
    };
    Outcome { status, kind, failed_entry, bytes, files, entries }
}
