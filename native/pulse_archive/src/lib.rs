//! pulse_archive: Pulse's archive engine. Only a C ABI
//! (include/pulse_archive.h); pulse.exe links the static library.
//!
//! First piece: writing ZIP archives with every core. libarchive's writer
//! deflates one entry after another on one thread; here each file is cut into
//! 1 MiB pieces that worker threads read and deflate independently (pigz's
//! scheme: every piece but the last ends on a sync flush, so the pieces join
//! into one valid deflate stream, and each is primed with the 32 KiB before it
//! so the ratio barely moves). The calling thread writes the pieces in order.
//!
//! Second: extracting ZIP archives the same way round (unzip.rs): one pass
//! over the central directory, then members inflated by workers in parallel,
//! each straight into the target path the caller chose.
//!
//! ABI 6: tar and tar.gz both ways (tar.rs reads in one pass, handing files
//! to the parallel writer in sink.rs; tarw.rs writes them like the ZIP
//! writer), that writer on its own for 7-Zip's extraction of other formats,
//! and CRC32 / SHA-1 / SHA-256 of files (checksum.rs).

mod checksum;
mod sink;
mod tar;
mod tarw;
mod unzip;
mod zip;

use std::ffi::c_void;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::os::windows::ffi::OsStringExt;
use std::sync::atomic::AtomicBool;

pub use zip::{Entry, Options, Outcome};

pub const ABI_VERSION: u32 = 8;

pub(crate) const ERROR_CANCELLED: u32 = 1223;
pub(crate) const ERROR_INTERNAL_ERROR: u32 = 1359;
pub(crate) const NO_ENTRY: u32 = u32::MAX;

/// Decode a bounded zlib stream without allocating output based on compressed metadata.
///
/// # Safety
/// The input and output must be valid disjoint buffers of the specified lengths.
#[no_mangle]
pub unsafe extern "C" fn pulse_zlib_decode_exact(
    src: *const u8,
    src_len: usize,
    dst: *mut u8,
    dst_len: usize,
) -> u32 {
    if src.is_null() || dst.is_null() || src_len == 0 || dst_len == 0 ||
        src_len > isize::MAX as usize || dst_len > isize::MAX as usize {
        return 0;
    }
    catch_unwind(|| {
        let input = unsafe { std::slice::from_raw_parts(src, src_len) };
        let output = unsafe { std::slice::from_raw_parts_mut(dst, dst_len) };
        let mut decoder = flate2::Decompress::new(true);
        let status = decoder.decompress(input, output, flate2::FlushDecompress::Finish);
        u32::from(matches!(status, Ok(flate2::Status::StreamEnd))
            && decoder.total_in() == src_len as u64
            && decoder.total_out() == dst_len as u64)
    })
    .unwrap_or(0)
}

#[repr(C)]
pub struct PulseZipEntry {
    pub path: *const u16,
    pub name: *const u16,
    pub size: u64,
    pub unix_mtime: i64,
    pub dos_datetime: u32,
    pub flags: u32,
}

pub const PULSE_ZIP_DIR: u32 = 1;
pub const PULSE_ZIP_DOS_ATTRS: u32 = 2;

#[repr(C)]
pub struct PulseZipOptions {
    pub threads: u32,
    pub level: u32,
    pub serial_reads: u32,
    pub memory_mib: u32,
}

#[repr(C)]
#[derive(Default)]
pub struct PulseZipOutcome {
    pub status: u32,
    pub failed_entry: u32,
    pub bytes_in: u64,
    pub bytes_out: u64,
    pub files: u64,
}

pub type PulseZipProgress = Option<unsafe extern "C" fn(*mut c_void, u64, u64)>;

unsafe fn wide(text: *const u16) -> Option<&'static [u16]> {
    if text.is_null() {
        return None;
    }
    let mut len = 0usize;
    while *text.add(len) != 0 {
        len += 1;
    }
    Some(std::slice::from_raw_parts(text, len))
}

