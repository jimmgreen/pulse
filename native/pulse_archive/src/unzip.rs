//! The ZIP reader: the central directory once, then members inflated by
//! workers in parallel, each straight into its target file.
//!
//! Everything read from the archive is untrusted: every offset and size is
//! checked against the file, a member never writes more than its listed size
//! (no zip bombs past what the caller accepted), and its CRC must match.
//! Member names are handed out as raw bytes; the caller sanitizes them and
//! chooses every target path.

#![forbid(unsafe_code)]

use std::fs::{File, OpenOptions};
use std::io::{self, ErrorKind, Write};
use std::os::windows::ffi::OsStringExt;
use std::os::windows::fs::{FileExt, OpenOptionsExt};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::Mutex;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use crc32fast::Hasher;
use flate2::{Decompress, FlushDecompress, Status};

use crate::{ERROR_CANCELLED, ERROR_INTERNAL_ERROR};

const FILE_SHARE_ALL: u32 = 0x1 | 0x2 | 0x4;
/// ERROR_INVALID_DATA: not a ZIP, or a damaged one.
pub const ERROR_INVALID_DATA: u32 = 13;
/// ERROR_NOT_SUPPORTED: a method or encryption this reader leaves to others.
pub const ERROR_NOT_SUPPORTED: u32 = 50;
/// ERROR_INSUFFICIENT_BUFFER: uncompressed payload exceeded max_bytes.
pub const ERROR_INSUFFICIENT_BUFFER: u32 = 122;
const MAX_CENTRAL_DIRECTORY: u64 = 512 << 20;
const MAX_ENTRIES: u64 = 4_000_000;
const IO_CHUNK: usize = 1 << 20;
const MAX_THREADS: u32 = 64;
/// 100 ns ticks from 1601 to 1970.
const EPOCH_TICKS: u64 = 116_444_736_000_000_000;

pub const FLAG_DIR: u32 = 1;
pub const FLAG_UTF8: u32 = 2;
pub const FLAG_ENCRYPTED: u32 = 4;
pub const FLAG_SUPPORTED: u32 = 8;

/// Live counters a caller may poll while `extract` runs (C: two
/// std::atomic<uint64_t>).
#[repr(C)]
#[derive(Default)]
pub struct Progress {
    pub bytes: AtomicU64,
    pub files: AtomicU64,
}

pub const KIND_NONE: u32 = 0;
pub const KIND_READ: u32 = 1;
pub const KIND_WRITE: u32 = 2;
pub const KIND_DATA: u32 = 3;
pub const KIND_CANCELLED: u32 = 4;
pub const KIND_UNSUPPORTED: u32 = 5;

pub struct Member<N = Vec<u8>> {
    pub name: N,
    pub fields: MemberFields,
}

pub struct MemberFields {
    pub flags: u32,
    pub method: u16,
    pub made_by: u16,
    pub dos: u32,
    pub external: u32,
    /// FILETIME ticks from the NTFS or Unix-time extra field; 0: none.
    pub filetime: u64,
    pub crc: u32,
    pub size: u64,
    pub compressed: u64,
    offset: u64,
}

pub struct Archive {
    path: Vec<u16>,
    len: u64,
    pub members: Vec<Member>,
}

pub struct Job {
    pub member: usize,
    pub target: Vec<u16>,
    /// FILETIME ticks for the last-write time; 0 leaves the file's own.
    pub filetime: u64,
}

#[derive(Default, Debug)]
pub struct Outcome {
    pub status: u32,
    pub failed_job: u32,
    pub kind: u32,
    pub bytes: u64,
    pub files: u64,
}

fn u16_at(b: &[u8], at: usize) -> u16 {
    u16::from_le_bytes([b[at], b[at + 1]])
}
fn u32_at(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes([b[at], b[at + 1], b[at + 2], b[at + 3]])
}
fn u64_at(b: &[u8], at: usize) -> u64 {
    let mut x = [0u8; 8];
    x.copy_from_slice(&b[at..at + 8]);
    u64::from_le_bytes(x)
}

fn os_error(error: &io::Error) -> u32 {
    error.raw_os_error().map(|code| code as u32).unwrap_or(ERROR_INTERNAL_ERROR)
}

