//! Region capture for the score mirror. A worker thread copies only the selected screen rectangle,
//! skips unchanged pictures, and pauses whenever another window covers the region.
use std::{
    ptr::null_mut,
    sync::{Arc, Mutex, atomic::{AtomicBool, Ordering}},
    thread::JoinHandle,
    time::{Duration, Instant},
};
use windows_sys::Win32::{
    Foundation::*,
    Graphics::Gdi::*,
    UI::WindowsAndMessaging::*,
};
use super::{Frame, FrameTx, jpeg::Encoder};

const TICK: Duration = Duration::from_millis(100); // at most 10 frames per second
const MAX_OUTPUT_SIDE: i32 = 1920;
const QUALITY: f32 = 0.8;
const MIN_SIDE: i32 = 16;

/// A region stored as fractions of the target window's client area, so moving the window or
/// toggling video full screen keeps pointing at the same part of the picture.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Region { pub window: isize, pub x: f64, pub y: f64, pub w: f64, pub h: f64 }

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Status { Live, Covered, Minimized, Lost }

#[derive(Clone, Copy)]
pub struct Shared { pub rect: Option<RECT>, pub status: Status }

pub fn client_rect(window: HWND) -> Option<RECT> {
    unsafe {
        let mut rect: RECT = std::mem::zeroed();
        if GetClientRect(window, &mut rect) == 0 { return None; }
        let mut origin = POINT { x: 0, y: 0 };
        if ClientToScreen(window, &mut origin) == 0 { return None; }
        Some(RECT { left: origin.x, top: origin.y, right: origin.x + rect.right, bottom: origin.y + rect.bottom })
    }
}

impl Region {
    /// Builds a region from an absolute screen rectangle inside `window`'s client area.
    pub fn from_screen(window: HWND, rect: RECT) -> Option<Self> {
        let client = client_rect(window)?;
        let (cw, ch) = ((client.right - client.left) as f64, (client.bottom - client.top) as f64);
        if cw < MIN_SIDE as f64 || ch < MIN_SIDE as f64 { return None; }
        let clamp = |v: i32, lo: i32, hi: i32| v.max(lo).min(hi);
        let (l, r) = (clamp(rect.left, client.left, client.right), clamp(rect.right, client.left, client.right));
        let (t, b) = (clamp(rect.top, client.top, client.bottom), clamp(rect.bottom, client.top, client.bottom));
        if r - l < MIN_SIDE || b - t < MIN_SIDE { return None; }
        Some(Self { window: window as isize, x: (l - client.left) as f64 / cw, y: (t - client.top) as f64 / ch, w: (r - l) as f64 / cw, h: (b - t) as f64 / ch })
    }
    pub fn to_screen(&self, client: RECT) -> RECT {
        let (cw, ch) = ((client.right - client.left) as f64, (client.bottom - client.top) as f64);
        let left = client.left + (self.x * cw).round() as i32;
        let top = client.top + (self.y * ch).round() as i32;
        RECT { left, top, right: left + (self.w * cw).round() as i32, bottom: top + (self.h * ch).round() as i32 }
    }
    /// Size of the frames that will be sent, after down-scaling the longest side.
    pub fn output_size(rect: RECT) -> (i32, i32) {
        let (w, h) = (rect.right - rect.left, rect.bottom - rect.top);
        let longest = w.max(h).max(1);
        if longest <= MAX_OUTPUT_SIDE { (w, h) } else { ((w as i64 * MAX_OUTPUT_SIDE as i64 / longest as i64).max(1) as i32, (h as i64 * MAX_OUTPUT_SIDE as i64 / longest as i64).max(1) as i32) }
    }
}

fn root_at(point: POINT) -> HWND { unsafe { let hit = WindowFromPoint(point); if hit.is_null() { hit } else { GetAncestor(hit, GA_ROOT) } } }

/// True when the target window is what is visible at the centre and four inset points.
fn unobstructed(window: HWND, rect: RECT) -> bool {
    let (w, h) = (rect.right - rect.left, rect.bottom - rect.top);
    let points = [(w / 2, h / 2), (w / 6, h / 6), (w * 5 / 6, h / 6), (w / 6, h * 5 / 6), (w * 5 / 6, h * 5 / 6)];
    points.iter().all(|(x, y)| root_at(POINT { x: rect.left + x, y: rect.top + y }) == window)
}