/// # Safety
/// `out_path` is a NUL-terminated UTF-16 path; `entries` points to `count`
/// entries whose strings stay valid for the call; `options` and `outcome` are
/// null or valid; `cancel` is null or a live `std::atomic<bool>`; `progress`
/// is null or callable with `context` from the calling thread.
#[no_mangle]
pub unsafe extern "C" fn pulse_zip_create(
    out_path: *const u16,
    entries: *const PulseZipEntry,
    count: usize,
    options: *const PulseZipOptions,
    cancel: *const AtomicBool,
    progress: PulseZipProgress,
    context: *mut c_void,
    outcome: *mut PulseZipOutcome,
) -> u32 {
    let result = catch_unwind(AssertUnwindSafe(|| -> PulseZipOutcome {
        let fail = |status| PulseZipOutcome { status, failed_entry: NO_ENTRY, ..Default::default() };
        let Some(out) = wide(out_path) else { return fail(ERROR_INTERNAL_ERROR) };
        if entries.is_null() && count != 0 {
            return fail(ERROR_INTERNAL_ERROR);
        }
        let raw = if count == 0 { &[][..] } else { std::slice::from_raw_parts(entries, count) };
        let mut list = Vec::with_capacity(count);
        for e in raw {
            let Some(name) = wide(e.name) else { return fail(ERROR_INTERNAL_ERROR) };
            let is_dir = e.flags & PULSE_ZIP_DIR != 0;
            let path = if is_dir { None } else { wide(e.path) };
            if !is_dir && path.is_none() {
                return fail(ERROR_INTERNAL_ERROR);
            }
            let dos_attrs = (e.flags & PULSE_ZIP_DOS_ATTRS != 0).then_some(e.flags >> 16);
            list.push(Entry::new(path, name, e.size, e.unix_mtime, e.dos_datetime, is_dir, dos_attrs));
        }
        let opts = match options.as_ref() {
            Some(o) => Options {
                threads: o.threads,
                level: o.level,
                serial_reads: o.serial_reads != 0,
                memory_mib: o.memory_mib,
            },
            None => Options::default(),
        };
        let mut report = |done: u64, total: u64| {
            if let Some(callback) = progress {
                callback(context, done, total);
            }
        };
        let o = zip::create(out, &list, &opts, cancel.as_ref(), &mut report);
        PulseZipOutcome {
            status: o.status,
            failed_entry: o.failed_entry,
            bytes_in: o.bytes_in,
            bytes_out: o.bytes_out,
            files: o.files,
        }
    }));
    let o = result.unwrap_or(PulseZipOutcome {
        status: ERROR_INTERNAL_ERROR,
        failed_entry: NO_ENTRY,
        ..Default::default()
    });
    let status = o.status;
    if let Some(slot) = outcome.as_mut() {
        *slot = o;
    }
    status
}

#[repr(C)]
pub struct PulseUnzipEntry {
    pub name: *const u8,
    pub name_len: u32,
    pub flags: u32,
    pub method: u16,
    pub made_by: u16,
    pub dos_datetime: u32,
    pub external_attrs: u32,
    pub reserved: u32,
    pub filetime: u64,
    pub size: u64,
    pub compressed: u64,
}

#[repr(C)]
pub struct PulseUnzipJob {
    pub entry: usize,
    pub target: *const u16,
    pub filetime: u64,
}

#[repr(C)]
#[derive(Default)]
pub struct PulseUnzipOutcome {
    pub status: u32,
    pub failed_job: u32,
    pub kind: u32,
    pub reserved: u32,
    pub bytes: u64,
    pub files: u64,
}

/// Opaque to C: the parsed central directory.
pub struct PulseUnzip(unzip::Archive);

