use std::io::ErrorKind;
use std::path::PathBuf;

use broker::{ipc, state::DaemonSnapshot};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::UnixStream;
use tokio::sync::{mpsc, watch};

async fn round_trip(path: &PathBuf, req: &str) -> serde_json::Value {
    let stream = UnixStream::connect(path).await.unwrap();
    let (reader, mut writer) = stream.into_split();
    writer
        .write_all(format!("{req}\n").as_bytes())
        .await
        .unwrap();

    let mut line = String::new();
    BufReader::new(reader).read_line(&mut line).await.unwrap();
    serde_json::from_str(&line).unwrap()
}

#[tokio::test]
async fn ipc_health_and_offline_guard() {
    let sock = std::env::temp_dir().join(format!("ibkrd-test-{}.sock", std::process::id()));
    let (cmd_tx, _cmd_rx) = mpsc::channel(4);
    let (_state_tx, state_rx) = watch::channel(DaemonSnapshot::default());
    let (shutdown_tx, shutdown_rx) = watch::channel(false);

    let server = tokio::spawn(ipc::run(sock.clone(), cmd_tx, state_rx, shutdown_rx));
    tokio::time::sleep(std::time::Duration::from_millis(50)).await;

    let health = round_trip(&sock, r#"{"cmd":"health"}"#).await;
    assert_eq!(health["ok"], true);
    assert_eq!(health["data"]["connected"], false);

    let offline = round_trip(&sock, r#"{"cmd":"server_time"}"#).await;
    assert_eq!(offline["ok"], false);

    let bad = round_trip(&sock, r#"{"cmd":"nope"}"#).await;
    assert_eq!(bad["ok"], false);

    let _ = shutdown_tx.send(true);
    server.await.unwrap().unwrap();

    match std::fs::metadata(sock) {
        Err(err) if err.kind() == ErrorKind::NotFound => {}
        other => panic!("expected IPC socket to be removed, got {other:?}"),
    }
}
