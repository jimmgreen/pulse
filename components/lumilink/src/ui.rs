//! One WebView2 surface in the existing Win32 host. The frontend owns all layout/drawing.
mod model;
mod dialogs;
use model::{Action, CopyTarget, Model};
use anyhow::{Context, Result, ensure};
use base64::Engine;
use raw_window_handle::{HandleError, HasWindowHandle, RawWindowHandle, Win32WindowHandle, WindowHandle};
use serde_json::{Value, json};
use std::{num::NonZeroIsize, ptr::{null, null_mut}, sync::{mpsc, Arc, Mutex, atomic::{AtomicBool, AtomicU64, Ordering}}, path::PathBuf};
use wry::{WebContext, WebView, WebViewBuilder, WebViewBuilderExtWindows};
use windows_sys::Win32::{Foundation::*, Graphics::{Dwm::*, Gdi::*}, System::{LibraryLoader::GetModuleHandleW, DataExchange::*, Memory::*}, UI::{Controls::MARGINS, HiDpi::*, WindowsAndMessaging::*}};
use crate::{Options, auth::SharedAuth, clipboard, desktop::{self, wide}, identity::Identity, pulse_link, score, server::{self, Command, Event, Events, ScoreEvent}, transfer::FileCommand};
use windows_sys::Win32::UI::Input::KeyboardAndMouse::{RegisterHotKey, UnregisterHotKey, MOD_ALT, MOD_CONTROL, MOD_NOREPEAT};

