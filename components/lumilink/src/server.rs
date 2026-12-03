use anyhow::{
    Context,
    Result,
    bail,
    ensure
};
use std::{
    collections::BTreeMap,
    sync::{
        Arc,
        mpsc::SyncSender
    },
    time::{
        Duration,
        Instant
    }
};
use tokio::{
    net::TcpListener,
    sync::{
        mpsc,
        oneshot
    },
    task::JoinHandle,
    time::timeout
};
use tokio_rustls::TlsAcceptor;
use std::{
    pin::Pin,
    task::{
        Context as TaskContext,
        Poll
    },
    sync::atomic::{
        AtomicUsize,
        Ordering
    }
};
use tokio::io::{
    AsyncRead,
    AsyncWrite,
    ReadBuf
};
use crate::{
    Options,
    auth::{
        SharedAuth,
        PinnedClientVerifier,
        random_id
    },
    identity::{
        Identity,
        fingerprint
    },
    protocol::{
        self,
        Message,
        Sequence
    }
};
use crate::clipboard::sync::{
    Value as ClipboardValue,
    Version
};
pub enum Event {
    Files(crate::transfer::Snapshot),
    Status(String),
    PairRequest {
        name: String,
        fingerprint: String,
        decision: oneshot::Sender<bool>
    },
    Connected(String),
    Disconnected,
    Received {
        text: String,
        seq: u64
    },
    Sent {
        text: String,
        seq: u64
    },
    Ack {
        seq: u64,
        ms: u128
    },
    Latency(u128),
    ClipboardSession {
        session: String,
        version: u32
    },
    ClipboardRequest {
        session: String
    },
    ClipboardReceived {
        session: String,
        value: ClipboardValue
    },
    ClipboardAck {
        session: String,
        version: Option<Version>
    },
    ClipboardDeferred {
        session: String,
        version: Option<Version>
    },
    Score(ScoreEvent),
}
/// Score mirror progress for the UI. Reasons are fixed strings, never peer-supplied text.
pub enum ScoreEvent {
    Offered,
    Streaming,
    Stopped(&'static str),
}
#[derive(Clone)]
pub struct Events {
    pub tx: Option<SyncSender<Event>>,
    pub hwnd: usize,
    pub files:Option<Arc<std::sync::Mutex<Option<crate::transfer::Snapshot>>>>,
    pub files_generation:Arc<std::sync::atomic::AtomicU64>,
    pub generation:u64
}
impl Events {
    pub fn emit(&self, event: Event) -> bool {
        let event=if let Event::Files(snapshot)=event {
            if let Some(slot)=&self.files {
                let mut slot=slot.lock().unwrap();
                if self.generation!=self.files_generation.load(Ordering::SeqCst){
                    return true;
                }
                *slot=Some(snapshot);
                drop(slot);
                unsafe {
                    windows_sys::Win32::UI::WindowsAndMessaging::PostMessageW(self.hwnd as _, windows_sys::Win32::UI::WindowsAndMessaging::WM_APP + 1, 0, 0);
                }
                return true;
            }
            Event::Files(snapshot)
        } else {
            event
        };
        let Some(tx) = &self.tx else {
            return true;
        };
        if tx.try_send(event).is_err() {
            return false;
        }
        unsafe {
            windows_sys::Win32::UI::WindowsAndMessaging::PostMessageW(self.hwnd as _, windows_sys::Win32::UI::WindowsAndMessaging::WM_APP + 1, 0, 0);
        }
        true
    }
}
pub enum Command {
    Send { text: String, session: String, reply: crate::pulse_link::Reply },
    Ping,
    Disconnect,
    Revoke,
    Stop,
    GracefulStop,
    Files {
        session: String,
        command: crate::transfer::FileCommand,
        reply: Option<crate::pulse_link::Reply>,
    },
    Clipboard {
        session: String,
        value: Option<ClipboardValue>,
        observation: ClipboardObservation,
    },
    ScoreStart {
        session: String,
        width: u32,
        height: u32,
        frames: crate::score::FrameRx
    },
    ScoreStop { session: String },
}

pub struct ClipboardObservation {
    pub sequence: u32,
    pub generation: u64,
    pub current_generation: Arc<std::sync::atomic::AtomicU64>,
}

impl ClipboardObservation {
    fn current(&self) -> bool {
        self.generation == self.current_generation.load(Ordering::Acquire)
            && self.sequence == unsafe { windows_sys::Win32::System::DataExchange::GetClipboardSequenceNumber() }
    }
}
enum PendingKind {
    Text,
    Clipboard(Option<Version>)
}
fn clipboard_deferred(count: usize, candidate: Option<Version>, seen: Option<Version>) -> bool {
    count >= 64 || candidate.zip(seen).is_some_and(|(candidate,seen)| candidate < seen)
}
struct Pending {
    at: Instant,
    kind: PendingKind
}
pub fn pair_uri(opts: &Options, fp: &str, token: &str) -> String {
    format!("lanclip://pair?v=1&host={}&port={}&fp={fp}&token={token}", opts.bind, opts.port)
}
struct AbortReader(JoinHandle<()>);
impl Drop for AbortReader {
    fn drop(&mut self) {
        self.0.abort();
    }
}
struct TraceIo {
    socket: tokio::net::TcpStream,
    received: Arc<AtomicUsize>,
    sent: Arc<AtomicUsize>
}
impl AsyncRead for TraceIo {
    fn poll_read(self: Pin<&mut Self>, cx: &mut TaskContext<'_>, buffer: &mut ReadBuf<'_>) -> Poll<std::io::Result<()>> {
        let this = self.get_mut();
        let before = buffer.filled().len();
        let result = Pin::new(&mut this.socket).poll_read(cx, buffer);
        this.received.fetch_add(buffer.filled().len() - before, Ordering::Relaxed);
        result
    }
}
impl AsyncWrite for TraceIo {
    fn poll_write(self: Pin<&mut Self>, cx: &mut TaskContext<'_>, bytes: &[u8]) -> Poll<std::io::Result<usize>> {
        let this = self.get_mut();
        let result = Pin::new(&mut this.socket).poll_write(cx, bytes);
        if let Poll::Ready(Ok(n)) = result {
            this.sent.fetch_add(n, Ordering::Relaxed);
        }
        result
    }
    fn poll_flush(self: Pin<&mut Self>, cx: &mut TaskContext<'_>) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.get_mut().socket).poll_flush(cx)
    }
    fn poll_shutdown(self: Pin<&mut Self>, cx: &mut TaskContext<'_>) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.get_mut().socket).poll_shutdown(cx)
    }
}
type DataStream = tokio_rustls::server::TlsStream<TraceIo>;
struct DataConnection {
    stream:DataStream,
    fp:String,
    open:Message
}
struct FileSession {
    engine:crate::transfer::Engine,
    events:Events,
    last:crate::transfer::Snapshot,
    retry:bool
}
impl FileSession {
    fn publish(&mut self){
        let snapshot=self.engine.snapshot();
        if snapshot!=self.last {
            if self.events.emit(Event::Files(snapshot.clone())){
                self.last=snapshot;
                self.retry=false;
            } else{
                self.retry=true;
            }
        }
    }
}
impl std::ops::Deref for FileSession {
    type Target=crate::transfer::Engine;
    fn deref(&self)->&Self::Target{
        &self.engine
    }
}
impl std::ops::DerefMut for FileSession {
    fn deref_mut(&mut self)->&mut Self::Target{
        &mut self.engine
    }
}
impl Drop for FileSession {
    fn drop(&mut self){
        let snapshot=self.engine.disconnect();
        let pending=snapshot.tasks.iter().any(|t|!crate::transfer::terminal(&t.state));
        self.events.emit(Event::Files(snapshot.clone()));
        if pending{
            let finalize=self.engine.disconnected_finalizer(snapshot);
            let events=self.events.clone();
            tokio::task::spawn_blocking(move||{
                events.emit(Event::Files(finalize()));
            });
        }
    }
}
async fn route(acceptor:TlsAcceptor,tcp:tokio::net::TcpStream,auth:SharedAuth,diagnostic_path:std::path::PathBuf)->Result<(DataStream,String,Message)>{
    let received=Arc::new(AtomicUsize::new(0));
    let sent=Arc::new(AtomicUsize::new(0));
    let io=TraceIo{
        socket:tcp,
        received:received.clone(),
        sent:sent.clone()
    };
    let handshake=timeout(Duration::from_secs(10),acceptor.accept(io)).await;
    let mut stream=match handshake {
        Ok(Ok(s))=>s,
        other=>{
            let error=match other{
                Ok(Err(e))=>e.to_string(),
                Err(_)=>"TLS handshake timed out".into(),
                _=>unreachable!()
            };
            let(trusted,pairing_open)={
                let a=auth.lock().unwrap();
                (a.trusted.is_some(),a.can_pair())
            };
            let _=std::fs::write(diagnostic_path,format!("TLS: {error}\ntrusted={trusted}\npairing_open={pairing_open}\nreceived_bytes={}\nsent_bytes={}\n",received.load(Ordering::Relaxed),sent.load(Ordering::Relaxed)));
            bail!("TLS handshake failed")
        }
    };
    let certs=stream.get_ref().1.peer_certificates().context("client certificate required")?;
    let fp=fingerprint(certs.first().context("missing client certificate")?);
    let first=timeout(Duration::from_secs(10),protocol::read_limited(&mut stream,crate::transfer::wire::MAX_JSON)).await??;
    ensure!(matches!(first,Message::Hello{
        ..
    }
    |Message::FileOpen{
        ..
    }
    |Message::ScoreOpen{
        ..
    }),"hello, file_open or score_open required");
    Ok((stream,fp,first))
}
pub async fn run(opts: Options, identity: Identity, auth: SharedAuth, events: Events, mut commands: mpsc::Receiver<Command>) -> Result<()> {
    let provider = Arc::new(rustls::crypto::ring::default_provider());
    let verifier = Arc::new(PinnedClientVerifier {
        auth: auth.clone(), provider: provider.clone()
    });
    let config = rustls::ServerConfig::builder_with_provider(provider).with_safe_default_protocol_versions()?.with_client_cert_verifier(verifier).with_single_cert(vec![identity.cert], identity.key)?;
    let acceptor = TlsAcceptor::from(Arc::new(config));
    let probe_files=crate::transfer::ProbeFiles::from_args(&opts)?;
    let journal=opts.state.join("file-parts");
    let recovery=journal.clone();
    let warnings=tokio::task::spawn_blocking(move||crate::transfer::storage::recover(&recovery)).await?;
    let listener = TcpListener::bind((opts.bind, opts.port)).await.context("Cannot listen; address may be unavailable or port already in use")?;
    events.emit(Event::Status(format!("正在监听 {}:{} · 等待手机连接", opts.bind, opts.port)));
    if !warnings.is_empty(){
        events.emit(Event::Files(crate::transfer::Snapshot{
            session:None,supported:false,tasks:vec![crate::transfer::TaskView{
                id:random_id(16),name:"临时文件清理".into(),size:None,direction:"receive".into(),state:"failed".into(),bytes:0,detail:warnings.join("；"),path:None
            }
            ]
        }));
    }
    let (finished_tx, mut finished_rx) = mpsc::channel::<u64>(4);
    let mut active: Option<(u64,mpsc::Sender<Command>,mpsc::Sender<DataConnection>,JoinHandle<()>)> = None;
    let mut generation = 0u64;
    let mut routes=tokio::task::JoinSet::new();
    let mut shutdown_at = None;
    let trace_network = std::env::var_os("LANCLIP_NETWORK_DIAGNOSTICS").is_some();
    loop {
        tokio::select! {
            accepted = listener.accept(), if shutdown_at.is_none() => {
                let (tcp, addr) = accepted?;
                let is_lan = match addr.ip() {
                    std::net::IpAddr::V4(ip) => ip.is_private() || ip.is_loopback(),
                    _ => false
                };
                if trace_network {
                    let value = serde_json::json!({
                        "peer":addr.to_string(),"source_allowed":is_lan,"busy":active.is_some()
                    });
                    let _ = std::fs::write(opts.state.join("last-connection.json"), serde_json::to_vec_pretty(&value)?);
                }
                if !is_lan || routes.len()>=8 {
                    drop(tcp);
                    continue;
                }
                tcp.set_nodelay(true)?;
                routes.spawn(route(acceptor.clone(),tcp,auth.clone(),opts.state.join("last-handshake-error.txt")));
            }
            routed=routes.join_next(),
            if !routes.is_empty()=>{
                let Some(Ok(Ok((stream,fp,first))))=routed else{
                    continue;
                };
                match first {
                    Message::Hello{
                        ..
                    }
                    if active.is_none()=>{
                        let(tx,rx)=mpsc::channel(32);
                        let(data_tx,data_rx)=mpsc::channel(2);
                        generation+=1;
                        let current=generation;
                        let auth=auth.clone();
                        let mut events=events.clone();
                        events.generation=current;
                        let finished=finished_tx.clone();
                        let probe=opts.probe;
                        let journal=journal.clone();
                        let probe_files=probe_files.clone();
                        let task=tokio::spawn(async move{
                            let result=session(stream,fp,first,auth,events.clone(),rx,data_rx,probe,journal,probe_files).await;
                            if result.is_err(){
                                events.emit(Event::Status("连接已关闭；请检查手机权限、配对信息或重新连接".into()));
                            }
                            events.emit(Event::Disconnected);
                            let _=finished.send(current).await;
                        });
                        active=Some((current,tx,data_tx,task));
                    }
                    Message::FileOpen{
                        ..
                    }
                    |Message::ScoreOpen{
                        ..
                    }
                    =>{
                        let trusted=auth.lock().unwrap().trusted.as_ref().is_some_and(|t|t.fingerprint==fp);
                        if trusted {
                            if let Some((_,_,tx,_))=&active {
                                let _=tx.try_send(DataConnection{
                                    stream,fp,open:first
                                });
                            }
                        }
                    }
                    _=>(),
                }
            }
            Some(id) = finished_rx.recv() => {
                if active.as_ref().is_some_and(|a| a.0 == id) {
                    active = None;
                    if shutdown_at.is_some() { break; }
                }
            }
            _ = async { if let Some(at) = shutdown_at { tokio::time::sleep_until(at).await; } }, if shutdown_at.is_some() => {
                if let Some((_, _, _, task)) = active.take() { task.abort(); }
                break;
            }
            command = commands.recv(), if shutdown_at.is_none() => {
                match command {
                    Some(Command::Revoke) => {
                        auth.lock().unwrap().revoke()?;
                        if let Some((_,_,_,task))=active.take(){
                            task.abort();
                        }
                        events.emit(Event::Disconnected);
                        events.emit(Event::Status("已撤销信任并断开连接；再次连接需要重新配对".into()));
                    }
                    Some(Command::Disconnect) => {
                        if let Some((_,_,_,task))=active.take(){
                            task.abort();
                        }
                        events.emit(Event::Disconnected);
                        events.emit(Event::Status("连接已断开；已信任手机可重新连接".into()));
                    }
                    Some(Command::Stop) | None => {
                        if let Some((_,_,_,task))=active.take(){
                            task.abort();
                        }
                        break;
                    }
                    Some(Command::GracefulStop) => {
                        let Some((_, tx, _, task)) = &active else { break; };
                        shutdown_at = Some(tokio::time::Instant::now() + Duration::from_secs(2));
                        if tx.try_send(Command::GracefulStop).is_err() { task.abort(); break; }
                    }
                    Some(other) => {
                        let score=matches!(other,Command::ScoreStart{..});
                        if let Some((_,tx,_,_))=&active {
                            if let Err(error) = tx.try_send(other) {
                                refuse_local_command(error.into_inner(), "发送队列已满，请稍后重试");
                                if score {
                                    events.emit(Event::Score(ScoreEvent::Stopped("busy")));
                                } else {
                                    events.emit(Event::Status("发送队列已满，请稍后重试".into()));
                                }
                            }
                        } else if score {
                            events.emit(Event::Score(ScoreEvent::Stopped("disconnected")));
                        } else {
                            refuse_local_command(other, "尚未连接手机");
                            events.emit(Event::Status("尚未连接手机".into()));
                        }
                    }
                }
            }
        }
    }
    Ok(())
}

fn refuse_local_command(command: Command, reason: &'static str) {
    let reply = match command {
        Command::Files { reply, .. } => reply,
        Command::Send { reply, .. } => Some(reply),
        _ => None,
    };
    if let Some(reply) = reply { let _ = reply.send(Err(anyhow::anyhow!(reason))); }
}

async fn session(mut stream:DataStream,fp:String,hello:Message,auth:SharedAuth,events:Events,mut commands:mpsc::Receiver<Command>,mut data:mpsc::Receiver<DataConnection>,probe:bool,journal:std::path::PathBuf,probe_files:crate::transfer::ProbeFiles)->Result<()> {
    let Message::Hello{
        version,
        device_name,
        pair_token
    }
    =hello else{
        bail!("hello required")
    };
    ensure!(matches!(version,1|2|3|4)&&!device_name.is_empty()&&device_name.len()<=120&&!device_name.chars().any(char::is_control),"invalid hello");
    if !auth.lock().unwrap().validate(&fp, pair_token.as_deref()) {
        protocol::write(&mut stream, &Message::Error {
            code: "authentication_failed".into()
        }).await?;
        bail!("authentication failed");
    }
    let is_new = auth.lock().unwrap().trusted.is_none();
    if is_new {
        let accepted = if probe {
            true
        } else {
            let (tx, rx) = oneshot::channel();
            ensure!(events.emit(Event::PairRequest {
                name: device_name.clone(), fingerprint: fp.clone(), decision: tx
            }), "UI busy");
            timeout(Duration::from_secs(45), rx).await.unwrap_or(Ok(false)).unwrap_or(false)
        };
        if !accepted {
            protocol::write(&mut stream, &Message::Error {
                code: "pairing_rejected".into()
            }).await?;
            bail!("pairing rejected");
        }
        let result = auth.lock().unwrap().trust(&fp, &device_name, pair_token.as_deref());
        if result.is_err() {
            protocol::write(&mut stream, &Message::Error {
                code: "pairing_expired".into()
            }).await?;
            result?;
        }
    }
    let session_id = random_id(24);
    protocol::write(&mut stream, &Message::Welcome {
        version, session: session_id.clone(), device_name: "LanClip PC".into()
    }).await?;
    if std::env::var_os("LANCLIP_NETWORK_DIAGNOSTICS").is_some() {
        if let Some(state) = journal.parent() {
            let evidence = serde_json::json!({ "protocol": version, "pairing_reused": !is_new });
            let _ = std::fs::write(state.join("last-authenticated-connection.json"), evidence.to_string());
        }
    }
    events.emit(Event::Connected(device_name));
    ensure!(events.emit(Event::ClipboardSession {
        session: session_id.clone(), version
    }), "UI session queue full");
    events.files_generation.store(events.generation,Ordering::SeqCst);
    let pin=fp.clone();
    let (engine,mut file_workers)=crate::transfer::Engine::new(session_id.clone(),fp,version>=3,journal);
    // At most one score offer/stream per session; the score_guard is aborted when replaced or stopped.
    let mut mirror: Option<crate::score::Offer>=None;
    let mut score_guard: Option<AbortReader> = None;
    let (score_done_tx,mut score_done)=mpsc::channel::<String>(2);
    let mut files=FileSession{
        engine,
        events:events.clone(),
        last:crate::transfer::Snapshot::default(),
        retry:false
    };
    if let Some(source)=probe_files.source{
        files.command(crate::transfer::FileCommand::Queue(vec![source]))?;
    }
    files.publish();
    let (mut reader, mut writer) = tokio::io::split(stream);
    let (incoming_tx, mut incoming_rx) = mpsc::channel(8);
    // A dedicated bounded reader preserves partial frames while commands arrive.
    // Its guard aborts it on disconnect, revocation, or cancellation of this task.
    let _reader_guard = AbortReader(tokio::spawn(async move {
        loop {
            let value = protocol::read(&mut reader).await;
            let failed = value.is_err();
            if incoming_tx.send(value).await.is_err() || failed {
                break;
            }
        }
    }));
    let mut sequence = Sequence::default();
    let mut outgoing = 0u64;
    let mut pending = BTreeMap::<u64,
    Pending>::new();
    let mut clipboard_queued: Option<Option<ClipboardValue>> = None;
    let mut clipboard_seen: Option<Version> = None;
    let mut ping: Option<(u64, Instant)> = None;
    let mut last_receive = Instant::now();
    let mut heartbeat = tokio::time::interval_at(tokio::time::Instant::now() + Duration::from_secs(30), Duration::from_secs(30));
    let mut file_timer=file_deadline_timer();
    let mut shutting_down = false;
    loop {
        if shutting_down && !files.engine.has_pending() { break; }
        let outgoing_msg: Option<Message> = tokio::select! {
            incoming = incoming_rx.recv() => {
                let msg = incoming.context("connection closed")??;
                last_receive = Instant::now();
                match msg {
                    msg if msg.is_file()=>{
                        files.control(msg)?;
                        if let Some(directory)=&probe_files.receive{
                            files.probe_accept(directory);
                        }
                        None
                    }
                    Message::ClipboardRequest {
                        session
                    }
                    => {
                        ensure!(version >= 2 && session == session_id, "invalid clipboard session/version");
                        if probe {
                            clipboard_queued = Some(None);
                        } else {
                            ensure!(events.emit(Event::ClipboardRequest {
                                session
                            }), "UI clipboard queue full");
                        }
                        None
                    }
                    Message::Clipboard {
                        session,
                        seq,
                        revision,
                        origin,
                        text
                    }
                    => {
                        ensure!(version >= 2 && session == session_id, "invalid clipboard session/version");
                        sequence.accept(seq)?;
                        // null bootstrap belongs to PC only; a client cannot clear or initialize PC this way.
                        let text = text.context("client clipboard requires text")?;
                        let value = ClipboardValue {
                            version: Version {
                                revision,
                                origin
                            },
                            text: text.into()
                        };
                        clipboard_seen = Some(clipboard_seen.map_or(value.version, |seen| seen.max(value.version)));
                        if probe {
                            clipboard_queued = Some(Some(value));
                        } else {
                            ensure!(events.emit(Event::ClipboardReceived {
                                session, value
                            }), "UI clipboard queue full");
                        }
                        timeout(Duration::from_secs(10), protocol::write(&mut writer, &Message::Ack {
                            session: session_id.clone(), seq
                        })).await??;
                        None
                    }
                    Message::Text {
                        session,
                        seq,
                        text
                    }
                    => {
                        ensure!(session == session_id, "stale session");
                        sequence.accept(seq)?;
                        protocol::check_text(&text)?;
                        ensure!(events.emit(Event::Received {
                            text: text.clone(), seq
                        }), "UI receive queue full");
                        timeout(Duration::from_secs(10), protocol::write(&mut writer, &Message::Ack {
                            session: session_id.clone(), seq
                        })).await??;
                        if probe {
                            outgoing += 1;
                            Some(Message::Text {
                                session: session_id.clone(), seq: outgoing, text
                            })
                        } else {
                            None
                        }
                    }
                    Message::Ack {
                        session,
                        seq
                    }
                    => {
                        ensure!(session == session_id, "stale session");
                        if let Some(item) = pending.remove(&seq) {
                            match item.kind {
                                PendingKind::Text => {
                                    events.emit(Event::Ack {
                                        seq, ms: item.at.elapsed().as_millis()
                                    });
                                }
                                PendingKind::Clipboard(version) => {
                                    ensure!(events.emit(Event::ClipboardAck {
                                        session, version
                                    }), "UI clipboard ACK queue full");
                                }
                            }
                        }
                        None
                    }
                    Message::ScoreStop {
                        session,
                        id,
                        ..
                    }
                    => {
                        ensure!(session == session_id, "stale session");
                        if mirror.as_ref().is_some_and(|m| m.id == id) {
                            mirror = None;
                            drop(score_guard.take());
                            events.emit(Event::Score(ScoreEvent::Stopped("stopped_by_phone")));
                        }
                        None
                    }
                    Message::Ping {
                        session,
                        id
                    }
                    => {
                        ensure!(session == session_id, "stale session");
                        Some(Message::Pong {
                            session: session_id.clone(), id
                        })
                    }
                    Message::Pong {
                        session,
                        id
                    }
                    => {
                        ensure!(session == session_id, "stale session");
                        if ping.as_ref().is_some_and(|p| p.0 == id) {
                            let (_, start) = ping.take().unwrap();
                            events.emit(Event::Latency(start.elapsed().as_millis()));
                        }
                        None
                    }
                    _ => bail!("unexpected message"),
                }
            }
            command = commands.recv() => match command {
                Some(Command::Files { session, command, reply }) => {
                    if !reply.as_ref().is_some_and(|reply| reply.is_closed()) {
                        let result = if session != session_id || shutting_down {
                            Err(anyhow::anyhow!("连接已改变，文件操作未执行"))
                        } else { files.command(command) };
                        if let Some(reply) = reply {
                            let _ = reply.send(result.map(|()| serde_json::json!({})));
                        } else if let Err(error) = result { files.notice(error.to_string()); }
                    }
                    None
                }
                Some(Command::Send { text, session, reply }) => {
                    if reply.is_closed() {
                        None
                    } else if session != session_id || shutting_down {
                        let _ = reply.send(Err(anyhow::anyhow!("连接已改变，消息未发送")));
                        None
                    } else if pending.len() >= 64 {
                        let _ = reply.send(Err(anyhow::anyhow!("待确认消息过多，请等待送达")));
                        None
                    } else if let Err(error) = protocol::check_text(&text) {
                        let _ = reply.send(Err(error));
                        None
                    } else {
                        outgoing += 1;
                        events.emit(Event::Sent {
                            text: text.clone(), seq: outgoing
                        });
                        pending.insert(outgoing, Pending {
                            at: Instant::now(), kind: PendingKind::Text
                        });
                        let _ = reply.send(Ok(serde_json::json!({"seq": outgoing})));
                        Some(Message::Text {
                            session: session_id.clone(), seq: outgoing, text
                        })
                    }
                }
                Some(Command::Clipboard {
                    session, value, observation
                }) => {
                    if version < 2 || session != session_id {
                        None
                    } else {
                        let stamp = value.as_ref().map(|value| value.version);
                        if clipboard_deferred(pending.len(),stamp,clipboard_seen) || !observation.current() {
                            ensure!(events.emit(Event::ClipboardDeferred {
                                session, version: stamp
                            }), "UI clipboard deferral queue full");
                            None
                        } else {
                            let (revision, origin, text) = match value {
                                Some(value) => (value.version.revision, value.version.origin, Some(value.text.to_string())),
                                None => (0, protocol::Origin::Pc, None),
                            };
                            clipboard_seen = stamp.or(clipboard_seen);
                            outgoing += 1;
                            pending.insert(outgoing, Pending {
                                at: Instant::now(), kind: PendingKind::Clipboard(stamp)
                            });
                            Some(Message::Clipboard {
                                session: session_id.clone(), seq: outgoing, revision, origin, text
                            })
                        }
                    }
                }
                Some(Command::ScoreStart {
                    session, width, height, frames
                }) => {
                    if session != session_id || shutting_down {
                        events.emit(Event::Score(ScoreEvent::Stopped("disconnected")));
                        None
                    } else if version < crate::score::VERSION {
                        events.emit(Event::Score(ScoreEvent::Stopped("unsupported")));
                        None
                    } else {
                        drop(score_guard.take());
                        if let Some(old) = mirror.take() {
                            timeout(Duration::from_secs(10), protocol::write(&mut writer, &Message::ScoreStop {
                                session: session_id.clone(), id: old.id, reason: "stopped".into()
                            })).await??;
                        }
                        let offer = crate::score::Offer::new(frames);
                        let message = offer.message(&session_id, width, height);
                        mirror = Some(offer);
                        events.emit(Event::Score(ScoreEvent::Offered));
                        Some(message)
                    }
                }
                Some(Command::ScoreStop { session }) if session == session_id => {
                    drop(score_guard.take());
                    mirror.take().map(|old| {
                        events.emit(Event::Score(ScoreEvent::Stopped("stopped")));
                        Message::ScoreStop {
                            session: session_id.clone(), id: old.id, reason: "stopped".into()
                        }
                    })
                }
                Some(Command::ScoreStop { .. }) => None,
                Some(Command::GracefulStop) => { shutting_down = true; None }
                Some(Command::Ping) => {
                    let id = outgoing + 1 + rand::random::<u32>() as u64;
                    ping = Some((id, Instant::now()));
                    Some(Message::Ping {
                        session: session_id.clone(), id
                    })
                }
                _ => break,
            },
            Some(connection)=data.recv()=>{
                let DataConnection { stream: mut data_stream, fp: data_fp, open } = connection;
                match open {
                    Message::ScoreOpen { session, id, ticket, .. } => {
                        // Same pin, session and one-time ticket rules as file data connections.
                        let valid = data_fp == pin && session == session_id && mirror.as_mut().is_some_and(|m| m.claim(&id, &ticket));
                        if let (true, Some(offer)) = (valid, mirror.as_ref()) {
                            let (frames, id, done) = (offer.frames.clone(), offer.id.clone(), score_done_tx.clone());
                            drop(score_guard.replace(AbortReader(tokio::spawn(async move {
                                let _ = crate::score::stream(&mut data_stream, id.clone(), frames).await;
                                let _ = done.send(id).await;
                            }))));
                            events.emit(Event::Score(ScoreEvent::Streaming));
                        }
                    }
                    open => { let _=files.open(&data_fp,open,data_stream); }
                }
                None
            }
            Some(id)=score_done.recv()=>{
                if mirror.as_ref().is_some_and(|m| m.id == id) {
                    mirror = None;
                    drop(score_guard.take());
                    events.emit(Event::Score(ScoreEvent::Stopped("disconnected")));
                    Some(Message::ScoreStop { session: session_id.clone(), id, reason: "disconnected".into() })
                } else {
                    None
                }
            }
            Some(event)=file_workers.recv()=>{
                if let Some(detail)=files.worker(event){
                    files.notice(detail);
                }
                None
            }
            _=file_timer.tick(),
            if files.has_pending()||files.retry=>{
                files.tick();
                None
            }
            _ = heartbeat.tick() => {
                ensure!(last_receive.elapsed() < Duration::from_secs(90), "heartbeat timeout");
                ensure!(!pending.values().any(|item| item.at.elapsed() > Duration::from_secs(90)), "delivery timeout");
                if mirror.as_ref().is_some_and(|m| m.expired()) {
                    let old = mirror.take().unwrap();
                    events.emit(Event::Score(ScoreEvent::Stopped("timeout")));
                    timeout(Duration::from_secs(10), protocol::write(&mut writer, &Message::ScoreStop {
                        session: session_id.clone(), id: old.id, reason: "timeout".into()
                    })).await??;
                }
                let id = rand::random::<u32>() as u64;
                ping = Some((id, Instant::now()));
                Some(Message::Ping {
                    session: session_id.clone(), id
                })
            }
        };
        if let Some(msg) = outgoing_msg {
            timeout(Duration::from_secs(10), protocol::write(&mut writer, &msg)).await??;
        }
        for msg in files.drain(){
            timeout(Duration::from_secs(10),protocol::write(&mut writer,&msg)).await??;
        }
        files.publish();
        if pending.len() < 64 {
            if let Some(value) = clipboard_queued.take() {
                outgoing += 1;
                let (revision, origin, text, stamp) = match value {
                    Some(value) => (value.version.revision, value.version.origin, Some(value.text.to_string()), Some(value.version)),
                    None => (0, protocol::Origin::Pc, None, None),
                };
                pending.insert(outgoing, Pending {
                    at: Instant::now(), kind: PendingKind::Clipboard(stamp)
                });
                timeout(Duration::from_secs(10), protocol::write(&mut writer, &Message::Clipboard {
                    session: session_id.clone(), seq: outgoing, revision, origin, text
                })).await??;
            }
        }
    }
    Ok(())
}

#[cfg(test)]
mod clipboard_queue_tests {
    use super::*;
    #[test]
    fn switched_off_clipboard_invalidates_queued_local_observation_before_os_access() {
        let current_generation = Arc::new(std::sync::atomic::AtomicU64::new(3));
        let observation = ClipboardObservation { sequence: 0, generation: 3, current_generation: current_generation.clone() };
        current_generation.fetch_add(1, Ordering::Release);
        assert!(!observation.current());
    }
    #[test] fn no_text_reply_is_not_an_older_clipboard_update() {
        let seen=Version {
            revision:7,
            origin:protocol::Origin::Pc
        };
        assert!(!clipboard_deferred(0,None,Some(seen)));
        assert!(clipboard_deferred(64,None,None));
        assert!(clipboard_deferred(0,Some(Version {
            revision:6,origin:protocol::Origin::Pc
        }),Some(seen)));
    }
}

