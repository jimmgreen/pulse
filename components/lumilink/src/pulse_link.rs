//! Local, authenticated Pulse control. No clipboard, TLS, or capture work runs here.
use anyhow::{Context, Result, ensure};
use serde::{Deserialize, Serialize};
use serde_json::Value;
use sha2::{Digest, Sha256};
use std::{
    collections::VecDeque,
    ffi::OsString,
    io,
    os::windows::{
        ffi::{OsStrExt, OsStringExt},
        io::{AsRawHandle, FromRawHandle, OwnedHandle},
    },
    path::{Component, Path, PathBuf, Prefix},
    ptr::null_mut,
    sync::mpsc,
    time::{Duration, Instant},
};
use tokio::{
    io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt},
    net::windows::named_pipe::{NamedPipeServer, ServerOptions},
    sync::oneshot,
    time::{interval, timeout},
};
use windows_sys::Win32::{
    Foundation::{HANDLE, LocalFree, WAIT_TIMEOUT},
    Globalization::{
        CSTR_EQUAL, CompareStringOrdinal, LCMAP_LOWERCASE, LCMapStringEx, LOCALE_NAME_INVARIANT,
    },
    Security::{
        Authorization::{
            ConvertSidToStringSidW, ConvertStringSecurityDescriptorToSecurityDescriptorW,
            SDDL_REVISION_1,
        },
        GetSidSubAuthority, GetSidSubAuthorityCount, GetTokenInformation, IsValidSid,
        SECURITY_ATTRIBUTES, TOKEN_ELEVATION, TOKEN_INFORMATION_CLASS, TOKEN_MANDATORY_LABEL,
        TOKEN_QUERY, TOKEN_USER, TokenElevation, TokenIntegrityLevel, TokenUser,
    },
    Storage::FileSystem::SYNCHRONIZE,
    System::{
        Pipes::{GetNamedPipeClientProcessId, GetNamedPipeClientSessionId},
        RemoteDesktop::ProcessIdToSessionId,
        SystemServices::{SECURITY_MANDATORY_HIGH_RID, SECURITY_MANDATORY_MEDIUM_RID},
        Threading::{
            GetCurrentProcess, OpenProcess, OpenProcessToken, PROCESS_QUERY_LIMITED_INFORMATION,
            QueryFullProcessImageNameW, WaitForSingleObject,
        },
    },
    UI::WindowsAndMessaging::{PostMessageW, WM_APP},
};

pub const WINDOW_MESSAGE: u32 = WM_APP + 6;
const PREFIX: &str = r"\\.\pipe\Pulse.LumiLink.";
const VERSION: u32 = 1;
pub const FRAME_LIMIT: usize = 512 * 1024;
const PIPE_TIMEOUT: Duration = Duration::from_secs(2);
const UI_TIMEOUT: Duration = Duration::from_secs(4);
const REPLAY_LIMIT: usize = 64;

pub struct Options {
    pub pipe: String,
    pub client: PathBuf,
    pub test: bool,
    pub lan_test: bool,
    pub borrowed_state: Option<PathBuf>,
    pub existing_state: bool,
    pub clipboard_at_start: bool,
}

impl Options {
    pub fn validate(&mut self) -> Result<()> {
        user_sid(unsafe { GetCurrentProcess() })?;
        current_session()?;
        let suffix = self
            .pipe
            .strip_prefix(PREFIX)
            .context("invalid Pulse pipe prefix")?;
        ensure!(
            !suffix.is_empty()
                && suffix.len() <= 128
                && suffix
                    .bytes()
                    .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'-' | b'_')),
            "invalid Pulse pipe name"
        );
        ensure!(
            (self.test && !self.lan_test) || hashed_pipe_suffix(suffix),
            "Pulse requires a profile-bound pipe name"
        );
        ensure!(
            local_file_path(&self.client),
            "Pulse executable requires an absolute local file path"
        );
        self.client = self
            .client
            .canonicalize()
            .context("cannot locate the expected Pulse executable")?;
        ensure!(self.client.is_file(), "Pulse executable is not a file");
        Ok(())
    }

    pub fn validate_state(&self, state: &Path) -> Result<()> {
        ensure!(
            local_file_path(state),
            "Pulse profile must resolve to a local path"
        );
        let suffix = self
            .pipe
            .strip_prefix(PREFIX)
            .context("invalid Pulse pipe prefix")?;
        if self.test && !self.lan_test && !hashed_pipe_suffix(suffix) {
            return Ok(());
        }
        let state = state
            .to_str()
            .context("invalid canonical Pulse profile path")?;
        let state = state.strip_prefix(r"\\?\").unwrap_or(state);
        let sid = user_sid(unsafe { GetCurrentProcess() })?;
        let mode = if self.lan_test { "lan-test" } else if self.test { "test" } else { "normal" };
        ensure!(
            suffix == profile_pipe_suffix(&sid, current_session()?, state, mode)?,
            "Pulse pipe does not match this profile, user and session"
        );
        Ok(())
    }
}

