#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]
mod auth;
mod clipboard;
mod desktop;
mod identity;
mod protocol;
mod pulse_link;
mod score;
mod transfer;
mod server;
mod ui;
use anyhow::{
    Context,
    Result,
    ensure
};
use std::{
    ffi::OsString,
    net::{
        IpAddr,
        Ipv4Addr
    },
    path::{Path, PathBuf},
    sync::{
        Arc,
        Mutex
    }
};
const DEFAULT_PORT: u16 = 39537;

#[derive(Clone)]
pub struct Options {
    pub bind: Ipv4Addr,
    pub port: u16,
    pub state: PathBuf,
    pub probe: bool,
    pub ui_preview: bool
}

enum LaunchMode { Open, Tray, Send(PathBuf), RegisterExplorer, UnregisterExplorer }

struct Arguments {
    opts: Options,
    mode: LaunchMode,
    bind_override: Option<Ipv4Addr>,
    check: bool,
    pulse: Option<pulse_link::Options>,
}

fn arguments(exe: &Path, mut args: impl Iterator<Item = OsString>, review: bool) -> Result<Arguments> {
    let mut opts = Options {
        bind: Ipv4Addr::LOCALHOST,
        port: DEFAULT_PORT,
        state: exe.parent().context("missing executable directory")?.join(".state"),
        probe: false,
        ui_preview: review,
    };
    let mut bind_override = None;
    let mut check = false;
    let mut probe_files = false;
    let mut launch = None;
    let mut explicit_state = false;
    let mut pulse_host = false;
    let mut pulse_pipe = None;
    let mut pulse_client = None;
    let mut pulse_test = false;
    let mut pulse_lan_test = false;
    let mut pulse_borrowed_state = None;
    let mut pulse_existing = false;
    let mut pulse_start_clipboard = false;
    while let Some(arg) = args.next() {
        let flag = arg.to_str().context("invalid startup argument")?;
        match flag {
            "--bind" => {
                let value = args.next().context("missing bind address")?;
                opts.bind = value.to_str().context("invalid bind address")?.parse()?;
                bind_override = Some(opts.bind);
            }
            "--port" => {
                let value = args.next().context("missing port")?;
                opts.port = value.to_str().context("invalid port")?.parse()?;
            }
            "--state" => { opts.state = args.next().context("missing state directory")?.into(); explicit_state = true; }
            "--pulse-host" => pulse_host = true,
            "--pulse-test" => pulse_test = true,
            "--pulse-lan-test" => pulse_lan_test = true,
            "--pulse-borrow-state" => {
                ensure!(pulse_borrowed_state.is_none(), "Pulse may borrow only one identity directory");
                let path = PathBuf::from(args.next().context("missing borrowed Pulse identity directory")?);
                ensure!(pulse_link::local_file_path(&path), "borrowed identity must be an absolute local path");
                pulse_borrowed_state = Some(path);
            }
            "--pulse-existing-state" => pulse_existing = true,
            "--pulse-start-clipboard" => pulse_start_clipboard = true,
            "--pulse-pipe" => {
                ensure!(pulse_pipe.is_none(), "Pulse pipe may only be supplied once");
                pulse_pipe = Some(args.next().context("missing Pulse pipe")?.into_string().map_err(|_| anyhow::anyhow!("invalid Pulse pipe"))?);
            }
            "--pulse-client" => {
                ensure!(pulse_client.is_none(), "Pulse executable may only be supplied once");
                pulse_client = Some(PathBuf::from(args.next().context("missing Pulse executable")?));
            }
            "--probe" => opts.probe = true,
            "--probe-file-source" | "--probe-file-receive" => {
                let _ = args.next().context("missing synthetic probe path")?;
                probe_files = true;
            }
            "--ui-preview" => opts.ui_preview = true,
            "--webview-check" => { check = true; opts.ui_preview = true; }
            "--tray" | "--send-file" | "--register-explorer" | "--unregister-explorer" => {
                ensure!(launch.is_none(), "只能指定一种 LumiLink 启动操作");
                launch = Some(match flag {
                    "--tray" => LaunchMode::Tray,
                    "--register-explorer" => LaunchMode::RegisterExplorer,
                    "--unregister-explorer" => LaunchMode::UnregisterExplorer,
                    _ => {
                        let path = PathBuf::from(args.next().context("缺少需要发送的文件路径")?);
                        ensure!(desktop::valid_file_path(&path), "请选择一个有效的文件路径");
                        LaunchMode::Send(path)
                    }
                });
            }
            _ => anyhow::bail!("unknown argument"),
        }
    }
    ensure!(opts.bind.is_private() || opts.bind.is_loopback(), "only private LAN or loopback addresses allowed");
    ensure!(!probe_files || opts.probe, "synthetic files require loopback probe");
    ensure!(launch.is_none() || (!opts.ui_preview && !opts.probe), "desktop integration is available only in the normal app");
    ensure!(opts.port != 0, "port zero not supported");
    let pulse = if pulse_host {
        ensure!(explicit_state && pulse_link::local_file_path(&opts.state), "Pulse requires an explicit absolute local state directory");
        ensure!(!opts.ui_preview && !opts.probe && launch.is_none(), "Pulse host cannot run desktop, review or probe operations");
        if pulse_lan_test {
            ensure!(pulse_test && !pulse_existing && bind_override.is_some_and(|address| address.is_private()),
                "Pulse LAN test requires an explicit private IPv4 address and a separate test identity");
        } else {
            ensure!(!pulse_test || bind_override.is_some_and(|address| address.is_loopback()),
                "Pulse test requires an explicit loopback bind");
        }
        ensure!(pulse_lan_test || pulse_borrowed_state.is_none(), "Pulse may borrow pairing only in a LAN test");
        Some(pulse_link::Options {
            pipe: pulse_pipe.context("Pulse host requires --pulse-pipe")?,
            client: pulse_client.context("Pulse host requires --pulse-client")?,
            test: pulse_test,
            lan_test: pulse_lan_test,
            borrowed_state: pulse_borrowed_state,
            existing_state: pulse_existing,
            clipboard_at_start: pulse_start_clipboard,
        })
    } else {
        ensure!(pulse_pipe.is_none() && pulse_client.is_none() && !pulse_test && !pulse_lan_test &&
            !pulse_existing && !pulse_start_clipboard && pulse_borrowed_state.is_none(),
            "Pulse options require --pulse-host");
        None
    };
    Ok(Arguments { opts, mode: launch.unwrap_or(LaunchMode::Open), bind_override, check, pulse })
}