/// # Safety
/// `path` is a NUL-terminated UTF-16 path; `out` is valid for one write.
#[no_mangle]
pub unsafe extern "C" fn pulse_unzip_open(path: *const u16, out: *mut *mut PulseUnzip) -> u32 {
    if out.is_null() {
        return ERROR_INTERNAL_ERROR;
    }
    *out = std::ptr::null_mut();
    let Some(path) = wide(path) else { return ERROR_INTERNAL_ERROR };
    match catch_unwind(AssertUnwindSafe(|| unzip::Archive::open(path))) {
        Ok(Ok(archive)) => {
            *out = Box::into_raw(Box::new(PulseUnzip(archive)));
            0
        }
        Ok(Err(code)) => code,
        Err(_) => ERROR_INTERNAL_ERROR,
    }
}

/// # Safety
/// `archive` is null or from `pulse_unzip_open` and not yet closed.
#[no_mangle]
pub unsafe extern "C" fn pulse_unzip_count(archive: *const PulseUnzip) -> usize {
    archive.as_ref().map_or(0, |a| a.0.members.len())
}

/// The entry's fields; `name` stays valid until `pulse_unzip_close`.
///
/// # Safety
/// `archive` as for `pulse_unzip_count`; `out` is valid for one write.
#[no_mangle]
pub unsafe extern "C" fn pulse_unzip_entry(archive: *const PulseUnzip, index: usize, out: *mut PulseUnzipEntry) -> u32 {
    let (Some(a), Some(out)) = (archive.as_ref(), out.as_mut()) else { return ERROR_INTERNAL_ERROR };
    let Some(m) = a.0.members.get(index) else { return 87 }; // ERROR_INVALID_PARAMETER
    *out = unzip_entry(&m.name, &m.fields);
    0
}

fn unzip_entry(name: &[u8], m: &unzip::MemberFields) -> PulseUnzipEntry {
    PulseUnzipEntry {
        name: name.as_ptr(),
        name_len: name.len() as u32,
        flags: m.flags,
        method: m.method,
        made_by: m.made_by,
        dos_datetime: m.dos,
        external_attrs: m.external,
        reserved: 0,
        filetime: m.filetime,
        size: m.size,
        compressed: m.compressed,
    }
}

pub const PULSE_UNZIP_VISIT_OK: u32 = 0;
pub const PULSE_UNZIP_VISIT_MORE: u32 = 1;
pub const PULSE_UNZIP_VISIT_STOP: u32 = 2;
pub type PulseUnzipVisit = Option<unsafe extern "C" fn(*mut c_void, *const PulseUnzipEntry) -> u32>;

/// Visits complete records from a caller-owned central-directory window.
///
/// # Safety
/// `data` is readable for `length` bytes (null permitted for zero length).
/// `consumed` points to writable, distinct storage. The synchronous callback
/// must not unwind, mutate the input or retain the entry or its name.
#[no_mangle]
pub unsafe extern "C" fn pulse_unzip_visit_central(
    data: *const u8,
    length: usize,
    max_entries: usize,
    visit: PulseUnzipVisit,
    context: *mut c_void,
    consumed: *mut usize,
) -> u32 {
    let Some(consumed) = consumed.as_mut() else { return 87 };
    *consumed = 0;
    let Some(visit) = visit else { return 87 };
    if length > isize::MAX as usize || (data.is_null() && length != 0) {
        return 87;
    }
    let data = if length == 0 { &[][..] } else { std::slice::from_raw_parts(data, length) };
    catch_unwind(AssertUnwindSafe(|| {
        for _ in 0..max_entries {
            if *consumed == length {
                return PULSE_UNZIP_VISIT_OK;
            }
            match unzip::central_record(&data[*consumed..]) {
                Ok(Some((entry, used))) => {
                    let fields = unzip_entry(entry.name, &entry.fields);
                    let keep_going = visit(context, &fields);
                    *consumed += used;
                    if keep_going == 0 {
                        return PULSE_UNZIP_VISIT_STOP;
                    }
                }
                Ok(None) => return PULSE_UNZIP_VISIT_MORE,
                Err(code) => return code,
            }
        }
        PULSE_UNZIP_VISIT_STOP
    })).unwrap_or(ERROR_INTERNAL_ERROR)
}

