#[cfg(test)] mod tests {
    use super::*;
    fn dir() -> PathBuf {
        let d=PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target/test-state").join(format!("files-{}",crate::auth::random_id(8)));
        std::fs::create_dir_all(&d).unwrap();
        d
    }
    #[test] fn exclusive_commit_preserves_existing_file_and_cleans_journal() {
        let d=dir();
        let target=d.join("report.txt");
        std::fs::write(&target,b"existing").unwrap();
        let mut part=Part::create(&target,&d.join("journal"),Some(7)).unwrap();
        part.write(b"payload").unwrap();
        let saved=part.commit().unwrap();
        assert_ne!(saved,target);
        assert_eq!(std::fs::read(target).unwrap(),b"existing");
        assert_eq!(std::fs::read(saved).unwrap(),b"payload");
        assert_eq!(std::fs::read_dir(d.join("journal")).unwrap().count(),0);
        std::fs::remove_dir_all(d).unwrap();
    }
    #[test] fn partial_drop_and_crash_recovery_only_remove_owned_parts() {
        let d=dir();
        let j=d.join("journal");
        let target=d.join("x.txt");
        let unrelated=d.join("unrelated.part");
        std::fs::write(&unrelated,b"leave").unwrap();
        let p=Part::create(&target,&j,None).unwrap();
        let path=p.part.clone();
        drop(p);
        assert!(!path.exists());
        let p=Part::create(&target,&j,None).unwrap();
        let path=p.part.clone();
        let record=p.journal.clone();
        // Simulate a process ending after the journal was persisted.
        let mut p = p;
        p.committed = true;
        drop(p);
        let warnings=recover(&j);
        assert!(warnings.is_empty(),"{warnings:?}");
        assert!(!path.exists());
        assert!(!record.exists());
        assert!(unrelated.exists());
        std::fs::remove_dir_all(d).unwrap();
    }
    #[test] fn unsafe_names_are_sanitized_without_changing_selected_parent() {
        for name in ["../CON", "NUL.txt", "a/b\\c", "..", "x:\u{0001}"] {
            let safe=safe_name(name);
            assert!(!safe.contains(['/', '\\', ':']) && !safe.is_empty() && safe!="..", "{safe}");
        }
    }
    #[test] fn staged_receive_excludes_other_writers_until_commit() {
        let root = dir();
        let target = root.join("validated.txt");
        let mut staged = Part::create(&target, &root.join("journal"), Some(5)).unwrap();
        staged.write(b"alpha").unwrap();
        assert!(OpenOptions::new().write(true).open(&staged.part).is_err());
        let saved = staged.commit().unwrap();
        drop(staged);
        assert_eq!(fs::read(saved).unwrap(), b"alpha");
        fs::remove_dir_all(root).unwrap();
    }
    #[test] fn reserved_device_basename_with_spaces_is_not_committed_as_a_device_name() {
        assert_ne!(safe_name("CON .txt"),"CON .txt");
        assert_ne!(safe_name("CONIN$"),"CONIN$");
        assert_ne!(safe_name("COM¹.txt"),"COM¹.txt");
    }
}
use anyhow::{
    Context,
    Result,
    ensure,
    bail
};
use serde::{
    Serialize,
    Deserialize
};
use std::{
    fs::{
        self,
        File,
        OpenOptions
    },
    path::{
        Path,
        PathBuf
    }
};
use std::os::windows::{ffi::OsStrExt, fs::OpenOptionsExt, io::AsRawHandle};
use windows_sys::Win32::Storage::FileSystem::{
    DELETE, FILE_DISPOSITION_INFO, FILE_FLAG_OPEN_REPARSE_POINT, FILE_GENERIC_WRITE,
    FILE_ID_INFO, FILE_READ_ATTRIBUTES, FILE_RENAME_INFO, FILE_SHARE_READ, FileDispositionInfo, FileIdInfo,
    FileRenameInfo, GetFileInformationByHandleEx, SetFileInformationByHandle,
};

const MAX_JOURNAL_RECORD: u64 = 128 * 1024;

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub(super) struct FileKey {
    volume: u64,
    id: [u8; 16],
}

