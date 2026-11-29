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
  built with `--locked` into the CMake build tree (`rust-target/`).
- Few dependencies; each one named in the crate's description of why.
- Code that parses untrusted file formats (archives, images, documents) goes
  in a helper process rather than in `pulse.exe`. Writing an archive from the
  user's own files parses nothing and runs in `pulse.exe`.
- A component replaces a C++ path only with a benchmark that shows it is
  faster and gives the same result, and a run-time switch back.

| Crate | Used by | What |
|---|---|---|
| `pulse_hash` | `src/app/ai_dup_scan.cpp` (查找重复文件, AI `file.find_duplicates`) | BLAKE3 digests of whole files and of their first 64 KB on a few reader threads (one on spinning or network disks) |
| `pulse_archive` | `src/app/zip_compress.cpp` (压缩, the shelf's zip, AI `file.zip`) | ZIP writer: files cut into 1 MiB pieces deflated on every core (zlib-rs, pigz's sync-flush joins, each piece primed with the 32 KB before it), data that deflate cannot shrink stored, ZIP64 when needed |

Checks: `cargo test --release --workspace` in `native/`.

- `pulse_dup_scan_bench <folder>` runs the duplicate finder with the C++ and
  the Rust engine and fails when they find different groups;
  `PULSE_DUP_ENGINE=cpp` switches Pulse back to the byte-by-byte compare.
- `pulse_zip_bench <out_dir> <rounds> <source>...` zips with libarchive's
  writer and the Rust engine, alternating; `python scripts/verify_zip.py
  <zip> <source>...` checks an archive against the sources byte for byte.
  `PULSE_ZIP_ENGINE=cpp` switches Pulse back to libarchive.