fn hashed_pipe_suffix(suffix: &str) -> bool {
    suffix.len() == 64
        && suffix
            .bytes()
            .all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
}

fn current_session() -> Result<u32> {
    let mut session = 0;
    checked(unsafe { ProcessIdToSessionId(std::process::id(), &mut session) })?;
    ensure!(session != 0, "Pulse host requires an interactive session");
    Ok(session)
}

fn profile_pipe_suffix(sid: &str, session: u32, state: &str, mode: &str) -> Result<String> {
    let state: Vec<_> = state.encode_utf16().collect();
    let mut normalized = vec![0; state.len()];
    let length = unsafe {
        LCMapStringEx(
            LOCALE_NAME_INVARIANT,
            LCMAP_LOWERCASE,
            state.as_ptr(),
            state.len() as i32,
            normalized.as_mut_ptr(),
            normalized.len() as i32,
            null_mut(),
            null_mut(),
            0,
        )
    };
    ensure!(
        length == state.len() as i32,
        "cannot normalize canonical Pulse state path"
    );
    let profile = format!("{sid}\n{session}\n{mode}\n");
    let mut digest = Sha256::new();
    for unit in profile.encode_utf16().chain(normalized) {
        digest.update(unit.to_le_bytes());
    }
    Ok(format!("{:x}", digest.finalize()))
}

pub fn local_file_path(path: &Path) -> bool {
    crate::desktop::valid_file_path(path)
        && matches!(path.components().next(), Some(Component::Prefix(prefix)) if matches!(prefix.kind(), Prefix::Disk(_) | Prefix::VerbatimDisk(_)))
        && path.components().skip(1).all(|part| match part {
            Component::Normal(name) => name.to_str().is_some_and(|name| {
                !name.contains([':', '*', '?', '"', '<', '>', '|'])
                    && !name.chars().any(char::is_control)
            }),
            Component::RootDir => true,
            _ => false,
        })
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Request {
    version: u32,
    id: u32,
    command: Action,
}

#[derive(Deserialize)]
struct Correlation {
    id: u32,
}

#[derive(Deserialize)]
#[serde(tag = "action", rename_all = "snake_case", deny_unknown_fields)]
pub enum Action {
    Snapshot {},
    Watch {},
    OpenPairing {},
    ConfirmPairing {
        request_id: String,
        accept: bool,
    },
    ClosePairing {},
    Disconnect {},
    Revoke {},
    Ping {},
    QueueFiles {
        session: String,
        paths: Vec<PathBuf>,
    },
    FileAccept {
        session: String,
        id: String,
        path: PathBuf,
    },
    FileReject {
        session: String,
        id: String,
    },
    FileCancel {
        session: String,
        id: String,
    },
    FileRetry {
        session: String,
        id: String,
    },
    SetClipboard {
        enabled: bool,
    },
    RefreshClipboard {},
    ClipboardFull {},
    CopyClipboard {},
    ScoreSelect {},
    ScoreStop {},
    ScoreResume {},
    Send {
        text: String,
    },
    Messages {},
    Shutdown {},
}

impl Action {
    fn read_only(&self) -> bool {
        matches!(
            self,
            Self::Snapshot {} | Self::Watch {} | Self::Messages {} | Self::ClipboardFull {}
        )
    }
}

pub type Reply = oneshot::Sender<Result<Value>>;

pub enum UiEvent {
    Controller(bool),
    Request(Action, Reply),
    Shutdown,
}

#[derive(Serialize)]
struct Response<'a> {
    version: u32,
    id: u32,
    ok: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    data: Option<&'a Value>,
    #[serde(skip_serializing_if = "Option::is_none")]
    error: Option<&'a str>,
}

