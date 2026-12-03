//! Windows integration for the normal desktop process. The Shell only supplies file paths.
mod send_to;

use anyhow::{Context, Result, bail, ensure};
use std::{
    ffi::{OsStr, OsString}, fs, io, net::Ipv4Addr,
    os::windows::{ffi::{OsStrExt, OsStringExt}, fs::OpenOptionsExt, io::AsRawHandle},
    path::{Path, PathBuf, Prefix}, ptr::{null, null_mut},
    thread, time::{Duration, Instant},
};
use windows_sys::Win32::{
    Foundation::{CloseHandle, ERROR_ACCESS_DENIED, ERROR_ALREADY_EXISTS, ERROR_FILE_NOT_FOUND, ERROR_PATH_NOT_FOUND, ERROR_SUCCESS, GetLastError, HANDLE, HWND, LPARAM, POINT, RECT, SetLastError},
    Storage::FileSystem::{FILE_FLAG_BACKUP_SEMANTICS, FILE_ID_INFO, FileIdInfo, GetFileInformationByHandleEx},
    System::{DataExchange::COPYDATASTRUCT, Registry::*, Threading::CreateMutexW},
    UI::{Shell::*, WindowsAndMessaging::*},
};

const EXPLORER_KEY: &str = r"Software\Classes\*\shell\LumiLink.SendFile";
const EXPLORER_COMMAND_KEY: &str = r"Software\Classes\*\shell\LumiLink.SendFile\command";
const RUN_KEY: &str = r"Software\Microsoft\Windows\CurrentVersion\Run";
const RUN_VALUE: &str = "LumiLink";
const OPEN: usize = 0x4c4c_0001;
const SEND_FILE: usize = 0x4c4c_0002;
const MAX_PATH_BYTES: usize = 32_767 * 2;
const INSTANCE_ACCESS_HELP: &str = "无法向当前 LumiLink 实例转交请求。若它以管理员身份运行，请从托盘退出，再用普通权限打开 LumiLink。";
pub const TRAY_MESSAGE: u32 = WM_APP + 4;

pub fn wide(text: &str) -> Vec<u16> { text.encode_utf16().chain(Some(0)).collect() }

fn push_quoted(command: &mut Vec<u16>, arg: &OsStr) {
    const QUOTE: u16 = b'"' as u16;
    const SLASH: u16 = b'\\' as u16;
    command.push(QUOTE);
    let mut slashes = 0;
    for unit in arg.encode_wide() {
        if unit == SLASH {
            slashes += 1;
            continue;
        }
        let count = if unit == QUOTE { slashes * 2 + 1 } else { slashes };
        command.extend(std::iter::repeat_n(SLASH, count));
        command.push(unit);
        slashes = 0;
    }
    command.extend(std::iter::repeat_n(SLASH, slashes * 2));
    command.push(QUOTE);
}

pub struct Settings {
    exe: PathBuf,
    options: Vec<u16>,
}

pub struct Launch {
    pub class: Vec<u16>,
    pub settings: Settings,
    pub hidden: bool,
    pub file: Option<PathBuf>,
}

impl Settings {
    pub fn new(exe: &Path, state: &Path, bind: Option<Ipv4Addr>, port: u16) -> Self {
        let mut options = Vec::new();
        if exe.parent().is_none_or(|dir| dir.join(".state") != state) {
            options.extend("--state ".encode_utf16());
            push_quoted(&mut options, state.as_os_str());
            options.push(b' ' as u16);
        }
        if let Some(bind) = bind { options.extend(format!("--bind {bind} ").encode_utf16()); }
        if port != crate::DEFAULT_PORT { options.extend(format!("--port {port} ").encode_utf16()); }
        Self { exe: exe.to_owned(), options }
    }

    fn send_arguments(&self) -> Vec<u16> {
        let mut args = self.options.clone();
        args.extend("--send-file".encode_utf16());
        args
    }

    fn command(&self, args: impl IntoIterator<Item = u16>) -> Vec<u16> {
        let mut command = Vec::new();
        push_quoted(&mut command, self.exe.as_os_str());
        command.push(b' ' as u16);
        command.extend(args);
        command
    }

    fn explorer_command(&self) -> Vec<u16> {
        self.command(self.send_arguments().into_iter().chain(" \"%1\"".encode_utf16()))
    }