#[cfg(test)]
mod file_lifecycle_tests {
    use super::*;
    #[test]
    fn stale_file_generation_cannot_replace_latest_session_snapshot() {
        let slot=Arc::new(std::sync::Mutex::new(None));
        let generation=Arc::new(std::sync::atomic::AtomicU64::new(2));
        let current=Events{tx:None,hwnd:0,files:Some(slot.clone()),files_generation:generation,generation:2};
        let mut old=current.clone();old.generation=1;
        let newest=crate::transfer::Snapshot{session:Some("B".repeat(32)),supported:true,tasks:Vec::new()};
        current.emit(Event::Files(newest.clone()));old.emit(Event::Files(crate::transfer::Snapshot::default()));
        assert!(*slot.lock().unwrap()==Some(newest));
    }
}

fn file_deadline_timer() -> tokio::time::Interval {
    let mut timer = tokio::time::interval(Duration::from_secs(1));
    // The select branch is disabled while idle. Reactivation must skip missed
    // ticks rather than replaying one task scan per second of idle history.
    timer.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
    timer
}

#[cfg(test)]
mod review_round1_tests {
    use super::*;
    #[tokio::test]
    async fn review_round1_r4_file_timer_does_not_burst_after_disabled_idle_period() {
        let timer=file_deadline_timer();
        assert!(matches!(timer.missed_tick_behavior(),tokio::time::MissedTickBehavior::Skip|tokio::time::MissedTickBehavior::Delay));
    }
}
