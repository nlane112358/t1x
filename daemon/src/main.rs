use std::env;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::Duration;

use ibapi::client::blocking::Client;
use ibapi::prelude::*;
use signal_hook::consts::{SIGINT, SIGTERM};
use signal_hook::flag;

struct Config {
    addr: String,
    client_id: i32,
    symbol: String,
}

impl Config {
    fn from_env() -> Self {
        Self {
            // Always use 127.0.0.1 rather than "localhost" (Gateway can reject IPv6 ::1)
            addr: env::var("IB_ADDR").unwrap_or_else(|_| "127.0.0.1:4002".into()),
            client_id: env::var("IB_CLIENT_ID")
                .ok()
                .and_then(|v| v.parse().ok())
                .unwrap_or(100),
            symbol: env::var("IB_SYMBOL").unwrap_or_else(|_| "AAPL".into()),
        }
    }
}

fn main() {
    let cfg = Config::from_env();
    let shutdown = Arc::new(AtomicBool::new(false));

    for sig in [SIGINT, SIGTERM] {
        flag::register(sig, Arc::clone(&shutdown)).expect("failed to register signal handler");
    }

    eprintln!("daemon starting (target={}, client_id={})", cfg.addr, cfg.client_id);

    let mut backoff_secs = 2u64;

    while !shutdown.load(Ordering::Relaxed) {
        match Client::connect(&cfg.addr, cfg.client_id) {
            Ok(client) => {
                backoff_secs = 2; // reset backoff on clean handshake
                eprintln!("connected to IB Gateway (server time: {:?})", client.connection_time());

                if let Err(err) = run_session(&client, &cfg, &shutdown) {
                    eprintln!("session ended: {err}");
                }
            }
            Err(err) => {
                eprintln!("connect failed: {err}; retrying in {backoff_secs}s");
                sleep_interruptible(Duration::from_secs(backoff_secs), &shutdown);
                backoff_secs = (backoff_secs * 2).min(60);
            }
        }
    }

    eprintln!("shutdown signal received; exiting cleanly");
}

fn run_session(
    client: &Client,
    cfg: &Config,
    shutdown: &AtomicBool,
) -> Result<(), ibapi::Error> {
    // 1. Reconcile broker state after every connect/reconnect before trading
    reconcile(client)?;

    // 2. Subscribe to market data (example: 5-second real-time bars)
    let contract = Contract::stock(&cfg.symbol).build();
    
    let bars = client.realtime_bars(&contract).subscribe()?;

    // 3. Poll with a short timeout so SIGTERM is handled within 1 second
    while !shutdown.load(Ordering::Relaxed) {
        match bars.next_timeout(Duration::from_secs(1)) {
            Some(Ok(item)) => {
                // Handle bar data or TWS status notices (e.g., 1100/1101/1102)
                eprintln!("event: {item:?}");
            }
            Some(Err(err)) => {
                // Socket dropped or Gateway restarted — bubble up to reconnect loop
                return Err(err);
            }
            None if bars.is_terminated() => {
                eprintln!("subscription terminated by gateway");
                break;
            }
            None => {
                // Quiet second; verify socket health before continuing
                if !client.is_connected() {
                    eprintln!("gateway connection lost");
                    break;
                }
            }
        }
    }

    bars.cancel();
    Ok(())
}

fn reconcile(client: &Client) -> Result<(), ibapi::Error> {
    // Always treat IBKR as source of truth on startup/reconnect.
    // Query positions / open orders here before enabling strategy logic.
    let next_id = client.next_order_id();
    eprintln!("reconciliation complete (next_order_id={next_id})");
    Ok(())
}

fn sleep_interruptible(dur: Duration, shutdown: &AtomicBool) {
    let step = Duration::from_millis(250);
    let mut elapsed = Duration::ZERO;
    while elapsed < dur && !shutdown.load(Ordering::Relaxed) {
        thread::sleep(step);
        elapsed += step;
    }
}