fn read_exact_at(file: &File, buf: &mut [u8], mut offset: u64) -> io::Result<()> {
    let mut got = 0;
    while got < buf.len() {
        match file.seek_read(&mut buf[got..], offset) {
            Ok(0) => return Err(io::Error::from(ErrorKind::UnexpectedEof)),
            Ok(n) => {
                got += n;
                offset += n as u64;
            }
            Err(e) if e.kind() == ErrorKind::Interrupted => continue,
            Err(e) => return Err(e),
        }
    }
    Ok(())
}

fn open_archive(path: &[u16]) -> io::Result<File> {
    OpenOptions::new().read(true).share_mode(FILE_SHARE_ALL).open(std::ffi::OsString::from_wide(path))
}

fn bad() -> u32 {
    ERROR_INVALID_DATA
}

/// The extra fields of one central-directory record.
fn apply_extra<'a>(entry: &mut Member<&'a [u8]>, extra: &'a [u8], need_size: bool, need_comp: bool, need_off: bool) -> Result<(), u32> {
    let m = &mut entry.fields;
    let raw_name = entry.name;
    let mut at = 0usize;
    while at + 4 <= extra.len() {
        let id = u16_at(extra, at);
        let len = u16_at(extra, at + 2) as usize;
        let body = at + 4;
        if body + len > extra.len() {
            break; // a truncated trailing field: ignore it, as other readers do
        }
        let f = &extra[body..body + len];
        match id {
            0x0001 => {
                let mut p = 0usize;
                let mut take = |want: bool| -> Result<Option<u64>, u32> {
                    if !want {
                        return Ok(None);
                    }
                    if p + 8 > f.len() {
                        return Err(bad());
                    }
                    let v = u64_at(f, p);
                    p += 8;
                    Ok(Some(v))
                };
                if let Some(v) = take(need_size)? {
                    m.size = v;
                }
                if let Some(v) = take(need_comp)? {
                    m.compressed = v;
                }
                if let Some(v) = take(need_off)? {
                    m.offset = v;
                }
            }
            0x000a if f.len() >= 4 + 4 + 24 => {
                // NTFS: reserved, then tag 1 (size 24): mtime, atime, ctime.
                let mut p = 4;
                while p + 4 <= f.len() {
                    let tag = u16_at(f, p);
                    let size = u16_at(f, p + 2) as usize;
                    if tag == 1 && size >= 24 && p + 4 + 24 <= f.len() {
                        let t = u64_at(f, p + 4);
                        if t != 0 {
                            m.filetime = t;
                        }
                    }
                    p += 4 + size;
                }
            }
            0x5455 if f.len() >= 5 && f[0] & 1 != 0 && m.filetime == 0 => {
                let unix = u32_at(f, 1) as i32 as i64;
                if unix > 0 {
                    m.filetime = unix as u64 * 10_000_000 + EPOCH_TICKS;
                }
            }
            0x7075 if f.len() > 5 && f[0] == 1 => {
                // Info-ZIP Unicode path: valid while the CRC of the plain name matches.
                if u32_at(f, 1) == crc32fast::hash(raw_name) && std::str::from_utf8(&f[5..]).is_ok() {
                    entry.name = &f[5..];
                    m.flags |= FLAG_UTF8;
                }
            }
            _ => {}
        }
        at = body + len;
    }
    Ok(())
}

