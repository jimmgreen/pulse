use anyhow::{
    Context,
    Result,
    ensure
};
use base64::{
    Engine,
    engine::general_purpose::URL_SAFE_NO_PAD
};
use crate::protocol::Message;
pub const MAX_JSON: usize = 16_384;
pub const CHUNK: usize = 65_536;
pub const MAX_SIZE: u64 = 1_099_511_627_776;
pub const UNKNOWN_LIMIT: u64 = 1_073_741_824;
pub fn token(value: &str, bytes: usize) -> bool {
    URL_SAFE_NO_PAD.decode(value).is_ok_and(|decoded| decoded.len() == bytes && URL_SAFE_NO_PAD.encode(decoded) == value)
}
pub fn digest(value: &str) -> bool {
    value.len() == 64 && value.bytes().all(|c| c.is_ascii_digit() || (b'a'..=b'f').contains(&c))
}
pub fn reason(value: &str) -> bool {
    matches!(value, "cancelled" | "rejected" | "timeout" | "disconnected" | "source_unavailable" | "destination_unavailable" | "size_mismatch" | "hash_mismatch" | "too_large" | "io_error" | "busy" | "unsupported")
}
pub fn check_message(msg: &Message) -> Result<()> {
    let (session, id) = match msg {
        Message::FileOffer {
            session,
            id,
            name,
            size,
            ..
        }
        => {
            ensure!(!name.is_empty() && name.len() <= 240 && !name.chars().any(char::is_control), "invalid file name");
            ensure!(size.is_none_or(|n| n <= MAX_SIZE), "too_large");
            (Some(session),id)
        }
        Message::FileDecision {
            session,
            id,
            ..
        }
        => (Some(session),id),
        Message::FileReady {
            session,
            id,
            ticket
        }
        => {
            ensure!(token(ticket,32), "invalid ticket");
            (Some(session),id)
        }
        Message::FileCancel {
            session,
            id,
            reason:code
        }
        => {
            ensure!(reason(code), "invalid reason");
            (Some(session),id)
        }
        Message::FileResult {
            session,
            id,
            ok,
            bytes,
            sha256,
            reason:code
        }
        => {
            ensure!(*bytes <= MAX_SIZE, "invalid byte count");
            ensure!(if *ok {
                sha256.as_deref().is_some_and(digest) && code.is_none()
            } else {
                sha256.is_none() && code.as_deref().is_some_and(reason)
            }, "invalid result");
            (Some(session),id)
        }
        Message::FileOpen {
            version,
            session,
            id,
            ticket
        }
        => {
            ensure!(*version == 1 && token(ticket,32), "invalid file open");
            (Some(session),id)
        }
        Message::FileDataReady {
            id
        }
        => (None,id),
        Message::FileEnd {
            id,
            bytes,
            sha256
        }
        => {
            ensure!(*bytes <= MAX_SIZE && digest(sha256), "invalid file end");
            (None,id)
        }
        _ => return Ok(()),
    };
    ensure!(token(id,16) && session.is_none_or(|s| token(s,24)), "invalid file identity");
    Ok(())
}
pub fn checked_total(total: u64, count: usize, size: Option<u64>) -> Result<u64> {
    let next = total.checked_add(count as u64).ok_or_else(|| anyhow::anyhow!("too_large"))?;
    ensure!(next <= size.unwrap_or(UNKNOWN_LIMIT).min(MAX_SIZE), "{}", if size.is_some() {
        "size_mismatch"
    } else {
        "too_large"
    });
    Ok(next)
}
#[cfg(test)] mod tests {
    use super::*;
    #[test] fn checked_counters_are_u64_and_unknown_is_bounded() {
        assert_eq!(checked_total(4_294_967_296,1,Some(MAX_SIZE)).unwrap(),4_294_967_297);
        assert!(checked_total(UNKNOWN_LIMIT,1,None).is_err());
        assert!(checked_total(u64::MAX,1,Some(MAX_SIZE)).is_err());
    }
    #[tokio::test] async fn strict_control_rejects_missing_null_floats_and_data_prefix_is_capped() {
        let good = r#"{"type":"file_offer","session":"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA","id":"AAAAAAAAAAAAAAAAAAAAAA","sender":"android","name":"x","size":null}"#;
        for bad in [good.replace(",\"size\":null", ""),good.replace("null","1.0"),good.replace("null","1099511627777"),good.replace("\"name\":\"x\"","\"name\":\"x\\n\"")] {
            let mut bytes = (bad.len() as u32).to_be_bytes().to_vec();
            bytes.extend(bad.as_bytes());
            assert!(crate::protocol::read(&mut &bytes[..]).await.is_err(),"{bad}");
        }
        // Independent data/first-frame JSON rejects its oversized length before
        // allocation. General control uses its separate 400KiB envelope.
        let body = format!("{{\"type\":\"file_offer\",\"padding\":\"{}", "x".repeat(MAX_JSON));
        let mut bytes = (30_000u32).to_be_bytes().to_vec();
        bytes.extend(&body.as_bytes()[..MAX_JSON]);
        assert!(crate::protocol::read_limited(&mut &bytes[..],MAX_JSON).await.unwrap_err().to_string().contains("invalid frame length"));
    }
}
use super::{
    Cancellation,
    WorkerEvent,
    Summary
};
use std::{
    fs::{File, OpenOptions},
    path::Path,
    time::{Instant, SystemTime},
    io::Read,
};
use tokio::{
    io::{
        AsyncRead,
        AsyncReadExt,
        AsyncWrite,
        AsyncWriteExt
    },
    sync::mpsc
};
use sha2::{
    Digest,
    Sha256
};
fn progress(tx:&mpsc::Sender<WorkerEvent>,id:&str,bytes:u64,verifying:bool,last:&mut Instant){
    if verifying || last.elapsed()>=std::time::Duration::from_millis(250) {
        let _=tx.try_send(WorkerEvent::Progress{
            id:id.into(),bytes,verifying
        });
        *last=Instant::now();
    }
}
async fn read_exact<S:AsyncRead+Unpin>(stream:&mut S,mut bytes:&mut [u8],cancel:&Cancellation)->Result<()>{
    while !bytes.is_empty(){
        let n=cancel.io(async{
            Ok(stream.read(bytes).await?)
        }).await?;
        ensure!(n>0,"disconnected: premature EOF");
        bytes=&mut bytes[n..];
    }
    Ok(())
}
async fn write_all<S:AsyncWrite+Unpin>(stream:&mut S,mut bytes:&[u8],cancel:&Cancellation)->Result<()>{
    while !bytes.is_empty(){
        let n=cancel.io(async{
            Ok(stream.write(bytes).await?)
        }).await?;
        ensure!(n>0,"disconnected: write zero");
        bytes=&bytes[n..];
    }
    Ok(())
}
#[derive(Clone, PartialEq, Eq)]
pub struct SourceStamp {
    key: super::storage::FileKey,
    pub len: u64,
    modified: SystemTime,
}

