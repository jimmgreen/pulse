//! JPEG encoding through the Windows Imaging Component. Memory only; nothing touches disk.
use anyhow::{Context, Result, ensure};
use windows::{
    Win32::{
        Graphics::Imaging::*,
        System::{Com::*, Com::StructuredStorage::{IPropertyBag2, PROPBAG2}, Variant::VARIANT},
        UI::Shell::SHCreateMemStream,
    },
    core::{GUID, PWSTR, w},
};

pub struct Encoder { factory: IWICImagingFactory, scratch: Vec<u8> }

impl Encoder {
    /// The calling thread must have initialized COM (see `capture`).
    pub fn new() -> Result<Self> {
        let factory: IWICImagingFactory = unsafe { CoCreateInstance(&CLSID_WICImagingFactory, None, CLSCTX_INPROC_SERVER) }.context("WIC unavailable")?;
        Ok(Self { factory, scratch: Vec::new() })
    }

    /// `bgra` is top-down 32bpp BGRX with `width * 4` bytes per row.
    pub fn encode(&mut self, bgra: &[u8], width: u32, height: u32, quality: f32) -> Result<Vec<u8>> {
        ensure!(width > 0 && height > 0 && bgra.len() == width as usize * height as usize * 4, "invalid frame");
        // 24bpp BGR rows padded to 4 bytes, the native input of the WIC JPEG encoder.
        let stride = (width as usize * 3 + 3) & !3;
        self.scratch.clear();
        self.scratch.resize(stride * height as usize, 0);
        for (source, target) in bgra.chunks_exact(width as usize * 4).zip(self.scratch.chunks_exact_mut(stride)) {
            for (pixel, out) in source.chunks_exact(4).zip(target.chunks_exact_mut(3)) { out.copy_from_slice(&pixel[..3]); }
        }
        unsafe {
            let stream = SHCreateMemStream(None).context("memory stream unavailable")?;
            let encoder = self.factory.CreateEncoder(&GUID_ContainerFormatJpeg, std::ptr::null())?;
            encoder.Initialize(&stream, WICBitmapEncoderNoCache)?;
            let mut frame: Option<IWICBitmapFrameEncode> = None;
            let mut options: Option<IPropertyBag2> = None;
            encoder.CreateNewFrame(&mut frame, &mut options)?;
            let frame = frame.context("no JPEG frame")?;
            if let Some(options) = &options {
                let name = PROPBAG2 { pstrName: PWSTR(w!("ImageQuality").as_ptr() as *mut u16), ..Default::default() };
                let value = VARIANT::from(quality.clamp(0.1, 1.0));
                let _ = options.Write(1, &name, &value);
            }
            frame.Initialize(options.as_ref())?;
            frame.SetSize(width, height)?;
            let mut format: GUID = GUID_WICPixelFormat24bppBGR;
            frame.SetPixelFormat(&mut format)?;
            ensure!(format == GUID_WICPixelFormat24bppBGR, "unexpected JPEG pixel format");
            frame.WritePixels(height, stride as u32, &self.scratch)?;
            frame.Commit()?;
            encoder.Commit()?;
            let mut size = 0u64;
            stream.Seek(0, STREAM_SEEK_END, Some(&mut size))?;
            ensure!(size > 0 && size <= super::MAX_JPEG as u64, "encoded frame too large");
            stream.Seek(0, STREAM_SEEK_SET, None)?;
            let mut bytes = vec![0u8; size as usize];
            let mut read = 0u32;
            stream.Read(bytes.as_mut_ptr().cast(), size as u32, Some(&mut read)).ok()?;
            ensure!(read as u64 == size, "short read from memory stream");
            Ok(bytes)
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test] fn encodes_a_synthetic_frame_as_jpeg() {
        unsafe { let _ = CoInitializeEx(None, COINIT_MULTITHREADED); }
        let (w, h) = (64u32, 16u32);
        let pixels: Vec<u8> = (0..w * h).flat_map(|i| [(i % 251) as u8, (i % 7) as u8 * 30, 200, 255]).collect();
        let jpeg = Encoder::new().unwrap().encode(&pixels, w, h, 0.8).unwrap();
        assert_eq!(&jpeg[..3], &[0xFF, 0xD8, 0xFF], "JPEG SOI marker");
        assert_eq!(&jpeg[jpeg.len() - 2..], &[0xFF, 0xD9], "JPEG EOI marker");
    }
}