/// Parse exactly one record, borrowing even a validated Unicode-path extra.
/// None means a signature prefix, header or variable-length tail needs more
/// bytes; a malformed complete record is not retried with a larger buffer.
pub fn central_record(cd: &[u8]) -> Result<Option<(Member<&[u8]>, usize)>, u32> {
    const SIGNATURE: [u8; 4] = 0x0201_4b50u32.to_le_bytes();
    let prefix = cd.len().min(SIGNATURE.len());
    if cd[..prefix] != SIGNATURE[..prefix] {
        return Err(bad());
    }
    if cd.len() < 46 {
        return Ok(None);
    }
    let gp = u16_at(cd, 8);
    let comp32 = u32_at(cd, 20);
    let size32 = u32_at(cd, 24);
    let name_end = 46 + u16_at(cd, 28) as usize;
    let extra_end = name_end + u16_at(cd, 30) as usize;
    let end = extra_end + u16_at(cd, 32) as usize;
    if end > cd.len() {
        return Ok(None);
    }
    let made_by = u16_at(cd, 4);
    let method = u16_at(cd, 10);
    let external = u32_at(cd, 38);
    let off32 = u32_at(cd, 42);
    let mut entry = Member {
        name: &cd[46..name_end],
        fields: MemberFields {
            flags: if gp & (1 << 11) != 0 { FLAG_UTF8 } else { 0 },
            method,
            made_by,
            dos: u32_at(cd, 12),
            external,
            filetime: 0,
            crc: u32_at(cd, 16),
            size: size32 as u64,
            compressed: comp32 as u64,
            offset: off32 as u64,
        },
    };
    apply_extra(&mut entry, &cd[name_end..extra_end], size32 == u32::MAX, comp32 == u32::MAX, off32 == u32::MAX)?;
    let unix_mode = if made_by >> 8 == 3 { external >> 16 } else { 0 };
    if matches!(entry.name.last(), Some(b'/') | Some(b'\\')) || external & 0x10 != 0 || unix_mode & 0o170000 == 0o040000 {
        entry.fields.flags |= FLAG_DIR;
    }
    if gp & 1 != 0 {
        entry.fields.flags |= FLAG_ENCRYPTED;
    } else if method == 0 || method == 8 {
        entry.fields.flags |= FLAG_SUPPORTED;
    }
    Ok(Some((entry, end)))
}

impl Archive {
    pub fn open(path: &[u16]) -> Result<Archive, u32> {
        let file = open_archive(path).map_err(|e| os_error(&e))?;
        let len = file.metadata().map_err(|e| os_error(&e))?.len();
        if len < 22 {
            return Err(bad());
        }
        // End record: in the last 64 KiB + 22 bytes (the comment's room).
        let tail_len = len.min(65_535 + 22) as usize;
        let mut tail = vec![0u8; tail_len];
        read_exact_at(&file, &mut tail, len - tail_len as u64).map_err(|e| os_error(&e))?;
        let end = (0..=tail_len - 22).rev().find(|&i| u32_at(&tail, i) == 0x0605_4b50).ok_or_else(bad)?;
        let end_at = len - (tail_len - end) as u64;
        let mut count = u16_at(&tail, end + 10) as u64;
        let mut cd_size = u32_at(&tail, end + 12) as u64;
        let mut cd_offset = u32_at(&tail, end + 16) as u64;
        if u16_at(&tail, end + 4) != 0 || u16_at(&tail, end + 6) != 0 {
            return Err(ERROR_NOT_SUPPORTED); // split / spanned archives
        }
        if count == 0xFFFF || cd_size == 0xFFFF_FFFF || cd_offset == 0xFFFF_FFFF {
            if end_at < 20 {
                return Err(bad());
            }
            let mut loc = [0u8; 20];
            read_exact_at(&file, &mut loc, end_at - 20).map_err(|e| os_error(&e))?;
            if u32_at(&loc, 0) == 0x0706_4b50 {
                let e64 = u64_at(&loc, 8);
                if e64 + 56 > len {
                    return Err(bad());
                }
                let mut rec = [0u8; 56];
                read_exact_at(&file, &mut rec, e64).map_err(|e| os_error(&e))?;
                if u32_at(&rec, 0) != 0x0606_4b50 {
                    return Err(bad());
                }
                count = u64_at(&rec, 32);
                cd_size = u64_at(&rec, 40);
                cd_offset = u64_at(&rec, 48);
            }
        }
        if count > MAX_ENTRIES || cd_size > MAX_CENTRAL_DIRECTORY || cd_offset.checked_add(cd_size).map_or(true, |e| e > len) {
            return Err(bad());
        }
        let mut cd = vec![0u8; cd_size as usize];
        read_exact_at(&file, &mut cd, cd_offset).map_err(|e| os_error(&e))?;
        let mut members = Vec::with_capacity(count as usize);
        let mut at = 0usize;
        for _ in 0..count {
            let (entry, used) = central_record(&cd[at..])?.ok_or_else(bad)?;
            members.push(Member { name: entry.name.to_vec(), fields: entry.fields });
            at += used;
        }
        Ok(Archive { path: path.to_vec(), len, members })
    }

