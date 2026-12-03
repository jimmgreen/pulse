use anyhow::{
    Result,
    ensure
};
use serde::{
    Deserialize,
    Serialize
};
use tokio::io::{
    AsyncRead,
    AsyncReadExt,
    AsyncWrite,
    AsyncWriteExt
};
pub const MAX_TEXT: usize = crate::clipboard::sync::MAX_SYNC_BYTES;
pub const MAX_FRAME: usize = 400 * 1024;
pub use crate::clipboard::sync::Origin;
#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(tag = "type", rename_all = "snake_case", deny_unknown_fields)]
pub enum Message {
    Hello {
        version: u32,
        device_name: String,
        pair_token: Option<String>
    },
    Welcome {
        version: u32,
        session: String,
        device_name: String
    },
    Text {
        session: String,
        seq: u64,
        text: String
    },
    Clipboard {
        session: String,
        seq: u64,
        revision: u64,
        origin: Origin,
        text: Option<String>
    },
    ClipboardRequest {
        session: String
    },
    Ack {
        session: String,
        seq: u64
    },
    Ping {
        session: String,
        id: u64
    },
    Pong {
        session: String,
        id: u64
    },
    Error {
        code: String
    },
    FileOffer {
        session: String,
        id: String,
        sender: Origin,
        name: String,
        #[serde(deserialize_with = "required_nullable")] size: Option<u64>
    },
    FileDecision {
        session: String,
        id: String,
        accept: bool
    },
    FileReady {
        session: String,
        id: String,
        ticket: String
    },
    FileCancel {
        session: String,
        id: String,
        reason: String
    },
    FileResult {
        session: String,
        id: String,
        ok: bool,
        bytes: u64,
        #[serde(deserialize_with = "required_nullable")] sha256: Option<String>,
        #[serde(deserialize_with = "required_nullable")] reason: Option<String>
    },
    FileOpen {
        version: u32,
        session: String,
        id: String,
        ticket: String
    },
    FileDataReady {
        id: String
    },
    FileEnd {
        id: String,
        bytes: u64,
        sha256: String
    },
    // Score mirror (protocol 4). PC offers; Android opens a ticketed data connection.
    ScoreOffer {
        session: String,
        id: String,
        ticket: String,
        width: u32,
        height: u32
    },
    ScoreStop {
        session: String,
        id: String,
        reason: String
    },
    ScoreOpen {
        version: u32,
        session: String,
        id: String,
        ticket: String
    },
    ScoreDataReady {
        id: String
    },
    ScoreFrame {
        seq: u64,
        width: u32,
        height: u32,
        bytes: u32
    },
}
fn required_nullable<'de,
D: serde::Deserializer<'de>,
T: Deserialize<'de>>(d: D) -> std::result::Result<Option<T>,
D::Error> {
    Option::<T>::deserialize(d)
}
pub async fn read<R: AsyncRead + Unpin>(reader: &mut R) -> Result<Message> {
    read_limited(reader, MAX_FRAME).await
}
pub async fn read_limited<R: AsyncRead + Unpin>(reader: &mut R, limit: usize) -> Result<Message> {
    let len = reader.read_u32().await? as usize;
    ensure!(len > 0 && len <= limit, "invalid frame length");
    // Control keeps its existing 400KiB envelope to preserve arbitrary legal
    // JSON order/whitespace. First-frame and independent data readers pass the
    // stricter 16KiB limit here, checked before allocating any body.
    let mut bytes = vec![0; len];
    reader.read_exact(&mut bytes).await?;
    let message: Message = serde_json::from_slice(&bytes)?;
    ensure!(!(message.is_file() || message.is_score()) || len <= crate::transfer::wire::MAX_JSON, "file frame too large");
    check_message(&message)?;
    Ok(message)
}
pub async fn write<W: AsyncWrite + Unpin>(writer: &mut W, msg: &Message) -> Result<()> {
    check_message(msg)?;
    let bytes = serde_json::to_vec(msg)?;
    ensure!(!bytes.is_empty() && bytes.len() <= if msg.is_file() || msg.is_score() {
        crate::transfer::wire::MAX_JSON
    } else {
        MAX_FRAME
    }, "frame too large");
    writer.write_u32(bytes.len() as u32).await?;
    writer.write_all(&bytes).await?;
    writer.flush().await?;
    Ok(())
}
fn check_message(message: &Message) -> Result<()> {
    if let Message::Clipboard {
        revision,
        origin,
        text,
        ..
    }
    = message {
        check_clipboard(*revision, *origin, text.as_deref())?;
    }
    crate::transfer::wire::check_message(message)?;
    crate::score::check_message(message)?;
    Ok(())
}
impl Message {
    pub fn is_score(&self) -> bool {
        matches!(self, Self::ScoreOffer { .. } | Self::ScoreStop { .. } | Self::ScoreOpen { .. } | Self::ScoreDataReady { .. } | Self::ScoreFrame { .. })
    }
    pub fn is_file(&self) -> bool {
        matches!(self, Self::FileOffer {
            ..
        }
        | Self::FileDecision {
            ..
        }
        | Self::FileReady {
            ..
        }
        | Self::FileCancel {
            ..
        }
        | Self::FileResult {
            ..
        }
        | Self::FileOpen {
            ..
        }
        | Self::FileDataReady {
            ..
        }
        | Self::FileEnd {
            ..
        })
    }
}
pub fn check_clipboard(revision: u64, origin: Origin, text: Option<&str>) -> Result<()> {
    match text {
        Some(text) => {
            ensure!(revision > 0 && revision <= i64::MAX as u64, "invalid clipboard revision");
            check_text(text)?;
            ensure!(!text.contains('\0'), "clipboard text contains NUL");
        }
        None => ensure!(revision == 0 && origin == Origin::Pc, "invalid clipboard bootstrap"),
    }
    Ok(())
}
pub fn check_text(text: &str) -> Result<()> {
    ensure!(!text.is_empty() && text.len() <= MAX_TEXT, "text must be 1..65536 UTF-8 bytes");
    Ok(())
}
#[derive(Default)]
pub struct Sequence {
    last: u64
}
impl Sequence {
    pub fn accept(&mut self, current: u64) -> Result<()> {
        ensure!(current > self.last && current <= i64::MAX as u64, "duplicate or invalid sequence");
        self.last = current;
        Ok(())
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn clipboard_v2_contract_and_strict_unknown_fields() {
        for value in [r#"{"type":"clipboard","session":"synthetic","seq":1,"revision":1,"origin":"pc","text":"中😀"}"#, r#"{"type":"clipboard","session":"synthetic","seq":2,"revision":0,"origin":"pc","text":null}"#, r#"{"type":"clipboard_request","session":"synthetic"}"#] {
            assert!(serde_json::from_str::<Message>(value).is_ok(), "valid v2 clipboard frame rejected");
        }
        assert!(serde_json::from_str::<Message>(r#"{"type":"clipboard_request","session":"synthetic","extra":1}"#).is_err());
    }
    #[test] fn clipboard_bounds_bootstrap_and_plain_text_compatibility() {
        assert!(check_clipboard(1, Origin::Android, Some(&"😀".repeat(16_384))).is_ok());
        for (revision, origin, text) in [(0, Origin::Pc, Some("x")), (i64::MAX as u64 + 1, Origin::Android, Some("x")), (1, Origin::Pc, None), (0, Origin::Android, None), (1, Origin::Pc, Some("")), (1, Origin::Pc, Some("a\0b"))] {
            assert!(check_clipboard(revision, origin, text).is_err());
        }
        assert!(check_clipboard(1, Origin::Pc, Some(&"😀".repeat(16_385))).is_err());
        assert!(check_clipboard(0, Origin::Pc, None).is_ok());
        assert!(check_text("normal chat\0is unchanged").is_ok());
        assert!(serde_json::from_str::<Message>(r#"{"type":"hello","version":1,"device_name":"legacy","pair_token":null}"#).is_ok());
        assert!(serde_json::from_str::<Message>(r#"{"type":"clipboard","session":"synthetic","seq":1,"revision":1,"origin":"other","text":"x"}"#).is_err());
    }
    #[tokio::test] async fn invalid_clipboard_frame_is_rejected_by_bounded_reader() {
        let body = br#"{"type":"clipboard","session":"synthetic","seq":1,"revision":0,"origin":"android","text":"x"}"#;
        let mut bytes = (body.len() as u32).to_be_bytes().to_vec();
        bytes.extend_from_slice(body);
        assert!(read(&mut &bytes[..]).await.is_err());
    }
    #[tokio::test]
    async fn fragmented_unicode_round_trip() {
        let (mut a, mut b) = tokio::io::duplex(7);
        let msg = Message::Text {
            session: "session".into(),
            seq: 1,
            text: "中文\n😀".into()
        };
        let expected = serde_json::to_value(&msg).unwrap();
        let producer = tokio::spawn(async move {
            write(&mut a, &msg).await.unwrap();
        });
        let received = read(&mut b).await.unwrap();
        assert_eq!(serde_json::to_value(received).unwrap(), expected);
        producer.await.unwrap();
    }
    #[tokio::test]
    async fn rejects_oversized_before_allocating_body() {
        let bytes = ((MAX_FRAME + 1) as u32).to_be_bytes();
        assert!(read(&mut &bytes[..]).await.is_err());
        assert!(read(&mut &0u32.to_be_bytes()[..]).await.is_err());
    }
    #[tokio::test]
    async fn rejects_truncated_and_invalid_json() {
        assert!(read(&mut &b"\0\0\0\x04{}"[..]).await.is_err());
        assert!(read(&mut &b"\0\0\0\x02[]"[..]).await.is_err());
    }
    #[test]
    fn bounded_utf8_and_replay() {
        assert!(check_text(&"中".repeat(21_845)).is_ok());
        assert!(check_text(&"中".repeat(21_846)).is_err());
        assert!(check_text("").is_err());
        let mut sequence = Sequence::default();
        sequence.accept(1).unwrap();
        assert!(sequence.accept(1).is_err());
        assert!(sequence.accept(0).is_err());
        sequence.accept(3).unwrap();
        assert!(sequence.accept(2).is_err());
    }
}
#[cfg(test)]
mod file_contract_tests {
    use super::*;
    #[test]
    fn file_v3_offer_accepts_large_integer_and_explicit_unknown_size() {
        for size in ["4294967297", "null", "0"] {
            let json = format!(r#"{{"type":"file_offer","session":"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA","id":"AAAAAAAAAAAAAAAAAAAAAA","sender":"android","name":"中文😀.txt","size":{size}}}"#);
            assert!(serde_json::from_str::<Message>(&json).is_ok(), "wire3 file offer must parse: {size}");
        }
    }
}
#[cfg(test)] mod legacy_order_test {
    use super::*;
    #[tokio::test]
    async fn large_legacy_text_keeps_json_field_order_compatibility() {
        let body=format!(r#"{{"text":"{}","session":"s","seq":1,"type":"text"}}"#,"x".repeat(20_000));
        let mut bytes=(body.len() as u32).to_be_bytes().to_vec();bytes.extend(body.as_bytes());
        assert!(matches!(read(&mut &bytes[..]).await.unwrap(),Message::Text{..}));
    }
}

#[cfg(test)]
mod review_round1_tests {
    use super::*;
    fn frame(body:&str)->Vec<u8> {
        let mut bytes=(body.len()as u32).to_be_bytes().to_vec();bytes.extend(body.as_bytes());bytes
    }
    #[tokio::test]
    async fn review_round1_r3_general_reader_accepts_legacy_whitespace_and_rejects_oversized_file() {
        let body=format!("{}{}", " ".repeat(20_000),r#"{"text":"synthetic","session":"s","seq":1,"type":"text"}"#);
        assert!(matches!(read(&mut &frame(&body)[..]).await.unwrap(),Message::Text{..}));
        let valid_file=r#"{"type":"file_offer","session":"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA","id":"AAAAAAAAAAAAAAAAAAAAAA","sender":"android","name":"synthetic.txt","size":1}"#;
        let body=format!("{}{}", " ".repeat(20_000),valid_file);let bytes=frame(&body);let mut reader=&bytes[..];
        let error=read(&mut reader).await.unwrap_err();
        assert!(reader.is_empty(),"general reader must consume the bounded control body before strict file-size validation");
        assert!(error.to_string().contains("file frame too large"),"{error:#}");
        let masquerade=format!(r#"{{"text":"{}","type":"file_offer","session":"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA","id":"AAAAAAAAAAAAAAAAAAAAAA","sender":"android","name":"synthetic.txt","size":1}}"#,"x".repeat(20_000));
        assert!(read(&mut &frame(&masquerade)[..]).await.is_err(),"unknown text field cannot disguise a valid file control");
    }
    #[tokio::test]
    async fn review_round1_r3_data_and_first_frame_keep_small_preallocation_cap() {
        let bytes=frame(&" ".repeat(crate::transfer::wire::MAX_JSON+1));let mut reader=&bytes[..];
        assert!(read_limited(&mut reader,crate::transfer::wire::MAX_JSON).await.is_err());
        assert_eq!(reader.len(),bytes.len()-4,"oversized independent data JSON must not be consumed");
        let bytes=frame(&" ".repeat(MAX_FRAME+1));let mut reader=&bytes[..];assert!(read(&mut reader).await.is_err());
        assert_eq!(reader.len(),bytes.len()-4,"general frame cap must reject before body allocation/read");
    }
}
