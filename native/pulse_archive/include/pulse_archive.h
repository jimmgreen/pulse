// pulse_archive.h - the C ABI of native/pulse_archive (Rust): Pulse's archive
// engine, writing ZIP archives (pulse_zip_*) and extracting them
// (pulse_unzip_*). Built and linked only when CMake finds cargo
// (PULSE_HAS_RUST_ARCHIVE=1); every caller keeps a C++ path without it.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// One member of the archive to write, in archive order.
typedef struct PulseZipEntry {
    const wchar_t* path;    // on disk, NUL-terminated (\\?\ for long paths); unused for folders
    const wchar_t* name;    // in the archive, '/' between folders, no trailing '/'
    uint64_t size;          // bytes to store (the listing's size; never more is read)
    int64_t unix_mtime;     // seconds since 1970 (UTC); < 0 leaves the extended timestamp out
    uint32_t dos_datetime;  // (date << 16) | time, local time, as ZIP headers carry it
    uint32_t flags;         // PULSE_ZIP_DIR | PULSE_ZIP_DOS_ATTRS | (Windows attributes << 16)
} PulseZipEntry;

enum {
    PULSE_ZIP_DIR = 1,        // a folder entry
    // Written as 7-Zip writes on Windows: host MS-DOS, the Windows attributes
    // (read-only, hidden, system, archive ...) from the high 16 bits of
    // `flags` as the external attributes. Without it: host Unix, mode 0644 or
    // 0755 (folders), as libarchive writes. ABI 5.
    PULSE_ZIP_DOS_ATTRS = 2,
};

typedef struct PulseZipOptions {
    uint32_t threads;       // compressing workers, 1..64
    uint32_t level;         // deflate level 1..9 (6: zlib's and libarchive's default)
    uint32_t serial_reads;  // 1: one read at a time (spinning or network disks); compression stays parallel
    uint32_t memory_mib;    // bytes of pieces in flight (read, deflated, not yet written); 0: automatic
} PulseZipOptions;

typedef struct PulseZipOutcome {
    uint32_t status;        // 0, a Win32 error code, 1223 cancelled, 1359 internal failure
    uint32_t failed_entry;  // index of the entry that failed; 0xFFFFFFFF: the archive file itself
    uint64_t bytes_in;      // bytes read from the sources
    uint64_t bytes_out;     // size of the archive
    uint64_t files;         // file entries written
} PulseZipOutcome;

// Called from the calling thread after each piece is written: bytes stored so
// far and the total of the entries' sizes.
typedef void (*PulseZipProgress)(void* context, uint64_t done, uint64_t total);

// Writes a ZIP (deflate or stored per entry, ZIP64 when needed, UTF-8 names)
// to `out_path`, created hidden and replaced if it exists. Files are cut into
// pieces that the workers read and deflate in parallel; the calling thread
// writes them in order. `cancel` is a const std::atomic<bool>* or null. On any
// failure the partial file is left for the caller to delete. Returns
// outcome->status.
uint32_t pulse_zip_create(const wchar_t* out_path, const PulseZipEntry* entries, size_t count,
                          const PulseZipOptions* options, const void* cancel,
                          PulseZipProgress progress, void* context, PulseZipOutcome* outcome);

// ---- Reading ZIP archives -------------------------------------------------
// The central directory is read once by pulse_unzip_open; the caller lists
// the entries, sanitizes their names and picks every target path (nothing in
// an archive name ever reaches the file system here), then
// pulse_unzip_extract inflates the chosen entries on several workers.
// Stored and deflate entries without encryption are supported
// (PULSE_UNZIP_SUPPORTED); everything else is left to another reader.

typedef struct PulseUnzip PulseUnzip;

enum {
    PULSE_UNZIP_DIR = 1,        // a folder entry
    PULSE_UNZIP_UTF8 = 2,       // the name is UTF-8 (flag bit 11 or the Info-ZIP Unicode path field)
    PULSE_UNZIP_ENCRYPTED = 4,
    PULSE_UNZIP_SUPPORTED = 8,  // stored or deflate, not encrypted
};

typedef struct PulseUnzipEntry {
    const uint8_t* name;      // raw bytes as stored (not NUL-terminated); valid until pulse_unzip_close
    uint32_t name_len;
    uint32_t flags;           // PULSE_UNZIP_*
    uint16_t method;          // 0 stored, 8 deflate, ...
    uint16_t made_by;         // high byte: host system (0 MS-DOS, 3 Unix, 10 NTFS ...)
    uint32_t dos_datetime;    // (date << 16) | time, local time
    uint32_t external_attrs;  // Unix mode in the high 16 bits when made_by >> 8 == 3
    uint32_t reserved;
    uint64_t filetime;        // last write (FILETIME ticks) from the NTFS / Unix time extras; 0: use dos_datetime
    uint64_t size;            // uncompressed, as listed; extraction never writes more
    uint64_t compressed;
} PulseUnzipEntry;

typedef struct PulseUnzipJob {
    size_t entry;             // index of a supported file entry
    const wchar_t* target;    // full path to create (CREATE_NEW: never replaces), NUL-terminated
    uint64_t filetime;        // last-write time to set, FILETIME ticks; 0: leave it
} PulseUnzipJob;

enum {
    PULSE_UNZIP_FAIL_NONE = 0,
    PULSE_UNZIP_FAIL_READ = 1,         // reading the archive
    PULSE_UNZIP_FAIL_WRITE = 2,        // creating or writing a target
    PULSE_UNZIP_FAIL_DATA = 3,         // damaged data, CRC or size mismatch
    PULSE_UNZIP_FAIL_CANCELLED = 4,
    PULSE_UNZIP_FAIL_UNSUPPORTED = 5,  // a job named an unsupported or folder entry
};

typedef struct PulseUnzipOutcome {
    uint32_t status;          // 0, a Win32 error code (13: damaged data, 1223: cancelled)
    uint32_t failed_job;      // index into the jobs; 0xFFFFFFFF: none
    uint32_t kind;            // PULSE_UNZIP_FAIL_*
    uint32_t reserved;
    uint64_t bytes;           // bytes written by finished jobs
    uint64_t files;           // finished jobs
} PulseUnzipOutcome;

// 0 and *archive set, or a Win32 error code: 13 when it is not a ZIP (or a
// damaged one), 50 for split archives.
uint32_t pulse_unzip_open(const wchar_t* path, PulseUnzip** archive);
size_t pulse_unzip_count(const PulseUnzip* archive);
uint32_t pulse_unzip_entry(const PulseUnzip* archive, size_t index, PulseUnzipEntry* entry);
// Extracts every job on up to `threads` workers (largest first); `cancel` is
// a const std::atomic<bool>*, `progress` two std::atomic<uint64_t> (bytes
// written, files finished) to poll meanwhile; both may be null. Stops at the first failure: that job's target is
// deleted, finished ones stay. Returns outcome->status.
uint32_t pulse_unzip_extract(const PulseUnzip* archive, const PulseUnzipJob* jobs, size_t count, uint32_t threads,
                             const void* cancel, void* progress, PulseUnzipOutcome* outcome);
void pulse_unzip_close(PulseUnzip* archive);

// Bumped whenever a struct or a function above changes.
uint32_t pulse_archive_abi_version(void);

#ifdef __cplusplus
}
#endif