fn response(id: u32, outcome: Result<Value>) -> Vec<u8> {
    let error = outcome.as_ref().err().map(|e| e.to_string());
    let mut response = Response {
        version: VERSION,
        id,
        ok: error.is_none(),
        data: outcome.as_ref().ok(),
        error: error.as_deref(),
    };
    let mut bytes = serde_json::to_vec(&response).expect("response is JSON-serializable");
    if bytes.len() > FRAME_LIMIT {
        response.ok = false;
        response.data = None;
        response.error = Some("回复超过本机接口的长度上限");
        bytes = serde_json::to_vec(&response).expect("bounded IPC error is JSON-serializable");
    }
    bytes
}

async fn read_frame(stream: &mut (impl AsyncRead + Unpin)) -> Result<Vec<u8>> {
    let length = stream.read_u32_le().await? as usize;
    ensure!(
        (1..=FRAME_LIMIT).contains(&length),
        "invalid Pulse frame size"
    );
    let mut body = vec![0; length];
    stream.read_exact(&mut body).await?;
    Ok(body)
}

async fn write_frame(stream: &mut (impl AsyncWrite + Unpin), data: &[u8]) -> Result<()> {
    stream.write_u32_le(data.len() as u32).await?;
    stream.write_all(data).await?;
    Ok(())
}

fn checked(value: i32) -> io::Result<()> {
    if value != 0 {
        Ok(())
    } else {
        Err(io::Error::last_os_error())
    }
}

struct LocalMemory(*mut std::ffi::c_void);
impl Drop for LocalMemory {
    fn drop(&mut self) {
        unsafe {
            LocalFree(self.0);
        }
    }
}

fn user_sid(process: HANDLE) -> Result<String> {
    unsafe {
        let mut token = null_mut();
        checked(OpenProcessToken(process, TOKEN_QUERY, &mut token))?;
        let token = OwnedHandle::from_raw_handle(token);
        let mut elevation = TOKEN_ELEVATION::default();
        let mut size = 0;
        checked(GetTokenInformation(
            token.as_raw_handle(),
            TokenElevation,
            (&mut elevation as *mut TOKEN_ELEVATION).cast(),
            size_of::<TOKEN_ELEVATION>() as u32,
            &mut size,
        ))?;
        ensure!(
            elevation.TokenIsElevated == 0,
            "Pulse host requires an ordinary user token"
        );
        let integrity = token_buffer(
            &token,
            TokenIntegrityLevel,
            size_of::<TOKEN_MANDATORY_LABEL>(),
        )?;
        let sid = (*(integrity.as_ptr() as *const TOKEN_MANDATORY_LABEL))
            .Label
            .Sid;
        ensure!(IsValidSid(sid) != 0, "invalid Pulse token integrity");
        let count = *GetSidSubAuthorityCount(sid);
        ensure!(count > 0, "invalid Pulse token integrity");
        let level = *GetSidSubAuthority(sid, u32::from(count) - 1) as i32;
        ensure!(
            (SECURITY_MANDATORY_MEDIUM_RID..SECURITY_MANDATORY_HIGH_RID).contains(&level),
            "Pulse host requires ordinary interactive integrity"
        );

        let storage = token_buffer(&token, TokenUser, size_of::<TOKEN_USER>())?;
        let user = &*(storage.as_ptr() as *const TOKEN_USER);
        let mut string = null_mut();
        checked(ConvertSidToStringSidW(user.User.Sid, &mut string))?;
        let _allocated = LocalMemory(string.cast());
        let len = (0..184)
            .find(|i| *string.add(*i) == 0)
            .context("invalid SID string")?;
        Ok(String::from_utf16(std::slice::from_raw_parts(string, len))?)
    }
}

fn token_buffer(
    token: &OwnedHandle,
    class: TOKEN_INFORMATION_CLASS,
    minimum: usize,
) -> Result<Vec<usize>> {
    let mut size = 0;
    unsafe {
        GetTokenInformation(token.as_raw_handle(), class, null_mut(), 0, &mut size);
    }
    ensure!(
        (minimum..=16_384).contains(&(size as usize)),
        "invalid process token"
    );
    let mut storage = vec![0usize; (size as usize).div_ceil(size_of::<usize>())];
    checked(unsafe {
        GetTokenInformation(
            token.as_raw_handle(),
            class,
            storage.as_mut_ptr().cast(),
            size,
            &mut size,
        )
    })?;
    Ok(storage)
}

struct Security {
    descriptor: LocalMemory,
    sid: String,
    session: u32,
    client: Vec<u16>,
}

