//! The ZIP writer: pieces read and deflated by workers, written in order.

use std::collections::BTreeMap;
use std::ffi::OsString;
use std::fs::{File, OpenOptions};
use std::io::{self, BufWriter, ErrorKind, Seek, SeekFrom, Write};
use std::os::windows::ffi::OsStringExt;
use std::os::windows::fs::{FileExt, OpenOptionsExt};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::atomic::{AtomicBool, AtomicU8, Ordering};
use std::sync::{Condvar, Mutex};

use crc32fast::Hasher;
use flate2::{Compress, Compression, FlushCompress, Status};

use crate::{ERROR_CANCELLED, ERROR_INTERNAL_ERROR, NO_ENTRY};

const FILE_SHARE_ALL: u32 = 0x1 | 0x2 | 0x4;
const FILE_SHARE_READ: u32 = 0x1;
const FILE_ATTRIBUTE_HIDDEN: u32 = 0x2;
const ERROR_FILE_TOO_LARGE: u32 = 223;

/// Piece size, and files up to SPLIT_ABOVE go to one worker whole.
const PIECE: u64 = 1 << 20;
const SPLIT_ABOVE: u64 = 2 * PIECE;
/// Deflate's window: each piece is primed with this much of what precedes it.
const PRIME: u64 = 32 * 1024;
/// Entries larger than this reserve the ZIP64 sizes in their local header.
const ZIP64_LOCAL_ABOVE: u64 = 0xF000_0000;
const MAX_THREADS: u32 = 64;
/// Automatic budget for pieces in flight: AUTO_MEMORY_PER_WORKER per worker,
/// within AUTO_MEMORY_MIN..AUTO_MEMORY_MAX. Pieces wait in memory only until
/// the writer reaches them, so a few per worker keep every core busy.
const AUTO_MEMORY_PER_WORKER: u64 = PIECE;
const AUTO_MEMORY_MIN: u64 = 8 * PIECE;
const AUTO_MEMORY_MAX: u64 = 16 * PIECE;

const SIG_LOCAL: u32 = 0x0403_4b50;
const SIG_CENTRAL: u32 = 0x0201_4b50;
const SIG_END: u32 = 0x0605_4b50;
const SIG_END64: u32 = 0x0606_4b50;
const SIG_LOCATOR64: u32 = 0x0706_4b50;
const FLAG_UTF8: u16 = 1 << 11;
const METHOD_STORE: u16 = 0;
const METHOD_DEFLATE: u16 = 8;
/// Made by: Unix, spec 2.0, as libarchive writes it (mode bits in the
/// external attributes; Explorer, 7-Zip and macOS all read that).
const MADE_BY: u16 = (3 << 8) | 20;
/// Made by: MS-DOS, spec 2.0; Windows attributes in the low byte, as 7-Zip
/// writes on Windows, for entries that carry read-only / hidden / system.
const MADE_BY_DOS: u16 = 20;

const MODE_UNKNOWN: u8 = 0;
const MODE_DEFLATE: u8 = 1;
const MODE_STORE: u8 = 2;

pub struct Entry {
    path: Option<OsString>,
    name: Vec<u8>,
    size: u64,
    unix_mtime: i64,
    dos: u32,
    dir: bool,
    /// Windows attributes, written MS-DOS host style (as 7-Zip does).
    dos_attrs: Option<u32>,
}

impl Entry {
    pub fn new(
        path: Option<&[u16]>,
        name: &[u16],
        size: u64,
        unix_mtime: i64,
        dos: u32,
        dir: bool,
        dos_attrs: Option<u32>,
    ) -> Entry {
        let mut text = String::from_utf16_lossy(name).replace('\\', "/");
        while text.starts_with('/') {
            text.remove(0);
        }
        while text.ends_with('/') {
            text.pop();
        }
        if dir {
            text.push('/');
        }
        Entry {
            path: path.map(OsString::from_wide),
            name: text.into_bytes(),
            size: if dir { 0 } else { size },
            unix_mtime,
            dos,
            dir,
            dos_attrs,
        }
    }
}

pub struct Options {
    pub threads: u32,
    pub level: u32,
    pub serial_reads: bool,
    /// Budget for pieces in flight; 0: automatic.
    pub memory_mib: u32,
}

impl Default for Options {
    fn default() -> Options {
        let cores = std::thread::available_parallelism().map(|n| n.get() as u32).unwrap_or(4);
        Options { threads: cores, level: 6, serial_reads: false, memory_mib: 0 }
    }
}

