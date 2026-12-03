use anyhow::{Result, ensure};
use base64::{Engine, engine::general_purpose::URL_SAFE_NO_PAD};
use rand::RngCore;
use rustls::{DigitallySignedStruct, DistinguishedName, SignatureScheme, client::danger::HandshakeSignatureValid, server::danger::{ClientCertVerified, ClientCertVerifier}, pki_types::{CertificateDer, UnixTime}};
use serde::{Deserialize, Serialize};
use std::{fs, path::PathBuf, sync::{Arc, Mutex}, time::{Duration, Instant}};
use crate::identity::{atomic_write, fingerprint};

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct Trusted { pub fingerprint: String, pub device_name: String }
#[derive(Debug)]
pub struct Pairing { pub token: String, pub expires: Instant }
#[derive(Debug)]
pub struct Auth { pub trusted: Option<Trusted>, pub pairing: Option<Pairing>, path: Option<PathBuf> }
pub type SharedAuth = Arc<Mutex<Auth>>;
impl Auth {
    pub fn load(dir: &std::path::Path) -> Result<Self> {
        let path = dir.join("trusted.json");
        let trusted = match fs::read(&path) {
            Ok(bytes) => Some(serde_json::from_slice(&bytes)?),
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => None,
            Err(error) => return Err(error.into()),
        };
        Ok(Self { trusted, pairing: None, path: Some(path) })
    }
    pub fn borrow_trust(dir: &std::path::Path) -> Result<Self> {
        let auth = Self::load(dir)?;
        ensure!(auth.trusted.as_ref().is_some_and(|peer|
            peer.fingerprint.len() == 64
                && peer.fingerprint.bytes().all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
                && !peer.device_name.trim().is_empty()), "没有可用于联调的有效 LumiLink 信任记录");
        Ok(Self { path: None, ..auth })
    }
    pub fn read_only(&self) -> bool { self.path.is_none() }
    fn writable_path(&self) -> Result<&std::path::Path> {
        self.path.as_deref().ok_or_else(|| anyhow::anyhow!("联调使用只读信任记录"))
    }
    pub fn open_pairing(&mut self) -> Result<String> {
        self.writable_path()?;
        ensure!(self.trusted.is_none(), "revoke existing device before pairing another");
        let token = random_id(32);
        self.pairing = Some(Pairing { token: token.clone(), expires: Instant::now() + Duration::from_secs(300) });
        Ok(token)
    }
    pub fn can_pair(&self) -> bool { self.pairing.as_ref().is_some_and(|p| Instant::now() < p.expires) }
    pub fn validate(&self, fp: &str, token: Option<&str>) -> bool {
        if self.trusted.as_ref().is_some_and(|t| t.fingerprint == fp) { return true; }
        self.trusted.is_none() && self.can_pair() && token.is_some_and(|t| self.pairing.as_ref().is_some_and(|p| constant_time_equal(t.as_bytes(), p.token.as_bytes())))
    }
    pub fn trust(&mut self, fp: &str, name: &str, token: Option<&str>) -> Result<()> {
        ensure!(self.trusted.is_none() && self.validate(fp, token), "pairing expired or already consumed");
        let trusted = Trusted { fingerprint: fp.into(), device_name: name.into() };
        atomic_write(self.writable_path()?, &serde_json::to_vec_pretty(&trusted)?)?;
        self.trusted = Some(trusted);
        self.pairing = None;
        Ok(())
    }
    pub fn revoke(&mut self) -> Result<()> {
        let path = self.writable_path()?;
        if path.exists() { fs::remove_file(path)?; }
        self.trusted = None;
        self.pairing = None;
        Ok(())
    }
}
fn constant_time_equal(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() { return false; }
    a.iter().zip(b).fold(0u8, |diff, (a, b)| diff | (a ^ b)) == 0
}
pub fn random_id(size: usize) -> String {
    let mut bytes = vec![0; size];
    rand::rng().fill_bytes(&mut bytes);
    URL_SAFE_NO_PAD.encode(bytes)
}

