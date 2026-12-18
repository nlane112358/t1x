mod config;
mod session;
mod shutdown;

use std::time::Duration;

use ibapi::client::blocking::Client;

use crate::config::Config;
use crate::shutdown::Shutdown;

fn main() {
    let cfg = Config::from_env();
    let shutdown = Shutdown::install().expect("failed to register signal handler");

    eprintln!(
        "{} starting (target={}, client_id={})",
        env!("CARGO_PKG_NAME"),
        cfg.addr,
        cfg.client_id
    );

    let mut backoff_secs = 2u64;

    while !shutdown.is_requested() {
        match Client::connect(&cfg.addr, cfg.client_id) {
            Ok(client) => {
                backoff_secs = 2; // reset backoff on clean handshake
                eprintln!(
                    "connected to IB Gateway (server time: {:?})",
                    client.connection_time()
                );

                if let Err(err) = session::run(&client, &cfg, &shutdown) {
                    eprintln!("session ended: {err}");
                }
            }
            Err(err) => {
                eprintln!("connect failed: {err}; retrying in {backoff_secs}s");
                shutdown.sleep(Duration::from_secs(backoff_secs));
                backoff_secs = (backoff_secs * 2).min(60);
            }
        }
    }

    eprintln!("shutdown signal received; exiting cleanly");
}
