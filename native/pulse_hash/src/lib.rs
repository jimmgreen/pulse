//! pulse_hash: BLAKE3 digests of whole files (or their first bytes) for
//! Pulse's duplicate finder. Only a C ABI (include/pulse_hash.h); pulse.exe
//! links the static library.
//!
//! Workers take the next item from a shared counter and read each file front
//! to back with one buffer, so a spinning disk asked for one worker still
//! reads sequentially. Nothing here parses file contents.

use std::ffi::OsString;
use std::fs::OpenOptions;
use std::io::{ErrorKind, Read};
use std::os::windows::ffi::OsStringExt;
use std::os::windows::fs::OpenOptionsExt;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};

pub const ABI_VERSION: u32 = 1;

const FILE_SHARE_ALL: u32 = 0x1 | 0x2 | 0x4; // read | write | delete, like Pulse's own reads
const FILE_FLAG_SEQUENTIAL_SCAN: u32 = 0x0800_0000;
const ERROR_HANDLE_EOF: u32 = 38;
const ERROR_CANCELLED: u32 = 1223;
const ERROR_INTERNAL_ERROR: u32 = 1359;
const BUFFER: usize = 512 * 1024;
const MAX_WORKERS: usize = 16;

#[repr(C)]
pub struct PulseHashItem {
    pub path: *const u16,
    pub limit: u64,
    pub digest: [u8; 32],
    pub read: u64,
    pub status: u32,
}

/// The item array, shared by the workers; each index is taken by one of them.
struct Items(*mut PulseHashItem);
unsafe impl Send for Items {}
unsafe impl Sync for Items {}
impl Items {
    fn at(&self, index: usize) -> *mut PulseHashItem {
        unsafe { self.0.add(index) }
    }
}

unsafe fn wide_path(path: *const u16) -> Option<OsString> {
    if path.is_null() {
        return None;
    }
    let mut len = 0usize;
    while *path.add(len) != 0 {
        len += 1;
    }
    Some(OsString::from_wide(std::slice::from_raw_parts(path, len)))
}

fn os_error(error: &std::io::Error) -> u32 {
    error.raw_os_error().map(|code| code as u32).unwrap_or(ERROR_INTERNAL_ERROR)
}

/// One file: (digest, bytes read, status).
fn hash_file(path: &OsString, limit: u64, buffer: &mut [u8], cancel: Option<&AtomicBool>) -> ([u8; 32], u64, u32) {
    let mut file = match OpenOptions::new()
        .read(true)
        .share_mode(FILE_SHARE_ALL)
        .custom_flags(FILE_FLAG_SEQUENTIAL_SCAN)
        .open(path)
    {
        Ok(file) => file,
        Err(error) => return ([0; 32], 0, os_error(&error)),
    };
    let mut hasher = blake3::Hasher::new();
    let mut left = if limit == 0 { u64::MAX } else { limit };
    let mut read = 0u64;
    while left > 0 {
        if cancel.map_or(false, |flag| flag.load(Ordering::Relaxed)) {
            return ([0; 32], read, ERROR_CANCELLED);
        }
        let want = (buffer.len() as u64).min(left) as usize;
        match file.read(&mut buffer[..want]) {
            Ok(0) => break,
            Ok(got) => {
                hasher.update(&buffer[..got]);
                read += got as u64;
                left -= got as u64;
            }
            Err(error) if error.kind() == ErrorKind::Interrupted => continue,
            Err(error) => return ([0; 32], read, os_error(&error)),
        }
    }
    // A head shorter than the size the caller listed: the file changed.
    if limit != 0 && read < limit {
        return ([0; 32], read, ERROR_HANDLE_EOF);
    }
    (*hasher.finalize().as_bytes(), read, 0)
}

/// Safe core of `pulse_hash_files`, also used by the tests.
fn hash_all(items: &Items, count: usize, threads: u32, cancel: Option<&AtomicBool>, done: Option<&AtomicU64>) {
    let next = AtomicUsize::new(0);
    let workers = (threads.max(1) as usize).min(count).min(MAX_WORKERS);
    let work = || {
        let mut buffer = vec![0u8; BUFFER];
        loop {
            let index = next.fetch_add(1, Ordering::Relaxed);
            if index >= count {
                break;
            }
            // Each index is handed out once, so no other worker touches it.
            let item = unsafe { &mut *items.at(index) };
            let cancelled = cancel.map_or(false, |flag| flag.load(Ordering::Relaxed));
            let (digest, read, status) = if cancelled {
                ([0; 32], 0, ERROR_CANCELLED)
            } else {
                match unsafe { wide_path(item.path) } {
                    Some(path) => hash_file(&path, item.limit, &mut buffer, cancel),
                    None => ([0; 32], 0, ERROR_INTERNAL_ERROR),
                }
            };
            item.digest = digest;
            item.read = read;
            item.status = status;
            if let Some(counter) = done {
                counter.fetch_add(1, Ordering::Relaxed);
            }
        }
    };
    if workers <= 1 {
        work();
        return;
    }
    std::thread::scope(|scope| {
        for _ in 0..workers {
            scope.spawn(&work);
        }
    });
}

