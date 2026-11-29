// pulse_archive.h - the C ABI of native/pulse_archive (Rust): Pulse's archive
// engine. Built and linked only when CMake finds cargo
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
    uint32_t is_dir;        // 1: a folder entry
} PulseZipEntry;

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

// Bumped whenever a struct or a function above changes.
uint32_t pulse_archive_abi_version(void);

#ifdef __cplusplus
}
#endif