#[derive(Debug)]
pub struct PinnedClientVerifier { pub auth: SharedAuth, pub provider: Arc<rustls::crypto::CryptoProvider> }
impl ClientCertVerifier for PinnedClientVerifier {
    fn root_hint_subjects(&self) -> &[DistinguishedName] { &[] }
    fn verify_client_cert(&self, cert: &CertificateDer<'_>, intermediates: &[CertificateDer<'_>], _now: UnixTime) -> std::result::Result<ClientCertVerified, rustls::Error> {
        if cert.len() > 8192 || !intermediates.is_empty() || webpki::EndEntityCert::try_from(cert).is_err() {
            return Err(rustls::Error::InvalidCertificate(rustls::CertificateError::BadEncoding));
        }
        let auth = self.auth.lock().unwrap();
        let fp = fingerprint(cert);
        // During the explicit five-minute pairing window only, an unknown key may
        // prove possession in TLS. It receives no application data until its token
        // and the PC user's confirmation both succeed. Otherwise exact pins apply.
        if auth.trusted.as_ref().is_some_and(|t| t.fingerprint == fp) || (auth.trusted.is_none() && auth.can_pair()) {
            Ok(ClientCertVerified::assertion())
        } else { Err(rustls::Error::General("untrusted client identity".into())) }
    }
    fn verify_tls12_signature(&self, message: &[u8], cert: &CertificateDer<'_>, dss: &DigitallySignedStruct) -> std::result::Result<HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls12_signature(message, cert, dss, &self.provider.signature_verification_algorithms)
    }
    fn verify_tls13_signature(&self, message: &[u8], cert: &CertificateDer<'_>, dss: &DigitallySignedStruct) -> std::result::Result<HandshakeSignatureValid, rustls::Error> {
        rustls::crypto::verify_tls13_signature(message, cert, dss, &self.provider.signature_verification_algorithms)
    }
    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> { self.provider.signature_verification_algorithms.supported_schemes() }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn pairing_expiry_wrong_token_and_revocation() {
        let dir = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target/test-state").join(format!("lanclip-auth-{}", random_id(8)));
        fs::create_dir_all(&dir).unwrap();
        let mut auth = Auth::load(&dir).unwrap();
        assert!(!auth.validate("phone", None));
        let token = auth.open_pairing().unwrap();
        assert!(!auth.validate("phone", Some("wrong")));
        assert!(auth.validate("phone", Some(&token)));
        auth.pairing.as_mut().unwrap().expires = Instant::now() - Duration::from_secs(1);
        assert!(!auth.validate("phone", Some(&token)));
        let token = auth.open_pairing().unwrap();
        auth.trust("phone", "synthetic", Some(&token)).unwrap();
        assert!(auth.validate("phone", None));
        assert!(!auth.validate("other", Some(&token)));
        assert!(auth.open_pairing().is_err());
        assert!(Auth::load(&dir).unwrap().validate("phone", None));
        auth.revoke().unwrap();
        assert!(!auth.validate("phone", None));
        fs::remove_dir_all(dir).unwrap();
    }
    #[test]
    fn borrowed_pairing_cannot_be_replaced_or_revoked() {
        let dir = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("target/test-state").join(format!("lanclip-auth-{}", random_id(8)));
        fs::create_dir_all(&dir).unwrap();
        let pin = "a".repeat(64);
        let mut pairing = Auth::load(&dir).unwrap();
        let token = pairing.open_pairing().unwrap();
        pairing.trust(&pin, "synthetic phone", Some(&token)).unwrap();
        let before = fs::read(dir.join("trusted.json")).unwrap();
        let mut borrowed = Auth::borrow_trust(&dir).unwrap();
        assert!(borrowed.validate(&pin, None));
        assert!(borrowed.open_pairing().is_err());
        assert!(borrowed.revoke().is_err());
        assert_eq!(before, fs::read(dir.join("trusted.json")).unwrap());
        fs::remove_dir_all(dir).unwrap();
    }
}