const IPC_MESSAGE: u32 = WM_APP + 2;
const FILE_MESSAGE: u32 = WM_APP + 3;
const PAIR_TIMER: usize = 1;
const CONFIRM_TIMER: usize = 2;
const CLIPBOARD_TIMER: usize = 3;
const CLIPBOARD_SEND_TIMER: usize = 4;
const CLIPBOARD_WRITE_TIMER: usize = 5;
const CLIPBOARD_REFRESH_TIMER: usize = 6;
const SCORE_SELECT_TIMER: usize = 7;
const SCORE_TIMER: usize = 8;
const CHECK_TIMER: usize = 9;
const SCORE_HOTKEY: i32 = 1;
struct Window(HWND);
enum DesktopEvent {
    Activate(desktop::Request),
    TrayMenu,
    TaskbarCreated,
    Close,
    /// Window-affecting score work runs from the message loop, not inside the window procedure.
    ScoreSelect { from_button: bool },
    ScoreOverlay,
    ScoreSelected(score::select::Outcome),
}
struct ScoreRun { capture: score::capture::Capture, border: Option<score::capture::Border>, status: score::capture::Status }
struct WindowState {
    app: *mut App,
    desktop_tx: mpsc::SyncSender<DesktopEvent>,
    integrated: bool,
    taskbar_message: u32,
}
impl WindowState {
    fn post(&self, hwnd: HWND, event: DesktopEvent) -> bool {
        if self.desktop_tx.try_send(event).is_err() { return false; }
        unsafe { PostMessageW(hwnd, WM_NULL, 0, 0); }
        true
    }
}
enum NativeFiles {
    Selected { session: Option<String>, paths: Vec<PathBuf> },
    Saved { session: String, id: String, target: Option<PathBuf> },
    Notice(String),
}
enum FileDialog { Pick { session: String }, Save { session: String, id: String, name: String } }
impl HasWindowHandle for Window {
    fn window_handle(&self) -> std::result::Result<WindowHandle<'_>, HandleError> {
        let mut handle = Win32WindowHandle::new(NonZeroIsize::new(self.0 as isize).ok_or(HandleError::Unavailable)?);
        handle.hinstance = NonZeroIsize::new(unsafe { GetWindowLongPtrW(self.0, GWLP_HINSTANCE) });
        Ok(unsafe { WindowHandle::borrow_raw(RawWindowHandle::Win32(handle)) })
    }
}
impl Drop for Window { fn drop(&mut self) { unsafe { if IsWindow(self.0) != 0 { DestroyWindow(self.0); } } } }
struct PulseMode {
    rx: mpsc::Receiver<pulse_link::UiEvent>,
    test: bool,
    controller: bool,
    clipboard_at_start: bool,
    start_listener: Option<tokio::sync::oneshot::Sender<()>>,
}
struct App {
    hwnd: HWND, model: Model, webview: Option<WebView>, context: Option<WebContext>,
    tx: tokio::sync::mpsc::Sender<Command>, events: mpsc::Receiver<Event>, ipc: mpsc::Receiver<String>,
    native_files_tx: mpsc::SyncSender<NativeFiles>, native_files: mpsc::Receiver<NativeFiles>, dialog_busy: Arc<AtomicBool>,
    native_file_session: Arc<Mutex<Option<String>>>, latest_files: Arc<Mutex<Option<crate::transfer::Snapshot>>>,
    clipboard_listener: Option<clipboard::Listener>, clipboard_attempts: u8,
    clipboard_sync: Option<clipboard::sync::Policy>, remote_write: Option<clipboard::sync::Value>,
    explicit_remote: Option<clipboard::sync::Value>, clipboard_sequence: Option<u32>,
    clipboard_generation: Arc<AtomicU64>,
    clipboard_write_state: &'static str,
    write_attempts: u8, remote_write_failed: bool, suppress_sequence: Option<u32>, local_refresh_due: bool,
    ready: bool, running: bool, hidden_to_tray: bool, check: bool, check_started: bool, check_result: Option<Result<()>>,
    desktop_tx: mpsc::SyncSender<DesktopEvent>, score: Option<ScoreRun>, score_region: Option<score::capture::Region>,
    score_region_session: Option<String>,
    score_region_owner: Option<(u32, u32)>,
    selecting: bool, select_from_button: bool, select_started: Option<std::time::Instant>,
    pulse: Option<PulseMode>,
}
impl App {
    fn pulse_test(&self) -> bool { self.pulse.as_ref().is_some_and(|pulse| pulse.test) }
    fn capture_allowed(&self) -> bool { !self.model.preview() && self.pulse.as_ref().is_none_or(|pulse| !pulse.test && pulse.controller) }
    /// A selection whose result never arrived must not block the shortcut forever.
    fn selection_stale(&self) -> bool {
        self.selecting && !score::select::open() && self.select_started.is_none_or(|at| at.elapsed() > std::time::Duration::from_secs(2))
    }
    fn post_desktop(&self, event: DesktopEvent) -> Result<()> {
        self.desktop_tx.try_send(event).map_err(|_| anyhow::anyhow!("操作较多，请稍后重试"))?;
        unsafe { PostMessageW(self.hwnd, WM_NULL, 0, 0); }
        Ok(())
    }
    fn request_score_select(&mut self, from_button: bool) -> Result<()> {
        ensure!(self.capture_allowed(), "当前模式无法捕获屏幕");
        ensure!(self.model.score_available(), "请先连接 LumiLink 1.2.0 或更新版本的手机");
        if self.selection_stale() { self.selecting = false; }
        ensure!(!self.selecting, "正在框选谱面");
        if self.pulse.is_some() { self.begin_score_select(from_button); return Ok(()); }
        self.post_desktop(DesktopEvent::ScoreSelect { from_button })
    }
    /// Runs from the message loop. From the in-app button the window is minimised first so the
    /// overlay freezes the video, not LumiLink.
    fn begin_score_select(&mut self, from_button: bool) {
        if self.selection_stale() { self.selecting = false; }
        if self.selecting || !self.capture_allowed() || !self.model.score_available() { return; }
        self.selecting = true; self.select_from_button = from_button; self.select_started = Some(std::time::Instant::now());
        if from_button { unsafe {
            if self.pulse.is_none() { ShowWindow(self.hwnd, SW_MINIMIZE); }
            SetTimer(self.hwnd, SCORE_SELECT_TIMER, 350, None);
        } }
        else { self.open_overlay(); }
    }
    fn open_overlay(&mut self) {
        unsafe { KillTimer(self.hwnd, SCORE_SELECT_TIMER); }
        if !score::select::begin(self.hwnd) { self.score_selected(score::select::Outcome::Invalid("暂时无法打开框选画面，请重试")); }
    }
    fn score_selected(&mut self, outcome: score::select::Outcome) {
        if self.pulse.is_some() && (!self.selecting || !self.capture_allowed()) { return; }
        self.selecting = false; self.select_started = None;
        let failure = match outcome {
            score::select::Outcome::Region(region) => { self.start_score(region); if self.score.is_none() { self.model.score_notice } else { None } }
            score::select::Outcome::Invalid(text) => { self.model.score_notice = Some(text); Some(text) }
            score::select::Outcome::Cancelled => None,
        };
        // The card may be hidden behind the video, so a failed attempt brings LumiLink forward and says why.
        if self.pulse.is_none() && (failure.is_some() || (self.select_from_button && self.score.is_none())) { activate(self.hwnd); self.hidden_to_tray = false; self.publish(); }
        if let Some(text) = failure { self.file_notice(text); }
    }
    fn start_score(&mut self, region: score::capture::Region) {
        if !self.capture_allowed() || !self.model.score_available() { self.model.score_notice = Some("手机连接已改变，请重新框选"); return; }
        self.stop_capture();
        let window = region.window as HWND;
        let Some(client) = score::capture::client_rect(window) else { self.model.score_notice = Some("被框选的窗口已关闭"); return; };
        let Some(owner) = score_window_owner(window) else { self.model.score_notice = Some("被框选的窗口已关闭"); return; };
        let session = self.model.clipboard_session.clone().expect("available score requires an active session");
        let (width, height) = score::capture::Region::output_size(region.to_screen(client));
        let (tx, rx) = score::channel();
        if self.tx.try_send(Command::ScoreStart { session: session.clone(), width: width as u32, height: height as u32, frames: rx }).is_err() {
            self.model.score_notice = Some("操作队列暂忙，请重新框选"); return;
        }
        self.score = Some(ScoreRun { capture: score::capture::Capture::start(region, tx), border: score::capture::Border::new(), status: score::capture::Status::Live });
        self.score_region = Some(region); self.model.score_notice = None; self.model.score_resumable = true;
        self.score_region_session = Some(session);
        self.score_region_owner = Some(owner);
        self.model.score_capture = "live"; self.model.score_size = (width as u32, height as u32);
        unsafe { SetTimer(self.hwnd, SCORE_TIMER, 150, None); }
    }
    fn stop_capture(&mut self) {
        if self.score.take().is_some() { unsafe { KillTimer(self.hwnd, SCORE_TIMER); } }
        self.model.score_capture = "live";
    }
    fn stop_score(&mut self) {
        if self.pulse.is_some() && self.selecting {
            self.selecting = false;
            self.select_started = None;
            unsafe { KillTimer(self.hwnd, SCORE_SELECT_TIMER); }
            score::select::cancel(self.hwnd);
        }
        if self.score.is_some() {
            self.stop_capture();
            if let Some(session) = self.score_region_session.clone() { let _ = self.tx.try_send(Command::ScoreStop { session }); }
        }
        self.model.score_state = "idle";
    }
    /// Keeps the border on the region and reflects pauses. Publishes only on status changes.
    fn score_tick(&mut self) {
        use score::capture::Status;
        let Some(run) = &mut self.score else { return; };
        let state = run.capture.state();
        if let Some(border) = &mut run.border { border.place(state.rect.filter(|_| state.status != Status::Minimized), state.status != Status::Live); }
        if state.status == run.status { return; }
        run.status = state.status;
        if state.status == Status::Lost {
            self.stop_score(); self.model.score_notice = Some("被框选的窗口已关闭，投屏已停止");
            self.model.score_resumable = false;
            self.score_region = None;
            self.score_region_owner = None;
        } else {
            self.model.score_capture = match state.status { Status::Covered => "covered", Status::Minimized => "minimized", _ => "live" };
        }
        self.publish();
    }
    fn deliver(&self, message: Value) {
        if !self.ready { return; }
        if let Some(view) = &self.webview {
            // Serialized data only; the frontend uses textContent/escaping for user text.
            let _ = view.evaluate_script(&format!("window.LumiLink&&window.LumiLink.receive({message})"));
        }
    }
    fn publish(&self) { if !self.hidden_to_tray { self.deliver(json!({"kind": "snapshot", "state": self.model.snapshot()})); } }
    fn publish_clipboard(&self) { if !self.hidden_to_tray { self.deliver(json!({"kind": "clipboard", "session": self.model.clipboard_session, "clipboard": self.model.clipboard_snapshot()})); } }
    fn publish_files(&self) { if !self.hidden_to_tray { self.deliver(json!({"kind":"files", "session":self.model.files.session, "files":self.model.files})); } }
    fn file_notice(&self, text: &str) { self.deliver(json!({"kind":"file_notice","text":text})); }
    fn file_dialog(&self, dialog: FileDialog) -> Result<()> {
        ensure!(!self.model.preview(), "审阅模式不访问文件");
        ensure!(self.dialog_busy.compare_exchange(false, true, Ordering::AcqRel, Ordering::Relaxed).is_ok(), "请先完成当前文件选择");
        let busy = self.dialog_busy.clone(); let tx = self.native_files_tx.clone(); let hwnd = self.hwnd as usize;
        let started = std::thread::Builder::new().name("LumiLink-file-dialog".into()).spawn(move || {
            let outcome = match dialog {
                FileDialog::Pick { session } => dialogs::pick(hwnd).map(|paths| NativeFiles::Selected { session: Some(session), paths: paths.unwrap_or_default() }),
                FileDialog::Save { session, id, name } => dialogs::save(hwnd, &name).map(|target| NativeFiles::Saved { session, id, target }),
            }.unwrap_or_else(|error| NativeFiles::Notice(error.to_string()));
            busy.store(false, Ordering::Release);
            if tx.send(outcome).is_ok() { unsafe { PostMessageW(hwnd as _, FILE_MESSAGE, 0, 0); } }
        });
        if started.is_err() { self.dialog_busy.store(false, Ordering::Release); anyhow::bail!("暂时无法打开文件选择器，请重试"); }
        Ok(())
    }
    fn submit_file_command(&self, session: String, command: FileCommand) -> Result<()> {
        self.tx.try_send(Command::Files { session, command, reply: None }).map_err(|_| anyhow::anyhow!("操作队列暂忙，文件尚未提交，请重试"))
    }
    fn queue_files(&self, session: Option<String>, paths: Vec<PathBuf>) -> Result<()> {
        if paths.is_empty() { return Ok(()); }
        let session = session.filter(|id| self.model.file_session() == Some(id.as_str()))
            .context("连接已改变，文件尚未发送，请重新选择")?;
        ensure!(paths.len() <= 16, "一次最多选择16个文件，请分批发送");
        self.submit_file_command(session, FileCommand::Queue(paths))
    }
    fn drain_files(&mut self) {
        while let Ok(result) = self.native_files.try_recv() {
            if self.model.preview() { continue; }
            let result = match result {
                NativeFiles::Notice(text) => { self.file_notice(&text); continue; }
                NativeFiles::Selected { session, paths } => self.queue_files(session, paths),
                NativeFiles::Saved { session, id, target } => {
                    let Some(target) = target else { continue; };
                    if !self.model.file_task(&session, &id).is_ok_and(|task| task.direction == "receive" && task.state == "offered") { self.file_notice("接收请求已结束，未创建文件；请让手机重新发送"); continue; }
                    self.submit_file_command(session, FileCommand::Accept { id, target })
                }
            };
            if let Err(error) = result { self.file_notice(&error.to_string()); }
        }
    }
    fn resize(&self) { unsafe {
        if let Some(view) = &self.webview {
            let mut rect: RECT = std::mem::zeroed(); GetClientRect(self.hwnd, &mut rect);
            let _ = view.set_bounds(wry::Rect { position: wry::dpi::PhysicalPosition::new(0, 0).into(), size: wry::dpi::PhysicalSize::new(rect.right.max(1) as u32, rect.bottom.max(1) as u32).into() });
        }
    } }
    fn stop_clipboard(&mut self) {
        self.clipboard_generation.fetch_add(1, Ordering::AcqRel);
        self.clipboard_listener = None; self.clipboard_attempts = 0; self.model.clear_clipboard();
        self.remote_write = None; self.remote_write_failed = false; self.suppress_sequence = None; self.local_refresh_due = false;
        self.explicit_remote = None; self.clipboard_sequence = None;
        self.clipboard_write_state = "";
        if let Some(sync) = &mut self.clipboard_sync { sync.pause(); }
        unsafe { for timer in [CLIPBOARD_TIMER, CLIPBOARD_SEND_TIMER, CLIPBOARD_WRITE_TIMER, CLIPBOARD_REFRESH_TIMER] { KillTimer(self.hwnd, timer); } }
    }
    fn start_clipboard(&mut self) {
        if self.model.preview() { return; }
        self.stop_clipboard(); self.model.clipboard_on = true;
        if let Some(sync) = &mut self.clipboard_sync { sync.enabled = true; }
        if self.pulse_test() { return; }
        match clipboard::Listener::attach(self.hwnd) {
            Ok(listener) => { self.clipboard_listener = Some(listener); self.refresh_clipboard(); }
            Err(error) => {
                self.stop_clipboard();
                self.model.clipboard_on = false;
                self.model.clipboard_error = Some(error);
            }
        }
    }
    fn clipboard_needs_refresh(&self) -> bool {
        self.model.clipboard_on && !self.pulse_test()
            && (self.local_refresh_due || self.clipboard_sequence != Some(unsafe { GetClipboardSequenceNumber() }))
    }
    fn refresh_clipboard(&mut self) {
        if self.model.preview() || self.pulse_test() || !self.model.clipboard_on { return; }
        unsafe { KillTimer(self.hwnd, CLIPBOARD_TIMER); KillTimer(self.hwnd, CLIPBOARD_REFRESH_TIMER); }
        self.local_refresh_due = false;
        match clipboard::read_stamped(self.hwnd) {
            Ok((content, sequence)) => {
                let changed = self.model.clipboard_value.as_ref() != Some(&content);
                let recovered = self.model.clipboard_error.take().is_some();
                let fresh = self.clipboard_sequence != Some(sequence);
                self.clipboard_sequence = Some(sequence);
                self.clipboard_attempts = 0;
                if changed || recovered || fresh {
                    self.model.clipboard_value = Some(content); self.model.clipboard_revision += 1;
                    if changed || fresh { self.remote_write = None; self.explicit_remote = None; self.remote_write_failed = false; self.clipboard_write_state = ""; unsafe { KillTimer(self.hwnd, CLIPBOARD_WRITE_TIMER); } }
                    self.observe_clipboard();
                }
            }
            Err(error) => {
                if self.model.clipboard_error != Some(error) { self.model.clear_clipboard(); }
                self.model.clipboard_error = Some(error);
                self.clipboard_sequence = None;
                self.observe_clipboard();
                if error == clipboard::ReadError::Busy && self.clipboard_attempts < 6 { self.clipboard_attempts += 1; unsafe { SetTimer(self.hwnd, CLIPBOARD_TIMER, 80, None); } }
            }
        }
    }
    fn observe_clipboard(&mut self) {
        let text = match &self.model.clipboard_value {
            Some(clipboard::Content::Text { text, truncated: false }) if self.model.clipboard_error.is_none() => Some(text.as_str()), _ => None,
        };
        if let Some(sync) = &mut self.clipboard_sync { sync.local(text); }
        self.schedule_clipboard_send();
    }
    fn schedule_clipboard_send(&self) {
        // A one-shot debounce exists only while work is pending; no idle timer.
        if !self.pulse_test() && self.model.clipboard_error.is_none() && self.clipboard_sync.as_ref().is_some_and(|sync| sync.has_pending()) {
            unsafe { SetTimer(self.hwnd, CLIPBOARD_SEND_TIMER, 120, None); }
        }
    }
    fn send_clipboard(&mut self) {
        unsafe { KillTimer(self.hwnd, CLIPBOARD_SEND_TIMER); }
        if self.pulse_test() || !self.model.clipboard_on { return; }
        if self.clipboard_needs_refresh() { self.refresh_clipboard(); }
        let Some(sequence) = self.clipboard_sequence.filter(|sequence| *sequence == unsafe { GetClipboardSequenceNumber() }) else { return; };
        if self.model.clipboard_error.is_some() { return; }
        if let Some(sync) = &mut self.clipboard_sync { if let Some(value) = sync.take() {
            let stamp = value.as_ref().map(|value| value.version);
            let observation = server::ClipboardObservation {
                sequence,
                generation: self.clipboard_generation.load(Ordering::Acquire),
                current_generation: self.clipboard_generation.clone(),
            };
            if self.tx.try_send(Command::Clipboard { session: sync.session.clone(), value, observation }).is_err() {
                sync.failed_send(stamp); self.model.clipboard_sync_status = "同步队列暂忙，稍后重试"; self.schedule_clipboard_send();
            } else { self.model.clipboard_sync_status = "已发送，等待接收确认"; }
        } }
    }
    fn apply_remote_clipboard(&mut self) {
        unsafe { KillTimer(self.hwnd, CLIPBOARD_WRITE_TIMER); }
        if self.clipboard_needs_refresh() { self.refresh_clipboard(); }
        let Some(value) = self.remote_write.clone() else { return; };
        if !self.clipboard_sync.as_ref().is_some_and(|sync| sync.current(value.version)) { self.remote_write = None; return; }
        if self.pulse_test() {
            self.remote_write = None;
            self.model.clipboard_value = Some(clipboard::Content::Text { text: value.text.to_string(), truncated: false });
            self.model.clipboard_error = None; self.model.clipboard_revision += 1;
            self.model.clipboard_sync_status = "已接收手机文本";
            self.clipboard_write_state = "received";
            return;
        }
        if self.model.clipboard_text() == &*value.text { self.remote_write = None; self.remote_write_failed = false; self.model.clipboard_sync_status = "已同步到本机"; self.clipboard_write_state = "written"; return; }
        match clipboard::write(self.hwnd, &value.text) {
            Ok(sequence) => {
                self.suppress_sequence = Some(sequence); self.remote_write = None; self.remote_write_failed = false;
                self.clipboard_sequence = Some(sequence); self.explicit_remote = None;
                self.model.clipboard_value = Some(clipboard::Content::Text { text: value.text.to_string(), truncated: false });
                self.model.clipboard_error = None; self.model.clipboard_revision += 1; self.model.clipboard_sync_status = "已同步到本机";
                self.clipboard_write_state = "written";
            }
            Err(error) => {
                self.remote_write_failed = true; self.model.clipboard_sync_status = "手机文本未能写入本机剪贴板";
                self.clipboard_write_state = "write_failed";
                if matches!(error, clipboard::ReadError::Protected | clipboard::ReadError::FileClipboard) {
                    if self.pulse.is_some() { self.explicit_remote = Some(value); }
                    self.clipboard_write_state = if error == clipboard::ReadError::FileClipboard { "kept_files" } else { "kept_protected" };
                    self.model.clipboard_sync_status = match error {
                        clipboard::ReadError::FileClipboard => "已接收手机文本，剪贴板文件已保留",
                        _ => "已接收手机文本，受保护内容已保留",
                    };
                }
                if error == clipboard::ReadError::Busy && self.write_attempts < 6 {
                    self.write_attempts += 1; unsafe { SetTimer(self.hwnd, CLIPBOARD_WRITE_TIMER, 80, None); }
                } else { self.remote_write = None; }
            }
        }
    }
    fn synchronize_timers(&self) { unsafe {
        if self.model.pending.is_none() { KillTimer(self.hwnd, CONFIRM_TIMER); }
        if self.model.pair_expires.is_none() { KillTimer(self.hwnd, PAIR_TIMER); }
    } }
    fn drain_events(&mut self) {
        let mut full_state = false;
        let mut files_changed = false;
        let mut clipboard_changed = false;
        while let Ok(event) = self.events.try_recv() {
            if let Event::Files(snapshot) = &event { files_changed = true; full_state |= snapshot.session != self.model.files.session; }
            else if matches!(&event, Event::ClipboardRequest { .. } | Event::ClipboardReceived { .. } | Event::ClipboardAck { .. } | Event::ClipboardDeferred { .. }) { clipboard_changed = true; }
            else { full_state = true; }
            if matches!(&event, Event::PairRequest { .. }) { unsafe { SetTimer(self.hwnd, CONFIRM_TIMER, 45_000, None); } }
            match &event {
                Event::ClipboardSession { session, version } => {
                    self.clipboard_generation.fetch_add(1, Ordering::AcqRel);
                    self.remote_write = None; self.remote_write_failed = false; self.suppress_sequence = None;
                    self.explicit_remote = None;
                    self.clipboard_write_state = "";
                    unsafe { for timer in [CLIPBOARD_SEND_TIMER, CLIPBOARD_WRITE_TIMER, CLIPBOARD_REFRESH_TIMER] { KillTimer(self.hwnd, timer); } }
                    self.clipboard_sync = None;
                    if self.model.clipboard_on { self.refresh_clipboard(); }
                    if *version >= 2 {
                        let mut sync = clipboard::sync::Policy::new(session.clone(), self.model.clipboard_on);
                        let text = match &self.model.clipboard_value { Some(clipboard::Content::Text { text, truncated: false }) if self.model.clipboard_error.is_none() => Some(text.as_str()), _ => None };
                        sync.seed(text); self.clipboard_sync = Some(sync);
                    }
                }
                Event::ClipboardRequest { session } => {
                    if self.clipboard_sync.as_ref().is_some_and(|sync| sync.session == *session) {
                        if self.clipboard_needs_refresh() { self.refresh_clipboard(); }
                        if let Some(sync) = &mut self.clipboard_sync { sync.arm(); } self.schedule_clipboard_send();
                    }
                }
                Event::ClipboardReceived { session, value } => {
                    if self.clipboard_sync.as_ref().is_some_and(|sync| sync.session == *session) {
                        if self.clipboard_needs_refresh() { self.refresh_clipboard(); }
                        let apply = self.clipboard_sync.as_mut().and_then(|sync| sync.receive(value.clone()));
                        if let Some(value) = apply { self.explicit_remote = None; self.remote_write = Some(value); self.remote_write_failed = false; self.write_attempts = 0; self.apply_remote_clipboard(); }
                        self.schedule_clipboard_send();
                    }
                }
                Event::ClipboardAck { session, version } => {
                    if let Some(sync) = &mut self.clipboard_sync { if sync.session == *session { sync.ack(*version); if !self.remote_write_failed { self.model.clipboard_sync_status = "手机已接收 · 仅在前台写入"; } self.schedule_clipboard_send(); } }
                }
                Event::ClipboardDeferred { session, version } => {
                    if let Some(sync) = &mut self.clipboard_sync { if sync.session == *session { sync.failed_send(*version); self.schedule_clipboard_send(); } }
                }
                Event::Score(ScoreEvent::Stopped(_)) => self.stop_capture(),
                Event::Disconnected => {
                    self.clipboard_generation.fetch_add(1, Ordering::AcqRel);
                    if self.pulse.is_some() { self.stop_score(); self.model.score_resumable = false; self.score_region = None; self.score_region_session = None; self.score_region_owner = None; }
                    else { self.stop_capture(); }
                    self.clipboard_sync = None; self.remote_write = None; self.remote_write_failed = false;
                    self.explicit_remote = None;
                    self.clipboard_write_state = "";
                    unsafe { KillTimer(self.hwnd, CLIPBOARD_SEND_TIMER); KillTimer(self.hwnd, CLIPBOARD_WRITE_TIMER); }
                }
                _ => (),
            }
            self.model.event(event);
        }
        let latest = self.latest_files.lock().unwrap().take();
        if let Some(snapshot) = latest {
            files_changed = true; full_state |= snapshot.session != self.model.files.session;
            self.model.event(Event::Files(snapshot));
        }
        *self.native_file_session.lock().unwrap() = self.model.files.session.clone();
        self.synchronize_timers(); if full_state { self.publish(); } else { if clipboard_changed { self.publish_clipboard(); } if files_changed { self.publish_files(); } }
    }
    fn command(&mut self, action: Action) -> Result<Value> {
        match action {
            Action::PickFiles {} => {
                ensure!(self.model.connected && self.model.files.supported, "请先连接支持文件传输的手机");
                if self.model.preview() { self.file_notice("界面审阅：不会打开文件或发送内容"); } else {
                    let session = self.model.file_session().context("连接状态已改变，请重试")?.to_owned();
                    self.file_dialog(FileDialog::Pick { session })?;
                }
                Ok(json!({}))
            }
            Action::FileAccept { session, id } => {
                let task = self.model.file_task(&session, &id)?;
                ensure!(task.direction == "receive" && task.state == "offered", "接收请求已经结束");
                let name = task.name.clone();
                if self.model.preview() { self.file_notice("界面审阅：不会创建或保存文件"); } else { self.file_dialog(FileDialog::Save { session, id, name })?; }
                Ok(json!({}))
            }
            Action::ScoreSelect {} => { self.request_score_select(true)?; Ok(json!({})) }
            Action::ScoreStop {} => { self.stop_score(); self.model.score_notice = None; Ok(json!({})) }
            Action::ScoreResume {} => {
                ensure!(self.capture_allowed(), "当前模式无法捕获屏幕");
                ensure!(self.pulse.is_none() || self.score_region_session.is_some() && self.score_region_session == self.model.clipboard_session, "手机连接已改变，请重新框选");
                let region = self.score_region.filter(|r| self.score_region_owner.is_some() && score_window_owner(r.window as HWND) == self.score_region_owner).context("上次框选的窗口已关闭，请重新框选")?;
                self.start_score(region);
                if let Some(text) = self.model.score_notice { anyhow::bail!(text); }
                Ok(json!({}))
            }
            Action::Ready {} => { self.ready = true; Ok(json!({})) }
            Action::OpenPairing {} => { self.model.open_pairing()?; unsafe { SetTimer(self.hwnd, PAIR_TIMER, 300_000, None); } Ok(json!({})) }
            Action::ClosePairing {} => { self.model.close_pairing(); Ok(json!({})) }
            Action::ConfirmPairing { accept } => { self.model.confirm(accept)?; Ok(json!({})) }
            Action::Preview { screen } => { self.model.preview_screen(screen)?; Ok(json!({})) }
            Action::DismissError {} => { self.model.issue = None; Ok(json!({})) }
            Action::ClipboardFull {} => Ok(json!({"text": self.model.clipboard_text()})),
            Action::ToggleClipboard {} => {
                if self.model.preview() { self.model.clipboard_on = !self.model.clipboard_on; self.model.clear_clipboard(); if self.model.clipboard_on { self.model.clipboard_value = Some(clipboard::Content::Text { text: "会议时间改为下午 3 点\r\n这是本机文本的示例。".into(), truncated: false }); } }
                else if self.model.clipboard_on { self.model.clipboard_on = false; self.stop_clipboard(); } else { self.start_clipboard(); }
                Ok(json!({}))
            }
            Action::RefreshClipboard {} => { if !self.model.preview() { self.clipboard_attempts = 0; if self.model.clipboard_on { self.refresh_clipboard(); } else { self.start_clipboard(); } } Ok(json!({})) }
            Action::Copy { target } => {
                if !self.model.preview() {
                    let value = match target { CopyTarget::Address => self.model.address(), CopyTarget::Fingerprint => self.model.fingerprint.clone(), CopyTarget::PairUri => self.model.pair_uri.clone(), CopyTarget::Clipboard => self.model.clipboard_text().into() };
                    ensure!(!value.is_empty(), "当前没有可复制的内容"); copy_text(self.hwnd, &value)?;
                }
                Ok(json!({}))
            }
            Action::CloseApp {} => { unsafe { PostMessageW(self.hwnd, WM_CLOSE, 0, 0); } Ok(json!({})) }
            action => {
                let command = self.model.command(action)?;
                if self.model.preview() {
                    match command {
                        Command::Ping => self.model.event(Event::Latency(8)),
                        Command::Disconnect => self.model.event(Event::Disconnected),
                        Command::Revoke => { self.model.preview_trusted = false; self.model.connected = false; self.model.close_pairing(); }
                        Command::Send { .. } | Command::Stop | Command::GracefulStop | Command::Clipboard { .. } | Command::Files { .. } | Command::ScoreStart { .. } | Command::ScoreStop { .. } => (),
                    }
                } else {
                    if matches!(command, Command::Revoke) { self.model.close_pairing(); }
                    self.tx.try_send(command).map_err(|_| anyhow::anyhow!("操作队列已满，请稍后重试"))?;
                }
                Ok(json!({}))
            }
        }
    }
    fn pulse_file(&self, session: String, command: FileCommand, reply: &mut Option<pulse_link::Reply>) -> Result<Value> {
        let permit = self.tx.try_reserve().map_err(|_| anyhow::anyhow!("操作队列暂忙，文件尚未提交，请重试"))?;
        permit.send(Command::Files { session, command, reply: reply.take() });
        Ok(json!({}))
    }

