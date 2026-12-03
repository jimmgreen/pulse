//! Presentation state only. TLS, identity, trust and clipboard decoding stay in their existing modules.
use std::{collections::VecDeque, time::Instant};
use anyhow::{Result, bail, ensure};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use tokio::sync::oneshot;
use crate::{Options, auth::SharedAuth, clipboard, protocol, server::{self, Command, Event, ScoreEvent}};
use crate::transfer::{self, FileCommand};

const SAMPLE_FP: &str = "A7C491F26D8B0E355C2A88D147E9B06F1D337A52C8E490BF62D70A195E84F3C1";
pub const IPC_LIMIT: usize = 512 * 1024;

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Request { pub id: u32, pub command: Action }
#[derive(Deserialize)]
#[serde(tag = "action", rename_all = "snake_case", deny_unknown_fields)]
pub enum Action {
    Ready {}, Ping {}, OpenPairing {}, ClosePairing {},
    ConfirmPairing { accept: bool }, Disconnect {}, Revoke {},
    ToggleClipboard {}, RefreshClipboard {}, ClipboardFull {},
    PickFiles {}, FileAccept { session: String, id: String }, FileReject { session: String, id: String },
    FileCancel { session: String, id: String }, FileRetry { session: String, id: String },
    Copy { target: CopyTarget },
    ScoreSelect {}, ScoreStop {}, ScoreResume {},
    Preview { screen: PreviewScreen }, DismissError {}, CloseApp {},
}
#[derive(Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum CopyTarget { Address, Fingerprint, PairUri, Clipboard }
#[derive(Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum PreviewScreen { Connected, Disconnected, Confirm, Error }
pub fn decode(body: &str) -> Result<Request> {
    ensure!(body.len() <= IPC_LIMIT, "请求过大，请缩短消息后重试");
    serde_json::from_str(body).map_err(|_| anyhow::anyhow!("无法识别这项操作"))
}

pub struct Pending { pub id: String, pub name: String, pub fingerprint: String, pub decision: Option<oneshot::Sender<bool>> }

#[derive(Serialize)]
struct Record {
    seq: u64, direction: &'static str, text: String, delivered: bool,
    #[serde(skip)]
    size: usize,
}
#[derive(Serialize)]
pub struct Issue { pub title: String, pub body: String, pub details: String }