#[derive(Default, Debug)]
pub struct Outcome {
    pub status: u32,
    pub failed_entry: u32,
    pub bytes_in: u64,
    pub bytes_out: u64,
    pub files: u64,
}

/// One piece of one entry.
struct Task {
    entry: u32,
    offset: u64,
    len: u64,
    first: bool,
    last: bool,
}

/// What a worker hands the writer.
struct Piece {
    deflated: Option<Vec<u8>>,
    raw: Option<Vec<u8>>,
    crc: Hasher,
    len: u64,
}

struct Shared {
    next: usize,
    written: usize,
    /// Bytes of the pieces handed out and not yet written.
    inflight: u64,
    abort: bool,
    done: BTreeMap<usize, Result<Piece, u32>>,
}

fn lock(m: &Mutex<Shared>) -> std::sync::MutexGuard<'_, Shared> {
    m.lock().unwrap_or_else(|p| p.into_inner())
}

pub(crate) fn os_error(error: &io::Error) -> u32 {
    error.raw_os_error().map(|code| code as u32).unwrap_or(ERROR_INTERNAL_ERROR)
}

pub(crate) fn read_at(file: &File, buf: &mut [u8], mut offset: u64) -> io::Result<usize> {
    let mut got = 0;
    while got < buf.len() {
        match file.seek_read(&mut buf[got..], offset) {
            Ok(0) => break,
            Ok(n) => {
                got += n;
                offset += n as u64;
            }
            Err(e) if e.kind() == ErrorKind::Interrupted => continue,
            Err(e) => return Err(e),
        }
    }
    Ok(got)
}

pub(crate) fn open_source(path: &OsString) -> io::Result<File> {
    OpenOptions::new().read(true).share_mode(FILE_SHARE_ALL).open(path)
}

/// Reads [offset - prime, offset + len) of the entry; returns the buffer and
/// how much of its front is priming.
fn read_piece(entry: &Entry, task: &Task, serial: Option<&Mutex<()>>) -> Result<(Vec<u8>, usize), u32> {
    let path = entry.path.as_ref().ok_or(ERROR_INTERNAL_ERROR)?;
    let prime = if task.first { 0 } else { PRIME.min(task.offset) };
    let mut buf = vec![0u8; (prime + task.len) as usize];
    let _turn = serial.map(|m| m.lock().unwrap_or_else(|p| p.into_inner()));
    let file = open_source(path).map_err(|e| os_error(&e))?;
    let got = read_at(&file, &mut buf, task.offset - prime).map_err(|e| os_error(&e))?;
    // A file that shrank since it was listed: store what is there.
    let got = got.max(prime as usize);
    buf.truncate(got);
    Ok((buf, prime as usize))
}

/// Raw deflate of `data`; ends on a sync flush unless `last`.
pub(crate) fn deflate(z: &mut Compress, dictionary: &[u8], data: &[u8], last: bool) -> Result<Vec<u8>, u32> {
    z.reset();
    if !dictionary.is_empty() {
        z.set_dictionary(dictionary).map_err(|_| ERROR_INTERNAL_ERROR)?;
    }
    let mut out = Vec::with_capacity(data.len() + data.len() / 16 + 64);
    let flush = if last { FlushCompress::Finish } else { FlushCompress::Sync };
    let start_in = z.total_in();
    loop {
        if out.capacity() - out.len() < 64 {
            out.reserve(out.capacity() / 2 + 1024);
        }
        let consumed = (z.total_in() - start_in) as usize;
        let status = z.compress_vec(&data[consumed..], &mut out, flush).map_err(|_| ERROR_INTERNAL_ERROR)?;
        let consumed = (z.total_in() - start_in) as usize;
        match status {
            Status::StreamEnd => break,
            Status::Ok | Status::BufError => {
                // A sync flush is complete once all input is in and zlib left
                // room in the output.
                if !last && consumed == data.len() && out.len() < out.capacity() {
                    break;
                }
            }
        }
    }
    // The piece waits for the writer at its real size, not at the room it
    // was given (text deflates to a fifth).
    out.shrink_to_fit();
    Ok(out)
}

/// Not worth deflating: saves less than 1/64 (about 1.5%) of the bytes.
fn incompressible(deflated: usize, raw: usize) -> bool {
    deflated + raw / 64 >= raw
}