impl Security {
    fn new(client: &Path) -> Result<Self> {
        let sid = user_sid(unsafe { GetCurrentProcess() })?;
        let session = current_session()?;
        let acl = crate::desktop::wide(&format!("D:P(A;;GA;;;{sid})"));
        let mut descriptor = null_mut();
        checked(unsafe {
            ConvertStringSecurityDescriptorToSecurityDescriptorW(
                acl.as_ptr(),
                SDDL_REVISION_1,
                &mut descriptor,
                null_mut(),
            )
        })?;
        Ok(Self {
            descriptor: LocalMemory(descriptor),
            sid,
            session,
            client: client.as_os_str().encode_wide().collect(),
        })
    }

    fn listen(&self, name: &str, first: bool) -> Result<NamedPipeServer> {
        let mut attributes = SECURITY_ATTRIBUTES {
            nLength: size_of::<SECURITY_ATTRIBUTES>() as u32,
            lpSecurityDescriptor: self.descriptor.0,
            bInheritHandle: 0,
        };
        // Keep one listener while serving the current request, so closing a connection does
        // not make the name available for another process to replace.
        let mut options = ServerOptions::new();
        options
            .first_pipe_instance(first)
            .max_instances(2)
            .reject_remote_clients(true);
        unsafe {
            options.create_with_security_attributes_raw(
                name,
                (&mut attributes as *mut SECURITY_ATTRIBUTES).cast(),
            )
        }
        .context("cannot create the private Pulse pipe")
    }

    fn authenticate(&self, pipe: &NamedPipeServer) -> Result<Controller> {
        unsafe {
            let mut pid = 0;
            let mut session = 0;
            checked(GetNamedPipeClientSessionId(
                pipe.as_raw_handle(),
                &mut session,
            ))?;
            ensure!(session == self.session, "unexpected Pulse client session");
            checked(GetNamedPipeClientProcessId(pipe.as_raw_handle(), &mut pid))?;
            let handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, 0, pid);
            ensure!(!handle.is_null(), "cannot verify the Pulse client process");
            let process = Controller {
                pid,
                process: OwnedHandle::from_raw_handle(handle),
            };
            ensure!(
                process.alive() && user_sid(handle)? == self.sid,
                "unexpected Pulse client user"
            );
            let mut image = vec![0u16; 32_768];
            let mut len = image.len() as u32;
            checked(QueryFullProcessImageNameW(
                handle,
                0,
                image.as_mut_ptr(),
                &mut len,
            ))?;
            let path = PathBuf::from(OsString::from_wide(&image[..len as usize])).canonicalize()?;
            let actual: Vec<_> = path.as_os_str().encode_wide().collect();
            ensure!(
                CompareStringOrdinal(
                    self.client.as_ptr(),
                    self.client.len() as i32,
                    actual.as_ptr(),
                    actual.len() as i32,
                    0
                ) == CSTR_EQUAL,
                "unexpected Pulse client executable"
            );
            let mut current_client = 0;
            checked(GetNamedPipeClientProcessId(
                pipe.as_raw_handle(),
                &mut current_client,
            ))?;
            ensure!(
                current_client == pid && process.alive(),
                "Pulse client changed during authentication"
            );
            Ok(process)
        }
    }
}

struct Controller {
    pid: u32,
    process: OwnedHandle,
}
impl Controller {
    fn alive(&self) -> bool {
        unsafe { WaitForSingleObject(self.process.as_raw_handle(), 0) == WAIT_TIMEOUT }
    }
}

struct CachedReply {
    id: u32,
    signature: [u8; 32],
    bytes: Vec<u8>,
    pair: bool,
    time: Instant,
}

struct Window {
    hwnd: usize,
    events: mpsc::SyncSender<UiEvent>,
}
impl Window {
    fn post(&self, event: UiEvent) -> bool {
        self.events.try_send(event).is_ok()
            && unsafe { PostMessageW(self.hwnd as _, WINDOW_MESSAGE, 0, 0) != 0 }
    }
}

