//! Bounded plain-text clipboard adapter. No logging, history or file I/O.
#[path = "clipboard_sync.rs"]
pub mod sync;
use windows_sys::Win32::{
    Foundation::{HGLOBAL, HWND, GlobalFree},
    System::{DataExchange::*, Memory::{GlobalAlloc, GlobalLock, GlobalSize, GlobalUnlock, GMEM_MOVEABLE}},
};

// CF_UNICODETEXT is the standard Unicode plain-text format (winuser.h).
const UNICODE_TEXT: u32 = 13;
const FILE_DROP: u32 = 15;
pub const MAX_TEXT_UNITS: usize = 524_288; // At most 1 MiB of UTF-16 input.

#[derive(PartialEq, Eq)]
pub enum Content {
    Empty,
    NonText,
    Text { text: String, truncated: bool },
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ReadError { Busy, Unavailable, InvalidText, Protected, FileClipboard }

pub struct Listener { hwnd: HWND }
impl Listener {
    /// The caller keeps this HWND alive until the listener has been dropped.
    pub fn attach(hwnd: HWND) -> Result<Self, ReadError> {
        if hwnd.is_null() || unsafe { AddClipboardFormatListener(hwnd) } == 0 {
            Err(ReadError::Unavailable)
        } else { Ok(Self { hwnd }) }
    }
}
impl Drop for Listener { fn drop(&mut self) { unsafe { RemoveClipboardFormatListener(self.hwnd); } } }

struct ClipboardGuard;
impl Drop for ClipboardGuard { fn drop(&mut self) { unsafe { CloseClipboard(); } } }
struct MemoryGuard(HGLOBAL);
impl Drop for MemoryGuard { fn drop(&mut self) { unsafe { GlobalUnlock(self.0); } } }

pub fn read(owner: HWND) -> Result<Content, ReadError> {
    read_stamped(owner).map(|(content, _)| content)
}

struct Formats {
    exclude: u32,
    cloud: u32,
    shell_files: [u32; 2],
}

fn automatic_access() -> Result<(), ReadError> {
    static FORMATS: std::sync::OnceLock<Formats> = std::sync::OnceLock::new();
    let formats = FORMATS.get_or_init(|| {
        let register = |name: &str| {
            let name: Vec<u16> = name.encode_utf16().chain(Some(0)).collect();
            unsafe { RegisterClipboardFormatW(name.as_ptr()) }
        };
        Formats {
            exclude: register("ExcludeClipboardContentFromMonitorProcessing"),
            cloud: register("CanUploadToCloudClipboard"),
            shell_files: [register("FileGroupDescriptor"), register("FileGroupDescriptorW")],
        }
    });
    if formats.exclude == 0 || formats.cloud == 0 || formats.shell_files.contains(&0) {
        return Err(ReadError::Unavailable);
    }
    unsafe {
        if IsClipboardFormatAvailable(formats.exclude) != 0 {
            return Err(ReadError::Protected);
        }
        if IsClipboardFormatAvailable(FILE_DROP) != 0
            || formats.shell_files.iter().any(|format| IsClipboardFormatAvailable(*format) != 0)
        {
            return Err(ReadError::FileClipboard);
        }
        if IsClipboardFormatAvailable(formats.cloud) != 0 {
            let handle = GetClipboardData(formats.cloud);
            if handle.is_null() || GlobalSize(handle) < size_of::<u32>() {
                return Err(ReadError::Protected);
            }
            let data = GlobalLock(handle).cast::<u32>();
            if data.is_null() {
                return Err(ReadError::Protected);
            }
            let _memory = MemoryGuard(handle);
            if data.read_unaligned() != 1 {
                return Err(ReadError::Protected);
            }
        }
    }
    Ok(())
}

pub fn read_stamped(owner: HWND) -> Result<(Content, u32), ReadError> {
    unsafe {
        if OpenClipboard(owner) == 0 { return Err(ReadError::Busy); }
        let _clipboard = ClipboardGuard;
        automatic_access()?;
        if IsClipboardFormatAvailable(UNICODE_TEXT) == 0 {
            let content = if CountClipboardFormats() == 0 { Content::Empty } else { Content::NonText };
            return Ok((content, GetClipboardSequenceNumber()));
        }
        let handle = GetClipboardData(UNICODE_TEXT);
        if handle.is_null() { return Err(ReadError::Unavailable); }
        let bytes = GlobalSize(handle);
        if bytes < 2 || bytes % 2 != 0 { return Err(ReadError::InvalidText); }
        let pointer = GlobalLock(handle) as *const u16;
        if pointer.is_null() { return Err(ReadError::Unavailable); }
        let _memory = MemoryGuard(handle);
        // Keep the OS allocation locked only for the bounded decode. Never free
        // the clipboard's handle: Windows owns it.
        let available = bytes / 2;
        let units = std::slice::from_raw_parts(pointer, available.min(MAX_TEXT_UNITS + 1));
        Ok((decode(units, MAX_TEXT_UNITS)?, GetClipboardSequenceNumber()))
    }
}

fn encode(text: &str) -> Result<Vec<u16>, ReadError> {
    if !sync::valid_text(text) { return Err(ReadError::InvalidText); }
    Ok(text.encode_utf16().chain(Some(0)).collect())
}

/// Writes only validated Unicode text. Caller owns bounded retry and session/winner checks.
pub fn write(owner: HWND, text: &str) -> Result<u32, ReadError> {
    let words = encode(text)?;
    unsafe {
        if OpenClipboard(owner) == 0 { return Err(ReadError::Busy); }
        let _clipboard = ClipboardGuard;
        automatic_access()?;
        let memory = GlobalAlloc(GMEM_MOVEABLE, words.len() * 2);
        if memory.is_null() { return Err(ReadError::Unavailable); }
        let pointer = GlobalLock(memory);
        if pointer.is_null() { GlobalFree(memory); return Err(ReadError::Unavailable); }
        std::ptr::copy_nonoverlapping(words.as_ptr(), pointer as *mut u16, words.len()); GlobalUnlock(memory);
        if EmptyClipboard() == 0 || SetClipboardData(UNICODE_TEXT, memory).is_null() {
            GlobalFree(memory); return Err(ReadError::Unavailable);
        }
        Ok(GetClipboardSequenceNumber())
    }
}

fn decode(units: &[u16], limit: usize) -> Result<Content, ReadError> {
    let terminator = units.iter().position(|unit| *unit == 0);
    if terminator.is_none() && units.len() <= limit { return Err(ReadError::InvalidText); }
    let length = terminator.unwrap_or(units.len());
    let truncated = length > limit;
    let mut end = length.min(limit);
    // Do not cut between the two UTF-16 units of an emoji or other astral scalar.
    if truncated && end > 0 && (0xd800..=0xdbff).contains(&units[end - 1]) { end -= 1; }
    let text = String::from_utf16(&units[..end]).map_err(|_| ReadError::InvalidText)?;
    if text.is_empty() && !truncated { Ok(Content::Empty) }
    else { Ok(Content::Text { text, truncated }) }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn text(value: &str) -> Vec<u16> { value.encode_utf16().chain(Some(0)).collect() }
    fn assert_text(value: Content, expected: &str, shortened: bool) {
        match value { Content::Text { text, truncated } => { assert_eq!(text, expected); assert_eq!(truncated, shortened); }, _ => panic!("Expected Unicode text") }
    }
    #[test] fn preserves_unicode_and_newlines() { assert_text(decode(&text("中文 😀\r\nsecond\n第三行\tend"), 100).unwrap(), "中文 😀\r\nsecond\n第三行\tend", false); }
    #[test] fn remote_encoding_preserves_unicode_and_rejects_nul_without_os_access() {
        assert_eq!(encode(" \r\n中😀 ").unwrap(), text(" \r\n中😀 "));
        assert_eq!(encode("a\0b"), Err(ReadError::InvalidText));
        assert_eq!(encode(&"😀".repeat(16_385)), Err(ReadError::InvalidText));
    }
    #[test] fn stops_at_the_first_nul_not_allocator_padding() { assert_text(decode(&[65, 0, 66, 67, 0], 100).unwrap(), "A", false); }
    #[test] fn empty_text_is_empty() { assert!(matches!(decode(&[0], 100), Ok(Content::Empty))); }
    #[test] fn rejects_unterminated_short_allocations() { assert!(matches!(decode(&[65, 66], 100), Err(ReadError::InvalidText))); }
    #[test] fn rejects_invalid_utf16_without_sending_replacement_text() {
        assert!(matches!(decode(&[0xd800, 0], 8), Err(ReadError::InvalidText)));
    }
    #[test] fn exact_limit_is_not_reported_truncated() { assert_text(decode(&text("abcd"), 4).unwrap(), "abcd", false); }
    #[test] fn truncation_keeps_surrogate_pairs_intact() { assert_text(decode(&text("ab😀c"), 3).unwrap(), "ab", true); }
    #[test] fn bounded_unterminated_prefix_is_marked_truncated() { assert_text(decode(&[65, 66, 67, 68, 69], 4).unwrap(), "ABCD", true); }
}
