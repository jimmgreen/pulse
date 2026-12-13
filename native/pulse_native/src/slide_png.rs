//! Lossless RGB PNG for opaque, composited Direct2D slides. Keep a single
//! filtered scanline in addition to the existing WIC bitmap and compressed PNG.
use flate2::{write::ZlibEncoder, Compression};
use std::{ffi::c_void, io::Write};

fn finish_chunk(png: &mut [u8], start: usize) -> u32 {
    let size = png.len() - start - 8;
    png[start..start + 4].copy_from_slice(&(size as u32).to_be_bytes());
    crc32fast::hash(&png[start + 4..])
}

fn up_scalar(dst: &mut [u8], row: &[u8], above: &[u8]) -> bool {
    for ((rgb, bgra), prev) in dst
        .chunks_exact_mut(3)
        .zip(row.chunks_exact(4))
        .zip(above.chunks_exact(4))
    {
        if bgra[3] != 255 {
            return false;
        }
        rgb[0] = bgra[2].wrapping_sub(prev[2]);
        rgb[1] = bgra[1].wrapping_sub(prev[1]);
        rgb[2] = bgra[0].wrapping_sub(prev[0]);
    }
    true
}

// Process four BGRA pixels at a time. The alpha check must observe the
// original pixels, while the PNG Up differences wrap independently per byte.
#[cfg(target_arch = "x86_64")]
#[target_feature(enable = "ssse3")]
unsafe fn up_ssse3(dst: &mut [u8], row: &[u8], above: &[u8]) -> bool {
    use std::arch::x86_64::*;
    let rgb_order = _mm_setr_epi8(2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);
    let opaque = _mm_set1_epi8(-1);
    let mut mask = opaque;
    let mut output = dst.chunks_exact_mut(12);
    let mut current = row.chunks_exact(16);
    let mut previous = above.chunks_exact(16);
    for ((rgb, bgra), prev) in output.by_ref().zip(current.by_ref()).zip(previous.by_ref()) {
        // Each input chunk is exactly 16 bytes. Do not store four extra bytes
        // at the end of a scanline, even when its stride has spare padding.
        let a = unsafe { _mm_loadu_si128(bgra.as_ptr().cast()) };
        let b = unsafe { _mm_loadu_si128(prev.as_ptr().cast()) };
        mask = _mm_and_si128(mask, a);
        let shuffled = _mm_shuffle_epi8(_mm_sub_epi8(a, b), rgb_order);
        let packed: [u8; 16] = unsafe { std::mem::transmute(shuffled) };
        rgb.copy_from_slice(&packed[..12]);
    }
    _mm_movemask_epi8(_mm_cmpeq_epi8(mask, opaque)) & 0x8888 == 0x8888
        && up_scalar(output.into_remainder(), current.remainder(), previous.remainder())
}

fn up_filter(dst: &mut [u8], row: &[u8], above: &[u8]) -> bool {
    debug_assert_eq!(row.len(), above.len());
    debug_assert_eq!(row.len() / 4 * 3, dst.len());
    #[cfg(target_arch = "x86_64")]
    if is_x86_feature_detected!("ssse3") {
        return unsafe { up_ssse3(dst, row, above) };
    }
    up_scalar(dst, row, above)
}

fn encode(
    pixels: &[u8],
    w: usize,
    h: usize,
    stride: usize,
    cancelled: impl Fn() -> bool,
) -> Option<Vec<u8>> {
    if !(1..=4096).contains(&w) || !(1..=4096).contains(&h) || stride < w * 4 {
        return None;
    }
    let end = stride.checked_mul(h - 1)?.checked_add(w * 4)?;
    if end > pixels.len() || cancelled() {
        return None;
    }

    let mut png = Vec::with_capacity(64 * 1024);
    png.extend_from_slice(b"\x89PNG\r\n\x1a\n");
    let header = png.len();
    png.extend_from_slice(b"\0\0\0\0IHDR");
    png.extend_from_slice(&(w as u32).to_be_bytes());
    png.extend_from_slice(&(h as u32).to_be_bytes());
    png.extend_from_slice(&[8, 2, 0, 0, 0]); // RGB8, non-interlaced
    let crc = finish_chunk(&mut png, header);
    png.extend_from_slice(&crc.to_be_bytes());

    let data = png.len();
    png.extend_from_slice(b"\0\0\0\0IDAT");
    let mut encoder = ZlibEncoder::new(png, Compression::fast());
    let mut line = vec![0u8; 1 + w * 3];
    let mut above = &pixels[..w * 4];
    for (y, src) in pixels[..end].chunks(stride).enumerate() {
        if y % 8 == 0 && cancelled() {
            return None;
        }
        let row = &src[..w * 4];
        if y == 0 {
            for (rgb, bgra) in line[1..].chunks_exact_mut(3).zip(row.chunks_exact(4)) {
                if bgra[3] != 255 {
                    return None;
                }
                rgb.copy_from_slice(&[bgra[2], bgra[1], bgra[0]]);
            }
        } else {
            // PNG Up makes repeated rows (common in slide backgrounds) cheap
            // and preserves fine gradient steps without another bitmap.
            line[0] = 2;
            if row == above {
                line[1..].fill(0);
            } else if !up_filter(&mut line[1..], row, above) {
                return None;
            }
        }
        encoder.write_all(&line).ok()?;
        above = row;
    }
    let mut png = encoder.finish().ok()?;
    let crc = finish_chunk(&mut png, data);
    png.extend_from_slice(&crc.to_be_bytes());
    png.extend_from_slice(b"\0\0\0\0IEND\xae\x42\x60\x82");
    Some(png)
}

