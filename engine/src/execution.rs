use crate::{
    order::OrderId,
    types::{Order, Quantity, Side, Target},
};

// -----------------------------------------------------------------------------
// Execution actions
// -----------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Action {
    Submit { id: OrderId, order: Order },

    Cancel { id: OrderId },
}

// -----------------------------------------------------------------------------
// Execution planning
// -----------------------------------------------------------------------------

pub fn plan(position: Quantity, target: Target) -> Option<Order> {
    if position < 0 || target.quantity < 0 {
        return None;
    }

    let delta = target.quantity - position;

    if delta == 0 {
        return None;
    }

    let side = if delta > 0 { Side::Buy } else { Side::Sell };

    Some(Order {
        side,
        quantity: delta.abs(),
    })
}