    pub fn extract(
        &self,
        jobs: &[Job],
        threads: u32,
        cancel: Option<&AtomicBool>,
        progress: Option<&Progress>,
    ) -> Outcome {
        for (i, j) in jobs.iter().enumerate() {
            let ok = self.members.get(j.member).is_some_and(|m| m.fields.flags & FLAG_SUPPORTED != 0 && m.fields.flags & FLAG_DIR == 0);
            if !ok {
                return Outcome { status: ERROR_NOT_SUPPORTED, failed_job: i as u32, kind: KIND_UNSUPPORTED, ..Default::default() };
            }
        }
        // Largest first, so one big member does not start last and run alone.
        let mut order: Vec<usize> = (0..jobs.len()).collect();
        order.sort_by_key(|&i| std::cmp::Reverse(self.members[jobs[i].member].fields.compressed));
        let next = AtomicUsize::new(0);
        let stop = AtomicBool::new(false);
        let failure: Mutex<Option<(u32, u32, u32)>> = Mutex::new(None);
        let bytes = AtomicU64::new(0);
        let files = AtomicU64::new(0);
        let workers = (threads.clamp(1, MAX_THREADS) as usize).min(jobs.len().max(1));
        let cancelled = || cancel.is_some_and(|c| c.load(Ordering::Relaxed));
        let work = || {
            let source = match open_archive(&self.path) {
                Ok(f) => f,
                Err(e) => {
                    stop.store(true, Ordering::Relaxed);
                    failure.lock().unwrap_or_else(|p| p.into_inner()).get_or_insert((os_error(&e), 0, KIND_READ));
                    return;
                }
            };
            let mut inflater = Decompress::new(false);
            // 1 MiB writes: 64 KiB made big members 40% slower, 256 KiB the
            // incompressible ones 13% (measured on 8 and 20 workers).
            let mut input = vec![0u8; IO_CHUNK / 4];
            let mut output = vec![0u8; IO_CHUNK];
            loop {
                if stop.load(Ordering::Relaxed) {
                    return;
                }
                let k = next.fetch_add(1, Ordering::Relaxed);
                if k >= order.len() {
                    return;
                }
                let index = order[k];
                let job = &jobs[index];
                let result = if cancelled() {
                    Err((ERROR_CANCELLED, KIND_CANCELLED))
                } else {
                    catch_unwind(AssertUnwindSafe(|| {
                        self.extract_one(&source, job, &mut inflater, &mut input, &mut output, &stop, cancel, progress.map(|p| &p.bytes))
                    }))
                    .unwrap_or(Err((ERROR_INTERNAL_ERROR, KIND_DATA)))
                };
                match result {
                    Ok(n) => {
                        bytes.fetch_add(n, Ordering::Relaxed);
                        files.fetch_add(1, Ordering::Relaxed);
                        if let Some(p) = progress {
                            p.files.fetch_add(1, Ordering::Relaxed);
                        }
                    }
                    Err((status, kind)) => {
                        stop.store(true, Ordering::Relaxed);
                        let mut f = failure.lock().unwrap_or_else(|p| p.into_inner());
                        // Another worker's own failure stopped this one: keep the first.
                        if f.is_none() && kind != KIND_CANCELLED || f.is_none() && cancelled() {
                            *f = Some((status, index as u32, kind));
                        }
                        return;
                    }
                }
            }
        };
        if workers <= 1 {
            work();
        } else {
            std::thread::scope(|s| {
                for _ in 0..workers {
                    s.spawn(&work);
                }
            });
        }
        let failure = failure.into_inner().unwrap_or_else(|p| p.into_inner());
        let (status, failed_job, kind) = match failure {
            Some(f) => f,
            None if cancelled() => (ERROR_CANCELLED, u32::MAX, KIND_CANCELLED),
            None => (0, u32::MAX, KIND_NONE),
        };
        Outcome { status, failed_job, kind, bytes: bytes.into_inner(), files: files.into_inner() }
    }

