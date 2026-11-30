//! The parallel file writer: extracted files handed over whole (small ones)
//! or streamed in pieces (big ones), each created new by one of a few worker
//! threads, its last-write time and attributes set, then closed.
//!
//! Creating and closing a file costs about a millisecond on Windows (the
//! antivirus looks at every new file as it closes), far more than writing a
//! small one; one thread doing that for each file of a source tree is what
//! made extraction slow. Several workers hide it.
//!
//! A target is always created new (never replacing anything); a failed one is
//! deleted. The first failure stops the workers; the rest of the queue is
//! dropped unwritten.

use std::ffi::OsString;
use std::fs::OpenOptions;
use std::io::{self, Write};
use std::os::windows::ffi::OsStringExt;
use std::os::windows::fs::OpenOptionsExt;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::mpsc::{sync_channel, Receiver, SyncSender};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;
use std::time::{Duration, UNIX_EPOCH};

use crate::{ERROR_CANCELLED, ERROR_INTERNAL_ERROR};

const FILE_SHARE_ALL: u32 = 0x1 | 0x2 | 0x4;
/// 100 ns ticks from 1601 to 1970.
const EPOCH_TICKS: u64 = 116_444_736_000_000_000;
/// ERROR_HANDLE_EOF: a streamed file ended before its size.
pub const ERROR_HANDLE_EOF: u32 = 38;
const MAX_THREADS: u32 = 64;

#[link(name = "kernel32")]
extern "system" {
    fn SetFileAttributesW(name: *const u16, attributes: u32) -> i32;
}

pub enum Data {
    Whole(Vec<u8>),
    /// Pieces in order; the sender hangs up after the last one.
    Stream(Receiver<Vec<u8>>),
}

pub struct Job {
    /// Index the caller gave the file (reported back on failure).
    pub tag: u64,
    /// Full path, no NUL.
    pub target: Vec<u16>,
    pub data: Data,
    /// Bytes the file must end up with.
    pub size: u64,
    /// Last-write time, FILETIME ticks; 0: leave it.
    pub filetime: u64,
    /// Windows attributes set once the file is closed; 0: none.
    pub attributes: u32,
}

#[derive(Clone, Copy, Debug)]
pub struct Failure {
    pub status: u32,
    pub tag: u64,
}

#[derive(Default)]
struct State {
    stop: AtomicBool,
    failure: Mutex<Option<Failure>>,
    bytes: AtomicU64,
    files: AtomicU64,
}

impl State {
    fn fail(&self, f: Failure) {
        self.stop.store(true, Ordering::Relaxed);
        let mut slot = self.failure.lock().unwrap_or_else(|p| p.into_inner());
        if slot.is_none() {
            *slot = Some(f);
        }
    }
}

pub struct Sink {
    tx: Option<SyncSender<Job>>,
    workers: Vec<JoinHandle<()>>,
    state: Arc<State>,
}

fn os_error(error: &io::Error) -> u32 {
    error.raw_os_error().map(|code| code as u32).unwrap_or(ERROR_INTERNAL_ERROR)
}

