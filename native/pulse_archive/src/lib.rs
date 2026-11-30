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

mod unzip;
mod zip;

use std::ffi::c_void;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::atomic::AtomicBool;

pub use zip::{Entry, Options, Outcome};

pub const ABI_VERSION: u32 = 5;

pub(crate) const ERROR_CANCELLED: u32 = 1223;
pub(crate) const ERROR_INTERNAL_ERROR: u32 = 1359;
pub(crate) const NO_ENTRY: u32 = u32::MAX;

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
    *out = PulseUnzipEntry {
        name: m.name.as_ptr(),
        name_len: m.name.len() as u32,
        flags: m.flags,
        method: m.method,
        made_by: m.made_by,
        dos_datetime: m.dos,
        external_attrs: m.external,
        reserved: 0,
        filetime: m.filetime,
        size: m.size,
        compressed: m.compressed,
    };
    0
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

#[no_mangle]
pub extern "C" fn pulse_archive_abi_version() -> u32 {
    ABI_VERSION
}

#[cfg(test)]
mod tests;