    fn locate_member_data(&self, source: &File, index: usize) -> Result<(&MemberFields, u64), (u32, u32)> {
        let Some(entry) = self.members.get(index) else {
            return Err((87, KIND_UNSUPPORTED)); // ERROR_INVALID_PARAMETER
        };
        let m = &entry.fields;
        if (m.flags & FLAG_SUPPORTED) == 0 || (m.flags & FLAG_DIR) != 0 {
            return Err((ERROR_NOT_SUPPORTED, KIND_UNSUPPORTED));
        }
        let mut local = [0u8; 30];
        if m.offset.checked_add(30).map_or(true, |e| e > self.len) {
            return Err((bad(), KIND_DATA));
        }
        read_exact_at(source, &mut local, m.offset).map_err(|e| (os_error(&e), KIND_READ))?;
        if u32_at(&local, 0) != 0x0403_4b50 {
            return Err((bad(), KIND_DATA));
        }
        let data_at = m.offset + 30 + u16_at(&local, 26) as u64 + u16_at(&local, 28) as u64;
        if data_at.checked_add(m.compressed).map_or(true, |e| e > self.len) {
            return Err((bad(), KIND_DATA));
        }
        if m.method == 0 && m.compressed != m.size {
            return Err((bad(), KIND_DATA));
        }
        Ok((m, data_at))
    }

    pub fn read_member<F>(&self, index: usize, max_bytes: usize, allow_prefix: bool, mut write: F) -> Result<bool, u32>
    where
        F: FnMut(&[u8]) -> Result<(), u32>,
    {
        let source = open_archive(&self.path).map_err(|e| os_error(&e))?;
        let (m, data_at) = self.locate_member_data(&source, index).map_err(|(s, _)| s)?;
        if !allow_prefix && m.size > max_bytes as u64 {
            return Err(ERROR_INSUFFICIENT_BUFFER);
        }
        let mut crc = Hasher::new();
        let mut written: u64 = 0;
        let mut truncated = false;
        let mut input = vec![0u8; IO_CHUNK.min(256 * 1024)];
        let mut output = vec![0u8; IO_CHUNK.min(256 * 1024)];
        if m.method == 0 {
            let mut pos = 0u64;
            while pos < m.size {
                let n = (m.size - pos).min(output.len() as u64) as usize;
                read_exact_at(&source, &mut output[..n], data_at + pos).map_err(|e| os_error(&e))?;
                let remain = max_bytes.saturating_sub(written as usize);
                if n > remain {
                    if !allow_prefix {
                        return Err(ERROR_INSUFFICIENT_BUFFER);
                    }
                    if remain > 0 {
                        write(&output[..remain])?;
                    }
                    truncated = true;
                    break;
                }
                crc.update(&output[..n]);
                write(&output[..n])?;
                written += n as u64;
                pos += n as u64;
            }
        } else {
            let mut inflater = Decompress::new(false);
            let mut fed = 0u64;
            let mut have = 0usize;
            let mut start = 0usize;
            loop {
                if have == 0 && fed < m.compressed {
                    let n = (m.compressed - fed).min(input.len() as u64) as usize;
                    read_exact_at(&source, &mut input[..n], data_at + fed).map_err(|e| os_error(&e))?;
                    fed += n as u64;
                    have = n;
                    start = 0;
                }
                let before_in = inflater.total_in();
                let before_out = inflater.total_out();
                let flush = if fed == m.compressed { FlushDecompress::Finish } else { FlushDecompress::None };
                let status = inflater
                    .decompress(&input[start..start + have], &mut output, flush)
                    .map_err(|_| bad())?;
                let used = (inflater.total_in() - before_in) as usize;
                let made = (inflater.total_out() - before_out) as usize;
                start += used;
                have -= used;
                if written + made as u64 > m.size {
                    return Err(bad());
                }
                let remain = max_bytes.saturating_sub(written as usize);
                if made > remain {
                    if !allow_prefix {
                        return Err(ERROR_INSUFFICIENT_BUFFER);
                    }
                    if remain > 0 {
                        write(&output[..remain])?;
                    }
                    truncated = true;
                    break;
                }
                if made > 0 {
                    crc.update(&output[..made]);
                    write(&output[..made])?;
                    written += made as u64;
                }
                match status {
                    Status::StreamEnd => break,
                    _ if used == 0 && made == 0 && have == 0 && fed == m.compressed => {
                        return Err(bad());
                    }
                    _ => {}
                }
            }
        }
        if truncated {
            return Ok(true);
        }
        if written != m.size || crc.finalize() != m.crc {
            return Err(bad());
        }
        Ok(false)
    }