fn write_one(job: Job, state: &State) -> Result<u64, u32> {
    let path = OsString::from_wide(&job.target);
    let mut out = OpenOptions::new()
        .write(true)
        .create_new(true)
        .share_mode(FILE_SHARE_ALL & !0x2)
        .open(&path)
        .map_err(|e| os_error(&e))?;
    let result = (|| -> Result<u64, u32> {
        let mut written = 0u64;
        match job.data {
            Data::Whole(bytes) => {
                if bytes.len() as u64 != job.size {
                    return Err(ERROR_INTERNAL_ERROR);
                }
                out.write_all(&bytes).map_err(|e| os_error(&e))?;
                written = bytes.len() as u64;
                state.bytes.fetch_add(written, Ordering::Relaxed);
            }
            Data::Stream(rx) => {
                while let Ok(piece) = rx.recv() {
                    if state.stop.load(Ordering::Relaxed) {
                        return Err(ERROR_CANCELLED);
                    }
                    if written + piece.len() as u64 > job.size {
                        return Err(ERROR_INTERNAL_ERROR);
                    }
                    out.write_all(&piece).map_err(|e| os_error(&e))?;
                    written += piece.len() as u64;
                    state.bytes.fetch_add(piece.len() as u64, Ordering::Relaxed);
                }
                if written != job.size {
                    return Err(ERROR_HANDLE_EOF);
                }
            }
        }
        // Any time from 1601 on, 1970 itself and before included (7-Zip stamps a
        // tar entry whose header time is 0 with 1970-01-01); 0 leaves it.
        if job.filetime != 0 {
            let t = if job.filetime >= EPOCH_TICKS {
                UNIX_EPOCH.checked_add(Duration::from_nanos((job.filetime - EPOCH_TICKS).saturating_mul(100)))
            } else {
                UNIX_EPOCH.checked_sub(Duration::from_nanos((EPOCH_TICKS - job.filetime).saturating_mul(100)))
            };
            if let Some(t) = t {
                let _ = out.set_modified(t);
            }
        }
        Ok(written)
    })();
    drop(out);
    match result {
        Ok(n) => {
            if job.attributes != 0 {
                let mut name = job.target.clone();
                name.push(0);
                // SAFETY: `name` is a NUL-terminated UTF-16 string that outlives the call.
                unsafe { SetFileAttributesW(name.as_ptr(), job.attributes) };
            }
            Ok(n)
        }
        Err(e) => {
            let _ = std::fs::remove_file(&path);
            Err(e)
        }
    }
}

impl Sink {
    /// `threads` workers; `queue` jobs may wait for them (submit blocks beyond).
    pub fn new(threads: u32, queue: usize) -> Sink {
        let (tx, rx) = sync_channel::<Job>(queue.max(1));
        let rx = Arc::new(Mutex::new(rx));
        let state = Arc::new(State::default());
        let workers = (0..threads.clamp(1, MAX_THREADS))
            .map(|_| {
                let rx = Arc::clone(&rx);
                let state = Arc::clone(&state);
                std::thread::spawn(move || loop {
                    let job = {
                        let r = rx.lock().unwrap_or_else(|p| p.into_inner());
                        match r.recv() {
                            Ok(j) => j,
                            Err(_) => return,
                        }
                    };
                    if state.stop.load(Ordering::Relaxed) {
                        continue; // dropped: a streamed one's sender sees the hang-up
                    }
                    let tag = job.tag;
                    match catch_unwind(AssertUnwindSafe(|| write_one(job, &state))).unwrap_or(Err(ERROR_INTERNAL_ERROR)) {
                        Ok(_) => {
                            state.files.fetch_add(1, Ordering::Relaxed);
                        }
                        Err(status) => state.fail(Failure { status, tag }),
                    }
                })
            })
            .collect();
        Sink { tx: Some(tx), workers, state }
    }

    /// Queues a file; blocks while the queue is full. Err: the sink stopped
    /// (a failure, or `stop`); the job was not taken.
    pub fn submit(&self, job: Job) -> Result<(), ()> {
        if self.state.stop.load(Ordering::Relaxed) {
            return Err(());
        }
        match &self.tx {
            Some(tx) => tx.send(job).map_err(|_| ()),
            None => Err(()),
        }
    }

    pub fn failure(&self) -> Option<Failure> {
        *self.state.failure.lock().unwrap_or_else(|p| p.into_inner())
    }

    pub fn stopped(&self) -> bool {
        self.state.stop.load(Ordering::Relaxed)
    }

    /// Workers drop what is queued and stop after their current file.
    pub fn stop(&self) {
        self.state.stop.store(true, Ordering::Relaxed);
    }

    pub fn bytes(&self) -> u64 {
        self.state.bytes.load(Ordering::Relaxed)
    }

    pub fn files(&self) -> u64 {
        self.state.files.load(Ordering::Relaxed)
    }

    fn join(&mut self) {
        self.tx = None;
        for w in self.workers.drain(..) {
            let _ = w.join();
        }
    }

    /// Waits for every queued file; the first failure, bytes and files written.
    pub fn finish(mut self) -> (Option<Failure>, u64, u64) {
        self.join();
        (self.failure(), self.bytes(), self.files())
    }
}

impl Drop for Sink {
    fn drop(&mut self) {
        if !self.workers.is_empty() {
            // Not finished (the caller gave up): nothing more is written.
            self.stop();
            self.join();
        }
    }
}