/// Extracts each job's entry (a supported file entry) into its target,
/// created new (never replacing anything), on up to `threads` workers.
/// `progress` (two std::atomic<uint64_t>: bytes written, files finished;
/// may be null) can be polled meanwhile.
/// Stops at the first failure; the failed target is deleted, finished ones
/// stay. Returns outcome->status.
///
/// # Safety
/// `archive` as for `pulse_unzip_count`; `jobs` points to `count` jobs whose
/// targets are NUL-terminated UTF-16 paths; `cancel` is null or a live
/// std::atomic<bool>; `outcome` is null or valid for one write.
#[no_mangle]
pub unsafe extern "C" fn pulse_unzip_extract(
    archive: *const PulseUnzip,
    jobs: *const PulseUnzipJob,
    count: usize,
    threads: u32,
    cancel: *const AtomicBool,
    progress: *const unzip::Progress,
    outcome: *mut PulseUnzipOutcome,
) -> u32 {
    let result = catch_unwind(AssertUnwindSafe(|| -> PulseUnzipOutcome {
        let fail = |status| PulseUnzipOutcome { status, failed_job: NO_ENTRY, ..Default::default() };
        let Some(a) = archive.as_ref() else { return fail(ERROR_INTERNAL_ERROR) };
        if jobs.is_null() && count != 0 {
            return fail(ERROR_INTERNAL_ERROR);
        }
        let raw = if count == 0 { &[][..] } else { std::slice::from_raw_parts(jobs, count) };
        let mut list = Vec::with_capacity(count);
        for j in raw {
            let Some(target) = wide(j.target) else { return fail(ERROR_INTERNAL_ERROR) };
            list.push(unzip::Job { member: j.entry, target: target.to_vec(), filetime: j.filetime });
        }
        let o = a.0.extract(&list, threads, cancel.as_ref(), progress.as_ref());
        PulseUnzipOutcome { status: o.status, failed_job: o.failed_job, kind: o.kind, reserved: 0, bytes: o.bytes, files: o.files }
    }));
    let o = result.unwrap_or(PulseUnzipOutcome { status: ERROR_INTERNAL_ERROR, failed_job: NO_ENTRY, ..Default::default() });
    let status = o.status;
    if let Some(slot) = outcome.as_mut() {
        *slot = o;
    }
    status
}

/// # Safety
/// `archive` is null or from `pulse_unzip_open`, closed once.
#[no_mangle]
pub unsafe extern "C" fn pulse_unzip_close(archive: *mut PulseUnzip) {
    if !archive.is_null() {
        drop(Box::from_raw(archive));
    }
}

pub type PulseUnzipWrite = Option<unsafe extern "C" fn(*mut c_void, *const u8, usize) -> u32>;

/// # Safety
/// `archive` as for `pulse_unzip_count`; `write` is callable synchronously with `context`;
/// `truncated` is null or valid for one write.
#[no_mangle]
pub unsafe extern "C" fn pulse_unzip_read_member(
    archive: *const PulseUnzip,
    index: usize,
    max_bytes: usize,
    allow_prefix: u32,
    write: PulseUnzipWrite,
    context: *mut c_void,
    truncated: *mut u32,
) -> u32 {
    if let Some(slot) = truncated.as_mut() {
        *slot = 0;
    }
    let (Some(a), Some(write)) = (archive.as_ref(), write) else { return 87 };
    match catch_unwind(AssertUnwindSafe(|| {
        a.0.read_member(index, max_bytes, allow_prefix != 0, |chunk| {
            if chunk.is_empty() || write(context, chunk.as_ptr(), chunk.len()) != 0 {
                Ok(())
            } else {
                Err(ERROR_CANCELLED)
            }
        })
    })) {
        Ok(Ok(is_truncated)) => {
            if let Some(slot) = truncated.as_mut() {
                *slot = if is_truncated { 1 } else { 0 };
            }
            0
        }
        Ok(Err(code)) => code,
        Err(_) => ERROR_INTERNAL_ERROR,
    }
}

pub struct PulseUnzipStream(unzip::MemberStream);

