//! pulse_archive: Pulse's archive engine. Only a C ABI
//! (include/pulse_archive.h); pulse.exe links the static library.
//!
//! First piece: writing ZIP archives with every core. libarchive's writer
//! deflates one entry after another on one thread; here each file is cut into
//! 1 MiB pieces that worker threads read and deflate independently (pigz's
//! scheme: every piece but the last ends on a sync flush, so the pieces join
//! into one valid deflate stream, and each is primed with the 32 KiB before it
//! so the ratio barely moves). The calling thread writes the pieces in order.

mod zip;

use std::ffi::c_void;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::atomic::AtomicBool;

pub use zip::{Entry, Options, Outcome};

pub const ABI_VERSION: u32 = 2;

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
    pub is_dir: u32,
}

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
            let path = if e.is_dir != 0 { None } else { wide(e.path) };
            if e.is_dir == 0 && path.is_none() {
                return fail(ERROR_INTERNAL_ERROR);
            }
            list.push(Entry::new(path, name, e.size, e.unix_mtime, e.dos_datetime, e.is_dir != 0));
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

#[no_mangle]
pub extern "C" fn pulse_archive_abi_version() -> u32 {
    ABI_VERSION
}

#[cfg(test)]
mod tests;
