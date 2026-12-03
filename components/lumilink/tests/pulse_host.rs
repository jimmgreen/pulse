use serde_json::{Value, json};
use std::{
    io,
    net::{TcpListener, TcpStream},
    path::{Path, PathBuf},
    process::{Child, Command, Stdio},
    time::Duration,
};
use tokio::{
    io::{AsyncReadExt, AsyncWriteExt},
    net::windows::named_pipe::ClientOptions,
    time::{sleep, timeout},
};

struct TestHost {
    child: Child,
    state: PathBuf,
    pipe: String,
    port: u16,
}

impl TestHost {
    fn launch() -> Self {
        Self::launch_for(&std::env::current_exe().unwrap())
    }

    fn launch_for(controller: &Path) -> Self {
        let unique = format!("rust-test.{}.{}", std::process::id(), rand::random::<u64>());
        let pipe = format!(r"\\.\pipe\Pulse.LumiLink.{unique}");
        let state = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
            .join("target/test-state")
            .join(unique);
        let (mut command, port) = start_at(&pipe, &state, controller);
        let child = command.spawn().unwrap();
        Self {
            child,
            state,
            pipe,
            port,
        }
    }

    async fn exchange(&mut self, length: u32, request: &[u8]) -> io::Result<Value> {
        let mut pipe = timeout(Duration::from_secs(8), async {
            loop {
                match ClientOptions::new().open(&self.pipe) {
                    Ok(pipe) => break pipe,
                    Err(error) if matches!(error.raw_os_error(), Some(2 | 231)) => {
                        assert!(
                            self.child.try_wait().unwrap().is_none(),
                            "managed backend exited before pipe creation"
                        );
                        sleep(Duration::from_millis(30)).await;
                    }
                    Err(error) => panic!("{error}"),
                }
            }
        })
        .await
        .unwrap();
        timeout(Duration::from_secs(5), async {
            pipe.write_u32_le(length).await?;
            pipe.write_all(request).await?;
            let size = pipe.read_u32_le().await?;
            assert!((1..=512 * 1024).contains(&size));
            let mut bytes = vec![0; size as usize];
            pipe.read_exact(&mut bytes).await?;
            Ok::<_, io::Error>(serde_json::from_slice(&bytes).unwrap())
        })
        .await
        .unwrap()
    }

    async fn send(&mut self, id: u32, command: Value) -> Value {
        let request = serde_json::to_vec(&json!({"version":1,"id":id,"command":command})).unwrap();
        self.exchange(request.len() as u32, &request).await.unwrap()
    }
}

fn start(pipe: &str, state: &Path, controller: &Path) -> Command {
    start_at(pipe, state, controller).0
}

fn start_at(pipe: &str, state: &Path, controller: &Path) -> (Command, u16) {
    let reserved = TcpListener::bind(("127.0.0.1", 0)).unwrap();
    let port = reserved.local_addr().unwrap().port();
    let mut command = Command::new(env!("CARGO_BIN_EXE_lanclip-pc"));
    command
        .args([
            "--pulse-host",
            "--pulse-test",
            "--bind",
            "127.0.0.1",
            "--port",
            &port.to_string(),
            "--pulse-pipe",
            pipe,
            "--state",
        ])
        .arg(state)
        .arg("--pulse-client")
        .arg(controller);
    (command, port)
}

impl Drop for TestHost {
    fn drop(&mut self) {
        let _ = self.child.kill();
        let _ = self.child.wait();
        let _ = std::fs::remove_dir_all(&self.state);
    }
}

#[tokio::test]
async fn hidden_host_supports_explicit_local_operations() {
    let mut host = TestHost::launch();
    let snapshot = timeout(Duration::from_secs(10), async {
        let mut id = 1;
        loop {
            let response = host.send(id, json!({"action":"snapshot"})).await;
            assert_eq!(response["ok"], true, "{response}");
            assert_eq!(response["id"], id);
            if response["data"]["serverReady"] == true {
                break response;
            }
            id += 1;
            sleep(Duration::from_millis(20)).await;
        }
    })
    .await
    .unwrap();
    assert_eq!(snapshot["data"]["clipboard"]["on"], false);
    assert_eq!(snapshot["data"]["score"]["hotkey"], false);
    assert!(!host.state.join("webview-cache").exists());
    let open = json!({"action":"open_pairing"});
    let pair = host.send(1001, open.clone()).await;
    assert_eq!(pair["ok"], true, "{pair}");
    let qr = &pair["data"]["pair"];
    assert!(qr["uri"].as_str().unwrap().starts_with("lanclip://"));
    let matrix = qr["matrix"].as_array().unwrap();
    assert!(matrix.len() > 20);
    assert!(matrix.iter().all(|row| row.as_str().is_some_and(
        |bits| bits.len() == matrix.len() && bits.bytes().all(|b| matches!(b, b'0' | b'1'))
    )));
    assert_eq!(host.send(1001, open).await, pair);
    let resumed = host.send(1002, json!({"action":"watch"})).await;
    assert_eq!(resumed["data"]["pair"]["open"], true);
    for key in ["uri", "qr", "matrix"] {
        assert!(resumed["data"]["pair"].get(key).is_none());
    }
    assert!(resumed["data"]["clipboard"].get("preview").is_none());
    assert!(resumed["data"].get("records").is_none());
    assert_eq!(
        host.send(1003, json!({"action":"messages"})).await["data"]["records"],
        json!([])
    );
    assert_eq!(
        host.send(1004, json!({"action":"clipboard_full"})).await["data"]["text"],
        ""
    );
    assert_eq!(
        host.send(1005, json!({"action":"copy_clipboard"})).await["ok"],
        false
    );
    assert_eq!(
        host.send(1006, json!({"action":"score_select"})).await["ok"],
        false
    );
    assert_eq!(
        host.send(
            1007,
            json!({"action":"confirm_pairing","request_id":"stale","accept":true})
        )
        .await["ok"],
        false
    );
    assert_eq!(
        host.send(1008, json!({"action":"snapshot","unexpected":true}))
            .await["ok"],
        false
    );
    assert!(host.exchange(512 * 1024 + 1, &[]).await.is_err());
    assert_eq!(
        host.send(1009, json!({"action":"set_clipboard","enabled":true}))
            .await["ok"],
        true
    );
    assert_eq!(
        host.send(1010, json!({"action":"snapshot"})).await["data"]["clipboard"]["on"],
        true
    );
    assert_eq!(
        host.send(1011, json!({"action":"shutdown"})).await["ok"],
        true
    );
    timeout(Duration::from_secs(5), async {
        loop {
            if let Some(code) = host.child.try_wait().unwrap() {
                assert!(code.success());
                break;
            }
            sleep(Duration::from_millis(25)).await;
        }
    })
    .await
    .unwrap();
}