/// # Safety
/// `items` points to `count` initialised items whose paths stay valid for the
/// call; `cancel` is null or a live `std::atomic<bool>`, `done` null or a live
/// `std::atomic<uint64_t>`.
#[no_mangle]
pub unsafe extern "C" fn pulse_hash_files(
    items: *mut PulseHashItem,
    count: usize,
    threads: u32,
    cancel: *const AtomicBool,
    done: *const AtomicU64,
) -> u32 {
    if items.is_null() || count == 0 {
        return 0;
    }
    let shared = Items(items);
    let outcome = catch_unwind(AssertUnwindSafe(|| hash_all(&shared, count, threads, cancel.as_ref(), done.as_ref())));
    if outcome.is_ok() {
        0
    } else {
        ERROR_INTERNAL_ERROR
    }
}

#[no_mangle]
pub extern "C" fn pulse_hash_abi_version() -> u32 {
    ABI_VERSION
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Write;
    use std::os::windows::ffi::OsStrExt;
    use std::path::PathBuf;

    fn wide(path: &PathBuf) -> Vec<u16> {
        path.as_os_str().encode_wide().chain(std::iter::once(0)).collect()
    }

    fn item(path: &[u16], limit: u64) -> PulseHashItem {
        PulseHashItem { path: path.as_ptr(), limit, digest: [0; 32], read: 0, status: u32::MAX }
    }

    fn fixture(name: &str, bytes: &[u8]) -> PathBuf {
        // PULSE_HASH_TEST_DIR: a writable place when %TEMP% is not (a
        // low-integrity build tree).
        let base = std::env::var_os("PULSE_HASH_TEST_DIR").map(PathBuf::from).unwrap_or_else(std::env::temp_dir);
        let dir = base.join(format!("pulse_hash_test_{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let path = dir.join(name);
        std::fs::File::create(&path).unwrap().write_all(bytes).unwrap();
        path
    }

    #[test]
    fn whole_files_heads_and_failures() {
        let big: Vec<u8> = (0..3_000_000u32).map(|i| (i * 7 % 251) as u8).collect();
        let a = fixture("a.bin", &big);
        let b = fixture("b.bin", &big);
        let mut changed = big.clone();
        *changed.last_mut().unwrap() ^= 1;
        let c = fixture("c.bin", &changed);
        let missing = a.with_file_name("missing.bin");
        let (wa, wb, wc, wm) = (wide(&a), wide(&b), wide(&c), wide(&missing));
        let mut items = vec![
            item(&wa, 0),
            item(&wb, 0),
            item(&wc, 0),
            item(&wc, 65536),
            item(&wm, 0),
            item(&wa, 4_000_000),
        ];
        let done = AtomicU64::new(0);
        let rc = unsafe { pulse_hash_files(items.as_mut_ptr(), items.len(), 3, std::ptr::null(), &done) };
        assert_eq!(rc, 0);
        assert_eq!(done.load(Ordering::Relaxed), items.len() as u64);
        let whole = *blake3::hash(&big).as_bytes();
        assert_eq!(items[0].status, 0);
        assert_eq!(items[0].digest, whole);
        assert_eq!(items[0].read, big.len() as u64);
        assert_eq!(items[1].digest, whole);
        assert_eq!(items[2].status, 0);
        assert_ne!(items[2].digest, whole);
        assert_eq!(items[3].digest, *blake3::hash(&big[..65536]).as_bytes());
        assert_eq!(items[3].read, 65536);
        assert_eq!(items[4].status, 2); // ERROR_FILE_NOT_FOUND
        assert_eq!(items[5].status, ERROR_HANDLE_EOF);
    }

    #[test]
    fn cancelled_before_start() {
        let a = fixture("d.bin", b"0123456789");
        let wa = wide(&a);
        let mut items = vec![item(&wa, 0), item(&wa, 0)];
        let cancel = AtomicBool::new(true);
        let rc = unsafe { pulse_hash_files(items.as_mut_ptr(), items.len(), 1, &cancel, std::ptr::null()) };
        assert_eq!(rc, 0);
        assert!(items.iter().all(|it| it.status == ERROR_CANCELLED));
    }

    #[test]
    fn layout_matches_the_header() {
        assert_eq!(std::mem::size_of::<PulseHashItem>(), 64);
        assert_eq!(std::mem::offset_of!(PulseHashItem, digest), 16);
        assert_eq!(std::mem::offset_of!(PulseHashItem, read), 48);
        assert_eq!(std::mem::offset_of!(PulseHashItem, status), 56);
    }
}
