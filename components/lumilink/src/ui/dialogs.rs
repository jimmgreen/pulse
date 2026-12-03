//! Native dialogs are invoked only by explicit user actions, on one temporary UI thread.
use anyhow::{Result, ensure};
use std::{ffi::OsString, os::windows::ffi::OsStringExt, path::{Component, PathBuf}};
use windows_sys::Win32::UI::Controls::Dialogs::*;

fn wide(value: &str) -> Vec<u16> { value.encode_utf16().chain(Some(0)).collect() }

fn paths(buffer: &[u16]) -> Result<Vec<PathBuf>> {
    let parts: Vec<_> = buffer.split(|word| *word == 0).take_while(|part| !part.is_empty()).map(OsString::from_wide).collect();
    ensure!(!parts.is_empty() && parts.len() <= 17, "一次最多选择16个文件");
    let directory = PathBuf::from(&parts[0]);
    ensure!(directory.is_absolute(), "文件位置无效，请重新选择");
    if parts.len() == 1 { return Ok(vec![directory]); }
    parts[1..].iter().map(|name| {
        let path = PathBuf::from(name);
        ensure!(path.components().count() == 1 && matches!(path.components().next(), Some(Component::Normal(_))), "文件名无效，请重新选择");
        Ok(directory.join(path))
    }).collect()
}

pub fn pick(owner: usize) -> Result<Option<Vec<PathBuf>>> { unsafe {
    let mut buffer = vec![0u16; 65_536];
    let filter: Vec<_> = "所有文件 (*.*)\0*.*\0\0".encode_utf16().collect();
    let title = wide("选择要发送到手机的文件（最多16个）");
    let mut dialog = OPENFILENAMEW { lStructSize: std::mem::size_of::<OPENFILENAMEW>() as u32,
        hwndOwner: owner as _, lpstrFilter: filter.as_ptr(), lpstrFile: buffer.as_mut_ptr(), nMaxFile: buffer.len() as u32,
        lpstrTitle: title.as_ptr(), Flags: OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_DONTADDTORECENT,
        ..Default::default() };
    if GetOpenFileNameW(&mut dialog) == 0 { ensure!(CommDlgExtendedError() == 0, "文件选择器暂不可用，请重试或拖入文件"); return Ok(None); }
    Ok(Some(paths(&buffer)?))
} }

pub fn save(owner: usize, name: &str) -> Result<Option<PathBuf>> { unsafe {
    let name = crate::transfer::storage::safe_name(name);
    let mut buffer = vec![0u16; 65_536]; let suggested = wide(&name);
    ensure!(suggested.len() <= buffer.len(), "文件名过长");
    buffer[..suggested.len()].copy_from_slice(&suggested);
    let filter: Vec<_> = "所有文件 (*.*)\0*.*\0\0".encode_utf16().collect();
    let title = wide("确认接收并选择保存位置（同名自动另存）");
    let mut dialog = OPENFILENAMEW { lStructSize: std::mem::size_of::<OPENFILENAMEW>() as u32,
        hwndOwner: owner as _, lpstrFilter: filter.as_ptr(), lpstrFile: buffer.as_mut_ptr(), nMaxFile: buffer.len() as u32,
        lpstrTitle: title.as_ptr(), Flags: OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST | OFN_DONTADDTORECENT,
        ..Default::default() };
    if GetSaveFileNameW(&mut dialog) == 0 { ensure!(CommDlgExtendedError() == 0, "保存位置选择器暂不可用，请重试"); return Ok(None); }
    let mut selected = paths(&buffer)?; ensure!(selected.len() == 1, "保存位置无效");
    Ok(selected.pop())
} }

#[cfg(test)]
mod tests {
    use super::*;
    fn words(value: &str) -> Vec<u16> { value.encode_utf16().collect() }
    #[test] fn picker_decodes_one_or_multiple_native_paths_without_changing_directory() {
        assert_eq!(paths(&words("C:\\synthetic\\文件🙂.txt\0\0")).unwrap(), vec![PathBuf::from("C:\\synthetic\\文件🙂.txt")]);
        assert_eq!(paths(&words("C:\\synthetic\0a.txt\0中文.pdf\0\0")).unwrap(), vec![PathBuf::from("C:\\synthetic\\a.txt"), PathBuf::from("C:\\synthetic\\中文.pdf")]);
    }
    #[test] fn picker_rejects_oversized_selection_and_invalid_native_components() {
        for value in ["relative.txt\0\0", "C:\\synthetic\0..\0\0", "C:\\synthetic\0..\\escape\0\0", "C:\\synthetic\0D:\\other\0\0"] { assert!(paths(&words(value)).is_err()); }
        let many = format!("C:\\synthetic\0{}\0", "a.txt\0".repeat(17)); assert!(paths(&words(&many)).is_err());
    }
}