/// 64×16 luminance thumbnail used only to decide whether the picture changed.
fn signature(bgra: &[u8], w: usize, h: usize) -> [u8; 1024] {
    let mut out = [0u8; 1024];
    for gy in 0..16 { for gx in 0..64 {
        let (x, y) = ((gx * 2 + 1) * w / 128, (gy * 2 + 1) * h / 32);
        let i = (y.min(h - 1) * w + x.min(w - 1)) * 4;
        out[gy * 64 + gx] = ((bgra[i] as u32 * 29 + bgra[i + 1] as u32 * 150 + bgra[i + 2] as u32 * 77) >> 8) as u8;
    } }
    out
}
pub fn changed(previous: &[u8; 1024], current: &[u8; 1024]) -> bool {
    let total: u32 = previous.iter().zip(current).map(|(a, b)| a.abs_diff(*b) as u32).sum();
    // A few pixels of video noise/compression shimmer are ignored; a moving note line is not.
    total > 1024 * 2 || previous.iter().zip(current).any(|(a, b)| a.abs_diff(*b) > 48)
}

/// Reused GDI surface for one output size.
struct Surface { dc: HDC, bitmap: HBITMAP, old: HGDIOBJ, bits: *mut u8, w: i32, h: i32 }
impl Surface {
    fn new(w: i32, h: i32) -> Option<Self> {
        unsafe {
            let dc = CreateCompatibleDC(null_mut()); if dc.is_null() { return None; }
            let mut info: BITMAPINFO = std::mem::zeroed();
            info.bmiHeader = BITMAPINFOHEADER { biSize: size_of::<BITMAPINFOHEADER>() as u32, biWidth: w, biHeight: -h, biPlanes: 1, biBitCount: 32, biCompression: BI_RGB, ..std::mem::zeroed() };
            let mut bits = null_mut();
            let bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &mut bits, null_mut(), 0);
            if bitmap.is_null() || bits.is_null() { DeleteDC(dc); return None; }
            let old = SelectObject(dc, bitmap);
            SetStretchBltMode(dc, HALFTONE); SetBrushOrgEx(dc, 0, 0, null_mut());
            Some(Self { dc, bitmap, old, bits: bits.cast(), w, h })
        }
    }
    fn grab(&mut self, rect: RECT) -> Option<&[u8]> {
        unsafe {
            let screen = GetDC(null_mut()); if screen.is_null() { return None; }
            let (sw, sh) = (rect.right - rect.left, rect.bottom - rect.top);
            let ok = if (sw, sh) == (self.w, self.h) { BitBlt(self.dc, 0, 0, sw, sh, screen, rect.left, rect.top, SRCCOPY) }
                else { StretchBlt(self.dc, 0, 0, self.w, self.h, screen, rect.left, rect.top, sw, sh, SRCCOPY) };
            ReleaseDC(null_mut(), screen);
            GdiFlush();
            (ok != 0).then(|| std::slice::from_raw_parts(self.bits, self.w as usize * self.h as usize * 4))
        }
    }
}
impl Drop for Surface { fn drop(&mut self) { unsafe { SelectObject(self.dc, self.old); DeleteObject(self.bitmap); DeleteDC(self.dc); } } }

pub struct Capture { stop: Arc<AtomicBool>, thread: Option<JoinHandle<()>>, pub shared: Arc<Mutex<Shared>> }
impl Capture {
    pub fn start(region: Region, frames: FrameTx) -> Self {
        let stop = Arc::new(AtomicBool::new(false));
        let shared = Arc::new(Mutex::new(Shared { rect: None, status: Status::Live }));
        let (flag, state) = (stop.clone(), shared.clone());
        let thread = std::thread::Builder::new().name("LumiLink-score-capture".into()).spawn(move || run(region, frames, flag, state)).ok();
        if thread.is_none() { shared.lock().unwrap().status = Status::Lost; }
        Self { stop, thread, shared }
    }
    pub fn state(&self) -> Shared { *self.shared.lock().unwrap() }
}
impl Drop for Capture {
    fn drop(&mut self) { self.stop.store(true, Ordering::Release); if let Some(thread) = self.thread.take() { let _ = thread.join(); } }
}

