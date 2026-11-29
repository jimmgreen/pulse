# native/ — Rust components

Small Rust libraries that Pulse links where Rust pays off: code that reads or
parses data in bulk and is easy to get wrong in C++. The UI, the Shell
integration and everything COM stay in C++.

Rules:

- Optional. CMake builds a component only when it finds `cargo`
  (`-DPULSE_RUST=OFF` turns them all off). Every caller keeps a C++ path, and
  a target that links a component gets `PULSE_HAS_RUST_<NAME>=1`.
- C ABI only: one header in `include/`, `#[repr(C)]` structs with a layout
  test, no Rust panic crosses the boundary (`catch_unwind`).
- Static CRT like `pulse.exe` (`.cargo/config.toml`), `Cargo.lock` committed,
  built with `--locked` into the CMake build tree (`rust-target/`).
- Few dependencies; each one named in the crate's description of why.
- Code that parses untrusted file formats (archives, images, documents) goes
  in a helper process rather than in `pulse.exe`.

| Crate | Used by | What |
|---|---|---|
| `pulse_hash` | `src/app/ai_dup_scan.cpp` (查找重复文件, AI `file.find_duplicates`) | BLAKE3 digests of whole files and of their first 64 KB on a few reader threads (one on spinning or network disks) |

Checks: `cargo test --release` in the crate; `pulse_dup_scan_bench <folder>`
runs the duplicate finder with the C++ and the Rust engine and fails when they
find different groups. `PULSE_DUP_ENGINE=cpp` switches Pulse back to the
byte-by-byte compare at run time.
