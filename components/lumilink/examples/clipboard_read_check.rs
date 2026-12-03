//! Metadata-only live Win32 check. Does not write to the user's clipboard.
#[path = "../src/clipboard.rs"]
mod clipboard;
use windows_sys::Win32::UI::WindowsAndMessaging::*;

fn main() {
    unsafe {
        let class: Vec<u16> = "STATIC\0".encode_utf16().collect();
        let hwnd = CreateWindowExW(0, class.as_ptr(), std::ptr::null(), 0, 0, 0, 0, 0, HWND_MESSAGE, std::ptr::null_mut(), std::ptr::null_mut(), std::ptr::null());
        assert!(!hwnd.is_null(), "Cannot create message-only window");
        let listener = clipboard::Listener::attach(hwnd).expect("Cannot subscribe to clipboard notifications");
        let result = clipboard::read(hwnd);
        // Never output text, hashes of text, or lengths of private clipboard data.
        match &result {
            Ok(clipboard::Content::Text { truncated, .. }) => println!("{{\"listener_registered\":true,\"read\":\"unicode_text\",\"truncated\":{truncated},\"content_logged\":false,\"clipboard_modified\":false}}"),
            Ok(clipboard::Content::Empty) => println!("{{\"listener_registered\":true,\"read\":\"empty\",\"content_logged\":false,\"clipboard_modified\":false}}"),
            Ok(clipboard::Content::NonText) => println!("{{\"listener_registered\":true,\"read\":\"non_text_skipped\",\"content_logged\":false,\"clipboard_modified\":false}}"),
            Err(error) => eprintln!("Clipboard read did not complete: {error:?}"),
        }
        drop(listener); DestroyWindow(hwnd);
        if result.is_err() { std::process::exit(1); }
    }
}