impl SourceStamp {
    fn of(file: &File) -> Result<Self> {
        let metadata = file.metadata().context("source_unavailable")?;
        ensure!(metadata.is_file() && metadata.len() <= MAX_SIZE, "source_unavailable");
        Ok(Self {
            key: super::storage::FileKey::of(file).context("source_unavailable")?,
            len: metadata.len(),
            modified: metadata.modified().context("source_unavailable")?,
        })
    }

    pub fn observe(path: &Path) -> Result<Self> {
        Self::of(&File::open(path).context("source_unavailable")?)
    }
}

pub async fn send<S:AsyncWrite+Unpin>(stream:&mut S,path:&Path,id:&str,selected:&SourceStamp,cancel:&Cancellation,tx:&mpsc::Sender<WorkerEvent>)->Result<Summary>{
    let mut options=OpenOptions::new();
    options.read(true);
    // Refuse an existing writer and deny write/delete sharing for this stream.
    // A transferred file must stay stable while its one-pass digest is computed.
    #[cfg(windows)] {
        use std::os::windows::fs::OpenOptionsExt;
        options.share_mode(windows_sys::Win32::Storage::FileSystem::FILE_SHARE_READ);
    }
    let mut source=options.open(path).map_err(|e|anyhow::anyhow!("source_unavailable: {e}"))?;
    ensure!(&SourceStamp::of(&source)? == selected, "source_unavailable: source changed");
    let mut buffer=[0u8;
    CHUNK];
    let mut total=0u64;
    let mut hasher=Sha256::new();
    let mut last=Instant::now();
    loop {
        ensure!(!cancel.cancelled(),"cancelled");
        let n=source.read(&mut buffer).map_err(|e|anyhow::anyhow!("source_unavailable: {e}"))?;
        if n==0{
            break;
        }
        total=checked_total(total,n,Some(selected.len))?;
        hasher.update(&buffer[..n]);
        write_all(stream,&(n as u32).to_be_bytes(),cancel).await?;
        write_all(stream,&buffer[..n],cancel).await?;
        cancel.io(async{
            stream.flush().await?;
            Ok(())
        }).await?;
        progress(tx,id,total,false,&mut last);
    }
    ensure!(selected.len==total,"size_mismatch");
    ensure!(&SourceStamp::of(&source)? == selected, "source_unavailable: source changed");
    let sha256=format!("{:x}",hasher.finalize());
    cancel.io(async{
        stream.write_u32(0).await?;
        crate::protocol::write(stream,&Message::FileEnd{
            id:id.into(),bytes:total,sha256:sha256.clone()
        }).await?;
        Ok(())
    }).await?;
    Ok(Summary{
        bytes:total,sha256,path:None
    })
}
#[cfg(test)]
pub async fn receive<S:AsyncRead+Unpin>(stream:&mut S,target:&Path,journal:&Path,id:&str,size:Option<u64>,cancel:&Cancellation,tx:&mpsc::Sender<WorkerEvent>)->Result<Summary>{
    ensure!(!cancel.cancelled(),"cancelled");
    let part=super::storage::Part::create(target,journal,size).map_err(|e|anyhow::anyhow!("destination_unavailable: {e:#}"))?;
    receive_part(stream,part,id,size,cancel,tx).await
}
pub async fn receive_part<S:AsyncRead+Unpin>(stream:&mut S,mut part:super::storage::Part,id:&str,size:Option<u64>,cancel:&Cancellation,tx:&mpsc::Sender<WorkerEvent>)->Result<Summary>{
    let result=async {
        let mut buffer=[0u8;
        CHUNK];
        let mut total=0u64;
        let mut hasher=Sha256::new();
        let mut last=Instant::now();
        loop {
            let mut header=[0u8;
            4];
            read_exact(stream,&mut header,cancel).await?;
            let n=u32::from_be_bytes(header)as usize;
            if n==0{
                break;
            }
            ensure!(n<=CHUNK,"too_large: block length");
            let next=checked_total(total,n,size)?;
            read_exact(stream,&mut buffer[..n],cancel).await?;
            ensure!(!cancel.cancelled(),"cancelled");
            part.write(&buffer[..n])?;
            hasher.update(&buffer[..n]);
            total=next;
            progress(tx,id,total,false,&mut last);
        }
        let end=cancel.io(async{
            crate::protocol::read_limited(stream,MAX_JSON).await
        }).await?;
        let Message::FileEnd{
            id:end_id,
            bytes,
            sha256
        }
        =end else{
            anyhow::bail!("hash_mismatch: file_end required")
        };
        ensure!(end_id==id&&bytes==total&&size.is_none_or(|size|size==total),"size_mismatch");
        let actual=format!("{:x}",hasher.finalize());
        ensure!(actual==sha256,"hash_mismatch");
        progress(tx,id,total,true,&mut last);
        part.sync()?;
        ensure!(!cancel.cancelled(),"cancelled");
        cancel.commit(||{
            let saved=part.commit()?;
            Ok(Summary{
                bytes:total,sha256:actual,path:Some(saved)
            })
        })
    }.await;
    if result.is_err(){
        if let Err(cleanup)=part.cleanup(){
            return Err(anyhow::anyhow!("io_error: {cleanup:#}; transfer: {}",result.err().unwrap()));
        }
    }
    result
}
#[cfg(test)] mod stream_tests {
    use super::*;
    fn dir()->std::path::PathBuf {
        let d=std::path::PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target/test-state").join(format!("stream-{}",crate::auth::random_id(8)));
        std::fs::create_dir_all(&d).unwrap();
        d
    }
    fn end(bytes:&[u8],id:&str,digest:&str)->Vec<u8>{
        let mut data=(bytes.len() as u32).to_be_bytes().to_vec();
        if bytes.is_empty(){
            data.clear();
        } else{
            data.extend(bytes);
        }
        data.extend(0u32.to_be_bytes());
        let json=serde_json::to_vec(&Message::FileEnd{
            id:id.into(),bytes:bytes.len() as u64,sha256:digest.into()
        }).unwrap();
        data.extend((json.len() as u32).to_be_bytes());
        data.extend(json);
        data
    }
    #[tokio::test] async fn empty_unicode_and_hash_failure_preserve_existing_target(){
        let d=dir();
        let journal=d.join("journal");
        let id=crate::auth::random_id(16);
        let(tx,_)=mpsc::channel(32);
        for bytes in [b"".as_slice(),"合成😀".as_bytes()] {
            let hash=format!("{:x}",Sha256::digest(bytes));
            let data=end(bytes,&id,&hash);
            let result=receive(&mut &data[..],&d.join("中文😀.txt"),&journal,&id,Some(bytes.len() as u64),&Cancellation::new(),&tx).await.unwrap();
            assert_eq!(std::fs::read(result.path.unwrap()).unwrap(),bytes);
        }
        let original=d.join("keep.txt");
        std::fs::write(&original,b"keep").unwrap();
        let data=end(b"bad",&id,&"0".repeat(64));
        assert!(receive(&mut &data[..],&original,&journal,&id,Some(3),&Cancellation::new(),&tx).await.is_err());
        assert_eq!(std::fs::read(original).unwrap(),b"keep");
        assert_eq!(std::fs::read_dir(&journal).unwrap().count(),0);
        std::fs::remove_dir_all(d).unwrap();
    }
    #[tokio::test] async fn oversized_truncated_mismatched_and_cancelled_streams_leave_no_partial(){
        let d=dir();
        let journal=d.join("journal");
        let id=crate::auth::random_id(16);
        let(tx,_)=mpsc::channel(32);
        for data in [((CHUNK+1)as u32).to_be_bytes().to_vec(),vec![0,0,0,1],end(b"x",&id,&format!("{:x}",Sha256::digest(b"x")))] {
            assert!(receive(&mut &data[..],&d.join("target"),&journal,&id,Some(2),&Cancellation::new(),&tx).await.is_err());
            assert!(!d.join("target").exists());
            assert_eq!(std::fs::read_dir(&journal).unwrap().count(),0);
        }
        let cancel=Cancellation::new();
        cancel.cancel();
        assert!(receive(&mut &[][..],&d.join("target"),&journal,&id,None,&cancel,&tx).await.is_err());
        std::fs::remove_dir_all(d).unwrap();
    }
    #[tokio::test] async fn fragmented_backpressure_transfer_round_trip(){
        let d=dir();
        let source=d.join("source.bin");
        let data:Vec<u8>=(0..200_003).map(|n|(n%251)as u8).collect();
        std::fs::write(&source,&data).unwrap();
        let id=crate::auth::random_id(16);
        let(tx,_)=mpsc::channel(32);
        let(mut a,mut b)=tokio::io::duplex(17);
        let cancel=Cancellation::new();
        let send_cancel=cancel.clone();
        let send_tx=tx.clone();
        let send_id=id.clone();
        let selected=SourceStamp::observe(&source).unwrap();
        let producer=tokio::spawn(async move{
            send(&mut a,&source,&send_id,&selected,&send_cancel,&send_tx).await
        });
        let result=receive(&mut b,&d.join("saved.bin"),&d.join("journal"),&id,Some(data.len() as u64),&cancel,&tx).await.unwrap();
        let sent=producer.await.unwrap().unwrap();
        assert_eq!(result.sha256,sent.sha256);
        assert_eq!(std::fs::read(result.path.unwrap()).unwrap(),data);
        std::fs::remove_dir_all(d).unwrap();
    }
}