/// # Safety
/// `archive` as for `pulse_unzip_count`; `stream` is valid for one write.
#[no_mangle]
pub unsafe extern "C" fn pulse_unzip_stream_open(
    archive: *const PulseUnzip,
    index: usize,
    stream: *mut *mut PulseUnzipStream,
) -> u32 {
    let Some(slot) = stream.as_mut() else { return 87 };
    *slot = std::ptr::null_mut();
    let Some(a) = archive.as_ref() else { return 87 };
    match catch_unwind(AssertUnwindSafe(|| unzip::MemberStream::open(&a.0, index))) {
        Ok(Ok(s)) => {
            *slot = Box::into_raw(Box::new(PulseUnzipStream(s)));
            0
        }
        Ok(Err(code)) => code,
        Err(_) => ERROR_INTERNAL_ERROR,
    }
}

/// # Safety
/// `stream` is from `pulse_unzip_stream_open`; `buffer` is valid for `capacity` bytes;
/// `bytes_read` is valid for one write.
#[no_mangle]
pub unsafe extern "C" fn pulse_unzip_stream_read(
    stream: *mut PulseUnzipStream,
    buffer: *mut u8,
    capacity: usize,
    bytes_read: *mut usize,
) -> u32 {
    let Some(out) = bytes_read.as_mut() else { return 87 };
    *out = 0;
    let Some(s) = stream.as_mut() else { return 87 };
    if (buffer.is_null() && capacity != 0) || capacity > isize::MAX as usize {
        return 87;
    }
    let slice = if capacity == 0 { &mut [][..] } else { std::slice::from_raw_parts_mut(buffer, capacity) };
    match catch_unwind(AssertUnwindSafe(|| s.0.read(slice))) {
        Ok(Ok(n)) => {
            *out = n;
            0
        }
        Ok(Err(code)) => code,
        Err(_) => ERROR_INTERNAL_ERROR,
    }
}

/// # Safety
/// The caller must validate archive identity before resuming a paused stream.
/// `stream` is null or an exclusively held live stream from `pulse_unzip_stream_open`.
#[no_mangle]
pub unsafe extern "C" fn pulse_unzip_stream_pause(stream: *mut PulseUnzipStream) {
    if let Some(s) = stream.as_mut() {
        s.0.pause();
    }
}

/// # Safety
/// `stream` is null or from `pulse_unzip_stream_open`, closed once.
#[no_mangle]
pub unsafe extern "C" fn pulse_unzip_stream_close(stream: *mut PulseUnzipStream) {
    if !stream.is_null() {
        drop(Box::from_raw(stream));
    }
}

// ---- tar / tar.gz ----------------------------------------------------------

pub const PULSE_TAR_DIR: u32 = 1;
pub const PULSE_TAR_MTIME: u32 = 2;
pub const PULSE_TAR_SKIP: u32 = 0;
pub const PULSE_TAR_WRITE: u32 = 1;
pub const PULSE_TAR_STOP: u32 = 2;

#[repr(C)]
pub struct PulseTarEntry {
    pub name: *const u8,
    pub name_len: u32,
    pub typeflag: u32,
    pub link: *const u8,
    pub link_len: u32,
    pub flags: u32,
    pub size: u64,
    pub mtime: i64,
    pub mtime_ns: u32,
    pub mode: u32,
    pub index: u64,
}

#[repr(C)]
pub struct PulseTarAction {
    pub target: *const u16,
    pub filetime: u64,
    pub attributes: u32,
    pub stop_status: u32,
}

pub type PulseTarVisit = Option<unsafe extern "C" fn(*mut c_void, *const PulseTarEntry, *mut PulseTarAction) -> u32>;

#[repr(C)]
#[derive(Default)]
pub struct PulseTarOutcome {
    pub status: u32,
    pub kind: u32,
    pub failed_entry: u64,
    pub bytes: u64,
    pub files: u64,
    pub entries: u64,
}

