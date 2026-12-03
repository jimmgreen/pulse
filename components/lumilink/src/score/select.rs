//! Full-monitor selection overlay. The monitor under the cursor is frozen and dimmed; the user
//! drags a rectangle over the score. Releasing the mouse confirms, Esc or right click cancels.
//! The result is posted to the owner window; nothing is captured until the user confirms.
use std::ptr::null_mut;
use windows_sys::Win32::{
    Foundation::*,
    Graphics::Gdi::*,
    UI::{Input::KeyboardAndMouse::*, WindowsAndMessaging::*},
};
use super::capture::Region;

/// Posted to the owner with `LPARAM = Box<Outcome>` (ownership transfers to the receiver).
/// Must differ from every other private message of the main window (see `ui::PRIVATE_MESSAGES`).
pub const SELECTED: u32 = WM_APP + 5;
pub const CLASS: &str = "LumiLinkScoreSelect";
/// True while a selection overlay window exists.
pub fn open() -> bool { unsafe { !FindWindowW(crate::desktop::wide(CLASS).as_ptr(), std::ptr::null()).is_null() } }
pub fn cancel(owner: HWND) {
    unsafe {
        let hwnd = FindWindowW(crate::desktop::wide(CLASS).as_ptr(), std::ptr::null());
        if hwnd.is_null() || GetWindowThreadProcessId(hwnd, null_mut()) != windows_sys::Win32::System::Threading::GetCurrentThreadId() { return; }
        let overlay = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *mut Overlay;
        if !overlay.is_null() && (*overlay).owner == owner {
            (*overlay).done = true;
            DestroyWindow(hwnd);
        }
    }
}
pub enum Outcome { Region(Region), Cancelled, Invalid(&'static str) }
const MIN_DRAG: i32 = 24;

struct Overlay {
    owner: HWND, origin: POINT, size: SIZE,
    frozen: HDC, frozen_bitmap: HBITMAP, frozen_old: HGDIOBJ,
    dim: HDC, dim_bitmap: HBITMAP, dim_old: HGDIOBJ,
    anchor: Option<POINT>, current: POINT, done: bool,
}
impl Drop for Overlay {
    fn drop(&mut self) { unsafe {
        SelectObject(self.frozen, self.frozen_old); DeleteObject(self.frozen_bitmap); DeleteDC(self.frozen);
        SelectObject(self.dim, self.dim_old); DeleteObject(self.dim_bitmap); DeleteDC(self.dim);
    } }
}

fn memory(screen: HDC, w: i32, h: i32) -> Option<(HDC, HBITMAP, HGDIOBJ)> { unsafe {
    let dc = CreateCompatibleDC(screen); if dc.is_null() { return None; }
    let bitmap = CreateCompatibleBitmap(screen, w, h); if bitmap.is_null() { DeleteDC(dc); return None; }
    Some((dc, bitmap, SelectObject(dc, bitmap)))
} }

/// Opens the overlay on the monitor under the cursor. Returns false if it could not be created.
pub fn begin(owner: HWND) -> bool { unsafe {
    let mut cursor = POINT { x: 0, y: 0 }; GetCursorPos(&mut cursor);
    let monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
    let mut info: MONITORINFO = std::mem::zeroed(); info.cbSize = size_of::<MONITORINFO>() as u32;
    if GetMonitorInfoW(monitor, &mut info) == 0 { return false; }
    let m = info.rcMonitor; let (w, h) = (m.right - m.left, m.bottom - m.top);
    let screen = GetDC(null_mut()); if screen.is_null() { return false; }
    let built = (|| {
        let (frozen, frozen_bitmap, frozen_old) = memory(screen, w, h)?;
        let Some((dim, dim_bitmap, dim_old)) = memory(screen, w, h) else {
            SelectObject(frozen, frozen_old); DeleteObject(frozen_bitmap); DeleteDC(frozen); return None;
        };
        BitBlt(frozen, 0, 0, w, h, screen, m.left, m.top, SRCCOPY);
        BitBlt(dim, 0, 0, w, h, frozen, 0, 0, SRCCOPY);
        // Darken the copy with a constant-alpha black layer.
        if let Some((black, black_bitmap, black_old)) = memory(screen, 1, 1) {
            let r = RECT { left: 0, top: 0, right: 1, bottom: 1 };
            FillRect(black, &r, GetStockObject(BLACK_BRUSH) as HBRUSH);
            AlphaBlend(dim, 0, 0, w, h, black, 0, 0, 1, 1, BLENDFUNCTION { BlendOp: AC_SRC_OVER as u8, BlendFlags: 0, SourceConstantAlpha: 150, AlphaFormat: 0 });
            SelectObject(black, black_old); DeleteObject(black_bitmap); DeleteDC(black);
        }
        Some(Box::new(Overlay { owner, origin: POINT { x: m.left, y: m.top }, size: SIZE { cx: w, cy: h },
            frozen, frozen_bitmap, frozen_old, dim, dim_bitmap, dim_old, anchor: None, current: cursor, done: false }))
    })();
    ReleaseDC(null_mut(), screen);
    let Some(overlay) = built else { return false; };
    let instance = windows_sys::Win32::System::LibraryLoader::GetModuleHandleW(std::ptr::null());
    let class = crate::desktop::wide(CLASS);
    let wc = WNDCLASSW { style: CS_DBLCLKS, lpfnWndProc: Some(procedure), hInstance: instance, lpszClassName: class.as_ptr(), hCursor: LoadCursorW(null_mut(), IDC_CROSS), ..std::mem::zeroed() };
    RegisterClassW(&wc);
    let raw = Box::into_raw(overlay);
    let hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, class.as_ptr(), crate::desktop::wide("框选谱面").as_ptr(), WS_POPUP,
        m.left, m.top, w, h, null_mut(), null_mut(), instance, raw.cast());
    if hwnd.is_null() { drop(Box::from_raw(raw)); return false; }
    ShowWindow(hwnd, SW_SHOW); SetForegroundWindow(hwnd); SetFocus(hwnd);
    true
} }

fn normalized(a: POINT, b: POINT) -> RECT { RECT { left: a.x.min(b.x), top: a.y.min(b.y), right: a.x.max(b.x), bottom: a.y.max(b.y) } }

/// Finishes the overlay: the window is destroyed first so it cannot be mistaken for the target.
unsafe fn finish(hwnd: HWND, overlay: &mut Overlay, rect: Option<RECT>) { unsafe {
    if overlay.done { return; }
    overlay.done = true;
    let owner = overlay.owner;
    let screen = rect.map(|r| RECT { left: r.left + overlay.origin.x, top: r.top + overlay.origin.y, right: r.right + overlay.origin.x, bottom: r.bottom + overlay.origin.y });
    DestroyWindow(hwnd);
    let outcome = match screen {
        None => Outcome::Cancelled,
        Some(r) => {
            let centre = POINT { x: (r.left + r.right) / 2, y: (r.top + r.bottom) / 2 };
            let hit = WindowFromPoint(centre);
            let target = if hit.is_null() { hit } else { GetAncestor(hit, GA_ROOT) };
            let shell = GetShellWindow();
            if target.is_null() || target == owner || target == shell || target == GetDesktopWindow() {
                Outcome::Invalid("请框选视频窗口里的谱面区域")
            } else {
                Region::from_screen(target, r).map(Outcome::Region).unwrap_or(Outcome::Invalid("框选区域太小或不在窗口内，请重新框选"))
            }
        }
    };
    let boxed = Box::into_raw(Box::new(outcome));
    if PostMessageW(owner, SELECTED, 0, boxed as LPARAM) == 0 { drop(Box::from_raw(boxed)); }
} }

unsafe fn paint(hwnd: HWND, o: &Overlay) { unsafe {
    let mut ps: PAINTSTRUCT = std::mem::zeroed();
    let dc = BeginPaint(hwnd, &mut ps);
    let Some((back, back_bitmap, back_old)) = memory(dc, o.size.cx, o.size.cy) else { EndPaint(hwnd, &ps); return; };
    BitBlt(back, 0, 0, o.size.cx, o.size.cy, o.dim, 0, 0, SRCCOPY);
    if let Some(anchor) = o.anchor {
        let r = normalized(anchor, o.current);
        BitBlt(back, r.left, r.top, r.right - r.left, r.bottom - r.top, o.frozen, r.left, r.top, SRCCOPY);
        let pen = CreatePen(PS_SOLID, 2, 0x00F0_662F);
        let old_pen = SelectObject(back, pen); let old_brush = SelectObject(back, GetStockObject(NULL_BRUSH));
        Rectangle(back, r.left - 1, r.top - 1, r.right + 1, r.bottom + 1);
        SelectObject(back, old_pen); SelectObject(back, old_brush); DeleteObject(pen);
    }
    // Instruction banner, top centre.
    let text = crate::desktop::wide("拖动框选谱面 · 松开鼠标开始投屏 · Esc 或右键取消");
    let font = CreateFontW(-22, 0, 0, 0, FW_SEMIBOLD as i32, 0, 0, 0, DEFAULT_CHARSET as u32, 0, 0, CLEARTYPE_QUALITY as u32, 0, crate::desktop::wide("Microsoft YaHei UI").as_ptr());
    let old_font = SelectObject(back, font);
    let mut measure = RECT { left: 0, top: 0, right: o.size.cx, bottom: 0 };
    DrawTextW(back, text.as_ptr(), -1, &mut measure, DT_CALCRECT | DT_SINGLELINE);
    let (tw, th) = (measure.right - measure.left, measure.bottom - measure.top);
    let banner = RECT { left: (o.size.cx - tw) / 2 - 20, top: 28, right: (o.size.cx + tw) / 2 + 20, bottom: 28 + th + 20 };
    let fill = CreateSolidBrush(0x0038_261D); FillRect(back, &banner, fill); DeleteObject(fill);
    SetBkMode(back, TRANSPARENT as i32); SetTextColor(back, 0x00FB_F6F3);
    let mut text_rect = banner;
    DrawTextW(back, text.as_ptr(), -1, &mut text_rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(back, old_font); DeleteObject(font);
    BitBlt(dc, 0, 0, o.size.cx, o.size.cy, back, 0, 0, SRCCOPY);
    SelectObject(back, back_old); DeleteObject(back_bitmap); DeleteDC(back);
    EndPaint(hwnd, &ps);
} }

fn point(l: LPARAM) -> POINT { POINT { x: (l & 0xFFFF) as i16 as i32, y: ((l >> 16) & 0xFFFF) as i16 as i32 } }

unsafe extern "system" fn procedure(hwnd: HWND, msg: u32, w: WPARAM, l: LPARAM) -> LRESULT { unsafe {
    if msg == WM_NCCREATE { let create = &*(l as *const CREATESTRUCTW); SetWindowLongPtrW(hwnd, GWLP_USERDATA, create.lpCreateParams as isize); }
    let raw = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *mut Overlay;
    if raw.is_null() { return DefWindowProcW(hwnd, msg, w, l); }
    if msg == WM_NCDESTROY {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        let mut overlay = Box::from_raw(raw);
        if !overlay.done { overlay.done = true; let boxed = Box::into_raw(Box::new(Outcome::Cancelled)); if PostMessageW(overlay.owner, SELECTED, 0, boxed as LPARAM) == 0 { drop(Box::from_raw(boxed)); } }
        return DefWindowProcW(hwnd, msg, w, l);
    }
    let overlay = &mut *raw;
    match msg {
        WM_ERASEBKGND => return 1,
        WM_PAINT => { paint(hwnd, overlay); return 0; }
        WM_LBUTTONDOWN => { let p = point(l); overlay.anchor = Some(p); overlay.current = p; SetCapture(hwnd); InvalidateRect(hwnd, std::ptr::null(), 0); return 0; }
        WM_MOUSEMOVE => { if overlay.anchor.is_some() { overlay.current = point(l); InvalidateRect(hwnd, std::ptr::null(), 0); } return 0; }
        WM_LBUTTONUP => {
            ReleaseCapture();
            if let Some(anchor) = overlay.anchor.take() {
                let r = normalized(anchor, point(l));
                if r.right - r.left >= MIN_DRAG && r.bottom - r.top >= MIN_DRAG / 2 { finish(hwnd, overlay, Some(r)); return 0; }
                InvalidateRect(hwnd, std::ptr::null(), 0); // too small: keep selecting
            }
            return 0;
        }
        WM_RBUTTONUP => { finish(hwnd, overlay, None); return 0; }
        WM_KEYDOWN if w == VK_ESCAPE as usize => { finish(hwnd, overlay, None); return 0; }
        WM_KILLFOCUS | WM_ACTIVATEAPP if overlay.anchor.is_none() && GetForegroundWindow() != hwnd => {
            // Another app took over (e.g. Alt+Tab): cancel rather than leave a frozen screen.
            if msg == WM_KILLFOCUS || w == 0 { finish(hwnd, overlay, None); return 0; }
        }
        _ => (),
    }
    DefWindowProcW(hwnd, msg, w, l)
} }