fn default_bind() -> Result<Ipv4Addr> {
    Ok(if_addrs::get_if_addrs()?.into_iter().find_map(|interface| match interface.ip() {
        IpAddr::V4(ip) if ip.is_private() => Some(ip),
        _ => None,
    }).unwrap_or(Ipv4Addr::LOCALHOST))
}

fn run() -> Result<()> {
    let exe = std::env::current_exe()?;
    let Arguments { mut opts, mode, bind_override, check, pulse } = arguments(&exe, std::env::args_os().skip(1), cfg!(feature = "ui-review"))?;
    if let Some(mut pulse) = pulse {
        pulse.validate()?;
        if bind_override.is_none() { opts.bind = default_bind()?; }
        if pulse.existing_state { ensure!(opts.state.is_dir(), "指定的 LumiLink 身份目录不存在"); }
        let instance = desktop::Instance::for_state(&opts.state)?;
        let _primary = instance.claim()?.context("此身份目录正由另一个 LumiLink 实例使用")?;
        opts.state = opts.state.canonicalize().context("无法解析 LumiLink 数据目录")?;
        pulse.validate_state(&opts.state)?;
        if let Some(source) = &pulse.borrowed_state {
            let source = source.canonicalize().context("无法解析现有 LumiLink 身份目录")?;
            ensure!(pulse_link::local_file_path(&source) && source.is_dir() && source != opts.state,
                "既有配对须位于独立的本地身份目录");
            let auth = auth::Auth::borrow_trust(&source)?;
            let identity = identity::load(&source)?;
            return ui::run_pulse(opts, identity, Arc::new(Mutex::new(auth)), pulse);
        }
        let auth = auth::Auth::load(&opts.state).context("无法读取 LumiLink 信任记录")?;
        if pulse.existing_state {
            ensure!(opts.state.join("identity.dpapi").is_file(), "指定的 LumiLink 身份不存在");
            ensure!(auth.trusted.as_ref().is_none_or(|peer| peer.fingerprint.len() == 64 && peer.fingerprint.bytes().all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b)) && !peer.device_name.trim().is_empty()), "指定的 LumiLink 信任记录无效");
        } else {
            ensure!(auth.trusted.is_none() || opts.state.join("identity.dpapi").is_file(), "信任记录存在，但 LumiLink 身份缺失");
        }
        let identity = if pulse.existing_state { identity::load(&opts.state)? } else { identity::load_or_create(&opts.state)? };
        return ui::run_pulse(opts, identity, Arc::new(Mutex::new(auth)), pulse);
    }
    if check {
        return ui::check(opts);
    }
    if opts.ui_preview {
        return ui::review(opts);
    }
    if opts.probe {
        if bind_override.is_none() { opts.bind = default_bind()?; }
        ensure!(opts.bind.is_loopback(), "probe mode is restricted to loopback");
        let identity = identity::load_or_create(&opts.state)?;
        let auth = Arc::new(Mutex::new(auth::Auth::load(&opts.state)?));
        let token = {
            let mut a = auth.lock().unwrap();
            if a.trusted.is_none() {
                a.open_pairing()?
            } else {
                String::new()
            }
        };
        std::fs::write(opts.state.join("probe-uri.txt"), server::pair_uri(&opts, &identity.fingerprint, &token))?;
        let (_tx, rx) = tokio::sync::mpsc::channel(32);
        let events = server::Events {
            tx: None,
            hwnd: 0,
            files:None,
            files_generation:Arc::new(std::sync::atomic::AtomicU64::new(0)),
            generation:0
        };
        return tokio::runtime::Builder::new_current_thread().enable_all().build()?.block_on(server::run(opts, identity, auth, events, rx));
    }

    opts.state = std::path::absolute(&opts.state)?;
    let settings = desktop::Settings::new(&exe, &opts.state, bind_override, opts.port);
    let (hidden, request) = match mode {
        LaunchMode::RegisterExplorer => return settings.register_explorer(),
        LaunchMode::UnregisterExplorer => return desktop::Settings::unregister_explorer(),
        LaunchMode::Tray => (true, desktop::Request::Open),
        LaunchMode::Open => (false, desktop::Request::Open),
        LaunchMode::Send(path) => (false, desktop::Request::Send(path)),
    };
    let instance = desktop::Instance::for_state(&opts.state)?;
    let Some(_primary) = instance.claim()? else {
        return if hidden { Ok(()) } else { instance.forward(&request) };
    };

    if bind_override.is_none() { opts.bind = default_bind()?; }
    let identity = identity::load_or_create(&opts.state)?;
    let auth = Arc::new(Mutex::new(auth::Auth::load(&opts.state)?));
    let file = match request { desktop::Request::Send(path) => Some(path), desktop::Request::Open => None };
    let desktop = desktop::Launch { class: instance.class(), settings, hidden, file };
    ui::run(opts, identity, auth, desktop)
}

fn main() {
    if let Err(error) = run() {
        let message = format!("LumiLink 无法启动：{error:#}");
        if std::env::args_os().any(|arg| arg.to_str().is_some_and(|arg| arg.starts_with("--pulse-") || matches!(arg, "--webview-check" | "--register-explorer" | "--unregister-explorer"))) {
            eprintln!("{message}");
            std::process::exit(1);
        }
        if std::env::args_os().any(|arg| arg == "--send-file") {
            ui::file_send_error(&format!("文件未发送。\n\n{error:#}"));
            std::process::exit(1);
        }
        ui::error(&message);
    }
}
