use crate::types::{Bar, Quantity};

#[derive(Debug, Clone, Copy, PartialEq)]
pub enum Event {
    Bar(Bar),

    Reconciled {
        position: Quantity,
        has_working_order: bool,
    },

    OrderCompleted {
        position: Quantity,
    },

    OrderRejected,

    Disconnected,

    Halt,
}
