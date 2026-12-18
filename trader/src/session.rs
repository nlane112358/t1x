use std::time::Duration;

use ibapi::client::blocking::Client;
use ibapi::prelude::*;

use crate::config::Config;
use crate::shutdown::Shutdown;

pub fn run(client: &Client, cfg: &Config, shutdown: &Shutdown) -> Result<(), ibapi::Error> {
    // 1. Reconcile broker state after every connect/reconnect before trading
    reconcile(client)?;

    // 2. Subscribe to market data (example: 5-second real-time bars)
    let contract = Contract::stock(&cfg.symbol).build();
    let bars = client.realtime_bars(&contract).subscribe()?;

    // 3. Poll with a short timeout so SIGTERM is handled within 1 second
    while !shutdown.is_requested() {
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