#[tokio::test]
async fn unexpected_client_image_receives_no_response() {
    // The helper requires its own executable here while the test harness connects.
    let mut host = TestHost::launch_for(Path::new(env!("CARGO_BIN_EXE_lanclip-pc")));
    let request = br#"{"version":1,"id":1,"command":{"action":"snapshot"}}"#;
    assert!(host.exchange(request.len() as u32, request).await.is_err());
    assert!(host.child.try_wait().unwrap().is_none());
    assert!(
        TcpStream::connect_timeout(
            &std::net::SocketAddr::from(([127, 0, 0, 1], host.port)),
            Duration::from_millis(100)
        )
        .is_err()
    );
    timeout(Duration::from_secs(5), async {
        loop {
            if let Some(code) = host.child.try_wait().unwrap() {
                assert!(code.success());
                break;
            }
            sleep(Duration::from_millis(25)).await;
        }
    })
    .await
    .unwrap();
}

#[tokio::test]
async fn shared_state_is_exclusive_and_import_does_not_generate_missing_identity() {
    let mut host = TestHost::launch();
    assert_eq!(host.send(1, json!({"action":"snapshot"})).await["ok"], true);
    let client = std::env::current_exe().unwrap();
    let separate_pipe = format!("{}.conflict", host.pipe);
    let conflict = start(&separate_pipe, &host.state, &client)
        .stderr(Stdio::piped())
        .output()
        .unwrap();
    assert!(!conflict.status.success());
    assert!(String::from_utf8_lossy(&conflict.stderr).contains("另一个 LumiLink 实例"));
    assert_eq!(host.send(2, json!({"action":"shutdown"})).await["ok"], true);
    assert!(host.child.wait().unwrap().success());

    let identity = host.state.join("identity.dpapi");
    let original = std::fs::read(&identity).unwrap();
    host.pipe = separate_pipe.clone();
    host.child = start(&host.pipe, &host.state, &client)
        .arg("--pulse-existing-state")
        .spawn()
        .unwrap();
    let state = host.send(1, json!({"action":"snapshot"})).await;
    assert_eq!(state["data"]["trusted"], false);
    assert_eq!(host.send(2, json!({"action":"shutdown"})).await["ok"], true);
    assert!(host.child.wait().unwrap().success());
    assert_eq!(std::fs::read(&identity).unwrap(), original);

    let trust = host.state.join("trusted.json");
    std::fs::write(
        &trust,
        br#"{"fingerprint":"invalid","device_name":"Synthetic phone"}"#,
    )
    .unwrap();
    let refused = start(&separate_pipe, &host.state, &client)
        .arg("--pulse-existing-state")
        .stderr(Stdio::piped())
        .output()
        .unwrap();
    assert!(!refused.status.success());
    assert!(String::from_utf8_lossy(&refused.stderr).contains("信任记录无效"));
    assert_eq!(std::fs::read(&identity).unwrap(), original);

    std::fs::remove_file(&identity).unwrap();
    let refused = start(&separate_pipe, &host.state, &client)
        .arg("--pulse-existing-state")
        .stderr(Stdio::piped())
        .output()
        .unwrap();
    assert!(!refused.status.success());
    assert!(!identity.exists());
}

#[test]
fn wrong_profile_bound_pipe_fails_before_creating_identity() {
    let state = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .join("target/test-state")
        .join(format!(
            "pipe-key.{}.{}",
            std::process::id(),
            rand::random::<u64>()
        ));
    let fake_pipe = format!(r"\\.\pipe\Pulse.LumiLink.{}", "0".repeat(64));
    let refused = start(&fake_pipe, &state, &std::env::current_exe().unwrap())
        .stderr(Stdio::piped())
        .output()
        .unwrap();
    assert!(!refused.status.success());
    assert!(
        String::from_utf8_lossy(&refused.stderr).contains("Pulse pipe does not match this profile")
    );
    assert!(!state.join("identity.dpapi").exists());
    std::fs::remove_dir(&state).unwrap();
}