fn run_task(
    entries: &[Entry],
    modes: &[AtomicU8],
    task: &Task,
    z: &mut Compress,
    serial: Option<&Mutex<()>>,
) -> Result<Piece, u32> {
    let entry = &entries[task.entry as usize];
    if entry.dir {
        return Ok(Piece { deflated: None, raw: Some(Vec::new()), crc: Hasher::new(), len: 0 });
    }
    let (buf, prime) = read_piece(entry, task, serial)?;
    let data = &buf[prime..];
    let mut crc = Hasher::new();
    crc.update(data);
    let len = data.len() as u64;
    let mode = &modes[task.entry as usize];
    let raw_only = |buf: Vec<u8>| {
        let mut buf = buf;
        buf.drain(..prime);
        buf
    };
    if mode.load(Ordering::Acquire) == MODE_STORE {
        return Ok(Piece { deflated: None, raw: Some(raw_only(buf)), crc, len });
    }
    let out = deflate(z, &buf[..prime], data, task.last)?;
    if task.first {
        let store = incompressible(out.len(), data.len());
        if !task.last {
            mode.store(if store { MODE_STORE } else { MODE_DEFLATE }, Ordering::Release);
        }
        return Ok(if store {
            Piece { deflated: None, raw: Some(raw_only(buf)), crc, len }
        } else {
            Piece { deflated: Some(out), raw: None, crc, len }
        });
    }
    Ok(match mode.load(Ordering::Acquire) {
        MODE_STORE => Piece { deflated: None, raw: Some(raw_only(buf)), crc, len },
        MODE_DEFLATE => Piece { deflated: Some(out), raw: None, crc, len },
        // The first piece is still being decided: keep both.
        _ => Piece { deflated: Some(out), raw: Some(raw_only(buf)), crc, len },
    })
}

fn plan(entries: &[Entry]) -> Vec<Task> {
    let mut tasks = Vec::with_capacity(entries.len());
    for (i, e) in entries.iter().enumerate() {
        let entry = i as u32;
        if e.dir || e.size <= SPLIT_ABOVE {
            tasks.push(Task { entry, offset: 0, len: e.size, first: true, last: true });
            continue;
        }
        let pieces = e.size.div_ceil(PIECE);
        for k in 0..pieces {
            let offset = k * PIECE;
            tasks.push(Task {
                entry,
                offset,
                len: PIECE.min(e.size - offset),
                first: k == 0,
                last: k + 1 == pieces,
            });
        }
    }
    tasks
}

/// The archive file, with the offset tracked by hand (BufWriter has none).
struct Sink {
    out: BufWriter<File>,
    pos: u64,
}

impl Sink {
    fn put(&mut self, bytes: &[u8]) -> io::Result<()> {
        self.out.write_all(bytes)?;
        self.pos += bytes.len() as u64;
        Ok(())
    }
}

struct Central {
    entry: u32,
    method: u16,
    crc: u32,
    csize: u64,
    usize: u64,
    offset: u64,
    zip64_local: bool,
}

/// The entry being streamed piece by piece.
struct Open {
    central: Central,
    crc: Hasher,
}

fn le16(v: &mut Vec<u8>, x: u16) {
    v.extend_from_slice(&x.to_le_bytes());
}
fn le32(v: &mut Vec<u8>, x: u32) {
    v.extend_from_slice(&x.to_le_bytes());
}
fn le64(v: &mut Vec<u8>, x: u64) {
    v.extend_from_slice(&x.to_le_bytes());
}

fn external_attrs(e: &Entry) -> u32 {
    match e.dos_attrs {
        Some(a) => (a & 0xFFFF) | if e.dir { 0x10 } else { 0 },
        None => {
            let mode: u32 = if e.dir { 0o040755 } else { 0o100644 };
            (mode << 16) | if e.dir { 0x10 } else { 0x20 }
        }
    }
}

fn has_mtime(e: &Entry) -> bool {
    e.unix_mtime >= 0 && e.unix_mtime <= u32::MAX as i64
}

fn flags(e: &Entry) -> u16 {
    if e.name.is_ascii() {
        0
    } else {
        FLAG_UTF8
    }
}

