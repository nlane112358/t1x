use crate::portfolio::Portfolio;
use crate::types::{Bar, Target};

pub trait Strategy {
    fn on_bar(&mut self, bar: &Bar, portfolio: &Portfolio) -> Option<Target>;
}

pub struct ThresholdStrategy {
    pub threshold: f64,
    pub quantity: i64,
}

impl Strategy for ThresholdStrategy {
    fn on_bar(&mut self, bar: &Bar, _portfolio: &Portfolio) -> Option<Target> {
        let quantity = if bar.close > self.threshold {
            self.quantity
        } else {
            0
        };

        Some(Target { quantity })
    }
}
