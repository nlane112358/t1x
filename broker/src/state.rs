use ibapi::accounts::Position;
use serde::Serialize;
use tokio::sync::oneshot;

#[derive(Clone, Debug, Default, Serialize)]
pub struct DaemonSnapshot {
    pub connected: bool,
    pub server_version: Option<i32>,
    pub positions: Vec<Position>,
    pub last_error: Option<String>,
}

pub enum Command {
    RefreshPositions {
        reply: oneshot::Sender<Result<Vec<Position>, String>>,
    },
    ServerTime {
        reply: oneshot::Sender<Result<String, String>>,
    },
}