    /// One member into its target; Ok(bytes written). On failure the target
    /// is deleted.
    #[allow(clippy::too_many_arguments)]
    fn extract_one(
        &self,
        source: &File,
        job: &Job,
        inflater: &mut Decompress,
        input: &mut [u8],
        output: &mut [u8],
        stop: &AtomicBool,
        cancel: Option<&AtomicBool>,
        done: Option<&AtomicU64>,
    ) -> Result<u64, (u32, u32)> {
        let (m, data_at) = self.locate_member_data(source, job.member)?;
        let read_err = |e: io::Error| (os_error(&e), KIND_READ);
        let target = std::ffi::OsString::from_wide(&job.target);
        let mut out = OpenOptions::new()
            .write(true)
            .create_new(true)
            .share_mode(FILE_SHARE_ALL & !0x2)
            .open(&target)
            .map_err(|e| (os_error(&e), KIND_WRITE))?;
        let result = (|| -> Result<u64, (u32, u32)> {
            let mut crc = Hasher::new();
            let mut written = 0u64;
            let interrupted = || stop.load(Ordering::Relaxed) || cancel.is_some_and(|c| c.load(Ordering::Relaxed));
            let mut emit = |out: &mut File, data: &[u8], written: &mut u64| -> Result<(), (u32, u32)> {
                crc.update(data);
                out.write_all(data).map_err(|e| (os_error(&e), KIND_WRITE))?;
                *written += data.len() as u64;
                if let Some(d) = done {
                    d.fetch_add(data.len() as u64, Ordering::Relaxed);
                }
                Ok(())
            };
            if m.method == 0 {
                let mut pos = 0u64;
                while pos < m.size {
                    if interrupted() {
                        return Err((ERROR_CANCELLED, KIND_CANCELLED));
                    }
                    let n = (m.size - pos).min(output.len() as u64) as usize;
                    read_exact_at(source, &mut output[..n], data_at + pos).map_err(read_err)?;
                    emit(&mut out, &output[..n], &mut written)?;
                    pos += n as u64;
                }
            } else {
                inflater.reset(false);
                let mut fed = 0u64; // compressed bytes read
                let mut have = 0usize; // unread bytes at the front of `input`
                let mut start = 0usize;
                loop {
                    if interrupted() {
                        return Err((ERROR_CANCELLED, KIND_CANCELLED));
                    }
                    if have == 0 && fed < m.compressed {
                        let n = (m.compressed - fed).min(input.len() as u64) as usize;
                        read_exact_at(source, &mut input[..n], data_at + fed).map_err(read_err)?;
                        fed += n as u64;
                        have = n;
                        start = 0;
                    }
                    let before_in = inflater.total_in();
                    let before_out = inflater.total_out();
                    let flush = if fed == m.compressed { FlushDecompress::Finish } else { FlushDecompress::None };
                    let status = inflater
                        .decompress(&input[start..start + have], output, flush)
                        .map_err(|_| (bad(), KIND_DATA))?;
                    let used = (inflater.total_in() - before_in) as usize;
                    let made = (inflater.total_out() - before_out) as usize;
                    start += used;
                    have -= used;
                    if written + made as u64 > m.size {
                        return Err((bad(), KIND_DATA)); // more than listed: refuse
                    }
                    emit(&mut out, &output[..made], &mut written)?;
                    match status {
                        Status::StreamEnd => break,
                        _ if used == 0 && made == 0 && have == 0 && fed == m.compressed => {
                            return Err((bad(), KIND_DATA)); // truncated stream
                        }
                        _ => {}
                    }
                }
            }
            if written != m.size || crc.finalize() != m.crc {
                return Err((bad(), KIND_DATA));
            }
            if job.filetime > EPOCH_TICKS {
                let t: SystemTime = UNIX_EPOCH + Duration::from_nanos((job.filetime - EPOCH_TICKS).saturating_mul(100));
                let _ = out.set_modified(t);
            }
            Ok(written)
        })();
        drop(out);
        if result.is_err() {
            let _ = std::fs::remove_file(&target);
        }
        result
    }
}