/// Extracts a tar or tar.gz in one pass; `visit` runs on this thread for
/// every entry and picks what happens to it. Returns outcome->status.
///
/// # Safety
/// `path` is a NUL-terminated UTF-16 path; `visit` is callable with
/// `context` from this thread and fills the action it is given (a target it
/// returns stays valid until it returns again); `cancel` is null or a live
/// std::atomic<bool>; `progress` null or three std::atomic<uint64_t>;
/// `outcome` null or valid for one write.
#[no_mangle]
pub unsafe extern "C" fn pulse_tar_extract(
    path: *const u16,
    threads: u32,
    cancel: *const AtomicBool,
    progress: *const tar::Progress,
    visit: PulseTarVisit,
    context: *mut c_void,
    outcome: *mut PulseTarOutcome,
) -> u32 {
    let result = catch_unwind(AssertUnwindSafe(|| -> PulseTarOutcome {
        let fail = |status| PulseTarOutcome { status, kind: tar::KIND_UNSUPPORTED, failed_entry: tar::NO_ENTRY, ..Default::default() };
        let (Some(path), Some(visit)) = (wide(path), visit) else { return fail(ERROR_INTERNAL_ERROR) };
        let mut call = |e: &tar::Entry| -> tar::Verdict {
            let raw = PulseTarEntry {
                name: e.name.as_ptr(),
                name_len: e.name.len() as u32,
                typeflag: e.typeflag as u32,
                link: e.link.as_ptr(),
                link_len: e.link.len() as u32,
                flags: if e.dir { PULSE_TAR_DIR } else { 0 } | if e.has_mtime { PULSE_TAR_MTIME } else { 0 },
                size: e.size,
                mtime: e.mtime,
                mtime_ns: e.mtime_ns,
                mode: e.mode,
                index: e.index,
            };
            let mut action = PulseTarAction { target: std::ptr::null(), filetime: 0, attributes: 0, stop_status: 0 };
            match visit(context, &raw, &mut action) {
                PULSE_TAR_SKIP => tar::Verdict::Skip,
                PULSE_TAR_WRITE => match wide(action.target) {
                    Some(t) => tar::Verdict::Write { target: t.to_vec(), filetime: action.filetime, attributes: action.attributes },
                    None => tar::Verdict::Stop(ERROR_INTERNAL_ERROR),
                },
                _ => tar::Verdict::Stop(if action.stop_status != 0 { action.stop_status } else { ERROR_INTERNAL_ERROR }),
            }
        };
        let o = tar::extract(path, threads, cancel.as_ref(), progress.as_ref(), &mut call);
        PulseTarOutcome { status: o.status, kind: o.kind, failed_entry: o.failed_entry, bytes: o.bytes, files: o.files, entries: o.entries }
    }));
    let o = result.unwrap_or(PulseTarOutcome { status: ERROR_INTERNAL_ERROR, kind: tar::KIND_DATA, failed_entry: tar::NO_ENTRY, ..Default::default() });
    let status = o.status;
    if let Some(slot) = outcome.as_mut() {
        *slot = o;
    }
    status
}

#[repr(C)]
pub struct PulseTarOptions {
    pub threads: u32,
    pub level: u32,
    pub serial_reads: u32,
    pub memory_mib: u32,
}

