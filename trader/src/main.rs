mod broker;
mod config;
mod ipc;
mod state;

use tokio::signal::unix::{signal, SignalKind};
use tokio::sync::{mpsc, watch};
use tracing::{error, info};
use tracing_subscriber::EnvFilter;

use crate::config::Config;
use crate::state::DaemonSnapshot;

#[tokio::main]
async fn main() {
    tracing_subscriber::fmt()
        .with_env_filter(EnvFilter::from_default_env())
        .init();

    let cfg = match Config::from_env() {
        Ok(c) => c,
        Err(err) => {
            error!(%err, "configuration error");
            std::process::exit(1);
        }
    };

    let (cmd_tx, cmd_rx) = mpsc::channel(64);
    let (state_tx, state_rx) = watch::channel(DaemonSnapshot::default());
    let (shutdown_tx, shutdown_rx) = watch::channel(false);

    let broker_task = tokio::spawn(broker::run(
        cfg.clone(),
        cmd_rx,
        state_tx,
        shutdown_rx.clone(),
    ));

    let ipc_task = tokio::spawn(ipc::run(
        cfg.socket_path.clone(),
        cmd_tx,
        state_rx,
        shutdown_rx,
    ));

    wait_for_shutdown_signal().await;
    info!("shutdown signal received");
    let _ = shutdown_tx.send(true);

    let _ = broker_task.await;
    if let Ok(Err(err)) = ipc_task.await {
        error!(%err, "IPC server exited with error");
    }
}

async fn wait_for_shutdown_signal() {
    let mut sigterm = signal(SignalKind::terminate()).expect("failed to install SIGTERM handler");
    tokio::select! {
        _ = tokio::signal::ctrl_c() => {}
        _ = sigterm.recv() => {}
    }
}
