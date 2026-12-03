//! The tar writer, plain or gzip-compressed (.tar, .tar.gz): the tar stream
//! is cut into tasks that workers read (and deflate) in parallel; the calling
//! thread writes them in order.
//!
//! Small files go in batches (up to BATCH bytes), each batch one deflate
//! segment; big files in 1 MiB pieces primed with the 32 KiB before them, as
//! the ZIP writer does. Every segment but the last ends on a sync flush, so
//! they join into one deflate stream inside one gzip member (pigz's scheme).
//! A batch starts without a dictionary: a few percent of size for every core.
//!
//! Headers are GNU tar as 7-Zip writes them: UTF-8 names, '././@LongLink'
//! records for names over 100 bytes, base-256 for sizes and times that octal
//! cannot hold.

use std::collections::BTreeMap;
use std::ffi::OsString;
use std::fs::OpenOptions;
use std::io::{BufWriter, Write};
use std::os::windows::ffi::OsStringExt;
use std::os::windows::fs::OpenOptionsExt;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Condvar, Mutex};

use crc32fast::Hasher;
use flate2::{Compress, Compression};

use crate::zip::{deflate, open_source, os_error, read_at, Outcome};
use crate::{ERROR_CANCELLED, ERROR_INTERNAL_ERROR, NO_ENTRY};

const FILE_SHARE_READ: u32 = 0x1;
const FILE_ATTRIBUTE_HIDDEN: u32 = 0x2;
/// ERROR_HANDLE_EOF: a file shrank since it was listed.
const ERROR_HANDLE_EOF: u32 = 38;
const BLOCK: u64 = 512;
const PIECE: u64 = 1 << 20;
const SPLIT_ABOVE: u64 = 2 * PIECE;
const BATCH: u64 = PIECE;
const BATCH_COUNT: usize = 256;
const PRIME: u64 = 32 * 1024;
const MAX_THREADS: u32 = 64;
const AUTO_MEMORY_MIN: u64 = 8 * PIECE;
const AUTO_MEMORY_MAX: u64 = 32 * PIECE;

pub struct Entry {
    path: Option<OsString>,
    name: Vec<u8>,
    size: u64,
    mtime: i64,
    dir: bool,
    mode: u32,
}

impl Entry {
    pub fn new(path: Option<&[u16]>, name: &[u16], size: u64, mtime: i64, dir: bool, read_only: bool) -> Entry {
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
        let mode = match (dir, read_only) {
            (true, false) => 0o755,
            (true, true) => 0o555,
            (false, false) => 0o644,
            (false, true) => 0o444,
        };
        Entry { path: path.map(OsString::from_wide), name: text.into_bytes(), size: if dir { 0 } else { size }, mtime, dir, mode }
    }
}

pub struct Options {
    pub threads: u32,
    /// 0: plain tar; 1..9: gzip at that deflate level.
    pub level: u32,
    pub serial_reads: bool,
    pub memory_mib: u32,
}

/// [first, end) entries whole (a batch), or one piece of entry `first`.
struct Task {
    first: usize,
    end: usize,
    offset: u64,
    len: u64,
    piece: bool,
    head: bool,
    tail: bool,
    trailer: bool,
}

struct Piece {
    bytes: Vec<u8>,
    crc: Hasher,
    /// Bytes of the tar stream (headers, data, padding).
    stream: u64,
    /// Bytes read from files.
    data: u64,
}

struct Shared {
    next: usize,
    written: usize,
    inflight: u64,
    abort: bool,
    done: BTreeMap<usize, Result<Piece, (u32, u32)>>,
}

fn lock(m: &Mutex<Shared>) -> std::sync::MutexGuard<'_, Shared> {
    m.lock().unwrap_or_else(|p| p.into_inner())
}

/// A numeric field: octal with a NUL when it fits, else GNU base-256.
fn number(field: &mut [u8], v: i64) {
    let w = field.len();
    let digits = w - 1;
    if v >= 0 && (v as u128) < 1u128 << (3 * digits) {
        let text = format!("{:0width$o}", v, width = digits);
        field[..digits].copy_from_slice(text.as_bytes());
        field[digits] = 0;
        return;
    }
    let bytes = (v as i128).to_be_bytes();
    field.copy_from_slice(&bytes[16 - w..]);
    field[0] = if v < 0 { 0xFF } else { 0x80 };
}