fn local_header(e: &Entry, c: &Central) -> Vec<u8> {
    let mut h = Vec::with_capacity(30 + e.name.len() + 29);
    le32(&mut h, SIG_LOCAL);
    le16(&mut h, if c.zip64_local { 45 } else { 20 });
    le16(&mut h, flags(e));
    le16(&mut h, c.method);
    le32(&mut h, e.dos);
    le32(&mut h, c.crc);
    if c.zip64_local {
        le32(&mut h, u32::MAX);
        le32(&mut h, u32::MAX);
    } else {
        le32(&mut h, c.csize as u32);
        le32(&mut h, c.usize as u32);
    }
    le16(&mut h, e.name.len() as u16);
    let extra: u16 = (if has_mtime(e) { 9 } else { 0 }) + (if c.zip64_local { 20 } else { 0 });
    le16(&mut h, extra);
    h.extend_from_slice(&e.name);
    if has_mtime(e) {
        le16(&mut h, 0x5455); // extended timestamp: modification time
        le16(&mut h, 5);
        h.push(1);
        le32(&mut h, e.unix_mtime as u32);
    }
    if c.zip64_local {
        le16(&mut h, 0x0001);
        le16(&mut h, 16);
        le64(&mut h, c.usize);
        le64(&mut h, c.csize);
    }
    h
}

fn central_header(e: &Entry, c: &Central) -> Vec<u8> {
    let big_u = c.usize >= u32::MAX as u64;
    let big_c = c.csize >= u32::MAX as u64;
    let big_o = c.offset >= u32::MAX as u64;
    let z64 = (big_u as u16 + big_c as u16 + big_o as u16) * 8;
    let mut h = Vec::with_capacity(46 + e.name.len() + 9 + 28);
    le32(&mut h, SIG_CENTRAL);
    le16(&mut h, if e.dos_attrs.is_some() { MADE_BY_DOS } else { MADE_BY });
    le16(&mut h, if z64 > 0 || c.zip64_local { 45 } else { 20 });
    le16(&mut h, flags(e));
    le16(&mut h, c.method);
    le32(&mut h, e.dos);
    le32(&mut h, c.crc);
    le32(&mut h, if big_c { u32::MAX } else { c.csize as u32 });
    le32(&mut h, if big_u { u32::MAX } else { c.usize as u32 });
    le16(&mut h, e.name.len() as u16);
    let extra: u16 = (if has_mtime(e) { 9 } else { 0 }) + (if z64 > 0 { 4 + z64 } else { 0 });
    le16(&mut h, extra);
    le16(&mut h, 0); // comment
    le16(&mut h, 0); // disk
    le16(&mut h, 0); // internal attributes
    le32(&mut h, external_attrs(e));
    le32(&mut h, if big_o { u32::MAX } else { c.offset as u32 });
    h.extend_from_slice(&e.name);
    if has_mtime(e) {
        le16(&mut h, 0x5455);
        le16(&mut h, 5);
        h.push(1);
        le32(&mut h, e.unix_mtime as u32);
    }
    if z64 > 0 {
        le16(&mut h, 0x0001);
        le16(&mut h, z64);
        if big_u {
            le64(&mut h, c.usize);
        }
        if big_c {
            le64(&mut h, c.csize);
        }
        if big_o {
            le64(&mut h, c.offset);
        }
    }
    h
}

fn end_records(count: u64, cd_offset: u64, cd_size: u64, at: u64) -> Vec<u8> {
    let mut h = Vec::with_capacity(98);
    let need64 = count >= 0xFFFF || cd_offset >= u32::MAX as u64 || cd_size >= u32::MAX as u64;
    if need64 {
        le32(&mut h, SIG_END64);
        le64(&mut h, 44);
        le16(&mut h, MADE_BY);
        le16(&mut h, 45);
        le32(&mut h, 0);
        le32(&mut h, 0);
        le64(&mut h, count);
        le64(&mut h, count);
        le64(&mut h, cd_size);
        le64(&mut h, cd_offset);
        le32(&mut h, SIG_LOCATOR64);
        le32(&mut h, 0);
        le64(&mut h, at);
        le32(&mut h, 1);
    }
    le32(&mut h, SIG_END);
    le16(&mut h, 0);
    le16(&mut h, 0);
    let n16 = if need64 { 0xFFFF } else { count as u16 };
    le16(&mut h, n16);
    le16(&mut h, n16);
    le32(&mut h, if need64 { u32::MAX } else { cd_size as u32 });
    le32(&mut h, if need64 { u32::MAX } else { cd_offset as u32 });
    le16(&mut h, 0);
    h
}

