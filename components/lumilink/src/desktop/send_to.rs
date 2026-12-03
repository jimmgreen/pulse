use anyhow::{Context, Result, ensure};
use std::{
    ffi::OsString,
    fs,
    os::windows::ffi::{OsStrExt, OsStringExt},
    path::{Path, PathBuf},
    ptr::null,
};
use windows::{
    Win32::{
        System::Com::{
            CLSCTX_INPROC_SERVER, COINIT_APARTMENTTHREADED, CoCreateInstance, CoInitializeEx,
            CoTaskMemFree, CoUninitialize, IPersistFile, STGM_READ,
        },
        UI::Shell::{
            FOLDERID_SendTo, IShellLinkW, KF_FLAG_DEFAULT, SHCNE_UPDATEDIR, SHCNF_PATHW,
            SHChangeNotify, SHGetKnownFolderPath, ShellLink,
        },
    },
    core::{Interface, PCWSTR, w},
};

const SHORTCUT_NAME: &str = "LumiLink.lnk";
const DESCRIPTION: PCWSTR = w!("LumiLink 文件发送快捷方式");

struct ShellApartment;

impl ShellApartment {
    fn init() -> Result<Self> {
        unsafe { CoInitializeEx(None, COINIT_APARTMENTTHREADED).ok()? };
        Ok(Self)
    }
}

impl Drop for ShellApartment {
    fn drop(&mut self) {
        unsafe { CoUninitialize() }
    }
}

fn send_to_folder() -> Result<PathBuf> {
    let folder = unsafe { SHGetKnownFolderPath(&FOLDERID_SendTo, KF_FLAG_DEFAULT, None)? };
    let path = unsafe { OsString::from_wide(folder.as_wide()) };
    unsafe { CoTaskMemFree(Some(folder.0.cast())) };
    Ok(path.into())
}

fn wide_path(path: &Path) -> Vec<u16> {
    path.as_os_str().encode_wide().chain(Some(0)).collect()
}

fn new_link() -> Result<IShellLinkW> {
    Ok(unsafe { CoCreateInstance(&ShellLink, None, CLSCTX_INPROC_SERVER)? })
}

fn load_link(path: &Path) -> Result<IShellLinkW> {
    let link = new_link()?;
    let file = link.cast::<IPersistFile>()?;
    unsafe { file.Load(PCWSTR(wide_path(path).as_ptr()), STGM_READ)? };
    Ok(link)
}

fn is_our_link(path: &Path) -> Result<bool> {
    let link = load_link(path).context("无法读取同名快捷方式")?;
    let mut description = [0; 128];
    unsafe { link.GetDescription(&mut description)? };
    let end = description.iter().position(|&unit| unit == 0).unwrap_or(description.len());
    Ok(&description[..end] == unsafe { DESCRIPTION.as_wide() })
}

fn save_link(path: &Path, target: &Path, mut arguments: Vec<u16>) -> Result<()> {
    ensure!(
        !path.try_exists()? || is_our_link(path)?,
        "“发送到”中已存在同名快捷方式"
    );
    let link = new_link()?;
    arguments.push(0);
    unsafe {
        link.SetPath(PCWSTR(wide_path(target).as_ptr()))?;
        link.SetArguments(PCWSTR(arguments.as_ptr()))?;
        link.SetDescription(DESCRIPTION)?;
        link.cast::<IPersistFile>()?.Save(PCWSTR(wide_path(path).as_ptr()), true)?;
    }
    Ok(())
}

fn notify_folder(folder: &Path) {
    unsafe {
        SHChangeNotify(
            SHCNE_UPDATEDIR,
            SHCNF_PATHW,
            Some(wide_path(folder).as_ptr().cast()),
            Some(null()),
        );
    }
}

pub fn register(target: &Path, arguments: Vec<u16>) -> Result<()> {
    let _apartment = ShellApartment::init()?;
    let folder = send_to_folder()?;
    save_link(&folder.join(SHORTCUT_NAME), target, arguments)?;
    notify_folder(&folder);
    Ok(())
}

pub fn unregister() -> Result<()> {
    let _apartment = ShellApartment::init()?;
    let folder = send_to_folder()?;
    let shortcut = folder.join(SHORTCUT_NAME);
    if shortcut.try_exists()? && is_our_link(&shortcut)? {
        fs::remove_file(shortcut)?;
        notify_folder(&folder);
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn shortcut_round_trips_send_arguments_and_can_be_refreshed() -> Result<()> {
        let _apartment = ShellApartment::init()?;
        let path = std::env::temp_dir().join(format!("LumiLink 发送测试-{}.lnk", rand::random::<u64>()));
        let target = std::env::current_exe()?;
        let args: Vec<u16> = r#"--state "D:\资料 空间\.state" --send-file"#.encode_utf16().collect();
        let result = (|| {
            save_link(&path, &target, args.clone())?;
            save_link(&path, &target, args.clone())?;
            let link = load_link(&path)?;
            let mut readback = [0; 512];
            unsafe { link.GetArguments(&mut readback)? };
            assert_eq!(&readback[..args.len()], args);
            assert_eq!(readback[args.len()], 0);
            assert!(is_our_link(&path)?);
            Ok(())
        })();
        let _ = fs::remove_file(path);
        result
    }
}