fn header_block(name: &[u8], mode: u32, size: u64, mtime: i64, typeflag: u8) -> [u8; 512] {
    let mut h = [0u8; 512];
    let n = name.len().min(100);
    h[..n].copy_from_slice(&name[..n]);
    number(&mut h[100..108], mode as i64);
    number(&mut h[108..116], 0); // uid
    number(&mut h[116..124], 0); // gid
    number(&mut h[124..136], size as i64);
    number(&mut h[136..148], mtime);
    h[156] = typeflag;
    h[257..265].copy_from_slice(b"ustar  \0");
    h[148..156].fill(b' ');
    let sum: u32 = h.iter().map(|&b| b as u32).sum();
    let text = format!("{:06o}", sum);
    h[148..154].copy_from_slice(text.as_bytes());
    h[154] = 0;
    h[155] = b' ';
    h
}

fn pad(out: &mut Vec<u8>, size: u64) {
    let p = (BLOCK - size % BLOCK) % BLOCK;
    out.resize(out.len() + p as usize, 0);
}

/// The entry's header blocks: a GNU long-name record first when needed.
pub(crate) fn header(e: &Entry, out: &mut Vec<u8>) {
    if e.name.len() > 100 {
        let len = e.name.len() as u64 + 1;
        out.extend_from_slice(&header_block(b"././@LongLink", 0o644, len, 0, b'L'));
        out.extend_from_slice(&e.name);
        out.push(0);
        pad(out, len);
    }
    let typeflag = if e.dir { b'5' } else { b'0' };
    out.extend_from_slice(&header_block(&e.name, e.mode, e.size, e.mtime, typeflag));
}

fn read_exact_file(e: &Entry, offset: u64, buf: &mut [u8], serial: Option<&Mutex<()>>) -> Result<(), u32> {
    let path = e.path.as_ref().ok_or(ERROR_INTERNAL_ERROR)?;
    let _turn = serial.map(|m| m.lock().unwrap_or_else(|p| p.into_inner()));
    let file = open_source(path).map_err(|err| os_error(&err))?;
    let got = read_at(&file, buf, offset).map_err(|err| os_error(&err))?;
    if got != buf.len() {
        return Err(ERROR_HANDLE_EOF);
    }
    Ok(())
}

fn run_task(
    entries: &[Entry],
    task: &Task,
    z: Option<&mut Compress>,
    serial: Option<&Mutex<()>>,
) -> Result<Piece, (u32, u32)> {
    let mut seg: Vec<u8> = Vec::with_capacity(task.len as usize + 1024);
    let mut prime = 0usize;
    let mut data = 0u64;
    if task.trailer {
        seg.resize(2 * BLOCK as usize, 0);
    } else if task.piece {
        let e = &entries[task.first];
        let at = task.first as u32;
        if task.head {
            header(e, &mut seg);
        } else if z.is_some() {
            prime = PRIME.min(task.offset) as usize;
        }
        let start = seg.len();
        seg.resize(start + prime + task.len as usize, 0);
        read_exact_file(e, task.offset - prime as u64, &mut seg[start..], serial).map_err(|c| (c, at))?;
        data = task.len;
        if task.tail {
            pad(&mut seg, e.size);
        }
    } else {
        for (i, e) in entries.iter().enumerate().take(task.end).skip(task.first) {
            header(e, &mut seg);
            if !e.dir && e.size > 0 {
                let start = seg.len();
                seg.resize(start + e.size as usize, 0);
                read_exact_file(e, 0, &mut seg[start..], serial).map_err(|c| (c, i as u32))?;
                data += e.size;
                pad(&mut seg, e.size);
            }
        }
    }
    let body = &seg[prime..];
    let mut crc = Hasher::new();
    crc.update(body);
    let stream = body.len() as u64;
    let bytes = match z {
        Some(z) => {
            let entry = if task.trailer { NO_ENTRY } else { task.first as u32 };
            deflate(z, &seg[..prime], body, task.trailer).map_err(|c| (c, entry))?
        }
        None => {
            if prime > 0 {
                seg.drain(..prime);
            }
            seg
        }
    };
    Ok(Piece { bytes, crc, stream, data })
}

