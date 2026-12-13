// pulse_archive.h - the C ABI of native/pulse_archive (Rust): Pulse's archive
// engine, writing ZIP archives (pulse_zip_*) and extracting them
// (pulse_unzip_*), tar and tar.gz both ways (pulse_tar_*), a parallel file
// writer for other extractors (pulse_sink_*) and file checksums
// (pulse_checksum_files). Built and linked only when CMake finds cargo
// (PULSE_HAS_RUST_ARCHIVE=1); every caller keeps a C++ path without it.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Decode exactly one zlib stream into a separate caller-owned buffer.
// Returns 1 only if the checksum and both lengths match, otherwise 0.
uint32_t pulse_zlib_decode_exact(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len);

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

// ABI 7: visit a caller-owned window of central-directory bytes. Each entry
// and its name are borrowed for that synchronous callback only. Return nonzero
// to continue or zero to stop; never throw across the callback boundary.
typedef uint32_t (*PulseUnzipVisit)(void* context, const PulseUnzipEntry* entry);
enum {
    PULSE_UNZIP_VISIT_OK = 0,      // exact end of the supplied window
    PULSE_UNZIP_VISIT_MORE = 1,    // retry unconsumed tail with more bytes
    PULSE_UNZIP_VISIT_STOP = 2,    // max_entries reached or callback stopped
    PULSE_UNZIP_VISIT_INVALID = 13 // malformed record; do not retry that tail
};
// No I/O or retained state. *consumed counts complete records' bytes on
// every result, including the record that stopped the callback. STOP takes
// precedence over OK. Invalid arguments return 87; internal errors 1359.
uint32_t pulse_unzip_visit_central(const uint8_t* data, size_t length, size_t max_entries,
                                  PulseUnzipVisit visit, void* context, size_t* consumed);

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

// ABI 8: seek directly to one supported member in the opened archive and stream
// its uncompressed bytes to `write` in memory without staging files on disk.
// Return nonzero from `write` to continue or zero to stop (`ERROR_CANCELLED`).
// If `allow_prefix` is nonzero and uncompressed data exceeds `max_bytes`, the
// first `max_bytes` bytes are emitted, `*truncated` (when non-null) is set to 1,
// and 0 is returned without validating the full-member CRC. When `allow_prefix`
// is zero and the member exceeds `max_bytes`, returns `ERROR_INSUFFICIENT_BUFFER` (122).
typedef uint32_t (*PulseUnzipWrite)(void* context, const uint8_t* data, size_t len);
uint32_t pulse_unzip_read_member(const PulseUnzip* archive, size_t index, size_t max_bytes, uint32_t allow_prefix,
                                 PulseUnzipWrite write, void* context, uint32_t* truncated);

// Stateful streaming reader over a single supported ZIP member (incremental chunks).
typedef struct PulseUnzipStream PulseUnzipStream;
uint32_t pulse_unzip_stream_open(const PulseUnzip* archive, size_t index, PulseUnzipStream** stream);
uint32_t pulse_unzip_stream_read(PulseUnzipStream* stream, uint8_t* buffer, size_t capacity, size_t* bytes_read);
// Release the file handle. Callers must check the archive identity before the next read.
void pulse_unzip_stream_pause(PulseUnzipStream* stream);
void pulse_unzip_stream_close(PulseUnzipStream* stream);

// ---- tar and tar.gz (ABI 6) ------------------------------------------------
// pulse_tar_extract reads the archive once, front to back (gzip-compressed
// when it starts with the gzip magic), and shows every entry to `visit` on
// the calling thread, in archive order. The caller sanitizes the name and
// answers: skip it, write the file to a target it chose (created new by one
// of the writer threads, never replacing anything), or stop. Folders and
// links are the caller's to make or skip. POSIX ustar and GNU headers, pax
// path / linkpath / size / mtime and GNU long names are read; anything else
// (v7 headers, sparse, devices, pax global headers ...) ends with
// PULSE_TAR_FAIL_UNSUPPORTED, damage with PULSE_TAR_FAIL_DATA, before or
// after files were written: the caller then clears its folder.

enum {
    PULSE_TAR_DIR = 1,    // a folder (type '5', or a file type with a trailing '/')
    PULSE_TAR_MTIME = 2,  // mtime / mtime_ns are set (header time not 0, or a pax mtime)
};

typedef struct PulseTarEntry {
    const uint8_t* name;  // as stored (pax path, GNU long name or ustar prefix/name), not NUL-terminated
    uint32_t name_len;
    uint32_t typeflag;    // the header's type byte: '0' (or 0, '7') file, '5' folder, '1' hard link, '2' symlink
    const uint8_t* link;  // link target as stored
    uint32_t link_len;
    uint32_t flags;       // PULSE_TAR_*
    uint64_t size;        // bytes of the file
    int64_t mtime;        // seconds since 1970, UTC
    uint32_t mtime_ns;
    uint32_t mode;        // permission bits
    uint64_t index;       // 0, 1, 2 ... in archive order
} PulseTarEntry;

enum { PULSE_TAR_SKIP = 0, PULSE_TAR_WRITE = 1, PULSE_TAR_STOP = 2 };

typedef struct PulseTarAction {
    const wchar_t* target;  // PULSE_TAR_WRITE: full path, NUL-terminated; must stay valid until visit is called again
    uint64_t filetime;      // last-write time to set, FILETIME ticks; 0: leave it
    uint32_t attributes;    // Windows attributes set after closing; 0: none
    uint32_t stop_status;   // PULSE_TAR_STOP: the status reported
} PulseTarAction;