/// Writes the pieces in order; the state machine of the writer thread.
struct Writer<'a> {
    entries: &'a [Entry],
    sink: Sink,
    central: Vec<Central>,
    open: Option<Open>,
    bytes_in: u64,
    files: u64,
}

impl<'a> Writer<'a> {
    fn take(&mut self, task: &Task, piece: Piece) -> Result<(), (u32, u32)> {
        let e = &self.entries[task.entry as usize];
        let io = |err: io::Error| (os_error(&err), NO_ENTRY);
        if task.first {
            let method = if e.dir || piece.deflated.is_none() { METHOD_STORE } else { METHOD_DEFLATE };
            let c = Central {
                entry: task.entry,
                method,
                crc: 0,
                csize: 0,
                usize: 0,
                offset: self.sink.pos,
                zip64_local: !task.last && e.size > ZIP64_LOCAL_ABOVE,
            };
            self.open = Some(Open { central: c, crc: Hasher::new() });
            if !task.last {
                // Placeholder; the sizes and the CRC go in at the last piece.
                let o = self.open.as_ref().unwrap();
                let header = local_header(e, &o.central);
                self.sink.put(&header).map_err(io)?;
            }
        }
        let mut open = self.open.take().ok_or((ERROR_INTERNAL_ERROR, task.entry))?;
        let data: Vec<u8> = if open.central.method == METHOD_DEFLATE {
            piece.deflated.ok_or((ERROR_INTERNAL_ERROR, task.entry))?
        } else if let Some(raw) = piece.raw {
            raw
        } else {
            // Deflated before the first piece chose to store: read it again.
            let path = e.path.as_ref().ok_or((ERROR_INTERNAL_ERROR, task.entry))?;
            let file = open_source(path).map_err(|err| (os_error(&err), task.entry))?;
            let mut buf = vec![0u8; piece.len as usize];
            let got = read_at(&file, &mut buf, task.offset).map_err(|err| (os_error(&err), task.entry))?;
            if got as u64 != piece.len {
                return Err((38, task.entry)); // ERROR_HANDLE_EOF: changed under us
            }
            buf
        };
        open.crc.combine(&piece.crc);
        open.central.usize += piece.len;
        open.central.csize += data.len() as u64;
        self.bytes_in += piece.len;
        if task.first && task.last {
            open.central.crc = open.crc.clone().finalize();
            let header = local_header(e, &open.central);
            self.sink.put(&header).map_err(io)?;
        }
        self.sink.put(&data).map_err(io)?;
        if !task.last {
            self.open = Some(open);
            return Ok(());
        }
        let mut c = open.central;
        c.crc = open.crc.finalize();
        if !task.first {
            if !c.zip64_local && (c.csize >= u32::MAX as u64 || c.usize >= u32::MAX as u64) {
                return Err((ERROR_FILE_TOO_LARGE, task.entry));
            }
            let header = local_header(e, &c);
            let end = self.sink.pos;
            self.sink.out.seek(SeekFrom::Start(c.offset)).map_err(io)?;
            self.sink.out.write_all(&header).map_err(io)?;
            self.sink.out.seek(SeekFrom::Start(end)).map_err(io)?;
        }
        if !e.dir {
            self.files += 1;
        }
        self.central.push(c);
        Ok(())
    }

    fn finish(&mut self) -> io::Result<()> {
        let cd_offset = self.sink.pos;
        for c in std::mem::take(&mut self.central).iter() {
            let h = central_header(&self.entries[c.entry as usize], c);
            self.sink.put(&h)?;
        }
        let cd_size = self.sink.pos - cd_offset;
        let count = self.entries.len() as u64;
        let end = end_records(count, cd_offset, cd_size, self.sink.pos);
        self.sink.put(&end)?;
        self.sink.out.flush()
    }
}

