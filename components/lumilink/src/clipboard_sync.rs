//! Session-local, OS-independent clipboard convergence and latest-only scheduling.
use std::sync::Arc;
use serde::{Deserialize, Serialize};
pub const MAX_SYNC_BYTES: usize = 65_536;
#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum Origin { Android, Pc }
pub fn valid_text(text: &str) -> bool { !text.is_empty() && text.len() <= MAX_SYNC_BYTES && !text.contains('\0') }

#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub struct Version { pub revision: u64, pub origin: Origin }
#[derive(Clone, PartialEq, Eq)]
pub struct Value { pub version: Version, pub text: Arc<str> }
pub struct Policy {
    pub session: String, pub enabled: bool, pub armed: bool,
    clock: u64, winner: Option<Version>, value: Option<Value>, pending: Option<Value>, baseline: Option<Arc<str>>,
    inflight: Option<Option<Version>>, bootstrap: bool, initialized: bool,
}
impl Policy {
    pub fn new(session: String, enabled: bool) -> Self { Self { session, enabled, armed: false, clock: 0, winner: None, value: None, pending: None, baseline: None, inflight: None, bootstrap: false, initialized: false } }
    pub fn seed(&mut self, text: Option<&str>) {
        if self.enabled && !self.armed && self.winner.is_none() { self.baseline = text.filter(|text| valid_text(text)).map(Arc::from); }
    }
    pub fn local(&mut self, text: Option<&str>) {
        if !self.enabled { return; }
        self.baseline = None;
        let Some(text) = text.filter(|text| valid_text(text)) else {
            self.value = None; self.pending = None;
            // A request received while disabled still needs an initial reply when
            // re-enabled. Null carries no clock, so do not keep an unpublished winner.
            self.bootstrap = self.armed && !self.initialized;
            if self.bootstrap && self.inflight.is_none() { self.winner = None; }
            return;
        };
        if self.value.as_ref().is_some_and(|value| &*value.text == text) { return; }
        let Some(revision) = self.clock.checked_add(1).filter(|n| *n <= i64::MAX as u64) else {
            self.value = None; self.pending = None; return;
        };
        self.clock = revision;
        let value = Value { version: Version { revision, origin: Origin::Pc }, text: text.into() };
        self.winner = Some(value.version); self.value = Some(value.clone()); self.bootstrap = false;
        self.pending = self.armed.then_some(value);
    }
    pub fn arm(&mut self) {
        let first = !self.initialized && self.inflight.is_none();
        self.armed = true;
        if !self.enabled { return; }
        if first {
            if let Some(text) = self.baseline.take() { self.local(Some(&text)); }
            else if self.value.is_none() { self.winner = None; }
        }
        self.pending = self.value.clone(); self.bootstrap = self.pending.is_none();
    }
    pub fn receive(&mut self, value: Value) -> Option<Value> {
        if value.version.revision == 0 || value.version.revision > i64::MAX as u64 || !valid_text(&value.text) { return None; }
        self.clock = self.clock.max(value.version.revision);
        if !self.enabled { return None; }
        self.armed = true; self.initialized = true; self.baseline = None; self.bootstrap = false;
        match self.winner.map(|winner| value.version.cmp(&winner)) {
            Some(std::cmp::Ordering::Equal) => None,
            Some(std::cmp::Ordering::Less) => {
                self.pending = self.value.clone().filter(|winner| self.inflight != Some(Some(winner.version)));
                None
            }
            _ => {
                self.winner = Some(value.version); self.value = Some(value.clone()); self.pending = None;
                Some(value)
            }
        }
    }
    pub fn take(&mut self) -> Option<Option<Value>> {
        if !self.enabled || !self.armed || self.inflight.is_some() { return None; }
        if let Some(value) = self.pending.take() {
            if self.winner == Some(value.version) { self.inflight = Some(Some(value.version)); return Some(Some(value)); }
        }
        if self.bootstrap { self.bootstrap = false; self.inflight = Some(None); return Some(None); }
        None
    }
    pub fn ack(&mut self, version: Option<Version>) { if self.inflight == Some(version) { self.initialized = true; self.inflight = None; } }
    pub fn current(&self, version: Version) -> bool { self.enabled && self.winner == Some(version) }
    pub fn has_pending(&self) -> bool { self.enabled && self.armed && self.inflight.is_none() && (self.pending.is_some() || self.bootstrap) }
    pub fn failed_send(&mut self, version: Option<Version>) {
        if self.inflight != Some(version) { return; }
        self.inflight = None;
        if self.enabled {
            if !self.initialized && self.value.is_none() {
                self.winner = None; self.bootstrap = self.armed; return;
            }
            if self.pending.is_none() && version == self.winner { self.pending = self.value.clone(); }
            self.bootstrap = self.value.is_none() && self.winner.is_none() && version.is_none();
        }
    }
    pub fn pause(&mut self) { self.enabled = false; self.baseline = None; self.value = None; self.pending = None; self.bootstrap = false; }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn v(revision: u64, origin: Origin, text: &str) -> Value { Value { version: Version { revision, origin }, text: text.into() } }
    fn p() -> Policy { Policy::new("synthetic-session".into(), true) }
    #[test] fn observed_local_version_is_not_restamped_when_delayed() {
        let mut pc = p(); pc.local(Some("pc")); assert!(pc.take().is_none());
        assert!(pc.receive(v(1, Origin::Android, "phone")).is_none());
        let sent = pc.take().unwrap().unwrap(); assert_eq!(sent.version, Version { revision: 1, origin: Origin::Pc });
        assert_eq!(&*sent.text, "pc");
    }
    #[test] fn concurrent_copy_converges_without_echo_and_old_winner_corrects_once() {
        let mut pc = p(); pc.local(Some("pc")); pc.arm();
        let winner = pc.take().unwrap().unwrap();
        assert!(pc.receive(v(1, Origin::Android, "phone")).is_none());
        assert!(pc.take().is_none()); pc.ack(Some(winner.version));
        assert!(pc.receive(winner.clone()).is_none()); assert!(pc.take().is_none());
        let newer = v(2, Origin::Android, "new phone"); assert!(pc.receive(newer.clone()).is_some());
        assert!(pc.take().is_none()); assert!(pc.receive(newer).is_none());
    }
    #[test] fn burst_retains_latest_and_ack_does_not_resurrect_old_content() {
        let mut pc = p(); pc.local(Some("a")); pc.arm(); let first = pc.take().unwrap().unwrap();
        for _ in 0..100 { pc.local(Some("b")); }
        pc.local(Some("last")); assert!(pc.take().is_none()); pc.ack(Some(first.version));
        let last = pc.take().unwrap().unwrap(); assert_eq!(&*last.text, "last"); assert_eq!(last.version.revision, 3);
        assert!(pc.receive(v(200, Origin::Android, "remote")).is_some()); pc.ack(Some(last.version)); assert!(pc.take().is_none());
    }
    #[test] fn invalid_observation_drops_pending_without_clearing_remote() {
        let mut pc = p(); pc.seed(Some("already synchronized")); pc.arm();
        let initial=pc.take().unwrap().unwrap(); pc.ack(Some(initial.version));
        pc.local(Some("queued")); pc.local(None); assert!(pc.take().is_none());
        pc.local(Some(&"😀".repeat(16_385))); assert!(pc.take().is_none());
        let mut empty = p(); empty.arm(); assert!(empty.take().unwrap().is_none());
    }
    #[test] fn session_replacement_pause_and_stale_apply_are_inert() {
        let mut old = p(); old.local(Some("old")); old.arm(); let before = old.take().unwrap().unwrap();
        old.pause(); old.local(Some("paused")); assert!(old.take().is_none());
        assert!(old.receive(v(10, Origin::Android, "ignored")).is_none());
        let fresh = Policy::new("new-session".into(), true); assert!(!fresh.current(before.version)); assert!(!old.current(before.version));
    }
    #[test] fn utf8_limit_and_lamport_clock_follow_seen_remote() {
        let mut pc = p(); pc.local(Some(&"😀".repeat(16_384))); pc.arm(); assert_eq!(pc.take().unwrap().unwrap().text.len(), 65_536);
        assert!(pc.receive(v(100, Origin::Android, "remote")).is_some()); pc.ack(Some(Version { revision: 1, origin: Origin::Pc }));
        pc.local(Some("local after remote")); assert_eq!(pc.take().unwrap().unwrap().version.revision, 101);
    }
    #[test] fn null_bootstrap_is_inflight_and_stale_ack_cannot_unblock_new_work() {
        let mut pc = p(); pc.arm(); assert!(pc.take().unwrap().is_none()); pc.local(Some("local"));
        assert!(pc.take().is_none()); pc.ack(Some(Version { revision: 1, origin: Origin::Pc })); assert!(pc.take().is_none());
        pc.ack(None); let local = pc.take().unwrap().unwrap(); assert_eq!(&*local.text, "local");
    }
    #[test] fn busy_transport_retry_never_reintroduces_superseded_local_text() {
        let mut pc = p(); pc.local(Some("old")); pc.arm(); let old = pc.take().unwrap().unwrap();
        pc.receive(v(7, Origin::Android, "remote")); pc.failed_send(Some(old.version));
        assert!(pc.take().is_none(), "a superseded failed send must not echo the newer remote winner");
    }
    #[test] fn paused_remote_does_not_write_and_lamport_exhaustion_cannot_wrap() {
        let mut pc = p(); pc.pause(); assert!(pc.receive(v(9, Origin::Android, "remote")).is_none());
        pc.enabled = true; let last = v(i64::MAX as u64, Origin::Android, "last"); pc.receive(last); pc.local(Some("overflow")); assert!(pc.take().is_none());
    }
    #[test] fn paused_receives_advance_order_without_writing_or_retaining_the_remote_body() {
        let mut pc=p(); pc.local(Some("baseline")); pc.arm();
        let initial=pc.take().unwrap().unwrap(); pc.ack(Some(initial.version)); pc.pause();
        assert!(pc.receive(v(50,Origin::Android,"while paused")).is_none());
        assert!(pc.take().is_none());
        pc.enabled=true; pc.local(Some("genuine local copy after resume"));
        let next=pc.take().unwrap().unwrap();
        assert_eq!(next.version.revision,51);
        assert_eq!(&*next.text,"genuine local copy after resume");
    }
    #[test] fn changed_away_mobile_overrides_unversioned_pc_baseline() {
        let mut pc = p(); pc.seed(Some("PC baseline")); assert!(pc.take().is_none());
        assert!(pc.receive(v(1, Origin::Android, "copied while away")).is_some()); assert!(pc.take().is_none());
    }
    #[test] fn focus_return_request_reoffers_the_current_winner_without_restamping() {
        let mut pc=p(); pc.seed(Some("initial")); pc.arm();
        let first=pc.take().unwrap().unwrap(); pc.ack(Some(first.version));
        pc.local(Some("changed while phone had no focus"));
        let newer=pc.take().unwrap().unwrap(); pc.ack(Some(newer.version));
        pc.arm(); let replay=pc.take().unwrap().unwrap();
        assert_eq!(replay.version,newer.version); assert_eq!(replay.text,newer.text);
        pc.ack(Some(replay.version)); pc.local(None); pc.arm();
        assert!(pc.take().unwrap().is_none());
    }
    #[test] fn mobile_request_initializes_from_pc_baseline_without_proactive_push() {
        let mut pc = p(); pc.seed(Some("PC baseline")); assert!(pc.take().is_none()); pc.arm();
        let first = pc.take().unwrap().unwrap(); assert_eq!(&*first.text, "PC baseline"); assert_eq!(first.version, Version { revision: 1, origin: Origin::Pc });
    }
    #[test] fn genuine_local_copy_before_mobile_update_keeps_pc_tie_break() {
        let mut pc = p(); pc.seed(Some("PC baseline")); pc.local(Some("actual PC copy"));
        assert!(pc.receive(v(1, Origin::Android, "concurrent copy")).is_none());
        assert_eq!(&*pc.take().unwrap().unwrap().text, "actual PC copy");
    }
    #[test] fn initial_null_snapshot_accepts_phone_text_without_resetting_the_pc_clock() {
        let mut pc=p(); pc.local(Some("earlier PC one")); pc.local(Some("earlier PC two")); pc.local(None);
        pc.arm(); assert!(pc.take().expect("initial snapshot").is_none()); pc.ack(None);
        assert!(pc.receive(v(1,Origin::Android,"phone copied before startup")).is_some());
        pc.local(Some("later PC copy"));
        assert_eq!(pc.take().unwrap().unwrap().version,Version { revision:3,origin:Origin::Pc });
    }
    #[test] fn null_after_initialization_does_not_reaccept_old_phone_text() {
        for ack_first in [true,false] {
            let mut pc=p(); pc.local(Some("already synchronized PC")); pc.arm();
            let first=pc.take().unwrap().unwrap();
            if ack_first { pc.ack(Some(first.version)); }
            pc.local(None);
            if !ack_first { pc.ack(Some(first.version)); }
            pc.arm(); assert!(pc.take().unwrap().is_none()); pc.ack(None);
            assert!(pc.receive(v(1,Origin::Android,"stale phone text")).is_none());
        }
    }
    #[test] fn enabling_after_a_paused_initial_request_replies_even_when_pc_has_no_text() {
        let mut pc=p(); pc.local(Some("earlier PC one")); pc.local(Some("earlier PC two")); pc.pause();
        pc.arm(); assert!(pc.take().is_none(),"disabled clipboard must not produce a snapshot");
        pc.enabled=true; pc.local(None);
        assert!(pc.take().expect("reply to pending initial request").is_none()); pc.ack(None);
        assert!(pc.receive(v(1,Origin::Android,"phone before startup")).is_some());
        pc.local(Some("new PC copy")); assert_eq!(pc.take().unwrap().unwrap().version.revision,3);
    }
    #[test] fn clipboard_becoming_invalid_before_initial_send_still_replies_with_null() {
        let mut pc=p(); pc.seed(Some("PC pending snapshot")); pc.arm(); pc.local(None);
        assert!(pc.take().expect("initial request must still receive a reply").is_none()); pc.ack(None);
        assert!(pc.receive(v(1,Origin::Android,"phone before startup")).is_some());
    }
    #[test] fn failed_initial_transport_submission_does_not_freeze_an_unpublished_winner() {
        for invalidate_first in [true,false] {
            let mut pc=p(); pc.seed(Some("never delivered PC snapshot")); pc.arm();
            let initial=pc.take().unwrap().unwrap();
            if invalidate_first { pc.local(None); }
            pc.failed_send(Some(initial.version));
            if !invalidate_first { pc.local(None); }
            assert!(pc.take().expect("null reply after failed initial send").is_none()); pc.ack(None);
            assert!(pc.receive(v(1,Origin::Android,"phone before startup")).is_some());
        }
    }
}