pub struct MemberStream {
    source: Option<File>,
    path: Vec<u16>,
    data_at: u64,
    method: u16,
    expected_size: u64,
    expected_crc: u32,
    compressed_size: u64,
    pos: u64,
    fed: u64,
    have: usize,
    start: usize,
    written: u64,
    eof: bool,
    input: Vec<u8>,
    inflater: Option<Decompress>,
    crc: Hasher,
}

impl MemberStream {
    pub fn open(archive: &Archive, index: usize) -> Result<Self, u32> {
        let source = open_archive(&archive.path).map_err(|e| os_error(&e))?;
        let (m, data_at) = archive.locate_member_data(&source, index).map_err(|(s, _)| s)?;
        let compressed_size = m.compressed;
        let expected_size = m.size;
        let expected_crc = m.crc;
        let method = m.method;
        let (input, inflater) = if method == 0 {
            (Vec::new(), None)
        } else {
            (vec![0u8; 64 * 1024], Some(Decompress::new(false)))
        };
        Ok(Self {
            source: Some(source),
            path: archive.path.clone(),
            data_at,
            method,
            expected_size,
            expected_crc,
            compressed_size,
            pos: 0,
            fed: 0,
            have: 0,
            start: 0,
            written: 0,
            eof: false,
            input,
            inflater,
            crc: Hasher::new(),
        })
    }

    // A preview cursor can stay idle for minutes while an editor saves a replacement.
    // Preserve the compressed input and decoder, reopening only on a physical read.
    pub fn pause(&mut self) {
        self.source = None;
    }

    fn source_for_read<'a>(slot: &'a mut Option<File>, path: &[u16]) -> Result<&'a File, u32> {
        if slot.is_none() {
            *slot = Some(open_archive(path).map_err(|e| os_error(&e))?);
        }
        slot.as_ref().ok_or_else(bad)
    }

    pub fn read(&mut self, buf: &mut [u8]) -> Result<usize, u32> {
        if buf.is_empty() || self.eof {
            return Ok(0);
        }
        if self.method == 0 {
            if self.pos >= self.expected_size {
                self.eof = true;
                if self.crc.clone().finalize() != self.expected_crc {
                    return Err(bad());
                }
                return Ok(0);
            }
            let n = (self.expected_size - self.pos).min(buf.len() as u64) as usize;
            let source = Self::source_for_read(&mut self.source, &self.path)?;
            read_exact_at(source, &mut buf[..n], self.data_at + self.pos).map_err(|e| os_error(&e))?;
            self.crc.update(&buf[..n]);
            self.pos += n as u64;
            self.written += n as u64;
            if self.pos == self.expected_size {
                self.eof = true;
                if self.crc.clone().finalize() != self.expected_crc {
                    return Err(bad());
                }
            }
            return Ok(n);
        }
        let inflater = self.inflater.as_mut().ok_or_else(bad)?;
        loop {
            if self.have == 0 && self.fed < self.compressed_size {
                let n = (self.compressed_size - self.fed).min(self.input.len() as u64) as usize;
                let source = Self::source_for_read(&mut self.source, &self.path)?;
                read_exact_at(source, &mut self.input[..n], self.data_at + self.fed).map_err(|e| os_error(&e))?;
                self.fed += n as u64;
                self.have = n;
                self.start = 0;
            }
            let before_in = inflater.total_in();
            let before_out = inflater.total_out();
            let flush = if self.fed == self.compressed_size { FlushDecompress::Finish } else { FlushDecompress::None };
            let status = inflater
                .decompress(&self.input[self.start..self.start + self.have], buf, flush)
                .map_err(|_| bad())?;
            let used = (inflater.total_in() - before_in) as usize;
            let made = (inflater.total_out() - before_out) as usize;
            self.start += used;
            self.have -= used;
            if self.written + made as u64 > self.expected_size {
                return Err(bad());
            }
            if made > 0 {
                self.crc.update(&buf[..made]);
                self.written += made as u64;
            }
            if status == Status::StreamEnd {
                self.eof = true;
                if self.written != self.expected_size || self.crc.clone().finalize() != self.expected_crc {
                    return Err(bad());
                }
                return Ok(made);
            }
            if made > 0 {
                return Ok(made);
            }
            if used == 0 && self.have == 0 && self.fed == self.compressed_size {
                return Err(bad());
            }
        }
    }
}