    fn startup_command(&self) -> Result<Vec<u16>> {
        let command = self.command(self.options.iter().copied().chain("--tray".encode_utf16()));
        ensure!(command.len() <= 260, "启动命令过长，请将 LumiLink 放在路径较短的目录后重试");
        Ok(command)
    }

    pub fn register_explorer(&self) -> Result<()> {
        let percent = b'%' as u16;
        ensure!(
            !self.options.contains(&percent) && !self.exe.as_os_str().encode_wide().any(|unit| unit == percent),
            "请将 LumiLink 放在不含百分号的目录后重试"
        );
        send_to::register(&self.exe, self.send_arguments()).context("无法添加“发送到 → LumiLink”快捷方式")?;
        let mut icon = Vec::new();
        push_quoted(&mut icon, self.exe.as_os_str());
        icon.extend(",0".encode_utf16());
        set_value(EXPLORER_KEY, Some("MUIVerb"), "发送到 LumiLink".encode_utf16().collect())?;
        set_value(EXPLORER_KEY, Some("MultiSelectModel"), "Single".encode_utf16().collect())?;
        set_value(EXPLORER_KEY, Some("Icon"), icon)?;
        set_value(EXPLORER_COMMAND_KEY, None, self.explorer_command())?;
        notify_associations();
        Ok(())
    }

    pub fn unregister_explorer() -> Result<()> {
        let status = unsafe { RegDeleteTreeW(HKEY_CURRENT_USER, wide(EXPLORER_KEY).as_ptr()) };
        registry_result(status, true).context("无法移除 LumiLink 右键菜单")?;
        notify_associations();
        send_to::unregister().context("无法移除“发送到 → LumiLink”快捷方式")
    }

    fn startup_enabled(&self) -> Result<bool> {
        let mut size = 0;
        let status = unsafe {
            RegGetValueW(HKEY_CURRENT_USER, wide(RUN_KEY).as_ptr(), wide(RUN_VALUE).as_ptr(), RRF_RT_REG_SZ, null_mut(), null_mut(), &mut size)
        };
        registry_result(status, true).context("无法读取开机自启状态")?;
        Ok(status == ERROR_SUCCESS && size > 2)
    }

    fn set_startup(&self, enabled: bool) -> Result<()> {
        if enabled {
            set_value(RUN_KEY, Some(RUN_VALUE), self.startup_command()?)
        } else {
            let status = unsafe { RegDeleteKeyValueW(HKEY_CURRENT_USER, wide(RUN_KEY).as_ptr(), wide(RUN_VALUE).as_ptr()) };
            registry_result(status, true).context("无法关闭开机自启")
        }
    }
}

fn set_value(key: &str, name: Option<&str>, mut value: Vec<u16>) -> Result<()> {
    value.push(0);
    let name = name.map(wide);
    let status = unsafe {
        RegSetKeyValueW(HKEY_CURRENT_USER, wide(key).as_ptr(), name.as_ref().map_or(null(), |v| v.as_ptr()), REG_SZ,
            value.as_ptr().cast(), (value.len() * 2) as u32)
    };
    registry_result(status, false).context("无法保存 LumiLink 的 Windows 设置")
}

fn registry_result(status: u32, missing_ok: bool) -> io::Result<()> {
    if status == ERROR_SUCCESS || (missing_ok && matches!(status, ERROR_FILE_NOT_FOUND | ERROR_PATH_NOT_FOUND)) {
        Ok(())
    } else {
        Err(io::Error::from_raw_os_error(status as i32))
    }
}

fn notify_associations() {
    unsafe { SHChangeNotify(SHCNE_ASSOCCHANGED as i32, SHCNF_IDLIST, null(), null()); }
}

pub enum Request {
    Open,
    Send(PathBuf),
}

pub fn valid_file_path(path: &Path) -> bool {
    path.is_absolute() && path.file_name().is_some() &&
        matches!(path.components().next(), Some(std::path::Component::Prefix(p)) if
            matches!(p.kind(), Prefix::Disk(_) | Prefix::VerbatimDisk(_) | Prefix::UNC(_, _) | Prefix::VerbatimUNC(_, _))) &&
        path.as_os_str().encode_wide().take(32_768).count() <= 32_767 &&
        !path.as_os_str().encode_wide().any(|unit| unit == 0)
}

