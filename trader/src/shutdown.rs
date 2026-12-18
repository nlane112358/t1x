use std::io;
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::thread;
use std::time::Duration;

use signal_hook::consts::{SIGINT, SIGTERM};
use signal_hook::flag;

pub struct Shutdown {
    flag: Arc<AtomicBool>,
}

impl Shutdown {
    pub fn install() -> io::Result<Self> {
        let shutdown = Self {
            flag: Arc::new(AtomicBool::new(false)),
        };
        for sig in [SIGINT, SIGTERM] {
            flag::register(sig, Arc::clone(&shutdown.flag))?;
        }
        Ok(shutdown)
    }

    pub fn is_requested(&self) -> bool {
        self.flag.load(Ordering::Relaxed)
    }

    pub fn sleep(&self, dur: Duration) {
        let step = Duration::from_millis(250);
        let mut elapsed = Duration::ZERO;
        while elapsed < dur && !self.is_requested() {
            thread::sleep(step);
            elapsed += step;
        }
    }
}