impl FileKey {
    pub(super) fn of(file: &File) -> std::io::Result<Self> {
        let mut value = FILE_ID_INFO::default();
        if unsafe {
            GetFileInformationByHandleEx(
                file.as_raw_handle(), FileIdInfo, (&mut value as *mut FILE_ID_INFO).cast(),
                size_of::<FILE_ID_INFO>() as u32,
            )
        } == 0 {
            return Err(std::io::Error::last_os_error());
        }
        Ok(Self { volume: value.VolumeSerialNumber, id: value.FileId.Identifier })
    }
}
pub fn safe_name(name:&str)->String {
    let cleaned:String=name.chars().map(|c| if c.is_control() || "<>:\"/\\|?*".contains(c) {
        '_'
    } else {
        c
    }).collect();
    let mut result=cleaned.trim_matches([' ','.']).to_owned();
    while result.len()>220 {
        result.pop();
    }
    let stem=result.split('.').next().unwrap_or("").trim_end_matches([' ','.']).to_uppercase();
    if result.is_empty() || matches!(stem.as_str(),"CON"|"CONIN$"|"CONOUT$"|"PRN"|"AUX"|"NUL"|"COM¹"|"COM²"|"COM³"|"LPT¹"|"LPT²"|"LPT³"|"COM1"|"COM2"|"COM3"|"COM4"|"COM5"|"COM6"|"COM7"|"COM8"|"COM9"|"LPT1"|"LPT2"|"LPT3"|"LPT4"|"LPT5"|"LPT6"|"LPT7"|"LPT8"|"LPT9") {
        result=format!("file_{result}");
    }
    result
}
#[derive(Serialize,Deserialize)] #[serde(deny_unknown_fields)]
struct Entry {
    part:PathBuf,
    identity: Option<FileKey>,
}
pub struct Part {
    file: Option<File>,
    part:PathBuf,
    target:PathBuf,
    journal:PathBuf,
    synced:bool,
    committed:bool
}
impl Part {
    pub fn create(target:&Path,journal_dir:&Path,size:Option<u64>)->Result<Self> {
        ensure!(target.is_absolute(),"destination_unavailable");
        let parent=target.parent().context("destination_unavailable")?.canonicalize().context("destination_unavailable")?;
        ensure!(parent.is_dir(),"destination_unavailable");
        if let Some(size)=size {
            space(&parent,size)?;
        }
        let name=safe_name(target.file_name().context("destination_unavailable")?.to_str().context("destination_unavailable")?);
        fs::create_dir_all(journal_dir).context("destination_unavailable")?;
        ensure!(fs::read_dir(journal_dir)?.take(65).count()<64,"destination_unavailable: cleanup journal full");
        let id=crate::auth::random_id(16);
        let part=parent.join(format!(".lumilink-{id}.part"));
        let journal=journal_dir.join(format!("{id}.json"));
        let mut record=OpenOptions::new().write(true).create_new(true).open(&journal)?;
        let file=match OpenOptions::new().write(true).create_new(true)
            .access_mode(FILE_GENERIC_WRITE | FILE_READ_ATTRIBUTES | DELETE).share_mode(FILE_SHARE_READ).open(&part) {
            Ok(f)=>f,
            Err(e)=>{
                drop(record);
                let _=fs::remove_file(&journal);
                return Err(e.into());
            }
        };
        let staged = Self {
            file: Some(file),part,target:parent.join(name),journal,synced:false,committed:false
        };
        let journal_result = (|| -> Result<()> {
            use std::io::Write;
            let body = serde_json::to_vec(&Entry {
                part: staged.part.clone(),
                identity: Some(FileKey::of(staged.open_file()?)?),
            })?;
            ensure!(body.len() as u64 <= MAX_JOURNAL_RECORD, "destination_unavailable: cleanup entry too large");
            record.write_all(&body)?;
            record.sync_all()?;
            Ok(())
        })();
        drop(record);
        journal_result?;
        Ok(staged)
    }
    fn open_file(&self) -> Result<&File> {
        self.file.as_ref().context("io_error: staged file is closed")
    }

    pub fn write(&mut self, bytes: &[u8]) -> Result<()> {
        use std::io::Write;
        self.file.as_mut().context("io_error: staged file is closed")?.write_all(bytes)?;
        Ok(())
    }