pub fn create(
    out_path: &[u16],
    entries: &[Entry],
    opts: &Options,
    cancel: Option<&AtomicBool>,
    progress: &mut dyn FnMut(u64, u64),
) -> Outcome {
    let fail = |status, entry| Outcome { status, failed_entry: entry, ..Default::default() };
    let cancelled = || cancel.is_some_and(|c| c.load(Ordering::Relaxed));
    let file = match OpenOptions::new()
        .write(true)
        .create(true)
        .truncate(true)
        .share_mode(FILE_SHARE_READ)
        .attributes(FILE_ATTRIBUTE_HIDDEN)
        .open(OsString::from_wide(out_path))
    {
        Ok(f) => f,
        Err(e) => return fail(os_error(&e), NO_ENTRY),
    };
    let tasks = plan(entries);
    let total: u64 = entries.iter().map(|e| e.size).sum();
    let modes: Vec<AtomicU8> = entries.iter().map(|_| AtomicU8::new(MODE_UNKNOWN)).collect();
    let threads = opts.threads.clamp(1, MAX_THREADS) as usize;
    let workers = threads.min(tasks.len().max(1));
    let budget = if opts.memory_mib > 0 {
        opts.memory_mib as u64 * PIECE
    } else {
        (workers as u64 * AUTO_MEMORY_PER_WORKER).clamp(AUTO_MEMORY_MIN, AUTO_MEMORY_MAX)
    };
    let level = Compression::new(opts.level.clamp(1, 9));
    let serial_lock = Mutex::new(());
    let serial = if opts.serial_reads { Some(&serial_lock) } else { None };
    let shared = Mutex::new(Shared { next: 0, written: 0, inflight: 0, abort: false, done: BTreeMap::new() });
    let space = Condvar::new();
    let ready = Condvar::new();

    let mut writer = Writer {
        entries,
        sink: Sink { out: BufWriter::with_capacity(1 << 20, file), pos: 0 },
        central: Vec::with_capacity(entries.len()),
        open: None,
        bytes_in: 0,
        files: 0,
    };

    let work = || {
        let mut z = Compress::new(level, false);
        loop {
            let t = {
                let mut s = lock(&shared);
                loop {
                    if s.abort || s.next >= tasks.len() {
                        return;
                    }
                    // Always the writer's next piece, else what fits the budget.
                    let len = tasks[s.next].len.max(1);
                    if s.next == s.written || s.inflight + len <= budget {
                        s.inflight += len;
                        break;
                    }
                    s = space.wait(s).unwrap_or_else(|p| p.into_inner());
                }
                s.next += 1;
                s.next - 1
            };
            let result = if cancelled() {
                Err(ERROR_CANCELLED)
            } else {
                // A panic here must still hand the writer a result, or it
                // would wait for this piece forever.
                catch_unwind(AssertUnwindSafe(|| run_task(entries, &modes, &tasks[t], &mut z, serial)))
                    .unwrap_or(Err(ERROR_INTERNAL_ERROR))
            };
            let mut s = lock(&shared);
            s.done.insert(t, result);
            ready.notify_one();
        }
    };

    let mut failure: Option<(u32, u32)> = None;
    std::thread::scope(|scope| {
        for _ in 0..workers {
            scope.spawn(&work);
        }
        progress(0, total);
        for (t, task) in tasks.iter().enumerate() {
            let result = {
                let mut s = lock(&shared);
                loop {
                    if let Some(r) = s.done.remove(&t) {
                        break r;
                    }
                    s = ready.wait(s).unwrap_or_else(|p| p.into_inner());
                }
            };
            let step = match result {
                Ok(piece) if !cancelled() => writer.take(task, piece),
                Ok(_) => Err((ERROR_CANCELLED, NO_ENTRY)),
                Err(ERROR_CANCELLED) => Err((ERROR_CANCELLED, NO_ENTRY)),
                Err(code) => Err((code, task.entry)),
            };
            {
                let mut s = lock(&shared);
                s.written = t + 1;
                s.inflight -= task.len.max(1);
                if step.is_err() {
                    s.abort = true;
                }
                space.notify_all();
            }
            if let Err(f) = step {
                failure = Some(f);
                break;
            }
            progress(writer.bytes_in, total);
        }
        let mut s = lock(&shared);
        s.abort = true;
        space.notify_all();
    });
    if let Some((status, entry)) = failure {
        return Outcome { status, failed_entry: entry, bytes_in: writer.bytes_in, files: writer.files, bytes_out: 0 };
    }
    if cancelled() {
        return fail(ERROR_CANCELLED, NO_ENTRY);
    }
    if let Err(e) = writer.finish() {
        return fail(os_error(&e), NO_ENTRY);
    }
    Outcome {
        status: 0,
        failed_entry: NO_ENTRY,
        bytes_in: writer.bytes_in,
        bytes_out: writer.sink.pos,
        files: writer.files,
    }
}