#[cfg(test)]
mod active_cancel_tests {
    use super::*;
    #[tokio::test]
    async fn cancellation_interrupts_stalled_data_read_and_cleans_owned_part() {
        let dir=std::path::PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target/test-state").join(format!("cancel-{}",crate::auth::random_id(8)));
        std::fs::create_dir_all(&dir).unwrap();let journal=dir.join("journal");
        let part=super::super::storage::Part::create(&dir.join("saved"),&journal,Some(3)).unwrap();let cancel=Cancellation::new();let other=cancel.clone();let(tx,_)=mpsc::channel(32);let(_sender,mut stream)=tokio::io::duplex(8);
        let task=tokio::spawn(async move{receive_part(&mut stream,part,&crate::auth::random_id(16),Some(3),&other,&tx).await});
        tokio::task::yield_now().await;assert!(cancel.cancel());
        let result=tokio::time::timeout(std::time::Duration::from_secs(1),task).await.unwrap().unwrap();assert!(result.is_err());assert!(!dir.join("saved").exists());assert_eq!(std::fs::read_dir(&journal).unwrap().count(),0);std::fs::remove_dir_all(dir).unwrap();
    }
}
#[cfg(all(test,windows))] mod source_sharing_tests {
    use super::*;
    #[tokio::test]
    async fn active_writable_source_handle_is_rejected_before_any_bytes_are_sent() {
        let dir=std::path::PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target/test-state").join(format!("source-{}",crate::auth::random_id(8)));
        std::fs::create_dir_all(&dir).unwrap();let path=dir.join("source.bin");std::fs::write(&path,b"abc").unwrap();
        let selected=SourceStamp::observe(&path).unwrap();
        let writer=std::fs::OpenOptions::new().write(true).open(&path).unwrap();let(tx,_)=mpsc::channel(32);let mut socket=tokio::io::sink();
        let result=send(&mut socket,&path,&crate::auth::random_id(16),&selected,&Cancellation::new(),&tx).await;
        drop(writer);std::fs::remove_dir_all(dir).unwrap();assert!(result.is_err(),"a mutable source cannot produce an immutable transfer snapshot");
    }
}
