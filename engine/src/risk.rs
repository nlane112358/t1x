use crate::types::{Quantity, Target};

#[derive(Debug, Clone, Copy)]
pub struct RiskLimits {
    pub max_position: Quantity,
}

impl RiskLimits {
    pub fn allows(&self, target: Target) -> bool {
        target.quantity >= 0 && target.quantity <= self.max_position
    }
}
