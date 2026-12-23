use std::fs;
use std::io::ErrorKind;
use std::os::unix::fs::PermissionsExt;
use std::path::PathBuf;
use std::time::Duration;

use serde::{Deserialize, Serialize};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::{UnixListener, UnixStream};
use tokio::sync::{mpsc, oneshot, watch};
use tokio::time::timeout;
use tracing::{info, warn};

use crate::state::{Command, DaemonSnapshot};

const IPC_REPLY_TIMEOUT: Duration = Duration::from_secs(20);

#[derive(Deserialize)]
#[serde(tag = "cmd", rename_all = "snake_case")]
enum Request {
    Health,
    Positions,
    Refresh,
    ServerTime,
}

#[derive(Serialize)]
struct Response<T: Serialize> {
    ok: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    data: Option<T>,
    #[serde(skip_serializing_if = "Option::is_none")]
    error: Option<String>,
}

impl<T: Serialize> Response<T> {
    fn ok(data: T) -> Self {
        Self {
            ok: true,
            data: Some(data),
            error: None,
        }
    }
}
impl Response<()> {
    fn err(msg: impl Into<String>) -> Self {
        Self {
            ok: false,
            data: None,
            error: Some(msg.into()),
        }
    }
}

pub async fn run(
    socket_path: PathBuf,
    cmd_tx: mpsc::Sender<Command>,
    state_rx: watch::Receiver<DaemonSnapshot>,
    mut shutdown: watch::Receiver<bool>,
) -> std::io::Result<()> {
    if let Some(parent) = socket_path.parent() {
        if !parent.as_os_str().is_empty() {
            fs::create_dir_all(parent)?;
        }
    }

    match fs::remove_file(&socket_path) {
        Ok(()) => {}
        Err(e) if e.kind() == ErrorKind::NotFound => {}
        Err(e) => return Err(e),
    }

    let listener = UnixListener::bind(&socket_path)?;
    fs::set_permissions(&socket_path, fs::Permissions::from_mode(0o660))?;
    info!(path = %socket_path.display(), "IPC Unix socket listening");

    loop {
        tokio::select! {
            _ = shutdown.changed() => break,
            accepted = listener.accept() => {
                match accepted {
                    Ok((stream, _)) => {
                        let tx = cmd_tx.clone();
                        let rx = state_rx.clone();
                        tokio::spawn(async move {
                            if let Err(err) = handle_client(stream, tx, rx).await {
                                warn!(%err, "IPC client error");
                            }
                        });
                    }
                    Err(err) => warn!(%err, "IPC accept error"),
                }
            }
        }
    }

    let _ = fs::remove_file(&socket_path);
    info!("IPC listener stopped cleanly");
    Ok(())
}

async fn handle_client(
    stream: UnixStream,
    cmd_tx: mpsc::Sender<Command>,
    state_rx: watch::Receiver<DaemonSnapshot>,
) -> std::io::Result<()> {
    let (reader, mut writer) = stream.into_split();
    let mut lines = BufReader::new(reader).lines();

    while let Some(line) = lines.next_line().await? {
        if line.trim().is_empty() {
            continue;
        }

        let payload = dispatch(&line, &cmd_tx, &state_rx).await;
        writer.write_all(payload.as_bytes()).await?;
        writer.write_all(b"\n").await?;
    }

    Ok(())
}

async fn dispatch(
    line: &str,
    cmd_tx: &mpsc::Sender<Command>,
    state_rx: &watch::Receiver<DaemonSnapshot>,
) -> String {
    let encoded = match serde_json::from_str::<Request>(line) {
        Ok(Request::Health) => {
            let s = state_rx.borrow().clone();
            serde_json::to_string(&Response::ok(serde_json::json!({
                "connected": s.connected,
                "server_version": s.server_version,
                "position_count": s.positions.len(),
                "last_error": s.last_error,
            })))
        }
        Ok(Request::Positions) => {
            let positions = state_rx.borrow().positions.clone();
            serde_json::to_string(&Response::ok(positions))
        }
        Ok(Request::Refresh) => {
            if !state_rx.borrow().connected {
                serde_json::to_string(&Response::<()>::err("not connected to IB Gateway"))
            } else {
                send_command(cmd_tx, |reply| Command::RefreshPositions { reply }).await
            }
        }
        Ok(Request::ServerTime) => {
            if !state_rx.borrow().connected {
                serde_json::to_string(&Response::<()>::err("not connected to IB Gateway"))
            } else {
                send_command(cmd_tx, |reply| Command::ServerTime { reply }).await
            }
        }
        Err(err) => serde_json::to_string(&Response::<()>::err(format!("invalid request: {err}"))),
    };

    encoded.unwrap_or_else(|_| r#"{"ok":false,"error":"serialization error"}"#.into())
}

async fn send_command<T, F>(cmd_tx: &mpsc::Sender<Command>, build: F) -> serde_json::Result<String>
where
    T: Serialize,
    F: FnOnce(oneshot::Sender<Result<T, String>>) -> Command,
{
    let (reply, rx) = oneshot::channel();
    if cmd_tx.send(build(reply)).await.is_err() {
        return serde_json::to_string(&Response::<()>::err("broker channel closed"));
    }

    match timeout(IPC_REPLY_TIMEOUT, rx).await {
        Ok(Ok(Ok(data))) => serde_json::to_string(&Response::ok(data)),
        Ok(Ok(Err(err))) => serde_json::to_string(&Response::<()>::err(err)),
        Ok(Err(_)) => serde_json::to_string(&Response::<()>::err("broker unavailable")),
        Err(_) => serde_json::to_string(&Response::<()>::err("broker request timed out")),
    }
}