fn decode_request(kind: usize, bytes: &[u8]) -> Option<Request> {
    match kind {
        OPEN if bytes.is_empty() => Some(Request::Open),
        SEND_FILE if !bytes.is_empty() && bytes.len() <= MAX_PATH_BYTES && bytes.len().is_multiple_of(2) => {
            let units: Vec<_> = bytes.chunks_exact(2).map(|chunk| u16::from_le_bytes([chunk[0], chunk[1]])).collect();
            let path = PathBuf::from(OsString::from_wide(&units));
            valid_file_path(&path).then_some(Request::Send(path))
        }
        _ => None,
    }
}

/// `lparam` must come from a live WM_COPYDATA notification. No pointer is retained.
pub unsafe fn copy_request(lparam: LPARAM) -> Option<Request> {
    let data = unsafe { (lparam as *const COPYDATASTRUCT).as_ref()? };
    if data.cbData == 0 { return decode_request(data.dwData, &[]); }
    if data.dwData != SEND_FILE || data.cbData as usize > MAX_PATH_BYTES || data.lpData.is_null() { return None; }
    decode_request(data.dwData, unsafe { std::slice::from_raw_parts(data.lpData.cast(), data.cbData as usize) })
}

pub struct Instance { class: String }
pub struct InstanceClaim(HANDLE);

impl Drop for InstanceClaim {
    fn drop(&mut self) { unsafe { CloseHandle(self.0); } }
}

impl Instance {
    pub fn for_state(state: &Path) -> Result<Self> {
        // Use the directory identity so different spellings and junctions address the same app.
        fs::create_dir_all(state).context("无法创建 LumiLink 数据目录")?;
        let directory = fs::OpenOptions::new().access_mode(0).custom_flags(FILE_FLAG_BACKUP_SEMANTICS).open(state)?;
        let mut info = FILE_ID_INFO::default();
        if unsafe { GetFileInformationByHandleEx(directory.as_raw_handle(), FileIdInfo, (&mut info as *mut FILE_ID_INFO).cast(), size_of::<FILE_ID_INFO>() as u32) } == 0 {
            return Err(io::Error::last_os_error()).context("无法识别 LumiLink 数据目录");
        }
        let id = u128::from_le_bytes(info.FileId.Identifier);
        Ok(Self { class: format!("LumiLinkWindow-{:016x}-{id:032x}", info.VolumeSerialNumber) })
    }

    pub fn class(&self) -> Vec<u16> { wide(&self.class) }

    pub fn claim(&self) -> Result<Option<InstanceClaim>> {
        let name = wide(&format!(r"Local\{}", self.class));
        unsafe {
            let handle = CreateMutexW(null(), 0, name.as_ptr());
            if handle.is_null() {
                let error = io::Error::last_os_error();
                let context = if error.raw_os_error() == Some(ERROR_ACCESS_DENIED as i32) {
                    INSTANCE_ACCESS_HELP
                } else {
                    "无法检查 LumiLink 是否正在运行"
                };
                return Err(error).context(context);
            }
            let already_open = GetLastError() == ERROR_ALREADY_EXISTS;
            let claim = InstanceClaim(handle);
            Ok((!already_open).then_some(claim))
        }
    }

    pub fn forward(&self, request: &Request) -> Result<()> {
        let class = self.class();
        let deadline = Instant::now() + Duration::from_secs(10);
        let hwnd = loop {
            let hwnd = unsafe { FindWindowW(class.as_ptr(), null()) };
            if !hwnd.is_null() { break hwnd; }
            ensure!(Instant::now() < deadline, "LumiLink 尚未就绪，请稍后重试");
            thread::sleep(Duration::from_millis(80));
        };
        let (kind, mut path) = match request {
            Request::Open => (OPEN, Vec::new()),
            Request::Send(path) => (SEND_FILE, path.as_os_str().encode_wide().collect::<Vec<_>>()),
        };
        let data = COPYDATASTRUCT { dwData: kind, cbData: (path.len() * 2) as u32, lpData: path.as_mut_ptr().cast() };
        let mut accepted = 0;
        unsafe {
            let mut pid = 0;
            GetWindowThreadProcessId(hwnd, &mut pid);
            if pid != 0 { AllowSetForegroundWindow(pid); }
            SetLastError(ERROR_SUCCESS);
            let sent = SendMessageTimeoutW(hwnd, WM_COPYDATA, 0, (&data as *const COPYDATASTRUCT) as LPARAM,
                SMTO_ABORTIFHUNG | SMTO_BLOCK | SMTO_ERRORONEXIT, 2_000, &mut accepted);
            if sent == 0 && GetLastError() == ERROR_ACCESS_DENIED {
                bail!(INSTANCE_ACCESS_HELP);
            }
            ensure!(sent != 0 && accepted != 0, "当前 LumiLink 窗口暂未接收请求，请稍后重试");
        }
        Ok(())
    }
}