    fn pulse_clipboard_text(&self) -> &str {
        self.explicit_remote.as_ref().filter(|value| self.clipboard_sync.as_ref().is_some_and(|sync| sync.current(value.version)))
            .map(|value| value.text.as_ref()).unwrap_or_else(|| self.model.clipboard_text())
    }

    fn pulse_command(&mut self, action: pulse_link::Action, reply: &mut Option<pulse_link::Reply>) -> Result<Value> {
        use pulse_link::Action as Pulse;
        match action {
            Pulse::Snapshot {} | Pulse::Watch {} => {
                let mut snapshot = self.model.pulse_snapshot();
                snapshot["clipboard"]["canCopy"] = (!self.pulse_clipboard_text().is_empty()).into();
                snapshot["clipboard"]["writeState"] = self.clipboard_write_state.into();
                Ok(snapshot)
            }
            Pulse::OpenPairing {} => {
                if self.model.pair_expires.is_none_or(|expiry| expiry <= std::time::Instant::now()) { self.command(Action::OpenPairing {})?; }
                self.model.pairing_details()
            }
            Pulse::ConfirmPairing { request_id, accept } => { self.model.confirm_current(&request_id, accept)?; Ok(json!({})) }
            Pulse::ClosePairing {} => self.command(Action::ClosePairing {}),
            Pulse::Disconnect {} => self.command(Action::Disconnect {}),
            Pulse::Revoke {} => {
                ensure!(!self.model.auth.as_ref().is_some_and(|auth| auth.lock().unwrap().read_only()),
                    "联调使用只读信任记录");
                self.command(Action::Revoke {})
            }
            Pulse::Ping {} => self.command(Action::Ping {}),
            Pulse::QueueFiles { session, paths } => {
                ensure!(self.model.file_session() == Some(&session), "连接已改变，文件尚未发送，请重新选择");
                ensure!(!paths.is_empty() && paths.len() <= 16, "一次需要选择 1 到 16 个文件");
                ensure!(paths.iter().all(|path| pulse_link::local_file_path(path)), "请选择本机的绝对文件路径");
                self.pulse_file(session, FileCommand::Queue(paths), reply)
            }
            Pulse::FileAccept { session, id, path } => {
                let task = self.model.file_task(&session, &id)?;
                ensure!(task.direction == "receive" && task.state == "offered", "接收请求已经结束");
                ensure!(pulse_link::local_file_path(&path), "请选择本机的绝对保存路径");
                self.pulse_file(session, FileCommand::Accept { id, target: path }, reply)
            }
            Pulse::FileReject { session, id } => self.pulse_file_action(Action::FileReject { session, id }, reply),
            Pulse::FileCancel { session, id } => self.pulse_file_action(Action::FileCancel { session, id }, reply),
            Pulse::FileRetry { session, id } => self.pulse_file_action(Action::FileRetry { session, id }, reply),
            Pulse::SetClipboard { enabled } => {
                if enabled != self.model.clipboard_on { self.command(Action::ToggleClipboard {})?; }
                ensure!(self.model.clipboard_on == enabled, "暂时无法监听本机剪贴板");
                Ok(json!({}))
            }
            Pulse::RefreshClipboard {} => {
                ensure!(self.model.clipboard_on, "请先启用剪贴板同步");
                self.clipboard_attempts = 0;
                self.refresh_clipboard();
                Ok(json!({}))
            }
            Pulse::ClipboardFull {} | Pulse::CopyClipboard {} => {
                if self.clipboard_needs_refresh() { self.refresh_clipboard(); }
                let text = self.pulse_clipboard_text();
                if matches!(action, Pulse::ClipboardFull {}) { return Ok(json!({"text":text})); }
                ensure!(!self.pulse_test() && !text.is_empty(), "当前没有可复制的内容");
                copy_text(self.hwnd, text)?;
                let text = text.to_owned();
                let sequence = unsafe { GetClipboardSequenceNumber() };
                self.suppress_sequence = Some(sequence); self.clipboard_sequence = Some(sequence);
                self.model.clipboard_value = Some(clipboard::Content::Text { text, truncated: false });
                self.model.clipboard_error = None; self.model.clipboard_revision += 1;
                self.explicit_remote = None; self.remote_write = None; self.remote_write_failed = false;
                self.model.clipboard_sync_status = "已复制到本机剪贴板";
                self.clipboard_write_state = "copied";
                Ok(json!({}))
            }
            Pulse::ScoreSelect {} => self.command(Action::ScoreSelect {}),
            Pulse::ScoreStop {} => self.command(Action::ScoreStop {}),
            Pulse::ScoreResume {} => self.command(Action::ScoreResume {}),
            Pulse::Send { text } => {
                crate::protocol::check_text(&text)?;
                let session = self.model.clipboard_session.clone().filter(|_| self.model.connected).context("请先连接手机")?;
                let permit = self.tx.try_reserve().map_err(|_| anyhow::anyhow!("操作队列暂忙，消息尚未发送，请重试"))?;
                permit.send(Command::Send { text, session, reply: reply.take().unwrap() });
                Ok(json!({}))
            }
            Pulse::Messages {} => Ok(self.model.messages()),
            Pulse::Shutdown {} => { self.stop_score(); self.model.close_pairing(); self.stop_clipboard(); Ok(json!({})) }
        }
    }

