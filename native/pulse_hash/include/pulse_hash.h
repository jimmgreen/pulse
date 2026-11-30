// pulse_hash.h - the C ABI of native/pulse_hash (Rust): BLAKE3 digests of
// whole files or their first bytes, read by a few worker threads.
// Built and linked only when CMake finds cargo (PULSE_HAS_RUST_HASH=1).
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PulseHashItem {
    const wchar_t* path;  // in: NUL-terminated (long paths need the \\?\ prefix)
    uint64_t limit;       // in: bytes from the start to hash; 0 = the whole file
    uint8_t digest[32];   // out: BLAKE3 of what was read
    uint64_t read;        // out: bytes read
    uint32_t status;      // out: 0, a Win32 error code, 1223 cancelled, 38 shorter than `limit`
} PulseHashItem;

// Hashes every item on up to `threads` workers (1: one file at a time, for
// spinning and network disks). `cancel` is a const std::atomic<bool>* and
// `done` a std::atomic<uint64_t>* bumped once per finished item; both may be
// null. Returns 0, or 1359 when the library failed internally (no item is
// then trustworthy).
uint32_t pulse_hash_files(PulseHashItem* items, size_t count, uint32_t threads,
                          const void* cancel, void* done);

// Bumped whenever PulseHashItem or the functions above change.
uint32_t pulse_hash_abi_version(void);

#ifdef __cplusplus
}
#endif
