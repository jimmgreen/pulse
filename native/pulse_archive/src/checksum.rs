//! CRC32, SHA-1 and SHA-256 of whole files for the 7-Zip extension's
//! checksum command: several files at once, and inside a big file the three
//! digests on three threads (CRC32 with PCLMULQDQ, the SHA pair with the CPU's
//! SHA instructions where there are some).

use std::ffi::OsString;
use std::fs::{File, OpenOptions};
use std::io::{ErrorKind, Read};
use std::os::windows::fs::OpenOptionsExt;
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::mpsc::sync_channel;
use std::sync::Arc;

use sha1::Digest;

const FILE_SHARE_READ_WRITE: u32 = 0x1 | 0x2;
const FILE_FLAG_SEQUENTIAL_SCAN: u32 = 0x0800_0000;
const CHUNK: usize = 1 << 20;
/// Files from this size on get their three digests on three threads.
const SPLIT_FROM: u64 = 4 << 20;
const MAX_THREADS: u32 = 64;

pub const STATUS_OK: u32 = 0;
pub const STATUS_OPEN: u32 = 1;
pub const STATUS_READ: u32 = 2;
pub const STATUS_CANCELLED: u32 = 3;

#[derive(Default, Clone)]
pub struct Digests {
    pub size: u64,
    pub crc32: u32,
    pub sha1: [u8; 20],
    pub sha256: [u8; 32],
    pub status: u32,
}

fn open(path: &OsString) -> std::io::Result<File> {
    OpenOptions::new()
        .read(true)
        .share_mode(FILE_SHARE_READ_WRITE)
        .custom_flags(FILE_FLAG_SEQUENTIAL_SCAN)
        .open(path)
}

fn read_some(file: &mut File, buf: &mut [u8]) -> std::io::Result<usize> {
    let mut got = 0;
    while got < buf.len() {
        match file.read(&mut buf[got..]) {
            Ok(0) => break,
            Ok(n) => got += n,
            Err(e) if e.kind() == ErrorKind::Interrupted => continue,
            Err(e) => return Err(e),
        }
    }
    Ok(got)
}

fn cancelled(cancel: Option<&AtomicBool>) -> bool {
    cancel.is_some_and(|c| c.load(Ordering::Relaxed))
}

pub fn file_digests(path: &OsString, cancel: Option<&AtomicBool>, done: Option<&AtomicU64>) -> Digests {
    let mut d = Digests::default();
    let mut file = match open(path) {
        Ok(f) => f,
        Err(_) => {
            d.status = STATUS_OPEN;
            return d;
        }
    };
    let len = file.metadata().map(|m| m.len()).unwrap_or(0);
    let count = |n: usize| {
        if let Some(c) = done {
            c.fetch_add(n as u64, Ordering::Relaxed);
        }
    };
    let mut crc = crc32fast::Hasher::new();
    if len < SPLIT_FROM {
        let mut sha1 = sha1::Sha1::new();
        let mut sha256 = sha2::Sha256::new();
        let mut buf = vec![0u8; CHUNK.min(len as usize + 1).max(4096)];
        loop {
            if cancelled(cancel) {
                d.status = STATUS_CANCELLED;
                return d;
            }
            let n = match read_some(&mut file, &mut buf) {
                Ok(n) => n,
                Err(_) => {
                    d.status = STATUS_READ;
                    return d;
                }
            };
            if n == 0 {
                break;
            }
            crc.update(&buf[..n]);
            sha1.update(&buf[..n]);
            sha256.update(&buf[..n]);
            d.size += n as u64;
            count(n);
        }
        d.crc32 = crc.finalize();
        d.sha1 = sha1.finalize().into();
        d.sha256 = sha256.finalize().into();
        return d;
    }
    // Big file: this thread reads and does the CRC; one thread per SHA.
    let mut status = STATUS_OK;
    let (sha1, sha256) = std::thread::scope(|s| {
        let (tx1, rx1) = sync_channel::<Arc<Vec<u8>>>(4);
        let (tx2, rx2) = sync_channel::<Arc<Vec<u8>>>(4);
        let h1 = s.spawn(move || {
            let mut h = sha1::Sha1::new();
            while let Ok(chunk) = rx1.recv() {
                h.update(&chunk[..]);
            }
            let out: [u8; 20] = h.finalize().into();
            out
        });
        let h2 = s.spawn(move || {
            let mut h = sha2::Sha256::new();
            while let Ok(chunk) = rx2.recv() {
                h.update(&chunk[..]);
            }
            let out: [u8; 32] = h.finalize().into();
            out
        });
        loop {
            if cancelled(cancel) {
                status = STATUS_CANCELLED;
                break;
            }
            let mut buf = vec![0u8; CHUNK];
            let n = match read_some(&mut file, &mut buf) {
                Ok(n) => n,
                Err(_) => {
                    status = STATUS_READ;
                    break;
                }
            };
            if n == 0 {
                break;
            }
            buf.truncate(n);
            crc.update(&buf);
            d.size += n as u64;
            let chunk = Arc::new(buf);
            if tx1.send(Arc::clone(&chunk)).is_err() || tx2.send(chunk).is_err() {
                status = STATUS_READ;
                break;
            }
            count(n);
        }
        drop(tx1);
        drop(tx2);
        (h1.join().unwrap_or([0; 20]), h2.join().unwrap_or([0; 32]))
    });
    d.status = status;
    if status == STATUS_OK {
        d.crc32 = crc.finalize();
        d.sha1 = sha1;
        d.sha256 = sha256;
    }
    d
}

/// Digests of every path on up to `threads` workers (1: one file at a time,
/// for spinning and network disks). `done` counts bytes read.
pub fn digests(paths: &[OsString], threads: u32, cancel: Option<&AtomicBool>, done: Option<&AtomicU64>) -> Vec<Digests> {
    let results: Vec<std::sync::Mutex<Digests>> = paths.iter().map(|_| std::sync::Mutex::new(Digests::default())).collect();
    for r in &results {
        r.lock().unwrap_or_else(|p| p.into_inner()).status = STATUS_CANCELLED;
    }
    let next = AtomicUsize::new(0);
    let workers = (threads.clamp(1, MAX_THREADS) as usize).min(paths.len().max(1));
    let work = || loop {
        let i = next.fetch_add(1, Ordering::Relaxed);
        if i >= paths.len() || cancelled(cancel) {
            return;
        }
        let d = file_digests(&paths[i], cancel, done);
        *results[i].lock().unwrap_or_else(|p| p.into_inner()) = d;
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
    results.into_iter().map(|m| m.into_inner().unwrap_or_else(|p| p.into_inner())).collect()
}