/// Writes a tar (level 0) or tar.gz (level 1..9) of `entries` to
/// `out_path`, created hidden and replaced if it exists. Entry fields as for
/// pulse_zip_create: `unix_mtime` is signed seconds, `dos_datetime` unused,
/// PULSE_ZIP_DOS_ATTRS with read-only makes the mode read-only.
///
/// # Safety
/// As for `pulse_zip_create`.
#[no_mangle]
pub unsafe extern "C" fn pulse_tar_create(
    out_path: *const u16,
    entries: *const PulseZipEntry,
    count: usize,
    options: *const PulseTarOptions,
    cancel: *const AtomicBool,
    progress: PulseZipProgress,
    context: *mut c_void,
    outcome: *mut PulseZipOutcome,
) -> u32 {
    let result = catch_unwind(AssertUnwindSafe(|| -> PulseZipOutcome {
        let fail = |status| PulseZipOutcome { status, failed_entry: NO_ENTRY, ..Default::default() };
        let Some(out) = wide(out_path) else { return fail(ERROR_INTERNAL_ERROR) };
        if entries.is_null() && count != 0 {
            return fail(ERROR_INTERNAL_ERROR);
        }
        let raw = if count == 0 { &[][..] } else { std::slice::from_raw_parts(entries, count) };
        let mut list = Vec::with_capacity(count);
        for e in raw {
            let Some(name) = wide(e.name) else { return fail(ERROR_INTERNAL_ERROR) };
            let is_dir = e.flags & PULSE_ZIP_DIR != 0;
            let path = if is_dir { None } else { wide(e.path) };
            if !is_dir && path.is_none() {
                return fail(ERROR_INTERNAL_ERROR);
            }
            let read_only = e.flags & PULSE_ZIP_DOS_ATTRS != 0 && (e.flags >> 16) & 1 != 0;
            list.push(tarw::Entry::new(path, name, e.size, e.unix_mtime, is_dir, read_only));
        }
        let defaults = Options::default();
        let opts = match options.as_ref() {
            Some(o) => tarw::Options { threads: o.threads, level: o.level, serial_reads: o.serial_reads != 0, memory_mib: o.memory_mib },
            None => tarw::Options { threads: defaults.threads, level: 6, serial_reads: false, memory_mib: 0 },
        };
        let mut report = |done: u64, total: u64| {
            if let Some(callback) = progress {
                callback(context, done, total);
            }
        };
        let o = tarw::create(out, &list, &opts, cancel.as_ref(), &mut report);
        PulseZipOutcome { status: o.status, failed_entry: o.failed_entry, bytes_in: o.bytes_in, bytes_out: o.bytes_out, files: o.files }
    }));
    let o = result.unwrap_or(PulseZipOutcome { status: ERROR_INTERNAL_ERROR, failed_entry: NO_ENTRY, ..Default::default() });
    let status = o.status;
    if let Some(slot) = outcome.as_mut() {
        *slot = o;
    }
    status
}

// ---- the parallel writer on its own ----------------------------------------

/// Opaque to C: a running sink::Sink.
pub struct PulseSink(sink::Sink);

#[repr(C)]
#[derive(Default)]
pub struct PulseSinkOutcome {
    pub status: u32,
    pub reserved: u32,
    pub failed_tag: u64,
    pub bytes: u64,
    pub files: u64,
}

#[no_mangle]
pub extern "C" fn pulse_sink_open(threads: u32, queue: u32) -> *mut PulseSink {
    match catch_unwind(|| sink::Sink::new(threads, queue as usize)) {
        Ok(s) => Box::into_raw(Box::new(PulseSink(s))),
        Err(_) => std::ptr::null_mut(),
    }
}

/// Copies `size` bytes and queues the file; blocks while the queue is full.
/// 0, or the status of the first failure so far (1223 once stopped): the
/// file was then not taken.
///
/// # Safety
/// `sink` from `pulse_sink_open`, not closed; `target` a NUL-terminated
/// UTF-16 path; `data` valid for `size` bytes (or null when 0).
#[no_mangle]
pub unsafe extern "C" fn pulse_sink_write(
    sink: *mut PulseSink,
    tag: u64,
    target: *const u16,
    data: *const u8,
    size: usize,
    filetime: u64,
    attributes: u32,
) -> u32 {
    let (Some(s), Some(target)) = (sink.as_ref(), wide(target)) else { return ERROR_INTERNAL_ERROR };
    if data.is_null() && size != 0 {
        return ERROR_INTERNAL_ERROR;
    }
    let bytes = if size == 0 { Vec::new() } else { std::slice::from_raw_parts(data, size).to_vec() };
    let job = sink::Job { tag, target: target.to_vec(), data: sink::Data::Whole(bytes), size: size as u64, filetime, attributes };
    match s.0.submit(job) {
        Ok(()) => 0,
        Err(()) => s.0.failure().map_or(ERROR_CANCELLED, |f| f.status),
    }
}

