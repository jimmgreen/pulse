#![cfg_attr(not(test), no_std)]

#[cfg(not(test))]
#[panic_handler]
fn panic(_: &core::panic::PanicInfo<'_>) -> ! {
    // Unreachable for valid bounded Windows slices; abort without unwinding over FFI.
    extern "C" { fn abort() -> !; }
    unsafe { abort() }
}

const MISS: usize = usize::MAX;
const FALLBACK: usize = MISS - 1;

#[inline]
fn find(h: &[u16], p: &[u16], fold: Option<&[u16; 128]>) -> usize {
    let m = p.len();
    if m == 0 { return 0; }
    if m > h.len() { return MISS; }
    if fold.is_some() && p.iter().any(|&x| x >= 128) { return FALLBACK; }
    let key = |c: u16| fold.map_or(c, |f| f[c as usize]);
    let mut skip = [m; 256];
    for (j, &c) in p[..m-1].iter().enumerate() { skip[usize::from(key(c) & 255)] = m-1-j; }
    let last = key(p[m-1]);
    let mut i = 0;
    while i <= h.len()-m {
        let c = h[i+m-1];
        if fold.is_some() && c >= 128 { return FALLBACK; }
        let k = key(c);
        if k == last {
            let mut j = 0;
            while j+1 < m {
                if fold.is_some() && h[i+j] >= 128 { return FALLBACK; }
                if key(h[i+j]) != key(p[j]) { break; }
                j += 1;
            }
            if j+1 == m { return i; }
        }
        i += skip[usize::from(k & 255)];
    }
    MISS
}

/// Caller owns the read-only UTF-16 buffers for this synchronous call.
/// Nonempty slices must be valid, aligned, and at most isize::MAX bytes;
/// fold is null or points to exactly 128 CRT-folded u16 entries.
#[no_mangle]
pub unsafe extern "C" fn pulse_rs_find(h: *const u16, n: usize, p: *const u16, m: usize, fold: *const [u16; 128]) -> usize {
    if m == 0 { return 0; }
    if m > n { return MISS; }
    find(core::slice::from_raw_parts(h, n), core::slice::from_raw_parts(p, m), fold.as_ref())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn exact_units_and_collisions() {
        assert_eq!(find(&[0x171,0x71,0xd800,0xdc00,0], &[0xd800,0xdc00,0], None), 2);
        assert_eq!(find(&[1,0x101,1,1], &[1,1], None), 2);
        assert_eq!(find(&[], &[], None), 0);
    }
    #[test]
    fn folds_and_retry() {
        let f = core::array::from_fn(|i| (i as u8).to_ascii_lowercase() as u16);
        assert_eq!(find(&[75, 69], &[107, 101], Some(&f)), 0);
        assert_eq!(find(&[0x212a, 69], &[107, 101], Some(&f)), FALLBACK);
        assert_eq!(find(&[0x212a], &[0x212a], Some(&f)), FALLBACK);
    }
}