async fn serve_request(
    pipe: &mut NamedPipeServer,
    window: &Window,
    replay: &mut VecDeque<CachedReply>,
    attached: &mut bool,
) -> Result<bool> {
    let bytes = timeout(PIPE_TIMEOUT, read_frame(pipe)).await??;
    let request = match serde_json::from_slice::<Request>(&bytes) {
        Ok(request) if request.version == VERSION && request.id != 0 => request,
        _ => {
            let Correlation { id } = serde_json::from_slice(&bytes)?;
            ensure!(id != 0, "invalid Pulse request ID");
            let reply = response(id, Err(anyhow::anyhow!("请求格式或接口版本无效")));
            timeout(PIPE_TIMEOUT, write_frame(pipe, &reply)).await??;
            return Ok(false);
        }
    };
    if !*attached {
        ensure!(
            window.post(UiEvent::Controller(true)),
            "cannot attach the Pulse controller"
        );
        *attached = true;
    }
    let signature = Sha256::digest(&bytes).into();
    if let Some(cached) = replay.iter().find(|entry| entry.id == request.id) {
        let reply = if cached.signature == signature {
            cached.bytes.clone()
        } else {
            response(request.id, Err(anyhow::anyhow!("请求编号已被使用")))
        };
        timeout(PIPE_TIMEOUT, write_frame(pipe, &reply)).await??;
        return Ok(false);
    }
    let read_only = request.command.read_only();
    let pair = matches!(request.command, Action::OpenPairing {});
    let end_pair = matches!(
        request.command,
        Action::ClosePairing {} | Action::Revoke {} | Action::ConfirmPairing { .. }
    );
    let shutdown = matches!(request.command, Action::Shutdown {});
    let (tx, rx) = oneshot::channel();
    let result = if window.post(UiEvent::Request(request.command, tx)) {
        match timeout(UI_TIMEOUT, rx).await {
            Ok(Ok(result)) => result,
            _ => Err(anyhow::anyhow!("后台操作超时，刷新状态后再试")),
        }
    } else {
        Err(anyhow::anyhow!("后台请求队列暂忙"))
    };
    let ok = result.is_ok();
    let bytes = response(request.id, result);
    if ok && (end_pair || pair) {
        replay.retain(|entry| !entry.pair);
    }
    if !read_only {
        if replay.len() == REPLAY_LIMIT {
            replay.pop_front();
        }
        replay.push_back(CachedReply {
            id: request.id,
            signature,
            bytes: bytes.clone(),
            pair: pair && ok,
            time: Instant::now(),
        });
    }
    let written = timeout(PIPE_TIMEOUT, write_frame(pipe, &bytes)).await;
    if shutdown && ok {
        // Keep the endpoint alive while the client reads its final response.
        let _ = timeout(Duration::from_millis(250), pipe.read_u8()).await;
        return Ok(true);
    }
    written??;
    Ok(false)
}

async fn listen(
    options: Options,
    window: Window,
    ready: mpsc::SyncSender<Result<()>>,
    mut stop: oneshot::Receiver<()>,
) -> Result<()> {
    let initial = (|| {
        let security = Security::new(&options.client)?;
        let pipe = security.listen(&options.pipe, true)?;
        Ok::<_, anyhow::Error>((security, pipe))
    })();
    let (security, mut pipe) = match initial {
        Ok(initial) => {
            if ready.send(Ok(())).is_err() {
                return Ok(());
            }
            initial
        }
        Err(error) => {
            let _ = ready.send(Err(error));
            return Ok(());
        }
    };
    let mut controller: Option<Controller> = None;
    let mut replay = VecDeque::new();
    let mut tick = interval(Duration::from_millis(250));
    tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
    let startup_deadline =
        tokio::time::sleep(Duration::from_secs(if options.test { 3 } else { 8 }));
    tokio::pin!(startup_deadline);
    let mut attached = false;
    loop {
        tokio::select! {
            _ = &mut stop => break,
            _ = &mut startup_deadline, if !attached => {
                window.post(UiEvent::Shutdown);
                break;
            }
            _ = tick.tick(), if controller.is_some() => {
                replay.retain(|entry: &CachedReply| !entry.pair || entry.time.elapsed() < Duration::from_secs(300));
                if controller.as_ref().is_some_and(|client| !client.alive()) {
                    window.post(UiEvent::Controller(false));
                    controller = None;
                    replay.clear();
                }
            }
            status = pipe.connect() => {
                status?;
                let accepted = pipe;
                pipe = security.listen(&options.pipe, false)?;
                let Ok(peer) = security.authenticate(&accepted) else { continue; };
                if controller.as_ref().is_some_and(|current| current.pid != peer.pid) {
                    if controller.as_ref().is_some_and(Controller::alive) { continue; }
                    window.post(UiEvent::Controller(false));
                    controller = None;
                    replay.clear();
                }
                if controller.is_none() {
                    if attached && !window.post(UiEvent::Controller(true)) { break; }
                    controller = Some(peer);
                }
                let mut accepted = accepted;
                let done = tokio::select! {
                    _ = &mut stop => break,
                    result = serve_request(&mut accepted, &window, &mut replay, &mut attached) => result.unwrap_or(false),
                };
                if done { window.post(UiEvent::Shutdown); break; }
            }
        }
    }
    Ok(())
}