    pub fn sync(&mut self)->Result<()> {
        self.open_file()?.sync_all().context("io_error")?;
        self.synced=true;
        Ok(())
    }
    pub fn commit(&mut self)->Result<PathBuf> {
        // Rename the verified, write-exclusive handle without replacing an existing file.
        if !self.synced {
            self.sync()?;
        }
        for n in 0..10_000u32 {
            let candidate=if n==0 {
                self.target.clone()
            } else {
                let stem=self.target.file_stem().unwrap().to_string_lossy();
                let ext=self.target.extension().map(|e|format!(".{}",e.to_string_lossy())).unwrap_or_default();
                self.target.with_file_name(format!("{stem} ({n}){ext}"))
            };
            match rename_exclusive(self.open_file()?, &candidate) {
                Ok(())=>{
                    self.committed=true;
                    drop(self.file.take());
                    if fs::remove_file(&self.journal).is_err() {
                        /* recovery sees the absent part and removes this bounded record */
                    }
                    return Ok(candidate);
                }
                Err(e) if e.kind()==std::io::ErrorKind::AlreadyExists || candidate.exists()=>continue,
                Err(e)=>return Err(e).context("destination_unavailable"),
            }
        }
        bail!("destination_unavailable")
    }
    pub fn cleanup(&mut self)->Result<()> {
        if self.committed {
            return Ok(());
        }
        delete_on_close(self.open_file()?)
            .with_context(|| format!("io_error: temporary file remains at {}", self.part.display()))?;
        self.committed=true;
        drop(self.file.take());
        fs::remove_file(&self.journal).context("io_error: cleanup record remains")?;
        Ok(())
    }
}
impl Drop for Part {
    fn drop(&mut self){
        let _=self.cleanup();
    }
}
fn rename_exclusive(file: &File, target: &Path) -> std::io::Result<()> {
    let name: Vec<u16> = target.as_os_str().encode_wide().chain(Some(0)).collect();
    let bytes = std::mem::offset_of!(FILE_RENAME_INFO, FileName) + name.len() * size_of::<u16>();
    let mut storage = vec![0usize; bytes.div_ceil(size_of::<usize>())];
    let info = storage.as_mut_ptr().cast::<FILE_RENAME_INFO>();
    let ok = unsafe {
        (*info).FileNameLength = ((name.len() - 1) * size_of::<u16>()) as u32;
        std::ptr::copy_nonoverlapping(name.as_ptr(), std::ptr::addr_of_mut!((*info).FileName).cast(), name.len());
        SetFileInformationByHandle(file.as_raw_handle(), FileRenameInfo, info.cast(), bytes as u32)
    };
    if ok == 0 {
        Err(std::io::Error::last_os_error())
    } else {
        Ok(())
    }
}
fn delete_on_close(file: &File) -> std::io::Result<()> {
    let info = FILE_DISPOSITION_INFO { DeleteFile: true };
    if unsafe {
        SetFileInformationByHandle(
            file.as_raw_handle(), FileDispositionInfo,
            (&info as *const FILE_DISPOSITION_INFO).cast(), size_of::<FILE_DISPOSITION_INFO>() as u32,
        )
    } == 0 {
        return Err(std::io::Error::last_os_error());
    }
    Ok(())
}
#[cfg(windows)] fn space(parent:&Path,size:u64)->Result<()> {
    use std::os::windows::ffi::OsStrExt;
    let path:Vec<u16>=parent.as_os_str().encode_wide().chain(Some(0)).collect();
    let mut free=0;
    let ok=unsafe{
        windows_sys::Win32::Storage::FileSystem::GetDiskFreeSpaceExW(path.as_ptr(),&mut free,std::ptr::null_mut(),std::ptr::null_mut())
    };
    if ok!=0 {
        ensure!(free>=size,"destination_unavailable: insufficient free space");
    }
    Ok(())
}
#[cfg(not(windows))] fn space(_parent:&Path,_size:u64)->Result<()>{
    Ok(())
}
pub fn recover(journal_dir:&Path)->Vec<String> {
    let mut warnings=Vec::new();
    let entries=match fs::read_dir(journal_dir){
        Ok(v)=>v,
        Err(e) if e.kind()==std::io::ErrorKind::NotFound=>return warnings,
        Err(_)=>return vec!["无法读取文件清理清单".into()]
    };
    for entry in entries.take(64) {
        let result=(||->Result<()>{
            let path=entry?.path();
            ensure!(path.is_file(),"invalid cleanup record");
            let id=path.file_stem().and_then(|s|s.to_str()).context("invalid cleanup record")?;
            ensure!(super::wire::token(id,16),"invalid cleanup record");
            use std::io::Read;
            let mut bytes = Vec::new();
            File::open(&path)?.take(MAX_JOURNAL_RECORD + 1).read_to_end(&mut bytes)?;
            ensure!(bytes.len() as u64 <= MAX_JOURNAL_RECORD, "invalid cleanup record");
            let record:Entry=serde_json::from_slice(&bytes)?;
            ensure!(record.part.is_absolute() && record.part.file_name().and_then(|s|s.to_str())==Some(format!(".lumilink-{id}.part").as_str()),"invalid cleanup target");
            match OpenOptions::new().access_mode(DELETE | FILE_READ_ATTRIBUTES).share_mode(FILE_SHARE_READ)
                .custom_flags(FILE_FLAG_OPEN_REPARSE_POINT).open(&record.part) {
                Ok(part) => {
                    let identity = FileKey::of(&part)?;
                    ensure!(record.identity == Some(identity),
                        "临时文件身份无法核对，已保留：{}", record.part.display());
                    delete_on_close(&part).with_context(|| format!("临时文件待清理：{}", record.part.display()))?;
                }
                Err(e) if e.kind() == std::io::ErrorKind::NotFound => (),
                Err(e) => return Err(e).with_context(|| format!("临时文件待清理：{}", record.part.display())),
            }
            fs::remove_file(path)?;
            Ok(())
        })();
        if let Err(e)=result {
            warnings.push(format!("{e:#}"));
        }
    }
    warnings
}
