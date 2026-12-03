//! Score mirror (protocol 4): a user-selected screen region is sent to the phone as JPEG frames.
//! Only the selected region leaves the PC. Nothing is written to disk and no frame history is kept.
pub mod capture;
pub mod jpeg;
pub mod select;

use anyhow::{Context, Result, ensure};
use std::{sync::Arc, time::{Duration, Instant}};
use tokio::{io::{AsyncWrite, AsyncWriteExt}, sync::watch, time::timeout};
use crate::{protocol::{self, Message}, transfer::wire::token};

pub const VERSION: u32 = 4;
pub const MAX_JPEG: u32 = 4 * 1024 * 1024;
pub const MAX_SIDE: u32 = 8192;
pub const TICKET_TIMEOUT: Duration = Duration::from_secs(30);
const WRITE_TIMEOUT: Duration = Duration::from_secs(10);

pub fn reason(value: &str) -> bool {
    matches!(value, "stopped" | "disconnected" | "capture_lost" | "unsupported" | "busy" | "timeout")
}
fn side(value: u32) -> bool { (1..=MAX_SIDE).contains(&value) }

pub fn check_message(message: &Message) -> Result<()> {
    match message {
        Message::ScoreOffer { session, id, ticket, width, height } => ensure!(token(session, 24) && token(id, 16) && token(ticket, 32) && side(*width) && side(*height), "invalid score offer"),
        Message::ScoreStop { session, id, reason: code } => ensure!(token(session, 24) && token(id, 16) && reason(code), "invalid score stop"),
        Message::ScoreOpen { version, session, id, ticket } => ensure!(*version == 1 && token(session, 24) && token(id, 16) && token(ticket, 32), "invalid score open"),
        Message::ScoreDataReady { id } => ensure!(token(id, 16), "invalid score ready"),
        Message::ScoreFrame { seq, width, height, bytes } => ensure!(*seq > 0 && side(*width) && side(*height) && (1..=MAX_JPEG).contains(bytes), "invalid score frame"),
        _ => (),
    }
    Ok(())
}

/// One encoded frame. Producers replace the watched value, so only the newest frame is ever sent.
pub struct Frame { pub width: u32, pub height: u32, pub jpeg: Vec<u8> }
pub type FrameTx = watch::Sender<Option<Arc<Frame>>>;
pub type FrameRx = watch::Receiver<Option<Arc<Frame>>>;
pub fn channel() -> (FrameTx, FrameRx) { watch::channel(None) }

/// Session-side offer: a one-time ticket that a trusted phone redeems on a data connection.
pub struct Offer { pub id: String, ticket: String, issued: Instant, claimed: bool, pub frames: FrameRx }
impl Offer {
    pub fn new(frames: FrameRx) -> Self {
        Self { id: crate::auth::random_id(16), ticket: crate::auth::random_id(32), issued: Instant::now(), claimed: false, frames }
    }
    pub fn message(&self, session: &str, width: u32, height: u32) -> Message {
        Message::ScoreOffer { session: session.into(), id: self.id.clone(), ticket: self.ticket.clone(), width: width.clamp(1, MAX_SIDE), height: height.clamp(1, MAX_SIDE) }
    }
    /// Consumes the ticket once. The caller has already checked the TLS pin and the session.
    pub fn claim(&mut self, id: &str, ticket: &str) -> bool {
        let valid = !self.claimed && id == self.id && self.issued.elapsed() < TICKET_TIMEOUT
            && ticket.len() == self.ticket.len() && ticket.bytes().zip(self.ticket.bytes()).fold(0u8, |d, (a, b)| d | (a ^ b)) == 0;
        if valid { self.claimed = true; }
        valid
    }
    pub fn expired(&self) -> bool { !self.claimed && self.issued.elapsed() >= TICKET_TIMEOUT }
}

/// Streams frames until the producer stops or the phone goes away. The current frame (if any)
/// is sent first so a phone that joins late sees the score immediately.
pub async fn stream<S: AsyncWrite + Unpin>(stream: &mut S, id: String, mut frames: FrameRx) -> Result<()> {
    timeout(WRITE_TIMEOUT, protocol::write(stream, &Message::ScoreDataReady { id })).await??;
    let mut seq = 0u64;
    loop {
        let frame = frames.borrow_and_update().clone();
        if let Some(frame) = frame {
            let bytes = u32::try_from(frame.jpeg.len()).ok().filter(|n| (1..=MAX_JPEG).contains(n)).context("frame too large")?;
            seq += 1;
            let header = Message::ScoreFrame { seq, width: frame.width, height: frame.height, bytes };
            timeout(WRITE_TIMEOUT, async {
                protocol::write(stream, &header).await?;
                stream.write_all(&frame.jpeg).await?;
                stream.flush().await?;
                anyhow::Ok(())
            }).await??;
        }
        frames.changed().await.context("capture stopped")?;
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use tokio::io::AsyncReadExt;
    fn offer() -> Offer { Offer::new(channel().1) }
    #[test] fn ticket_is_single_use_bound_to_id_and_expires() {
        let mut o = offer(); let (id, ticket) = (o.id.clone(), o.ticket.clone());
        assert!(!o.claim(&id, &crate::auth::random_id(32)));
        assert!(!o.claim(&crate::auth::random_id(16), &ticket));
        assert!(o.claim(&id, &ticket)); assert!(!o.claim(&id, &ticket));
        let mut late = offer(); late.issued = Instant::now() - TICKET_TIMEOUT;
        let (id, ticket) = (late.id.clone(), late.ticket.clone());
        assert!(late.expired() && !late.claim(&id, &ticket));
    }
    #[test] fn messages_are_strictly_validated() {
        let o = offer(); let session = crate::auth::random_id(24);
        assert!(check_message(&o.message(&session, 1600, 300)).is_ok());
        assert!(check_message(&Message::ScoreFrame { seq: 1, width: 10, height: 10, bytes: MAX_JPEG + 1 }).is_err());
        assert!(check_message(&Message::ScoreFrame { seq: 0, width: 10, height: 10, bytes: 1 }).is_err());
        assert!(check_message(&Message::ScoreStop { session: session.clone(), id: o.id.clone(), reason: "other".into() }).is_err());
        assert!(check_message(&Message::ScoreOpen { version: 2, session, id: o.id.clone(), ticket: crate::auth::random_id(32) }).is_err());
        assert!(serde_json::from_str::<Message>(r#"{"type":"score_data_ready","id":"AAAAAAAAAAAAAAAAAAAAAA","extra":1}"#).is_err());
    }
    #[tokio::test] async fn stream_sends_ready_then_only_the_latest_frame() {
        let (tx, rx) = channel(); let id = crate::auth::random_id(16);
        tx.send_replace(Some(Arc::new(Frame { width: 2, height: 1, jpeg: vec![1] })));
        tx.send_replace(Some(Arc::new(Frame { width: 4, height: 3, jpeg: vec![7, 8, 9] })));
        let (mut a, mut b) = tokio::io::duplex(1 << 16);
        let task = tokio::spawn(async move { stream(&mut a, id, rx).await });
        assert!(matches!(protocol::read(&mut b).await.unwrap(), Message::ScoreDataReady { .. }));
        assert!(matches!(protocol::read(&mut b).await.unwrap(), Message::ScoreFrame { seq: 1, width: 4, height: 3, bytes: 3 }));
        let mut body = [0u8; 3]; b.read_exact(&mut body).await.unwrap(); assert_eq!(body, [7, 8, 9]);
        drop(tx); assert!(task.await.unwrap().is_err(), "stream ends when capture stops");
    }
}