/// The first failure so far (0: none).
///
/// # Safety
/// `sink` from `pulse_sink_open`, not closed.
#[no_mangle]
pub unsafe extern "C" fn pulse_sink_status(sink: *const PulseSink) -> u32 {
    sink.as_ref().and_then(|s| s.0.failure()).map_or(0, |f| f.status)
}

/// Workers drop what is queued; pulse_sink_close still has to be called.
///
/// # Safety
/// `sink` from `pulse_sink_open`, not closed.
#[no_mangle]
pub unsafe extern "C" fn pulse_sink_stop(sink: *mut PulseSink) {
    if let Some(s) = sink.as_ref() {
        s.0.stop();
    }
}

/// Waits for every queued file, then frees the sink. Returns the first
/// failure's status (0: every file written).
///
/// # Safety
/// `sink` null or from `pulse_sink_open`, closed once; `outcome` null or
/// valid for one write.
#[no_mangle]
pub unsafe extern "C" fn pulse_sink_close(sink: *mut PulseSink, outcome: *mut PulseSinkOutcome) -> u32 {
    if sink.is_null() {
        return 0;
    }
    let s = Box::from_raw(sink);
    let (failure, bytes, files) = catch_unwind(AssertUnwindSafe(|| s.0.finish())).unwrap_or((
        Some(sink::Failure { status: ERROR_INTERNAL_ERROR, tag: u64::MAX }),
        0,
        0,
    ));
    let o = PulseSinkOutcome {
        status: failure.map_or(0, |f| f.status),
        reserved: 0,
        failed_tag: failure.map_or(u64::MAX, |f| f.tag),
        bytes,
        files,
    };
    let status = o.status;
    if let Some(slot) = outcome.as_mut() {
        *slot = o;
    }
    status
}

// ---- checksums -------------------------------------------------------------

#[repr(C)]
pub struct PulseChecksumItem {
    pub path: *const u16,
    pub size: u64,
    pub crc32: u32,
    pub status: u32,
    pub sha1: [u8; 20],
    pub sha256: [u8; 32],
}

/// CRC32, SHA-1 and SHA-256 of every item's file on up to `threads` workers.
/// `done` (a std::atomic<uint64_t>, may be null) counts bytes read.
/// Item status: 0 done, 1 cannot open, 2 read failed, 3 not done (cancelled).
///
/// # Safety
/// `items` points to `count` items with NUL-terminated UTF-16 paths;
/// `cancel` null or a live std::atomic<bool>.
#[no_mangle]
pub unsafe extern "C" fn pulse_checksum_files(
    items: *mut PulseChecksumItem,
    count: usize,
    threads: u32,
    cancel: *const AtomicBool,
    done: *const std::sync::atomic::AtomicU64,
) -> u32 {
    if items.is_null() && count != 0 {
        return ERROR_INTERNAL_ERROR;
    }
    let list = if count == 0 { &mut [][..] } else { std::slice::from_raw_parts_mut(items, count) };
    let mut paths = Vec::with_capacity(count);
    for item in list.iter() {
        let Some(p) = wide(item.path) else { return ERROR_INTERNAL_ERROR };
        paths.push(std::ffi::OsString::from_wide(p));
    }
    let Ok(results) = catch_unwind(AssertUnwindSafe(|| checksum::digests(&paths, threads, cancel.as_ref(), done.as_ref()))) else {
        return ERROR_INTERNAL_ERROR;
    };
    for (item, d) in list.iter_mut().zip(results) {
        item.size = d.size;
        item.crc32 = d.crc32;
        item.status = d.status;
        item.sha1 = d.sha1;
        item.sha256 = d.sha256;
    }
    0
}

#[no_mangle]
pub extern "C" fn pulse_archive_abi_version() -> u32 {
    ABI_VERSION
}

#[cfg(test)]
mod tests;

#[cfg(test)]
mod tests_tar;