    fn pulse_file_action(&self, action: Action, reply: &mut Option<pulse_link::Reply>) -> Result<Value> {
        let Command::Files { session, command, .. } = self.model.command(action)? else { unreachable!("expected file action") };
        self.pulse_file(session, command, reply)
    }

    fn drain_pulse(&mut self) -> bool {
        while let Some(event) = self.pulse.as_ref().and_then(|pulse| pulse.rx.try_recv().ok()) {
            match event {
                pulse_link::UiEvent::Controller(connected) => {
                    let pulse = self.pulse.as_mut().unwrap();
                    pulse.controller = connected;
                    if connected {
                        if let Some(start) = pulse.start_listener.take() {
                            if pulse.clipboard_at_start { self.start_clipboard(); }
                            let _ = start.send(());
                        }
                    } else { self.stop_score(); self.model.close_pairing(); }
                }
                pulse_link::UiEvent::Request(action, reply) => {
                    if reply.is_closed() { continue; }
                    // Consume the newest protocol events before checking a pairing request
                    // or file/session ID supplied by the controller.
                    self.drain_events();
                    let mut reply = Some(reply);
                    let result = self.pulse_command(action, &mut reply);
                    if let Some(reply) = reply { let _ = reply.send(result); }
                }
                pulse_link::UiEvent::Shutdown => return true,
            }
            self.synchronize_timers();
        }
        false
    }
    fn drain_ipc(&mut self) {
        while let Ok(body) = self.ipc.try_recv() {
            if self.check && body.starts_with("{\"stage\":") { println!("WebView check stage: {}", &body[..body.len().min(200)]); continue; }
            if self.check && body.starts_with("{\"diagnostic\":") {
                let value: Value = serde_json::from_str(&body).unwrap_or_default();
                self.check_result = Some(Err(anyhow::anyhow!("WebView script error: {}", value["diagnostic"].as_str().unwrap_or("unknown"))));
                unsafe { PostMessageW(self.hwnd, WM_CLOSE, 0, 0); } continue;
            }
            if self.check && body.starts_with("{\"check\":") {
                let value: Value = serde_json::from_str(&body).unwrap_or_default();
                let hidden = unsafe { GetWindowLongW(self.hwnd, GWL_STYLE) as u32 & WS_VISIBLE == 0 };
                let passed = hidden && value.get("check").and_then(Value::as_bool) == Some(true);
                self.check_result = Some(if passed { Ok(()) } else { Err(anyhow::anyhow!("WebView smoke check failed: {}", value.get("error").and_then(Value::as_str).unwrap_or("unknown"))) });
                if passed { println!("Hidden WebView2 check: {} assertions passed; no visible window, LAN listener, identity or system clipboard used", value.get("assertions").and_then(Value::as_u64).unwrap_or(0)); }
                unsafe { PostMessageW(self.hwnd, WM_CLOSE, 0, 0); } continue;
            }
            let Ok(request) = model::decode(&body) else { continue; };
            let clipboard_only = matches!(&request.command, Action::ToggleClipboard {} | Action::RefreshClipboard {} | Action::ClipboardFull {});
            let files_only = matches!(&request.command, Action::PickFiles {} | Action::FileAccept { .. } | Action::FileReject { .. } | Action::FileCancel { .. } | Action::FileRetry { .. });
            let result = self.command(request.command); self.synchronize_timers(); if clipboard_only { self.publish_clipboard(); } else if files_only { self.publish_files(); } else { self.publish(); }
            self.deliver(match result { Ok(data) => json!({"kind":"reply","id":request.id,"ok":true,"data":data}), Err(error) => json!({"kind":"reply","id":request.id,"ok":false,"error":error.to_string()}) });
            self.start_check();
        }
    }
    fn start_check(&mut self) {
        if self.check && self.ready && !self.check_started { if let Some(view) = &self.webview {
            self.check_started = true; let _ = view.evaluate_script(include_str!("../web/check.js"));
        } }
    }
}

