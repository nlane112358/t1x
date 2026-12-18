use crate::types::{Order, Quantity, Side, Target};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Action {
    Submit(Order),
}

pub fn plan(position: Quantity, target: Target) -> Option<Action> {
    if position < 0 || target.quantity < 0 {
        return None;
    }

    let delta = target.quantity - position;

    if delta == 0 {
        return None;
    }

    let side = if delta > 0 { Side::Buy } else { Side::Sell };

    Some(Action::Submit(Order {
        side,
        quantity: delta.abs(),
    }))
}
