use std::env;

pub struct Config {
    pub addr: String,
    pub client_id: i32,
    pub symbol: String,
}

impl Config {
    pub fn from_env() -> Self {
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