fn run(region: Region, frames: FrameTx, stop: Arc<AtomicBool>, shared: Arc<Mutex<Shared>>) {
    use windows::Win32::System::Com::{CoInitializeEx, CoUninitialize, COINIT_MULTITHREADED};
    let com = unsafe { CoInitializeEx(None, COINIT_MULTITHREADED) }.is_ok();
    let set = |rect: Option<RECT>, status: Status| { *shared.lock().unwrap() = Shared { rect, status }; };
    match Encoder::new() {
        Ok(mut encoder) => {
            let window = region.window as HWND;
            let mut surface: Option<Surface> = None;
            let mut last: Option<[u8; 1024]> = None;
            while !stop.load(Ordering::Acquire) {
                let started = Instant::now();
                if unsafe { IsWindow(window) } == 0 { set(None, Status::Lost); break; }
                let rect = client_rect(window).map(|client| region.to_screen(client));
                match rect {
                    _ if unsafe { IsIconic(window) } != 0 => set(None, Status::Minimized),
                    Some(rect) if rect.right - rect.left >= MIN_SIDE && rect.bottom - rect.top >= MIN_SIDE => {
                        if !unobstructed(window, rect) { set(Some(rect), Status::Covered); }
                        else {
                            set(Some(rect), Status::Live);
                            let (w, h) = Region::output_size(rect);
                            if surface.as_ref().is_none_or(|s| (s.w, s.h) != (w, h)) { surface = Surface::new(w, h); last = None; }
                            if let Some(pixels) = surface.as_mut().and_then(|s| s.grab(rect)) {
                                let sig = signature(pixels, w as usize, h as usize);
                                if last.as_ref().is_none_or(|old| changed(old, &sig)) {
                                    if let Ok(jpeg) = encoder.encode(pixels, w as u32, h as u32, QUALITY) {
                                        frames.send_replace(Some(Arc::new(Frame { width: w as u32, height: h as u32, jpeg })));
                                        last = Some(sig);
                                    }
                                }
                            }
                        }
                    }
                    _ => set(None, Status::Covered),
                }
                std::thread::sleep(TICK.saturating_sub(started.elapsed()));
            }
            drop(surface);
        }
        Err(_) => set(None, Status::Lost),
    }
    if com { unsafe { CoUninitialize(); } }
}

