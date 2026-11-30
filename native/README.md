# native/ — Rust components

Small Rust libraries that Pulse links where Rust pays off: code that reads or
parses data in bulk, or keeps every core busy, and is easy to get wrong in
C++. The UI, the Shell integration and everything COM stay in C++.

Layout: one Cargo workspace (`Cargo.toml`, one `Cargo.lock`, one release
profile). Each component is a plain library crate with its C header in
`include/`; `pulse_native` is the single static library that `pulse.exe` and
the benches link, because two Rust static libraries in one link would each
bring their own copy of the Rust standard library.

Rules:

- Optional. CMake builds `pulse_native` only when it finds `cargo`
  (`-DPULSE_RUST=OFF` turns it off). Every caller keeps a C++ path, and a
  target that links a component (`pulse_hash`, `pulse_archive`, ...) gets
  `PULSE_HAS_RUST_<NAME>=1` plus `add_dependencies(<target> pulse_native_cargo)`.
- C ABI only: one header per crate, `#[repr(C)]` structs with a layout test,
  no Rust panic crosses the boundary (`catch_unwind`).
- Static CRT like `pulse.exe` (`.cargo/config.toml`), `Cargo.lock` committed,
  built with `--locked` into the CMake build tree (`rust-target/`). The 7-Zip
  extension (`extensions/7zip`, dynamic CRT) builds its own `pulse_native`
  with `RUSTFLAGS=-Ctarget-feature=-crt-static` (`-DPULSE_7ZIP_RUST=OFF`
  leaves it out).
- Few dependencies; each one named in the crate's description of why.
- Code that parses untrusted file formats (archives, images, documents) goes
  in a helper process rather than in `pulse.exe`. Writing an archive from the
  user's own files parses nothing and runs in `pulse.exe`. The ZIP reader
  (`unzip.rs`) is the one exception so far: it takes over from libarchive,
  which already parsed in `pulse.exe`, and it is safe Rust
  (`#![forbid(unsafe_code)]`) with every size in the archive checked before
  use. The user's 解压 runs it in the 7-Zip extension's sandboxed worker.
- A component replaces a C++ path only with a benchmark that shows it is
  faster and gives the same result, and a run-time switch back.

| Crate | Used by | What |
|---|---|---|
| `pulse_hash` | `src/app/ai_dup_scan.cpp` (查找重复文件, AI `file.find_duplicates`) | BLAKE3 digests of whole files and of their first 64 KB on a few reader threads (one on spinning or network disks) |
| `pulse_archive` | `src/app/zip_compress.cpp` (压缩, the shelf's zip, AI `file.zip`) | ZIP writer: files cut into 1 MiB pieces deflated on every core (zlib-rs, pigz's sync-flush joins, each piece primed with the 32 KB before it), data that deflate cannot shrink stored, ZIP64 when needed. ZIP reader: `src/app/ai_archive_tools.cpp` (`ExtractArchive`, AI `extract_archive`): the central directory read once, stored and deflate members inflated on up to 8 workers straight into targets the C++ side named and created new; CRC and listed size enforced. The same reader does 解压 of ZIP archives in `extensions/7zip/engine.cpp` (inside `pulse_7zip_worker.exe`), with 7-Zip's names, times, attributes, budgets and messages, and 7-Zip taking over for anything else (other methods, passwords, damage, names it cannot write). Also in that extension: 压缩为 zip / tar / tar.gz (`pulse_zip_create`, `pulse_tar_create`: a GNU tar as 7-Zip writes it, gzip deflated in pieces on every core in one member), 解压 of .tar / .tgz in one pass with no temporary tar (`pulse_tar_extract`: the C++ side sees each entry and decides as 7-Zip would), the parallel file writer under 7-Zip's own extraction of 7z / rar / the rest (`pulse_sink_*`: small files created, written, stamped and closed on several threads), and 校验和 (`pulse_checksum_files`: CRC32 / SHA-1 / SHA-256, a big file's three digests on three threads) |

Checks: `cargo test --release --workspace` in `native/`.

- `pulse_dup_scan_bench <folder>` runs the duplicate finder with the C++ and
  the Rust engine and fails when they find different groups;
  `PULSE_DUP_ENGINE=cpp` switches Pulse back to the byte-by-byte compare.
- `pulse_zip_bench <out_dir> <rounds> <source>...` zips with libarchive's
  writer and the Rust engine, alternating; `python scripts/verify_zip.py
  <zip> <source>...` checks an archive against the sources byte for byte.
  `PULSE_ZIP_ENGINE=cpp` switches Pulse back to libarchive.
- `pulse_unzip_bench <zip> <out_dir> <rounds>` extracts with libarchive and
  the Rust reader, alternating, into `<out_dir>\cpp` and `<out_dir>\rust`;
  compare the two trees (names, bytes, times). `PULSE_UNZIP_ENGINE=cpp`
  switches extraction back to libarchive, `PULSE_UNZIP_THREADS` sets the
  workers.
- `pulse_7zip_unzip_bench <zip> <out_dir> <rounds>` (in the extension's
  build) does the same for 解压: 7-Zip against the reader through
  `engine::Extract`; `pulse_7zip_worker_unzip_bench` goes through the worker
  process, and `pulse_7zip_unzip_parity_test <cases> <code_zip> <big_zip>
  <scratch>` checks that both end alike on the edge cases that
  `extensions/7zip/mkcases.py` writes. `PULSE_UNZIP_ENGINE=7z` switches 解压
  back to 7-Zip.
- `pulse_7zip_tar_parity_test <cases> <code_tar> <code_tgz> <big_tgz>
  <code_dir> <big_file> <scratch>` checks the ABI 6 paths against 7-Zip and
  the C++ checksum loop on the cases `extensions/7zip/mktar.py` writes: tar /
  tar.gz extraction (tree, times, counts, messages, which engine finished),
  tar / tar.gz creation read back by both, checksums value for value, and
  7-Zip's extraction with and without the parallel writer.
  `PULSE_UNZIP_ENGINE=7z` also turns the tar reader off, `PULSE_ZIP_ENGINE=7z`
  the tar writer, `PULSE_7Z_SINK=0` the parallel writer and
  `PULSE_HASH_ENGINE=cpp` the Rust checksums.
