use std::time::Duration;

use ibapi::accounts::{Position, PositionUpdate};
use ibapi::prelude::StreamExt;
use ibapi::subscriptions::SubscriptionItem;
use ibapi::{Client, RateLimiter};
use tokio::sync::{mpsc, watch};
use tokio::time::{interval, sleep, timeout};
use tracing::{error, info, warn};

use crate::config::Config;
use crate::state::{Command, DaemonSnapshot};

const REQUEST_TIMEOUT: Duration = Duration::from_secs(15);
const HEARTBEAT_INTERVAL: Duration = Duration::from_secs(15);

pub async fn run(
    cfg: Config,
    mut cmd_rx: mpsc::Receiver<Command>,
    state_tx: watch::Sender<DaemonSnapshot>,
    mut shutdown: watch::Receiver<bool>,
) {
    let mut backoff = Duration::from_secs(1);

    loop {
        if *shutdown.borrow() {
            break;
        }

        let connect_fut = Client::builder()
            .address(&cfg.ibkr_addr)
            .client_id(cfg.client_id)
            .rate_limiter(RateLimiter::default())
            .max_reconnect_attempts(0)
            .connect();

        let connect_result = tokio::select! {
            res = connect_fut => res,
            _ = shutdown.changed() => break,
        };

        match connect_result {
            Ok(client) => {
                info!(addr = %cfg.ibkr_addr, client_id = cfg.client_id, "connected to IB Gateway");
                backoff = Duration::from_secs(1);

                let positions = match fetch_positions(&client).await {
                    Ok(pos) => pos,
                    Err(err) => {
                        warn!(%err, "initial position sync failed");
                        Vec::new()
                    }
                };

                state_tx.send_modify(|s| {
                    s.connected = true;
                    s.server_version = Some(client.server_version());
                    s.positions = positions;
                    s.last_error = None;
                });

                match session_loop(&client, &mut cmd_rx, &state_tx, &mut shutdown).await {
                    Ok(()) => {
                        state_tx.send_modify(|s| s.connected = false);
                        break;
                    }
                    Err(err) => {
                        warn!(%err, "IBKR session ended");
                        state_tx.send_modify(|s| {
                            s.connected = false;
                            s.last_error = Some(err);
                        });
                    }
                }
            }
            Err(err) => {
                let msg = err.to_string();
                error!(error = %msg, retry_in = ?backoff, "IB Gateway connection failed");
                state_tx.send_modify(|s| {
                    s.connected = false;
                    s.last_error = Some(msg);
                });
            }
        }

        tokio::select! {
            _ = sleep(backoff) => {
                backoff = (backoff * 2).min(Duration::from_secs(60));
            }
            _ = shutdown.changed() => break,
        }
    }

    info!("broker actor stopped cleanly");
}

async fn session_loop(
    client: &Client,
    cmd_rx: &mut mpsc::Receiver<Command>,
    state_tx: &watch::Sender<DaemonSnapshot>,
    shutdown: &mut watch::Receiver<bool>,
) -> Result<(), String> {
    let mut heartbeat = interval(HEARTBEAT_INTERVAL);
    heartbeat.tick().await;

    loop {
        tokio::select! {
            _ = shutdown.changed() => return Ok(()),

            _ = heartbeat.tick() => {
                if !client.is_connected() {
                    return Err("gateway socket disconnected".into());
                }
                if let Err(err) = fetch_server_time(client).await {
                    return Err(format!("heartbeat failed: {err}"));
                }
            }

            maybe_cmd = cmd_rx.recv() => {
                let Some(cmd) = maybe_cmd else {
                    return Ok(());
                };
                match cmd {
                    Command::RefreshPositions { reply } => {
                        let res = fetch_positions(client).await;
                        if let Ok(ref pos) = res {
                            state_tx.send_modify(|s| s.positions = pos.clone());
                        }
                        let _ = reply.send(res);
                    }
                    Command::ServerTime { reply } => {
                        let _ = reply.send(fetch_server_time(client).await);
                    }
                }
            }
        }
    }
}

async fn fetch_positions(client: &Client) -> Result<Vec<Position>, String> {
    timeout(REQUEST_TIMEOUT, async {
        let mut sub = client.positions().await.map_err(|e| e.to_string())?;
        let mut out = Vec::new();
        while let Some(item) = sub.next().await {
            match item.map_err(|e| e.to_string())? {
                SubscriptionItem::Data(PositionUpdate::Position(pos)) => out.push(pos),
                SubscriptionItem::Data(PositionUpdate::End) => break,
                other => warn!(?other, "non-data event during position sync"),
            }
        }
        Ok(out)
    })
    .await
    .map_err(|_| "timed out fetching positions".to_string())?
}

async fn fetch_server_time(client: &Client) -> Result<String, String> {
    timeout(REQUEST_TIMEOUT, client.server_time())
        .await
        .map_err(|_| "timed out fetching server time".to_string())?
        .map(|t| t.to_string())
        .map_err(|e| e.to_string())
}