/// Frame drawn just outside the region so the user always sees what is being sent. It is four thin
/// strips rather than one window with a transparent middle, so no LumiLink window ever lies over
/// the region itself (the covering check samples points inside it). Click-through, never focused,
/// and excluded from screen capture.
pub struct Border { strips: [HWND; 4], warn: bool }
const BORDER: i32 = 3;
const GAP: i32 = 2;
/// The four strip rectangles around `r`: top, bottom, left, right. None overlaps `r`.
pub fn strips(r: RECT) -> [RECT; 4] {
    let (outer, inner) = (BORDER + GAP, GAP);
    [
        RECT { left: r.left - outer, top: r.top - outer, right: r.right + outer, bottom: r.top - inner },
        RECT { left: r.left - outer, top: r.bottom + inner, right: r.right + outer, bottom: r.bottom + outer },
        RECT { left: r.left - outer, top: r.top - inner, right: r.left - inner, bottom: r.bottom + inner },
        RECT { left: r.right + inner, top: r.top - inner, right: r.right + outer, bottom: r.bottom + inner },
    ]
}
impl Border {
    pub fn new() -> Option<Self> {
        unsafe {
            let instance = windows_sys::Win32::System::LibraryLoader::GetModuleHandleW(std::ptr::null());
            let class = crate::desktop::wide("LumiLinkScoreBorder");
            let wc = WNDCLASSW { lpfnWndProc: Some(border_proc), hInstance: instance, lpszClassName: class.as_ptr(), ..std::mem::zeroed() };
            RegisterClassW(&wc);
            let mut strips: [HWND; 4] = [null_mut(); 4];
            for slot in &mut strips {
                let hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, class.as_ptr(), std::ptr::null(), WS_POPUP, 0, 0, 1, 1, null_mut(), null_mut(), instance, std::ptr::null());
                if hwnd.is_null() { for made in strips.iter().filter(|h| !h.is_null()) { DestroyWindow(*made); } return None; }
                // Opaque layered + transparent = click-through.
                SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
                SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
                *slot = hwnd;
            }
            Some(Self { strips, warn: false })
        }
    }
    /// Shows the frame around `rect`; `warn` switches to the paused colour.
    pub fn place(&mut self, rect: Option<RECT>, warn: bool) {
        unsafe {
            let Some(r) = rect else { for h in self.strips { ShowWindow(h, SW_HIDE); } return; };
            let recolour = warn != self.warn; self.warn = warn;
            for (h, s) in self.strips.iter().zip(strips(r)) {
                if recolour { SetWindowLongPtrW(*h, GWLP_USERDATA, warn as isize); InvalidateRect(*h, std::ptr::null(), 1); }
                SetWindowPos(*h, HWND_TOPMOST, s.left, s.top, s.right - s.left, s.bottom - s.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
    }
}
impl Drop for Border { fn drop(&mut self) { unsafe { for h in self.strips { DestroyWindow(h); } } } }

unsafe extern "system" fn border_proc(hwnd: HWND, msg: u32, w: WPARAM, l: LPARAM) -> LRESULT { unsafe {
    match msg {
        WM_NCHITTEST => return HTTRANSPARENT as LRESULT,
        WM_PAINT => {
            let mut paint: PAINTSTRUCT = std::mem::zeroed();
            let dc = BeginPaint(hwnd, &mut paint);
            let mut rect: RECT = std::mem::zeroed(); GetClientRect(hwnd, &mut rect);
            // BGR: accent blue while live, amber while paused.
            let colour = if GetWindowLongPtrW(hwnd, GWLP_USERDATA) != 0 { 0x0010_8AE6 } else { 0x00F0_662F };
            let brush = CreateSolidBrush(colour); FillRect(dc, &rect, brush); DeleteObject(brush);
            EndPaint(hwnd, &paint);
            return 0;
        }
        _ => (),
    }
    DefWindowProcW(hwnd, msg, w, l)
} }

#[cfg(test)]
mod tests {
    use super::*;
    #[test] fn fractions_follow_window_resizes() {
        let r = Region { window: 0, x: 0.1, y: 0.75, w: 0.8, h: 0.2 };
        let small = r.to_screen(RECT { left: 100, top: 50, right: 1100, bottom: 650 });
        assert_eq!((small.left, small.top, small.right, small.bottom), (200, 500, 1000, 620));
        let full = r.to_screen(RECT { left: 0, top: 0, right: 1920, bottom: 1080 });
        assert_eq!((full.left, full.top, full.right - full.left, full.bottom - full.top), (192, 810, 1536, 216));
    }
    #[test] fn output_is_downscaled_only_above_the_cap() {
        assert_eq!(Region::output_size(RECT { left: 0, top: 0, right: 1600, bottom: 300 }), (1600, 300));
        assert_eq!(Region::output_size(RECT { left: 0, top: 0, right: 3840, bottom: 600 }), (1920, 300));
    }
    #[test] fn change_detection_ignores_shimmer_but_not_new_notes() {
        let base = [120u8; 1024];
        let mut shimmer = base; for v in shimmer.iter_mut().step_by(3) { *v += 2; }
        assert!(!changed(&base, &shimmer));
        let mut notes = base; for v in notes[300..340].iter_mut() { *v = 10; }
        assert!(changed(&base, &notes));
    }
    #[test] fn border_strips_surround_but_never_cover_the_region() {
        let r = RECT { left: 100, top: 200, right: 900, bottom: 350 };
        let overlaps = |a: &RECT, b: &RECT| a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
        for s in strips(r) { assert!(!overlaps(&s, &r), "strip {:?} covers the region", (s.left, s.top, s.right, s.bottom)); assert!(s.right > s.left && s.bottom > s.top); }
        let [top, bottom, left, right] = strips(r);
        assert!(top.bottom <= r.top && bottom.top >= r.bottom && left.right <= r.left && right.left >= r.right);
    }
    #[test] fn signature_samples_inside_tiny_frames() {
        let pixels = vec![200u8; 16 * 16 * 4];
        assert!(signature(&pixels, 16, 16).iter().all(|v| *v > 150));
    }
}