fn plan(entries: &[Entry]) -> Vec<Task> {
    let mut tasks = Vec::new();
    let mut i = 0;
    while i < entries.len() {
        let e = &entries[i];
        if !e.dir && e.size > SPLIT_ABOVE {
            let pieces = e.size.div_ceil(PIECE);
            for k in 0..pieces {
                let offset = k * PIECE;
                tasks.push(Task {
                    first: i,
                    end: i + 1,
                    offset,
                    len: PIECE.min(e.size - offset),
                    piece: true,
                    head: k == 0,
                    tail: k + 1 == pieces,
                    trailer: false,
                });
            }
            i += 1;
            continue;
        }
        let start = i;
        let mut bytes = 0u64;
        while i < entries.len() {
            let e = &entries[i];
            if !e.dir && e.size > SPLIT_ABOVE {
                break;
            }
            if i > start && (bytes + e.size > BATCH || i - start >= BATCH_COUNT) {
                break;
            }
            bytes += e.size + BLOCK;
            i += 1;
        }
        tasks.push(Task { first: start, end: i, offset: 0, len: bytes, piece: false, head: true, tail: true, trailer: false });
    }
    tasks.push(Task { first: 0, end: 0, offset: 0, len: 2 * BLOCK, piece: false, head: false, tail: false, trailer: true });
    tasks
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
    let gzip = opts.level > 0;
    let tasks = plan(entries);
    let total: u64 = entries.iter().map(|e| e.size).sum();
    let threads = opts.threads.clamp(1, MAX_THREADS) as usize;
    let workers = threads.min(tasks.len().max(1));
    let budget = if opts.memory_mib > 0 {
        opts.memory_mib as u64 * PIECE
    } else {
        (workers as u64 * 2 * PIECE).clamp(AUTO_MEMORY_MIN, AUTO_MEMORY_MAX)
    };
    let level = Compression::new(opts.level.clamp(1, 9));
    let serial_lock = Mutex::new(());
    let serial = if opts.serial_reads { Some(&serial_lock) } else { None };
    let shared = Mutex::new(Shared { next: 0, written: 0, inflight: 0, abort: false, done: BTreeMap::new() });
    let space = Condvar::new();
    let ready = Condvar::new();

    let work = || {
        let mut z = if gzip { Some(Compress::new(level, false)) } else { None };
        loop {
            let t = {
                let mut s = lock(&shared);
                loop {
                    if s.abort || s.next >= tasks.len() {
                        return;
                    }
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
                Err((ERROR_CANCELLED, NO_ENTRY))
            } else {
                catch_unwind(AssertUnwindSafe(|| run_task(entries, &tasks[t], z.as_mut(), serial)))
                    .unwrap_or(Err((ERROR_INTERNAL_ERROR, NO_ENTRY)))
            };
            let mut s = lock(&shared);
            s.done.insert(t, result);
            ready.notify_one();
        }
    };

    let mut out = BufWriter::with_capacity(1 << 20, file);
    let mut pos = 0u64;
    let mut crc = Hasher::new();
    let mut stream = 0u64;
    let mut bytes_in = 0u64;
    let mut failure: Option<(u32, u32)> = None;
    if gzip {
        let xfl = match opts.level {
            9 => 2,
            1 => 4,
            _ => 0,
        };
        // No name, no time; OS 0 (FAT/Windows), as 7-Zip writes on Windows.
        let head = [0x1f, 0x8b, 8, 0, 0, 0, 0, 0, xfl, 0];
        if let Err(e) = out.write_all(&head) {
            return fail(os_error(&e), NO_ENTRY);
        }
        pos += head.len() as u64;
    }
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
                Ok(_) if cancelled() => Err((ERROR_CANCELLED, NO_ENTRY)),
                Ok(piece) => match out.write_all(&piece.bytes) {
                    Ok(()) => {
                        pos += piece.bytes.len() as u64;
                        crc.combine(&piece.crc);
                        stream += piece.stream;
                        bytes_in += piece.data;
                        Ok(())
                    }
                    Err(e) => Err((os_error(&e), NO_ENTRY)),
                },
                Err((ERROR_CANCELLED, _)) => Err((ERROR_CANCELLED, NO_ENTRY)),
                Err(f) => Err(f),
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
            progress(bytes_in, total);
        }
        let mut s = lock(&shared);
        s.abort = true;
        space.notify_all();
    });
    let files = entries.iter().filter(|e| !e.dir).count() as u64;
    if let Some((status, entry)) = failure {
        return Outcome { status, failed_entry: entry, bytes_in, files: 0, bytes_out: 0 };
    }
    if cancelled() {
        return fail(ERROR_CANCELLED, NO_ENTRY);
    }
    if gzip {
        let mut tail = [0u8; 8];
        tail[..4].copy_from_slice(&crc.finalize().to_le_bytes());
        tail[4..].copy_from_slice(&(stream as u32).to_le_bytes());
        if let Err(e) = out.write_all(&tail) {
            return fail(os_error(&e), NO_ENTRY);
        }
        pos += 8;
    }
    if let Err(e) = out.flush() {
        return fail(os_error(&e), NO_ENTRY);
    }
    Outcome { status: 0, failed_entry: NO_ENTRY, bytes_in, bytes_out: pos, files }
}
