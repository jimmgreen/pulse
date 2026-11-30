//! pulse_native: the static library pulse.exe and the benches link. It only
//! pulls in the components; their C functions (`#[no_mangle]`) come along
//! with them, declared in each crate's `include/` header.

pub use pulse_archive;
pub use pulse_hash;