/// # Safety
/// The caller holds a read lock on bytes of BGRA pixels for this call.
/// The callbacks must not unwind or retain the temporary PNG pointer.
#[no_mangle]
pub unsafe extern "C" fn pulse_preview_png_bgra(
    pixels: *const u8,
    bytes: usize,
    width: u32,
    height: u32,
    stride: u32,
    cancelled: extern "C" fn() -> i32,
    write: extern "C" fn(*mut c_void, *const u8, usize) -> i32,
    context: *mut c_void,
) -> i32 {
    if pixels.is_null() || bytes > isize::MAX as usize {
        return 0;
    }
    let source = unsafe { std::slice::from_raw_parts(pixels, bytes) };
    std::panic::catch_unwind(|| {
        match encode(source, width as usize, height as usize, stride as usize, || {
            cancelled() != 0
        }) {
            Some(png) if cancelled() == 0 => write(context, png.as_ptr(), png.len()),
            _ => 0,
        }
    })
    .unwrap_or(0)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::{cell::Cell, io::Read};

    #[test]
    fn up_matches_scalar_at_tail_and_alpha_boundaries() {
        for width in [1, 3, 4, 5, 17, 319, 960, 2047, 4096] {
            let mut row = vec![255u8; width * 4];
            let mut above = row.clone();
            for i in 0..row.len() {
                if i % 4 == 3 {
                    continue;
                }
                row[i] = (i * 193 + 17) as u8;
                above[i] = (i * 71 + 5) as u8;
            }
            let mut actual = vec![0; width * 3];
            let mut expected = actual.clone();
            assert!(up_scalar(&mut expected, &row, &above));
            assert!(up_filter(&mut actual, &row, &above));
            assert_eq!(actual, expected);
            for pos in [0, width / 2, width - 1] {
                row[pos * 4 + 3] = 254;
                assert!(!up_filter(&mut actual, &row, &above));
                row[pos * 4 + 3] = 255;
            }
        }
    }

    #[test]
    fn padded_rows_keep_rgb_and_wrapping_deltas() {
        let pixels = [
            0, 9, 240, 255, 120, 30, 50, 255, 88, 99, // First row with padding
            0, 9, 240, 255, 120, 30, 50, 255, 99, 88, // Same pixels, different padding
            7, 4, 10, 255, 121, 31, 52, 255,
        ];
        let png = encode(&pixels, 2, 3, 10, || false).unwrap();
        assert_eq!(&png[..8], b"\x89PNG\r\n\x1a\n");
        let mut start = 8;
        for kind in [b"IHDR", b"IDAT", b"IEND"] {
            let len = u32::from_be_bytes(png[start..start + 4].try_into().unwrap()) as usize;
            let end = start + 8 + len;
            assert_eq!(&png[start + 4..start + 8], kind);
            assert_eq!(
                &png[end..end + 4],
                &crc32fast::hash(&png[start + 4..end]).to_be_bytes()
            );
            if kind == b"IDAT" {
                let mut raw = Vec::new();
                flate2::read::ZlibDecoder::new(&png[start + 8..end])
                    .read_to_end(&mut raw)
                    .unwrap();
                assert_eq!(
                    raw,
                    [0, 240, 9, 0, 50, 30, 120, 2, 0, 0, 0, 0, 0, 0, 2, 26, 251, 7, 2, 1, 1]
                );
            }
            start = end + 4;
        }
        assert_eq!(start, png.len());
    }

    #[test]
    fn reject_incomplete_or_non_opaque_frames_and_cancel_mid_frame() {
        for (w, h, stride) in [
            (0, 1, 4),
            (4097, 1, 4),
            (1, 1, 3),
            (1, 2, 5),
            (1, 2, usize::MAX),
        ] {
            assert!(encode(&[255; 8], w, h, stride, || false).is_none());
        }
        assert!(encode(&[0; 4], 1, 1, 4, || false).is_none());
        let calls = Cell::new(0);
        assert!(encode(&[255; 64], 1, 16, 4, || {
            calls.set(calls.get() + 1);
            calls.get() > 2
        })
        .is_none());
        assert_eq!(calls.get(), 3);
    }
}