pub enum TrayEvent { Open, Menu }
pub enum TrayAction { Open, Exit, None }

pub fn tray_event(lparam: LPARAM) -> Option<TrayEvent> {
    const KEY_SELECT: u32 = NIN_SELECT | NINF_KEY;
    match (lparam as u32) & 0xffff {
        NIN_SELECT | KEY_SELECT | WM_LBUTTONUP => Some(TrayEvent::Open),
        WM_CONTEXTMENU => Some(TrayEvent::Menu),
        _ => None,
    }
}

pub struct Tray {
    data: NOTIFYICONDATAW,
    added: bool,
}

impl Tray {
    pub fn new(hwnd: HWND, icon: HICON) -> Self {
        let mut tip = [0u16; 128];
        let name = wide("LumiLink");
        tip[..name.len()].copy_from_slice(&name);
        Self { data: NOTIFYICONDATAW {
            cbSize: size_of::<NOTIFYICONDATAW>() as u32, hWnd: hwnd, uID: 1,
            uFlags: NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP,
            uCallbackMessage: TRAY_MESSAGE, hIcon: icon, szTip: tip, ..Default::default()
        }, added: false }
    }

    pub fn add(&mut self) -> bool {
        if self.added { return true; }
        unsafe {
            if Shell_NotifyIconW(NIM_ADD, &self.data) == 0 { return false; }
            self.data.Anonymous.uVersion = NOTIFYICON_VERSION_4;
            self.added = Shell_NotifyIconW(NIM_SETVERSION, &self.data) != 0;
            if !self.added { Shell_NotifyIconW(NIM_DELETE, &self.data); }
        }
        self.added
    }

    pub fn recreate(&mut self) -> bool {
        if self.added { unsafe { Shell_NotifyIconW(NIM_DELETE, &self.data); } }
        self.added = false;
        self.add()
    }

    pub fn menu(&self, settings: &Settings) -> Result<TrayAction> {
        const OPEN: usize = 1;
        const STARTUP: usize = 2;
        const EXIT: usize = 3;
        let hwnd = self.data.hWnd;
        let startup = settings.startup_enabled();
        unsafe {
            let menu = CreatePopupMenu();
            ensure!(!menu.is_null(), "无法打开托盘菜单");
            let startup_flags = match startup.as_ref() { Ok(true) => MF_CHECKED, Ok(false) => MF_UNCHECKED, Err(_) => MF_GRAYED };
            let ok = AppendMenuW(menu, MF_STRING, OPEN, wide("打开 LumiLink").as_ptr()) != 0 &&
                AppendMenuW(menu, MF_STRING | startup_flags, STARTUP, wide(if startup.is_ok() { "开机自启" } else { "开机自启（状态不可用）" }).as_ptr()) != 0 &&
                AppendMenuW(menu, MF_SEPARATOR, 0, null()) != 0 &&
                AppendMenuW(menu, MF_STRING, EXIT, wide("退出 LumiLink").as_ptr()) != 0;
            if !ok { DestroyMenu(menu); bail!("无法创建托盘菜单"); }
            // NOTIFYICON_VERSION_4 doesn't supply an anchor in wParam for WM_CONTEXTMENU.
            let id = NOTIFYICONIDENTIFIER { cbSize: size_of::<NOTIFYICONIDENTIFIER>() as u32, hWnd: hwnd, uID: self.data.uID, ..Default::default() };
            let mut rect = RECT::default();
            let mut anchor = POINT::default();
            if Shell_NotifyIconGetRect(&id, &mut rect) >= 0 {
                anchor = POINT { x: rect.left, y: rect.top };
            } else {
                GetCursorPos(&mut anchor);
            }
            SetForegroundWindow(hwnd);
            let command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, anchor.x, anchor.y, 0, hwnd, null()) as usize;
            PostMessageW(hwnd, WM_NULL, 0, 0);
            DestroyMenu(menu);
            Shell_NotifyIconW(NIM_SETFOCUS, &self.data);
            match command {
                OPEN => Ok(TrayAction::Open),
                EXIT => Ok(TrayAction::Exit),
                STARTUP => { settings.set_startup(!startup?)?; Ok(TrayAction::None) }
                _ => Ok(TrayAction::None),
            }
        }
    }
}