// Returns PULSE_TAR_SKIP, PULSE_TAR_WRITE or PULSE_TAR_STOP.
typedef uint32_t (*PulseTarVisit)(void* context, const PulseTarEntry* entry, PulseTarAction* action);

enum {
    PULSE_TAR_FAIL_NONE = 0,
    PULSE_TAR_FAIL_READ = 1,         // reading the archive
    PULSE_TAR_FAIL_WRITE = 2,        // creating or writing a target
    PULSE_TAR_FAIL_DATA = 3,         // damaged (checksum, truncated, gzip CRC)
    PULSE_TAR_FAIL_CANCELLED = 4,
    PULSE_TAR_FAIL_UNSUPPORTED = 5,  // not a tar this reader takes
    PULSE_TAR_FAIL_STOPPED = 6,      // visit answered PULSE_TAR_STOP
};

typedef struct PulseTarOutcome {
    uint32_t status;        // 0, a Win32 error code (13 damaged, 50 unsupported, 1223 cancelled) or visit's stop_status
    uint32_t kind;          // PULSE_TAR_FAIL_*
    uint64_t failed_entry;  // index of the entry it failed at; UINT64_MAX: none
    uint64_t bytes;         // bytes written
    uint64_t files;         // files written
    uint64_t entries;       // entries shown to visit
} PulseTarOutcome;

// Three counters to poll while it runs.
typedef struct PulseTarProgress {
    uint64_t input;  // std::atomic<uint64_t>: bytes of the archive file read
    uint64_t bytes;  // bytes written
    uint64_t files;  // files written
} PulseTarProgress;

uint32_t pulse_tar_extract(const wchar_t* path, uint32_t threads, const void* cancel, void* progress,
                           PulseTarVisit visit, void* context, PulseTarOutcome* outcome);

typedef struct PulseTarOptions {
    uint32_t threads;       // reading (and deflating) workers, 1..64
    uint32_t level;         // 0: plain tar; 1..9: tar.gz at that deflate level
    uint32_t serial_reads;  // 1: one read at a time (spinning or network disks)
    uint32_t memory_mib;    // bytes in flight; 0: automatic
} PulseTarOptions;

// Writes a GNU tar (UTF-8 names, long-name records, base-256 when octal
// cannot hold a size or time), gzip-compressed at level 1..9, to `out_path`,
// created hidden and replaced if it exists. Entries as for pulse_zip_create:
// `unix_mtime` is signed seconds, `dos_datetime` unused; PULSE_ZIP_DOS_ATTRS
// with the read-only bit gives a read-only mode (0444 / 0555), else 0644 /
// 0755. Returns outcome->status (38 when a file shrank since it was listed).
uint32_t pulse_tar_create(const wchar_t* out_path, const PulseZipEntry* entries, size_t count,
                          const PulseTarOptions* options, const void* cancel,
                          PulseZipProgress progress, void* context, PulseZipOutcome* outcome);

// ---- the parallel file writer (ABI 6) ---------------------------------------
// For extractors that produce files one after another on one thread (7-Zip's
// formats): each file handed over is created new, written, given its time
// and attributes and closed by one of `threads` workers.

typedef struct PulseSink PulseSink;

typedef struct PulseSinkOutcome {
    uint32_t status;      // the first failure (0: every file written)
    uint32_t reserved;
    uint64_t failed_tag;  // that file's tag; UINT64_MAX: none
    uint64_t bytes;
    uint64_t files;
} PulseSinkOutcome;

// Null when it cannot start. `queue` files may wait (pulse_sink_write blocks beyond).
PulseSink* pulse_sink_open(uint32_t threads, uint32_t queue);
// Copies `size` bytes and queues the file. 0, or the first failure's status
// (1223 once stopped): the file was then not taken.
uint32_t pulse_sink_write(PulseSink* sink, uint64_t tag, const wchar_t* target, const uint8_t* data, size_t size,
                          uint64_t filetime, uint32_t attributes);
uint32_t pulse_sink_status(const PulseSink* sink);
// Queued files are dropped; pulse_sink_close is still needed.
void pulse_sink_stop(PulseSink* sink);
// Waits for every queued file and frees the sink; returns outcome->status.
uint32_t pulse_sink_close(PulseSink* sink, PulseSinkOutcome* outcome);

// ---- checksums (ABI 6) ------------------------------------------------------

enum {
    PULSE_CHECKSUM_OK = 0,
    PULSE_CHECKSUM_OPEN = 1,       // cannot open
    PULSE_CHECKSUM_READ = 2,       // read failed
    PULSE_CHECKSUM_CANCELLED = 3,  // not done
};

typedef struct PulseChecksumItem {
    const wchar_t* path;  // in: NUL-terminated (\\?\ for long paths)
    uint64_t size;        // out: bytes read
    uint32_t crc32;       // out
    uint32_t status;      // out: PULSE_CHECKSUM_*
    uint8_t sha1[20];     // out
    uint8_t sha256[32];   // out
} PulseChecksumItem;

// CRC32, SHA-1 and SHA-256 of every item's file on up to `threads` workers
// (1: one file at a time); a big file gets the three on three threads.
// `cancel` a const std::atomic<bool>*, `done` a std::atomic<uint64_t>*
// counting bytes read; both may be null. Returns 0, or 1359 (nothing valid).
uint32_t pulse_checksum_files(PulseChecksumItem* items, size_t count, uint32_t threads, const void* cancel, void* done);

// Bumped whenever a struct or a function above changes.
uint32_t pulse_archive_abi_version(void);

#ifdef __cplusplus
}
#endif