fn score_window_owner(hwnd: HWND) -> Option<(u32, u32)> {
    let mut pid = 0;
    let thread = unsafe { GetWindowThreadProcessId(hwnd, &mut pid) };
    (thread != 0 && pid != 0).then_some((thread, pid))
}
fn document() -> String {
    let icon = base64::engine::general_purpose::STANDARD.encode(include_bytes!("../resources/lumilink.png"));
    include_str!("../web/index.html").replace("/*__LUMILINK_STYLES__*/", include_str!("../web/styles.css"))
        .replace("__LUMILINK_ICON__", &format!("data:image/png;base64,{icon}")).replace("/*__LUMILINK_APP__*/", include_str!("../web/app.js"))
}
fn configure_backdrop(hwnd: HWND) { unsafe {
    let dark: i32 = 0;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE as _, &dark as *const _ as _, 4);
    let material = DWMSBT_TRANSIENTWINDOW;
    if DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE as _, &material as *const _ as _, 4) >= 0 {
        DwmExtendFrameIntoClientArea(hwnd, &MARGINS { cxLeftWidth: -1, cxRightWidth: -1, cyTopHeight: -1, cyBottomHeight: -1 });
    }
} }
fn copy_text(hwnd: HWND, value: &str) -> Result<()> { unsafe {
    ensure!(OpenClipboard(hwnd) != 0, "剪贴板正被占用，请稍后重试");
    struct Close; impl Drop for Close { fn drop(&mut self) { unsafe { CloseClipboard(); } } }
    let _close = Close; let words = wide(value); let memory = GlobalAlloc(GMEM_MOVEABLE, words.len() * 2);
    ensure!(!memory.is_null(), "没有足够内存完成复制");
    let pointer = GlobalLock(memory); if pointer.is_null() { GlobalFree(memory); anyhow::bail!("暂时无法复制"); }
    std::ptr::copy_nonoverlapping(words.as_ptr(), pointer as *mut u16, words.len()); GlobalUnlock(memory);
    if EmptyClipboard() == 0 || SetClipboardData(13, memory).is_null() { GlobalFree(memory); anyhow::bail!("复制暂未完成，请重试"); } Ok(())
} }
unsafe extern "system" fn procedure(hwnd: HWND, msg: u32, w: WPARAM, l: LPARAM) -> LRESULT { unsafe {
    if msg == WM_NCCREATE { let create = &*(l as *const CREATESTRUCTW); SetWindowLongPtrW(hwnd, GWLP_USERDATA, create.lpCreateParams as isize); }
    let state = (GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *const WindowState).as_ref();
    if let Some(state) = state {
        // Handle synchronous Shell messages without borrowing App. The message loop owns
        // visibility changes and modal UI, which can dispatch messages to this window again.
        match msg {
            WM_COPYDATA => {
                if state.integrated {
                    if let Some(request) = desktop::copy_request(l) {
                        return state.post(hwnd, DesktopEvent::Activate(request)) as LRESULT;
                    }
                }
                return 0;
            }
            WM_CLOSE => { state.post(hwnd, DesktopEvent::Close); return 0; }
            WM_ENDSESSION if w != 0 => { PostQuitMessage(0); return 0; }
            WM_NCDESTROY => { SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0); return DefWindowProcW(hwnd, msg, w, l); }
            desktop::TRAY_MESSAGE if state.integrated => {
                let event = match desktop::tray_event(l) {
                    Some(desktop::TrayEvent::Open) => DesktopEvent::Activate(desktop::Request::Open),
                    Some(desktop::TrayEvent::Menu) => DesktopEvent::TrayMenu,
                    None => return 0,
                };
                state.post(hwnd, event);
                return 0;
            }
            id if id != 0 && id == state.taskbar_message => { state.post(hwnd, DesktopEvent::TaskbarCreated); return 0; }
            WM_HOTKEY if w == SCORE_HOTKEY as usize => { state.post(hwnd, DesktopEvent::ScoreSelect { from_button: false }); return 0; }
            score::select::SELECTED => {
                let outcome = *Box::from_raw(l as *mut score::select::Outcome);
                state.post(hwnd, DesktopEvent::ScoreSelected(outcome));
                return 0;
            }
            _ => (),
        }
        let app = &mut *state.app;
        match msg {
        WM_SIZE => { if w != SIZE_MINIMIZED as usize { app.resize(); } return 0; }
        WM_DPICHANGED => { let r = &*(l as *const RECT); SetWindowPos(hwnd, null_mut(), r.left, r.top, r.right-r.left, r.bottom-r.top, SWP_NOZORDER|SWP_NOACTIVATE); app.resize(); return 0; }
        WM_GETMINMAXINFO => { let info = &mut *(l as *mut MINMAXINFO); let dpi = GetDpiForWindow(hwnd).max(96); info.ptMinTrackSize = POINT { x: (760 * dpi / 96) as i32, y: (480 * dpi / 96) as i32 }; return 0; }
        WM_ERASEBKGND => return 1,
        WM_PAINT => { let mut paint: PAINTSTRUCT = std::mem::zeroed(); let dc = BeginPaint(hwnd, &mut paint); FillRect(dc, &paint.rcPaint, GetStockObject(BLACK_BRUSH) as _); EndPaint(hwnd, &paint); return 0; }
        WM_DWMCOMPOSITIONCHANGED => { configure_backdrop(hwnd); return 0; }
        m if m == WM_APP + 1 => { app.drain_events(); return 0; }
        IPC_MESSAGE => { app.drain_ipc(); return 0; }
        pulse_link::WINDOW_MESSAGE => return 0,
        FILE_MESSAGE => { app.drain_files(); return 0; }
        WM_CLIPBOARDUPDATE => { if app.model.clipboard_on && !app.model.preview() && !app.pulse_test() {
            let sequence = GetClipboardSequenceNumber();
            if app.suppress_sequence == Some(sequence) { app.suppress_sequence = None; return 0; }
            app.suppress_sequence = None; app.clipboard_attempts = 0; app.local_refresh_due = true;
            // Read events are coalesced before allocating/decoding the bounded snapshot.
            SetTimer(hwnd, CLIPBOARD_REFRESH_TIMER, 120, None);
        } return 0; }
        WM_TIMER => { match w {
            PAIR_TIMER => { app.model.close_pairing(); app.model.fail("配对入口已经过期", "重新生成二维码，再用手机扫码即可。", ""); app.synchronize_timers(); app.publish(); }
            CONFIRM_TIMER => { app.model.decline(); KillTimer(hwnd, CONFIRM_TIMER); app.model.fail("这次确认已经超时", "没有新增信任设备。请让手机重新连接，并及时确认。", ""); app.publish(); }
            CLIPBOARD_TIMER => { app.refresh_clipboard(); app.publish_clipboard(); }
            CLIPBOARD_REFRESH_TIMER => { app.refresh_clipboard(); app.publish_clipboard(); }
            CLIPBOARD_SEND_TIMER => { app.send_clipboard(); app.publish_clipboard(); }
            CLIPBOARD_WRITE_TIMER => { app.apply_remote_clipboard(); app.publish_clipboard(); }
            SCORE_SELECT_TIMER => { KillTimer(hwnd, SCORE_SELECT_TIMER); state.post(hwnd, DesktopEvent::ScoreOverlay); }
            SCORE_TIMER => app.score_tick(),
            CHECK_TIMER => { app.check_result = Some(Err(anyhow::anyhow!("Hidden WebView check timed out (page ready: {})", app.ready))); PostMessageW(hwnd, WM_CLOSE, 0, 0); }
            _ => (),
        } return 0; }
        WM_DESTROY => { if app.running { PostQuitMessage(0); } return 0; }
        _ => (),
    } }
    DefWindowProcW(hwnd, msg, w, l)
} }