pub struct Host {
    stop: Option<oneshot::Sender<()>>,
    worker: Option<std::thread::JoinHandle<()>>,
}

impl Host {
    pub fn start(options: Options, hwnd: usize, events: mpsc::SyncSender<UiEvent>) -> Result<Self> {
        let runtime = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()?;
        let (stop, cancel) = oneshot::channel();
        let (ready, startup) = mpsc::sync_channel(1);
        let worker = std::thread::Builder::new()
            .name("Pulse-local-pipe".into())
            .spawn(move || {
                let window = Window { hwnd, events };
                let disconnected = Window {
                    hwnd,
                    events: window.events.clone(),
                };
                if let Err(error) = runtime.block_on(listen(options, window, ready, cancel)) {
                    disconnected.post(UiEvent::Controller(false));
                    eprintln!("Pulse local pipe failed: {error:#}");
                }
            })?;
        let host = Self {
            stop: Some(stop),
            worker: Some(worker),
        };
        startup
            .recv_timeout(Duration::from_secs(3))
            .context("Pulse pipe did not start")??;
        Ok(host)
    }
}

impl Drop for Host {
    fn drop(&mut self) {
        if let Some(stop) = self.stop.take() {
            let _ = stop.send(());
        }
        if let Some(worker) = self.worker.take() {
            let _ = worker.join();
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[tokio::test]
    async fn frame_reads_exact_utf8_bytes_and_rejects_invalid_lengths() {
        let phrase = "{\"text\":\"乐谱\\n第二行\"}";
        let mut framed = (phrase.len() as u32).to_le_bytes().to_vec();
        framed.extend_from_slice(phrase.as_bytes());
        assert_eq!(
            read_frame(&mut framed.as_slice()).await.unwrap(),
            phrase.as_bytes()
        );
        assert!(
            read_frame(&mut 0u32.to_le_bytes().as_slice())
                .await
                .is_err()
        );
        assert!(
            read_frame(&mut ((FRAME_LIMIT + 1) as u32).to_le_bytes().as_slice())
                .await
                .is_err()
        );
        assert!(
            read_frame(&mut framed[..framed.len() - 1].as_ref())
                .await
                .is_err()
        );
    }

    #[test]
    fn command_and_path_boundaries_are_strict() {
        let decode = |value: &str| serde_json::from_str::<Request>(value);
        assert!(decode(r#"{"version":1,"id":1,"command":{"action":"file_accept","session":"fit","id":"task","path":"C:/乐谱.txt"}}"#).is_ok());
        assert!(
            decode(r#"{"version":1,"id":1,"command":{"action":"snapshot","extra":0}}"#).is_err()
        );
        assert!(decode(r#"{"version":1,"id":1,"command":{"action":"set_clipboard","enabled":true,"enabled":false}}"#).is_err());
        assert!(
            decode(r#"{"version":1,"id":1,"command":{"action":"confirm_pairing","accept":true}}"#)
                .is_err()
        );
        assert!(local_file_path(Path::new(r"C:\乐谱.txt")));
        for path in [
            r"\\server\share\file",
            r"\\.\pipe\file",
            r"C:relative",
            r"C:\file.txt:stream",
            r"C:\..\file",
        ] {
            assert!(!local_file_path(Path::new(path)), "accepted {path}");
        }
    }

    #[test]
    fn pipe_key_matches_the_wire_profile_context() {
        let normal = profile_pipe_suffix("S-1-5-21-1", 4, r"D:\乐谱\State", "normal").unwrap();
        assert_eq!(
            normal,
            "abf680fafc844a3eced9643755a2c0c3340c7bc0b7151a59e31fc6e1444d495e"
        );
        assert_ne!(
            normal,
            profile_pipe_suffix("S-1-5-21-1", 4, r"D:\乐谱\State", "test").unwrap()
        );
        assert_ne!(
            normal,
            profile_pipe_suffix("S-1-5-21-1", 5, r"D:\乐谱\State", "normal").unwrap()
        );
        assert_ne!(
            profile_pipe_suffix("S-1-5-21-1", 4, r"D:\乐谱\State", "test").unwrap(),
            profile_pipe_suffix("S-1-5-21-1", 4, r"D:\乐谱\State", "lan-test").unwrap()
        );
    }
}