pub struct Model {
    pub opts: Options, pub auth: Option<SharedAuth>, pub fingerprint: String,
    pub connected: bool, pub server_ready: bool, pub peer: String,
    pub preview_trusted: bool, pub pending: Option<Pending>, pub waiting: bool,
    pub pair_uri: String, pub pair_qr: String, pub pair_expires: Option<Instant>,
    pub issue: Option<Issue>, pub latencies: VecDeque<u128>,
    connection_notice: Option<&'static str>,
    pub clipboard_on: bool, pub clipboard_value: Option<clipboard::Content>,
    pub clipboard_error: Option<clipboard::ReadError>, pub clipboard_revision: u64,
    pub clipboard_session: Option<String>, clipboard_cache: std::cell::RefCell<Option<(u64, String, usize)>>,
    pub clipboard_transport_version: u32, pub clipboard_sync_status: &'static str,
    pub files: transfer::Snapshot,
    records: VecDeque<Record>,
    record_bytes: usize,
    pub keep_messages: bool,
    /// Score mirror: server state (idle/waiting/streaming), local capture state and a fixed notice.
    pub score_state: &'static str, pub score_capture: &'static str, pub score_size: (u32, u32),
    pub score_notice: Option<&'static str>, pub score_hotkey: bool, pub score_resumable: bool,
}
impl Model {
    pub fn new(opts: Options, fingerprint: String, auth: Option<SharedAuth>) -> Self {
        let preview = opts.ui_preview;
        Self { opts, auth, fingerprint: if preview { SAMPLE_FP.into() } else { fingerprint }, connected: false,
            server_ready: preview, peer: String::new(), preview_trusted: false, pending: None, waiting: false,
            pair_uri: String::new(), pair_qr: String::new(), pair_expires: None, issue: None,
            latencies: VecDeque::new(), connection_notice: None, clipboard_on: preview,
            clipboard_value: preview.then(|| clipboard::Content::Text { text: "会议时间改为下午 3 点\r\n这是本机文本的示例。".into(), truncated: false }),
            clipboard_error: None, clipboard_revision: 0, clipboard_session: None, clipboard_cache: std::cell::RefCell::new(None), clipboard_transport_version: 0, clipboard_sync_status: "连接手机后同步", files: transfer::Snapshot::default(),
            records: VecDeque::new(), record_bytes: 0, keep_messages: false, score_state: "idle", score_capture: "live", score_size: (0, 0), score_notice: None, score_hotkey: false, score_resumable: false }
    }
    pub fn score_available(&self) -> bool { self.connected && self.clipboard_session.is_some() && self.clipboard_transport_version >= crate::score::VERSION }
    fn score_snapshot(&self) -> Value {
        json!({ "available": self.score_available(), "supported": !self.connected || self.clipboard_transport_version >= crate::score::VERSION,
                "state": self.score_state, "capture": self.score_capture, "width": self.score_size.0, "height": self.score_size.1,
                "notice": self.score_notice, "hotkey": self.score_hotkey, "resumable": self.score_resumable })
    }
    pub fn preview(&self) -> bool { self.opts.ui_preview }
    pub fn trusted(&self) -> bool {
        if self.preview() { self.preview_trusted } else { self.auth.as_ref().is_some_and(|a| a.lock().unwrap().trusted.is_some()) }
    }
    pub fn peer_name(&self) -> String {
        if !self.peer.is_empty() { return self.peer.clone(); }
        self.auth.as_ref().and_then(|a| a.lock().unwrap().trusted.as_ref().map(|t| t.device_name.clone())).unwrap_or_else(|| "手机".into())
    }
    pub fn address(&self) -> String { format!("{}:{}", self.opts.bind, self.opts.port) }
    pub fn clipboard_text(&self) -> &str {
        match &self.clipboard_value { Some(clipboard::Content::Text { text, .. }) if self.clipboard_on && self.clipboard_error.is_none() => text, _ => "" }
    }
    pub fn clear_clipboard(&mut self) { self.clipboard_value = None; self.clipboard_error = None; self.clipboard_revision += 1; }
    pub fn clipboard_snapshot(&self) -> Value { self.clipboard_state(true) }
    fn clipboard_state(&self, show_preview: bool) -> Value {
        let text = if self.clipboard_error.is_none() { self.clipboard_text() } else { "" };
        let clip_status = if !self.clipboard_on { "paused" } else if self.clipboard_error.is_some() { "error" }
            else { match self.clipboard_value { Some(clipboard::Content::Text { .. }) => "text", Some(clipboard::Content::NonText) => "non_text", _ => "empty" } };
        let summary = match self.clipboard_error {
            Some(clipboard::ReadError::Busy) => "剪贴板正被占用，请稍后重试",
            Some(clipboard::ReadError::Unavailable) => "暂时无法读取剪贴板",
            Some(clipboard::ReadError::InvalidText) => "当前文本格式无法读取",
            Some(clipboard::ReadError::Protected) => "此剪贴板内容已受保护",
            Some(clipboard::ReadError::FileClipboard) => "剪贴板中有文件，自动同步已跳过",
            None if !self.clipboard_on => "双向同步已暂停",
            None if clip_status == "non_text" => "当前是非文本内容，已跳过",
            None if text.is_empty() => "复制一段文字后自动显示",
            None if self.preview() => "示例内容",
            None if text.len() > protocol::MAX_TEXT || matches!(self.clipboard_value, Some(clipboard::Content::Text { truncated: true, .. })) => "超过 64 KiB，仅本机显示，不同步",
            None if self.clipboard_transport_version == 1 => "手机版本较旧，仅本机显示",
            None => self.clipboard_sync_status,
        };
        let mut cache = self.clipboard_cache.borrow_mut();
        if cache.as_ref().is_none_or(|cached| cached.0 != self.clipboard_revision || show_preview && cached.1.is_empty() && cached.2 > 0) {
            let preview = if show_preview { text.chars().take(240).collect() } else { String::new() };
            *cache = Some((self.clipboard_revision, preview, text.chars().count()));
        }
        let cached = cache.as_ref().unwrap();
        let mut snapshot = json!({ "on": self.clipboard_on, "status": clip_status, "summary": summary,
                "sync": self.clipboard_sync_status, "syncAvailable": self.clipboard_transport_version >= 2,
                "count": cached.2, "session": self.clipboard_session,
                "truncated": matches!(self.clipboard_value, Some(clipboard::Content::Text { truncated: true, .. })),
                "revision": self.clipboard_revision });
        if show_preview { snapshot["preview"] = json!(cached.1); }
        snapshot
    }
    pub fn snapshot(&self) -> Value { self.state(true) }
    pub fn pulse_snapshot(&self) -> Value { self.state(false) }
    fn state(&self, local_details: bool) -> Value {
        let mut pair = json!({ "open": !self.pair_uri.is_empty(),
            "stage": if self.pending.is_some() { "confirm" } else if self.waiting { "waiting" } else { "idle" } });
        if local_details { pair["uri"] = json!(self.pair_uri); pair["qr"] = json!(self.pair_qr); }
        json!({ "version": env!("CARGO_PKG_VERSION"), "preview": self.preview(), "connected": self.connected,
            "trusted": self.trusted(), "serverReady": self.server_ready, "peer": self.peer_name(), "address": self.address(),
            "fingerprint": self.fingerprint, "latencies": self.latencies,
            "pending": self.pending.as_ref().map(|p| json!({"name": p.name, "fingerprint": p.fingerprint, "request_id": p.id})),
            "pair": pair,
            "issue": self.issue, "connectionNotice": self.connection_notice,
            "clipboard": self.clipboard_state(local_details), "files": self.files, "score": self.score_snapshot() })
    }
    pub fn pairing_details(&self) -> Result<Value> {
        let qr = qrcode::QrCode::new(self.pair_uri.as_bytes())?;
        let matrix: Vec<String> = (0..qr.width()).map(|y| (0..qr.width()).map(|x| {
            if qr[(x, y)] == qrcode::Color::Dark { '1' } else { '0' }
        }).collect()).collect();
        Ok(json!({"pair": { "uri": self.pair_uri, "qr": self.pair_qr, "matrix": matrix }}))
    }
    pub fn messages(&self) -> Value { json!({"records": self.records}) }
    fn record(&mut self, seq: u64, direction: &'static str, text: String, delivered: bool) {
        if !self.keep_messages { return; }
        // Even the worst-case JSON escaping of a single protocol message fits. Evict
        // older complete messages so every retained record fits in one explicit reply.
        let mut record = Record { seq, direction, text, delivered, size: 0 };
        record.size = serde_json::to_vec(&record).expect("message record is serializable").len() + 1;
        self.record_bytes += record.size;
        self.records.push_back(record);
        while self.records.len() > 32 || self.record_bytes > crate::pulse_link::FRAME_LIMIT - 128 {
            self.record_bytes -= self.records.pop_front().unwrap().size;
        }
    }
    pub fn open_pairing(&mut self) -> Result<()> {
        ensure!(!self.trusted(), "这台电脑已有信任设备，请让手机重新连接；更换手机需先撤销旧信任");
        ensure!(self.server_ready, "电脑连接服务暂未就绪");
        self.decline(); self.waiting = false; self.issue = None; self.connection_notice = None;
        let uri = if self.preview() { "LumiLink UI review - no device pairing".into() } else {
            let auth = self.auth.as_ref().ok_or_else(|| anyhow::anyhow!("电脑身份尚未载入"))?;
            let token = auth.lock().unwrap().open_pairing()?;
            server::pair_uri(&self.opts, &self.fingerprint, &token)
        };
        self.pair_qr = qr_data(&uri)?; self.pair_uri = uri;
        self.pair_expires = Some(Instant::now() + std::time::Duration::from_secs(300)); Ok(())
    }
    pub fn close_pairing(&mut self) {
        self.decline(); self.pair_uri.clear(); self.pair_qr.clear(); self.pair_expires = None; self.waiting = false;
        if let Some(auth) = &self.auth { auth.lock().unwrap().pairing = None; }
    }
    pub fn decline(&mut self) { if let Some(p) = self.pending.take() { if let Some(tx) = p.decision { let _ = tx.send(false); } } }
    pub fn confirm_current(&mut self, id: &str, accept: bool) -> Result<()> {
        ensure!(self.pending.as_ref().is_some_and(|pending| pending.id == id), "这次确认已经结束，请重新连接");
        self.confirm(accept)
    }
    pub fn confirm(&mut self, accept: bool) -> Result<()> {
        let mut pending = self.pending.take().ok_or_else(|| anyhow::anyhow!("这次确认已经结束，请重新连接"))?;
        if self.preview() {
            if accept { self.preview_trusted = true; self.connected = true; self.peer = pending.name; self.close_pairing(); }
        } else if let Some(tx) = pending.decision.take() {
            ensure!(tx.send(accept).is_ok(), "手机连接已结束，请重新连接");
            self.waiting = accept;
        }
        if !accept { self.waiting = false; self.fail("本次连接已拒绝", "设备没有加入信任列表。若是自己的手机，可以重新连接。", ""); }
        Ok(())
    }
    pub fn fail(&mut self, title: &str, body: &str, details: &str) {
        self.issue = Some(Issue { title: title.into(), body: body.into(), details: details.into() });
    }
    pub fn sample_latency(&mut self, ms: u128) { self.latencies.push_back(ms); if self.latencies.len() > 32 { self.latencies.pop_front(); } }
    pub fn command(&self, action: Action) -> Result<Command> {
        match action {
            Action::FileReject { session, id } => { let task = self.file_task(&session, &id)?; ensure!(task.direction == "receive" && task.state == "offered", "接收请求已经结束"); Ok(Command::Files { session, command: FileCommand::Reject { id }, reply: None }) }
            Action::FileCancel { session, id } => { let task = self.file_task(&session, &id)?; ensure!(!matches!(task.state.as_str(), "completed" | "cancelled" | "rejected" | "failed" | "unconfirmed"), "任务已经结束"); Ok(Command::Files { session, command: FileCommand::Cancel { id }, reply: None }) }
            Action::FileRetry { session, id } => { let task = self.file_task(&session, &id)?; ensure!(task.direction == "send" && matches!(task.state.as_str(), "failed" | "unconfirmed"), "当前任务无法重试"); Ok(Command::Files { session, command: FileCommand::Retry { id }, reply: None }) }
            Action::Ping {} => { ensure!(self.connected, "请先连接手机"); Ok(Command::Ping) }
            Action::Disconnect {} => Ok(Command::Disconnect), Action::Revoke {} => Ok(Command::Revoke),
            _ => bail!("无法识别这项通信操作"),
        }
    }
    pub fn file_session(&self) -> Option<&str> {
        if self.connected && self.files.supported && self.files.session == self.clipboard_session {
            self.files.session.as_deref()
        } else { None }
    }
    pub fn file_task(&self, session: &str, id: &str) -> Result<&transfer::TaskView> {
        ensure!(self.file_session() == Some(session), "连接已改变，请重新选择操作");
        ensure!(transfer::wire::token(session, 24) && transfer::wire::token(id, 16), "文件任务信息无效");
        self.files.tasks.iter().find(|task| task.id == id).ok_or_else(|| anyhow::anyhow!("文件任务已经结束"))
    }
    pub fn event(&mut self, event: Event) {
        match event {
            Event::Files(snapshot) => { if snapshot.session == self.clipboard_session { self.files = snapshot; } }
            Event::Status(text) if text.starts_with("正在监听") => self.server_ready = true,
            Event::Status(text) if text.starts_with("监听启动失败") => { self.server_ready = false; self.fail("电脑连接服务暂未启动", "地址可能已变化，或另一个实例占用了端口。请检查网络后重新打开。", &text); }
            Event::Status(text) if text.starts_with("已撤销信任") => { self.connected = false; self.connection_notice = None; self.latencies.clear(); }
            Event::Status(text) if text.starts_with("连接已断开") => { self.connected = false; self.connection_notice = None; self.latencies.clear(); }
            Event::Status(text) if text.contains("队列") || text.contains("待确认") => self.fail("消息暂时没有发出", "请等待已有消息确认，再重新发送。", &text),
            Event::Status(_) => {
                let notice = if self.connected { "手机连接已断开" } else { "手机连接未完成" };
                self.connection_notice.get_or_insert(notice);
                self.connected = false;
                self.waiting = false;
                self.decline();
            }
            Event::PairRequest { name, fingerprint, decision } => { self.decline(); self.issue = None; self.connection_notice = None; self.pending = Some(Pending { id: crate::auth::random_id(16), name, fingerprint, decision: Some(decision) }); }
            Event::Connected(name) => { self.connected = true; self.peer = name; self.pending = None; self.waiting = false; self.issue = None; self.connection_notice = None; self.pair_uri.clear(); self.pair_qr.clear(); self.pair_expires = None; self.latencies.clear(); }
            Event::Disconnected => { if self.score_state != "idle" { self.score_notice = Some("手机连接中断，投屏已停止"); } self.score_state = "idle"; self.score_capture = "live"; self.connected = false; self.waiting = false; self.latencies.clear(); self.records.clear(); self.record_bytes = 0; self.clipboard_session = None; self.clipboard_transport_version = 0; self.clipboard_sync_status = "连接手机后同步"; self.files.supported = false; self.files.session = None; }
            Event::ClipboardSession { session, version } => { self.clipboard_session = Some(session); self.clipboard_transport_version = version; self.clipboard_sync_status = if version >= 2 { "等待手机前台初始化" } else { "手机版本较旧，仅本机显示" }; }
            Event::ClipboardRequest { .. } | Event::ClipboardReceived { .. } | Event::ClipboardAck { .. } | Event::ClipboardDeferred { .. } => (),
            Event::Received { text, seq } => self.record(seq, "receive", text, true),
            Event::Sent { text, seq } => self.record(seq, "send", text, false),
            Event::Ack { seq, ms } => {
                if let Some(record) = self.records.iter_mut().find(|record| record.direction == "send" && record.seq == seq) {
                    record.delivered = true;
                    self.sample_latency(ms);
                }
            }
            Event::Latency(ms) => self.sample_latency(ms),
            Event::Score(score) => match score {
                ScoreEvent::Offered => { self.score_state = "waiting"; self.score_notice = None; }
                ScoreEvent::Streaming => { self.score_state = "streaming"; self.score_notice = None; }
                ScoreEvent::Stopped(reason) => {
                    self.score_state = "idle"; self.score_capture = "live";
                    self.score_notice = match reason {
                        "stopped_by_phone" => Some("手机已退出谱架页，投屏已停止"),
                        "disconnected" => Some("手机连接中断，投屏已停止"),
                        "timeout" => Some("手机没有打开谱架页，请在手机上保持 LumiLink 在前台后重试"),
                        "unsupported" => Some("手机版本较旧，请升级到 LumiLink 1.2.0"),
                        "busy" => Some("操作队列暂忙，请重新框选"),
                        _ => None,
                    };
                }
            },
        }
    }
    pub fn preview_screen(&mut self, screen: PreviewScreen) -> Result<()> {
        ensure!(self.preview(), "真实连接状态由设备通信决定");
        self.close_pairing(); self.issue = None; self.connection_notice = None; self.latencies.clear();
        match screen {
            PreviewScreen::Connected => { self.preview_trusted = true; self.event(Event::Connected("Android 手机 · 示例".into())); self.sample_latency(8); }
            PreviewScreen::Disconnected => { self.connected = false; self.preview_trusted = false; self.peer.clear(); }
            PreviewScreen::Confirm => { self.connected = false; self.preview_trusted = false; self.pending = Some(Pending { id: crate::auth::random_id(16), name: "Android 手机 · 示例".into(), fingerprint: SAMPLE_FP.into(), decision: None }); }
            PreviewScreen::Error => { self.connected = false; self.fail("设备身份未通过确认", "这是错误页面示例。请核对电脑指纹；自己的手机更换身份后，可撤销旧信任并重新配对。", "示例详情 · 未进行真实握手或设备验证"); }
        }
        if self.connected {
            let session = "A".repeat(32);
            self.clipboard_session = Some(session.clone()); self.clipboard_transport_version = 3;
            self.files = transfer::Snapshot { session: Some(session), supported: true, tasks: vec![transfer::TaskView {
                id: "A".repeat(22), name: "示例：项目说明.pdf".into(), size: Some(245_760), direction: "receive".into(),
                state: "offered".into(), bytes: 0, detail: "界面审阅示例，不会创建文件".into(), path: None,
            }] };
        } else { self.files = transfer::Snapshot::default(); }
        Ok(())
    }
}
fn qr_data(value: &str) -> Result<String> {
    use base64::Engine;
    let qr = qrcode::QrCode::new(value.as_bytes())?; let n = qr.width(); let mut path = String::new();
    for y in 0..n { for x in 0..n { if qr[(x, y)] == qrcode::Color::Dark { path.push_str(&format!("M{} {}h1v1h-1z", x + 4, y + 4)); } } }
    let svg = format!(r##"<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {0} {0}" shape-rendering="crispEdges"><path fill="white" d="M0 0h{0}v{0}H0z"/><path fill="#101827" d="{path}"/></svg>"##, n + 8);
    Ok(format!("data:image/svg+xml;base64,{}", base64::engine::general_purpose::STANDARD.encode(svg)))
}

#[cfg(test)]
mod tests {
    #[test] fn clipboard_busy_does_not_present_the_last_text_as_current() {
        let mut m=preview();
        m.clipboard_value=Some(crate::clipboard::Content::Text { text:"synthetic previous clipboard".into(),truncated:false });
        m.clipboard_error=Some(crate::clipboard::ReadError::Busy); m.clipboard_revision+=1;
        let snapshot=m.snapshot();
        assert_eq!(snapshot["clipboard"]["status"],"error");
        assert_eq!(snapshot["clipboard"]["preview"],"");
    }
    use super::*;
    fn preview() -> Model { Model::new(Options { bind: std::net::Ipv4Addr::LOCALHOST, port: 39537, state: std::path::PathBuf::from("must-not-be-created-by-preview"), probe: false, ui_preview: true }, String::new(), None) }
    #[test] fn ipc_rejects_unknown_actions_fields_and_oversize() {
        assert!(decode(r#"{"id":1,"command":{"action":"copy","target":"fingerprint"}}"#).is_ok());
        for bad in [r#"{"id":1,"command":{"action":"shell","command":"x"}}"#, r#"{"id":1,"command":{"action":"ready","path":"x"}}"#, r#"{"id":1,"command":{"action":"ready"},"extra":1}"#] { assert!(decode(bad).is_err()); }
        assert!(decode(&" ".repeat(IPC_LIMIT + 1)).is_err());
    }
    #[test] fn diagnostics_require_connection() {
        let mut m = preview(); assert!(m.command(Action::Ping {}).is_err());
        m.connected = true; assert!(matches!(m.command(Action::Ping {}).unwrap(), Command::Ping));
    }
    #[test] fn snapshots_bound_clipboard_preview_clear_stale_text_and_keep_text_out_of_history() {
        let mut m = preview(); m.clipboard_value = Some(clipboard::Content::Text { text: "🙂".repeat(5000), truncated: false });
        let s = m.snapshot(); assert_eq!(s["clipboard"]["count"], 5000); assert_eq!(s["clipboard"]["preview"].as_str().unwrap().chars().count(), 240);
        m.clipboard_on = false; m.clear_clipboard(); assert_eq!(m.snapshot()["clipboard"]["preview"], ""); assert!(m.snapshot().get("records").is_none());
    }
    #[test] fn pair_confirmation_requires_explicit_accept_and_close_rejects() {
        let mut m = preview(); let(tx, mut rx) = oneshot::channel(); m.pending = Some(Pending { id: "request".into(), name: "test".into(), fingerprint: "fp".into(), decision: Some(tx) });
        assert!(m.confirm_current("stale", true).is_err());
        m.close_pairing(); assert_eq!(rx.try_recv().unwrap(), false); assert!(!m.connected); assert!(m.confirm(true).is_err());
    }
    #[test] fn interrupted_connection_is_reported_inline_until_reconnected() {
        let mut m = preview();
        m.preview_screen(PreviewScreen::Connected).unwrap();
        m.event(Event::Status("连接已关闭；请检查手机权限、配对信息或重新连接".into()));
        m.event(Event::Disconnected);
        m.event(Event::Status("尚未连接手机".into()));
        let state = m.snapshot();
        assert!(state["issue"].is_null());
        assert_eq!(state["connectionNotice"], "手机连接已断开");
        assert_eq!(state["connected"], false);
        assert_eq!(state["trusted"], true);
        assert!(m.file_session().is_none());
        m.event(Event::Connected("示例手机".into()));
        assert!(m.snapshot()["connectionNotice"].is_null());
    }
    #[test] fn clipboard_transport_events_have_session_metadata_and_never_create_chat_records() {
        let mut m = preview();
        m.event(Event::ClipboardSession { session: "synthetic-session".into(), version: 2 });
        let value = clipboard::sync::Value { version: clipboard::sync::Version { revision: 1, origin: protocol::Origin::Android }, text: "synthetic clipboard body".into() };
        m.event(Event::ClipboardReceived { session: "synthetic-session".into(), value: value.clone() });
        m.event(Event::ClipboardAck { session: "synthetic-session".into(), version: Some(value.version) });
        assert!(m.snapshot().get("records").is_none()); assert_eq!(m.snapshot()["clipboard"]["session"], "synthetic-session");
        assert!(!m.snapshot().to_string().contains("synthetic clipboard body"));
        m.event(Event::Disconnected); assert!(m.snapshot()["clipboard"]["session"].is_null());
    }
    fn with_file(state: &str, direction: &str) -> Model {
        let mut m = preview(); m.connected = true;
        let session = "A".repeat(32); m.event(Event::ClipboardSession { session: session.clone(), version: 3 });
        m.event(Event::Files(transfer::Snapshot { session: Some(session), supported: true, tasks: vec![transfer::TaskView {
            id: "A".repeat(22), name: "synthetic.txt".into(), size: Some(100), direction: direction.into(), state: state.into(), bytes: 0, detail: String::new(), path: None,
        }] })); m
    }
    #[test] fn file_commands_bind_to_current_session_and_cannot_inject_native_paths() {
        let mut m = with_file("offered", "receive"); let session = "A".repeat(32); let id = "A".repeat(22);
        assert!(decode(&format!(r#"{{"id":1,"command":{{"action":"file_accept","session":"{session}","id":"{id}"}}}}"#)).is_ok());
        assert!(decode(&format!(r#"{{"id":1,"command":{{"action":"file_accept","session":"{session}","id":"{id}","target":"C:/not-selected"}}}}"#)).is_err());
        assert!(decode(r#"{"id":1,"command":{"action":"pick_files","paths":["C:/not-selected"]}}"#).is_err());
        assert!(matches!(m.command(Action::FileReject { session: session.clone(), id: id.clone() }).unwrap(), Command::Files { session: sent, command: FileCommand::Reject { .. }, .. } if sent == session));
        assert!(m.command(Action::FileReject { session: "B".repeat(32), id: id.clone() }).is_err());
        m.event(Event::Disconnected); assert!(m.command(Action::FileReject { session, id }).is_err());
    }
    #[test] fn file_snapshots_ignore_old_sessions_and_do_not_enter_chat_records() {
        let mut m = with_file("transferring", "send");
        m.event(Event::Files(transfer::Snapshot { session: Some("B".repeat(32)), supported: true, tasks: Vec::new() }));
        m.event(Event::Files(transfer::Snapshot::default()));
        assert_eq!(m.files.tasks.len(), 1); assert!(m.snapshot().get("records").is_none()); assert!(m.snapshot()["clipboard"]["syncAvailable"].as_bool().unwrap());
        m.files.tasks[0].bytes = 75; assert_eq!(m.snapshot()["files"]["tasks"][0]["bytes"], 75);
        m.files.tasks[0].state = "completed".into();
        assert!(m.command(Action::FileCancel { session: "A".repeat(32), id: "A".repeat(22) }).is_err());
        m.files.tasks[0].state = "failed".into();
        assert!(matches!(m.command(Action::FileRetry { session: "A".repeat(32), id: "A".repeat(22) }).unwrap(), Command::Files { command: FileCommand::Retry { .. }, .. }));
    }
}