fn activate(hwnd: HWND) { unsafe {
    ShowWindow(hwnd, if IsIconic(hwnd) != 0 { SW_RESTORE } else { SW_SHOW });
    SetForegroundWindow(hwnd);
} }

fn native_notice(hwnd: HWND, text: &str) { unsafe {
    MessageBoxW(hwnd, wide(text).as_ptr(), wide("LumiLink").as_ptr(), MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
} }

pub fn file_send_error(message: &str) { native_notice(null_mut(), message); }

fn launch(opts: Options, identity: Option<Identity>, auth: Option<SharedAuth>, startup_error: Option<String>, check: bool, mut desktop: Option<desktop::Launch>, pulse: Option<pulse_link::Options>) -> Result<()> {
    let (tx, commands) = tokio::sync::mpsc::channel(32); let(events_tx, events) = mpsc::sync_channel(128); let(ipc_tx, ipc) = mpsc::sync_channel(64);
    let (native_files_tx, native_files) = mpsc::sync_channel(32);
    let (desktop_tx, desktop_rx) = mpsc::sync_channel(8);
    let (pulse_tx, pulse_rx) = mpsc::sync_channel(8);
    let managed = pulse.is_some();
    let (gate_tx, gate_rx) = tokio::sync::oneshot::channel();
    let pulse_mode = pulse.as_ref().map(|options| PulseMode {
        rx: pulse_rx,
        test: options.test,
        controller: false,
        clipboard_at_start: options.clipboard_at_start,
        start_listener: Some(gate_tx),
    });
    let start_listener = managed.then_some(gate_rx);
    let native_file_session = Arc::new(Mutex::new(None)); let latest_files = Arc::new(Mutex::new(None));
    let fingerprint = identity.as_ref().map(|i| i.fingerprint.clone()).unwrap_or_default();
    let mut app = Box::new(App { hwnd: null_mut(), model: Model::new(opts.clone(), fingerprint, auth.clone()), webview: None, context: None,
        tx, events, ipc, native_files_tx, native_files, dialog_busy: Arc::new(AtomicBool::new(false)), native_file_session: native_file_session.clone(), latest_files: latest_files.clone(), clipboard_listener: None, clipboard_attempts: 0, clipboard_sync: None, remote_write: None,
        explicit_remote: None, clipboard_sequence: None, clipboard_generation: Arc::new(AtomicU64::new(0)), clipboard_write_state: "", write_attempts: 0, remote_write_failed: false, suppress_sequence: None, local_refresh_due: false,
        ready: false, running: false, hidden_to_tray: managed || desktop.as_ref().is_some_and(|launch| launch.hidden), check, check_started: false, check_result: None,
        desktop_tx: desktop_tx.clone(), score: None, score_region: None, score_region_session: None, score_region_owner: None, selecting: false, select_from_button: false, select_started: None, pulse: pulse_mode });
    app.model.keep_messages = managed;
    if let Some(error) = startup_error { app.model.fail("LumiLink 暂时无法打开", "启动时遇到了问题。请检查设备状态后重新打开。", &error); }
    unsafe {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        let instance = GetModuleHandleW(null());
        let class = desktop.as_ref().map(|launch| launch.class.clone()).unwrap_or_else(|| wide(if managed { "LumiLinkPulseHostWindow" } else { "LumiLinkWebViewWindow" }));
        let taskbar_message = if desktop.is_some() { RegisterWindowMessageW(wide("TaskbarCreated").as_ptr()) } else { 0 };
        let mut window_state = WindowState { app: &mut *app, desktop_tx, integrated: desktop.is_some(), taskbar_message };
        let icon = LoadImageW(instance, 1usize as _, IMAGE_ICON, 32, 32, LR_SHARED);
        let window_class = WNDCLASSW { lpfnWndProc: Some(procedure), hInstance: instance, lpszClassName: class.as_ptr(), hIcon: icon, hCursor: LoadCursorW(null_mut(), IDC_ARROW), ..std::mem::zeroed() };
        ensure!(RegisterClassW(&window_class) != 0 || GetLastError() == 1410, "cannot register window");
        let scale = GetDpiForSystem() as f64 / 96.0;
        let style = if managed { WS_POPUP } else { WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN };
        let mut work: RECT = std::mem::zeroed(); SystemParametersInfoW(SPI_GETWORKAREA, 0, &mut work as *mut _ as _, 0);
        let mut bounds = RECT { left: 0, top: 0, right: (1300.0 * scale) as i32, bottom: (900.0 * scale) as i32 }; AdjustWindowRect(&mut bounds, style, 0);
        let hwnd = CreateWindowExW(if managed { WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE } else { 0 }, class.as_ptr(), wide(if opts.ui_preview { "LumiLink · 界面审阅" } else { "LumiLink" }).as_ptr(), style, CW_USEDEFAULT, CW_USEDEFAULT,
            (bounds.right-bounds.left).min((work.right-work.left-32).max(760)), (bounds.bottom-bounds.top).min((work.bottom-work.top-32).max(480)), null_mut(), null_mut(), instance, &mut window_state as *mut _ as _);
        ensure!(!hwnd.is_null(), "cannot create window"); let window = Window(hwnd); app.hwnd = hwnd;
        let small = if managed { null_mut() } else { LoadImageW(instance, 1usize as _, IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED) };
        let pulse_host = pulse.map(|options| pulse_link::Host::start(options, hwnd as usize, pulse_tx)).transpose()?;
        if !managed {
        SendMessageW(hwnd, WM_SETICON, ICON_BIG as usize, icon as isize);
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL as usize, small as isize);
        configure_backdrop(hwnd);
        let cache = if check { std::path::PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target/webview-check-profile") }
            else if opts.ui_preview { std::env::temp_dir().join("LumiLink-UI-Review-WebView") } else { opts.state.join("webview-cache") };
        let mut context = WebContext::new(Some(cache));
        let mut rect: RECT = std::mem::zeroed(); GetClientRect(hwnd, &mut rect);
        let page_tx = ipc_tx.clone();
        let content = document().into_bytes();
        let drop_tx = app.native_files_tx.clone(); let accept_drop = !opts.ui_preview && !check;
        let view = WebViewBuilder::new_with_web_context(&mut context)
            .with_custom_protocol("lumilink".into(), move |_, request| {
                let found = matches!(request.uri().path(), "/" | "/index.html");
                wry::http::Response::builder().status(if found { 200 } else { 404 }).header("Content-Type", "text/html; charset=utf-8")
                    .header("Cache-Control", "no-store")
                    .body(std::borrow::Cow::Owned(if found { content.clone() } else { b"Not found".to_vec() })).expect("fixed response headers")
            })
            .with_url("lumilink://localhost/index.html").with_transparent(true).with_devtools(false).with_focused(!check && !app.hidden_to_tray)
            .with_general_autofill_enabled(false).with_browser_accelerator_keys(false)
            .with_initialization_script(if check { "addEventListener('error',e=>window.ipc.postMessage(JSON.stringify({diagnostic:e.message})))" } else { "" })
            .with_on_page_load_handler(move |event, _| { if check { let stage = match event { wry::PageLoadEvent::Started => "started", wry::PageLoadEvent::Finished => "finished" }; let _ = page_tx.try_send(format!("{{\"stage\":\"page {stage}\"}}")); PostMessageW(hwnd, IPC_MESSAGE, 0, 0); } })
            .with_bounds(wry::Rect { position: wry::dpi::PhysicalPosition::new(0, 0).into(), size: wry::dpi::PhysicalSize::new(rect.right.max(1) as u32, rect.bottom.max(1) as u32).into() })
            .with_navigation_handler(|url| matches!(url.split('#').next().unwrap_or(""), "lumilink://localhost/index.html" | "http://lumilink.localhost/index.html"))
            .with_new_window_req_handler(|_, _| wry::NewWindowResponse::Deny)
            .with_drag_drop_handler(move |event| {
                if accept_drop { if let wry::DragDropEvent::Drop { paths, .. } = event {
                    let session = native_file_session.lock().unwrap().clone();
                    let value = if paths.len() <= 16 { NativeFiles::Selected { session, paths } } else { NativeFiles::Notice("一次最多拖入16个文件，请分批发送".into()) };
                    if drop_tx.try_send(value).is_ok() { PostMessageW(hwnd, FILE_MESSAGE, 0, 0); }
                } }
                true
            })
            .with_ipc_handler(move |request| { let body = request.into_body(); if body.len() <= model::IPC_LIMIT && ipc_tx.try_send(body).is_ok() { PostMessageW(hwnd, IPC_MESSAGE, 0, 0); } })
            .build_as_child(&window).context("无法初始化 Microsoft Edge WebView2，请确认 Windows WebView2 Runtime 已安装")?;
        app.webview = Some(view); app.context = Some(context); app.resize(); if app.ready { app.publish(); app.start_check(); }
        }
        let worker = if let (Some(identity), Some(auth)) = (identity, auth) {
            let events = Events { tx: Some(events_tx), hwnd: hwnd as usize, files: Some(latest_files), files_generation: Arc::new(AtomicU64::new(0)), generation: 0 }; let options = opts.clone();
            Some(std::thread::spawn(move || {
                let result = tokio::runtime::Builder::new_current_thread().enable_all().build().map_err(anyhow::Error::from)
                    .and_then(|rt| rt.block_on(async {
                        if let Some(start) = start_listener {
                            if start.await.is_err() { return Ok(()); }
                        }
                        server::run(options, identity, auth, events.clone(), commands).await
                    }));
                if let Err(error) = result { events.emit(Event::Status(format!("监听启动失败：{error}"))); }
            }))
        } else { None };
        if !managed && !opts.ui_preview && app.model.auth.is_some() { app.start_clipboard(); }
        app.running = true;
        let mut tray = desktop.as_ref().filter(|_| taskbar_message != 0).map(|_| desktop::Tray::new(hwnd, if small.is_null() { icon } else { small }));
        let tray_available = tray.as_mut().is_some_and(desktop::Tray::add);
        // Global score hotkey only in the real desktop app; a conflict leaves the in-app button.
        let hotkey = (desktop.is_some() || managed && !app.pulse_test()) && RegisterHotKey(hwnd, SCORE_HOTKEY, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, b'P' as u32) != 0;
        app.model.score_hotkey = hotkey;
        if check { ensure!(GetWindowLongW(hwnd, GWL_STYLE) as u32 & WS_VISIBLE == 0, "test window must stay hidden"); SetTimer(hwnd, CHECK_TIMER, 25_000, None); }
        else if !managed && (!app.hidden_to_tray || !tray_available) {
            app.hidden_to_tray = false;
            ShowWindow(hwnd, SW_SHOW);
            UpdateWindow(hwnd);
            app.publish();
        }
        if let Some(path) = desktop.as_mut().and_then(|launch| launch.file.take()) {
            window_state.post(hwnd, DesktopEvent::Activate(desktop::Request::Send(path)));
        }
        let mut message: MSG = std::mem::zeroed();
        'running: while GetMessageW(&mut message, null_mut(), 0, 0) > 0 {
            TranslateMessage(&message);
            DispatchMessageW(&message);
            if managed && app.drain_pulse() { break; }
            while let Ok(event) = desktop_rx.try_recv() {
                let mut needs_connection = false;
                match event {
                    DesktopEvent::Close => {
                        if !tray.as_mut().is_some_and(desktop::Tray::add) { break 'running; }
                        app.model.close_pairing();
                        app.synchronize_timers();
                        app.hidden_to_tray = true;
                        ShowWindow(hwnd, SW_HIDE);
                        continue;
                    }
                    DesktopEvent::TaskbarCreated => {
                        if tray.as_mut().is_some_and(desktop::Tray::recreate) || !app.hidden_to_tray { continue; }
                    }
                    DesktopEvent::TrayMenu => {
                        let (Some(tray), Some(launch)) = (&tray, &desktop) else { continue; };
                        match tray.menu(&launch.settings) {
                            Ok(desktop::TrayAction::Open) => (),
                            Ok(desktop::TrayAction::Exit) => break 'running,
                            Ok(desktop::TrayAction::None) => continue,
                            Err(error) => { native_notice(hwnd, &format!("{error:#}")); continue; }
                        }
                    }
                    DesktopEvent::ScoreSelect { from_button } => {
                        if app.model.score_available() { app.begin_score_select(from_button); }
                        else if managed { app.model.score_notice = Some("请先连接 LumiLink 1.2.0 或更新版本的手机，再框选谱面"); }
                        else if !from_button {
                            // Hotkey while no capable phone is connected: show why in the app.
                            app.hidden_to_tray = false; activate(hwnd); app.publish();
                            app.file_notice("请先连接 LumiLink 1.2.0 或更新版本的手机，再框选谱面");
                        }
                        continue;
                    }
                    DesktopEvent::ScoreOverlay => { if app.selecting { app.open_overlay(); app.publish(); } continue; }
                    DesktopEvent::ScoreSelected(outcome) => { app.score_selected(outcome); app.publish(); continue; }
                    DesktopEvent::Activate(desktop::Request::Open) => (),
                    DesktopEvent::Activate(desktop::Request::Send(path)) => {
                        if let Some(session) = app.model.file_session().map(str::to_owned) {
                            if app.dialog_busy.load(Ordering::Acquire) {
                                native_notice(hwnd, "请先完成当前文件选择，再从右键菜单发送。");
                                continue;
                            }
                            let prompt = format!("将以下文件发送到 {}？\n\n{}", app.model.peer_name(), path.display());
                            let send = MessageBoxW(hwnd, wide(&prompt).as_ptr(), wide("通过 LumiLink 发送文件").as_ptr(),
                                MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_SETFOREGROUND) == IDYES;
                            if send {
                                if let Err(error) = app.queue_files(Some(session), vec![path]) {
                                    native_notice(hwnd, &format!("文件未发送：{error}"));
                                }
                            }
                            continue;
                        }
                        needs_connection = true;
                    }
                }
                app.hidden_to_tray = false;
                activate(hwnd);
                app.publish();
                if needs_connection {
                    native_notice(hwnd, "文件未发送。请先连接支持文件传输的手机，再从文件右键菜单发送。");
                }
            }
        }
        drop(pulse_host);
        drop(tray);
        if hotkey { UnregisterHotKey(hwnd, SCORE_HOTKEY); }
        if managed { app.stop_score(); } else { app.stop_capture(); }
        app.model.close_pairing();
        app.clipboard_listener.take();
        let _ = app.tx.try_send(if managed { Command::GracefulStop } else { Command::Stop });
        app.running = false;
        app.webview.take();
        drop(window);
        let check_result = app.check_result.take();
        drop(app);
        if let Some(worker) = worker {
            if managed {
                let deadline = std::time::Instant::now() + std::time::Duration::from_secs(3);
                while !worker.is_finished() && std::time::Instant::now() < deadline { std::thread::sleep(std::time::Duration::from_millis(20)); }
            }
            if !managed || worker.is_finished() { let _ = worker.join(); }
        }
        if check { check_result.unwrap_or_else(|| Err(anyhow::anyhow!("WebView check ended without a result")))?; }
    }
    Ok(())
}
pub fn run(opts: Options, identity: Identity, auth: SharedAuth, desktop: desktop::Launch) -> Result<()> { launch(opts, Some(identity), Some(auth), None, false, Some(desktop), None) }
pub fn run_pulse(opts: Options, identity: Identity, auth: SharedAuth, pulse: pulse_link::Options) -> Result<()> { launch(opts, Some(identity), Some(auth), None, false, None, Some(pulse)) }
pub fn review(opts: Options) -> Result<()> { launch(opts, None, None, None, false, None, None) }
pub fn check(opts: Options) -> Result<()> { ensure!(opts.ui_preview, "checks must be isolated from real state"); launch(opts, None, None, None, true, None, None) }
pub fn error(message: &str) {
    let preview = cfg!(feature = "ui-review") || std::env::args_os().any(|arg| arg == "--ui-preview");
    let state = std::env::current_exe().ok().and_then(|p| p.parent().map(|p| p.join(".state"))).unwrap_or_default();
    let opts = Options { bind: std::net::Ipv4Addr::LOCALHOST, port: 39537, state, probe: false, ui_preview: preview };
    if launch(opts, None, None, Some(message.into()), false, None, None).is_err() { unsafe { MessageBoxW(null_mut(), wide(message).as_ptr(), wide("LumiLink 无法启动，请检查 WebView2 Runtime").as_ptr(), MB_OK | MB_ICONERROR); } }
}

/// Every private window message the main window handles. The procedure matches some of them in
/// an earlier block than others, so two equal ids silently route one message to the wrong handler.
const PRIVATE_MESSAGES: [(&str, u32); 6] = [
    ("server events", WM_APP + 1), ("ipc", IPC_MESSAGE), ("files", FILE_MESSAGE),
    ("tray", desktop::TRAY_MESSAGE), ("score selection", score::select::SELECTED), ("Pulse pipe", pulse_link::WINDOW_MESSAGE),
];
// Compile-time guard: a duplicate id fails the build instead of dropping messages at runtime.
const _: () = {
    let mut i = 0;
    while i < PRIVATE_MESSAGES.len() {
        let mut j = i + 1;
        while j < PRIVATE_MESSAGES.len() { assert!(PRIVATE_MESSAGES[i].1 != PRIVATE_MESSAGES[j].1, "duplicate private window message id"); j += 1; }
        i += 1;
    }
};

#[cfg(test)]
mod tests {
    use super::*;
    #[test] fn private_window_messages_are_unique() {
        for (i, (a, x)) in PRIVATE_MESSAGES.iter().enumerate() {
            for (b, y) in &PRIVATE_MESSAGES[i + 1..] { assert_ne!(x, y, "{a} and {b} share a window message id"); }
        }
    }
}
