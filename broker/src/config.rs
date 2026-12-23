use std::env;
use std::path::PathBuf;

#[derive(Clone, Debug)]
pub struct Config {
    pub ibkr_addr: String,
    pub client_id: i32,
    pub socket_path: PathBuf,
}

impl Config {
    pub fn from_env() -> Result<Self, String> {
        let ibkr_addr = env::var("IBKR_ADDR").unwrap_or_else(|_| "127.0.0.1:4002".into());
        let client_id = env::var("IBKR_CLIENT_ID")
            .unwrap_or_else(|_| "1".into())
            .parse::<i32>()
            .map_err(|e| format!("invalid IBKR_CLIENT_ID: {e}"))?;
        let socket_path =
            PathBuf::from(env::var("IBKRD_SOCKET").unwrap_or_else(|_| "/tmp/ibkrd.sock".into()));

        Ok(Self {
            ibkr_addr,
            client_id,
            socket_path,
        })
    }
}