impl Drop for Tray {
    fn drop(&mut self) {
        if self.added { unsafe { Shell_NotifyIconW(NIM_DELETE, &self.data); } }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::{ffi::OsString, os::windows::ffi::OsStringExt, path::Path, ptr::null_mut};
    use windows_sys::Win32::{Foundation::LocalFree, UI::Shell::CommandLineToArgvW};

    fn split_command(mut command: Vec<u16>) -> Vec<OsString> {
        if command.last() != Some(&0) { command.push(0); }
        let mut count = 0;
        unsafe {
            let args = CommandLineToArgvW(command.as_ptr(), &mut count);
            assert_ne!(args, null_mut());
            let decoded = (0..count as usize).map(|index| {
                let arg = *args.add(index);
                let mut len = 0;
                while *arg.add(len) != 0 { len += 1; }
                OsString::from_wide(std::slice::from_raw_parts(arg, len))
            }).collect();
            LocalFree(args.cast());
            decoded
        }
    }

    #[test]
    fn explorer_and_startup_keep_paths_and_explicit_network_options() {
        let exe = r"D:\带空格 的目录\LumiLink.exe";
        let state = r"D:\状态 数据\";
        let settings = Settings::new(Path::new(exe), Path::new(state), Some("192.168.2.3".parse().unwrap()), 41234);
        let startup = split_command(settings.startup_command().unwrap());
        assert_eq!(startup, [exe, "--state", state, "--bind", "192.168.2.3", "--port", "41234", "--tray"]);
        let file = split_command(settings.explorer_command());
        assert_eq!(&file[..7], &startup[..7]);
        assert_eq!(&file[7..], ["--send-file", "%1"]);
    }

    #[test]
    fn overlong_startup_command_is_rejected_without_truncation() {
        let exe = format!(r"D:\{}\LumiLink.exe", "a".repeat(240));
        let settings = Settings::new(Path::new(&exe), Path::new(r"D:\.state"), None, 39537);
        assert!(settings.startup_command().is_err());
        assert!(split_command(settings.explorer_command()).contains(&OsString::from(exe)));
    }

    #[test]
    fn forwarded_file_request_requires_a_bounded_absolute_path() {
        let bytes = |value: &str| value.encode_utf16().flat_map(u16::to_le_bytes).collect::<Vec<u8>>();
        let path = r"D:\文件夹\示例 文档.txt";
        assert!(matches!(decode_request(SEND_FILE, &bytes(path)), Some(Request::Send(value)) if value == Path::new(path)));
        for invalid in [bytes("relative.txt"), bytes("D:\\first\0second"), vec![0x42], vec![1; MAX_PATH_BYTES + 2]] {
            assert!(decode_request(SEND_FILE, &invalid).is_none());
        }
        assert!(matches!(decode_request(OPEN, &[]), Some(Request::Open)));
        assert!(decode_request(OPEN, &bytes(path)).is_none());
        assert!(decode_request(0, &bytes(path)).is_none());
    }

    #[test]
    fn instance_claim_is_exclusive_until_the_primary_releases_it() {
        let path = std::env::temp_dir().join(format!("LumiLink-claim-{}", rand::random::<u64>()));
        std::fs::create_dir(&path).unwrap();
        let name = Instance::for_state(&path).unwrap();
        let first = name.claim().unwrap().unwrap();
        assert!(name.claim().unwrap().is_none());
        drop(first);
        assert!(name.claim().unwrap().is_some());
        std::fs::remove_dir(&path).unwrap();
    }
}
