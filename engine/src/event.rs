use crate::{
    order::{OrderId, WorkingOrder},
    types::{Bar, Quantity},
};

// -----------------------------------------------------------------------------
// Order events
// -----------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct OrderEvent {
    pub id: OrderId,
    pub update: OrderUpdate,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum OrderUpdate {
    Submitted,

    Fill { cumulative_filled: Quantity },

    Cancelled,

    Rejected,
}

// -----------------------------------------------------------------------------
// Engine events
// -----------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq)]
pub enum Event {
    Bar(Bar),

    Reconciled {
        position: Quantity,
        working_order: Option<WorkingOrder>,
        next_order_id: OrderId,
    },

    Order(OrderEvent),

    CancelRequested,

    Disconnected,

    Halt,
}
