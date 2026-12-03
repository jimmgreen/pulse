use anyhow::{Context, Result, ensure};
use base64::{Engine, engine::general_purpose::STANDARD};
use rustls::pki_types::{CertificateDer, PrivateKeyDer, PrivatePkcs8KeyDer};
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use std::{fs, path::{Path, PathBuf}, ptr};
use windows_sys::Win32::{Foundation::LocalFree, Security::Cryptography::{CRYPT_INTEGER_BLOB, CRYPTPROTECT_UI_FORBIDDEN, CryptProtectData, CryptUnprotectData}};

pub fn fingerprint(bytes: &[u8]) -> String {
    Sha256::digest(bytes).iter().map(|b| format!("{b:02x}")).collect()
}

#[derive(Serialize, Deserialize)]
struct StoredIdentity { cert: String, key: String }
pub struct Identity { pub cert: CertificateDer<'static>, pub key: PrivateKeyDer<'static>, pub fingerprint: String }

fn protect(input: &[u8], encrypt: bool) -> Result<Vec<u8>> {
    let source = CRYPT_INTEGER_BLOB { cbData: input.len().try_into()?, pbData: input.as_ptr() as *mut u8 };
    let mut output = CRYPT_INTEGER_BLOB { cbData: 0, pbData: ptr::null_mut() };
    // Windows DPAPI binds the persisted private key to the current Windows user.
    let success = unsafe {
        if encrypt { CryptProtectData(&source, ptr::null(), ptr::null(), ptr::null(), ptr::null(), CRYPTPROTECT_UI_FORBIDDEN, &mut output) }
        else { CryptUnprotectData(&source, ptr::null_mut(), ptr::null(), ptr::null(), ptr::null(), CRYPTPROTECT_UI_FORBIDDEN, &mut output) }
    };
    ensure!(success != 0, "DPAPI operation failed: {}", std::io::Error::last_os_error());
    let bytes = unsafe { std::slice::from_raw_parts(output.pbData, output.cbData as usize).to_vec() };
    unsafe { LocalFree(output.pbData as *mut _); }
    Ok(bytes)
}

pub fn load_or_create(dir: &Path) -> Result<Identity> {
    fs::create_dir_all(dir)?;
    let path = dir.join("identity.dpapi");
    match path.try_exists()? {
        true => load(dir),
        false => {
            let key = rcgen::KeyPair::generate()?;
            let cert = rcgen::CertificateParams::new(vec!["lanclip.local".into()])?.self_signed(&key)?;
            let stored = StoredIdentity { cert: STANDARD.encode(cert.der()), key: STANDARD.encode(key.serialize_der()) };
            atomic_write(&path, &protect(&serde_json::to_vec(&stored)?, true)?)?;
            decode(stored)
        }
    }
}

pub fn load(dir: &Path) -> Result<Identity> {
    let bytes = fs::read(dir.join("identity.dpapi")).context("Cannot read the saved LumiLink identity")?;
    let stored = serde_json::from_slice(&protect(&bytes, false)?).context("Cannot open this Windows user's identity")?;
    decode(stored)
}

fn decode(stored: StoredIdentity) -> Result<Identity> {
    let cert = STANDARD.decode(stored.cert)?;
    Ok(Identity { fingerprint: fingerprint(&cert), cert: CertificateDer::from(cert), key: PrivatePkcs8KeyDer::from(STANDARD.decode(stored.key)?).into() })
}

pub fn atomic_write(path: &Path, bytes: &[u8]) -> Result<()> {
    let tmp: PathBuf = path.with_extension("tmp");
    fs::write(&tmp, bytes)?;
    // Windows rename cannot replace an existing file; trust is removed before re-pairing.
    ensure!(!path.exists(), "refusing to overwrite persisted identity/trust");
    fs::rename(tmp, path)?;
    Ok(())
}
