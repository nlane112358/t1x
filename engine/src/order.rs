use crate::{
    event::{OrderEvent, OrderUpdate},
    types::{Order, Quantity},
};

// -----------------------------------------------------------------------------
// Types
// -----------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct OrderId(pub u64);

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum OrderStatus {
    PendingSubmit,
    Submitted,
    PartiallyFilled,
    PendingCancel,
    Filled,
    Cancelled,
    Rejected,
}

impl OrderStatus {
    pub fn is_terminal(self) -> bool {
        matches!(self, Self::Filled | Self::Cancelled | Self::Rejected)
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum OrderError {
    InvalidQuantity,
    InvalidTransition,
    OrderIdMismatch,
    FillRegression,
    Overfill,
}

// -----------------------------------------------------------------------------
// Working order
// -----------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct WorkingOrder {
    id: OrderId,
    order: Order,
    filled: Quantity,
    status: OrderStatus,
}

// -----------------------------------------------------------------------------
// Construction
// -----------------------------------------------------------------------------

impl WorkingOrder {
    pub fn new(id: OrderId, order: Order) -> Result<Self, OrderError> {
        if order.quantity <= 0 {
            return Err(OrderError::InvalidQuantity);
        }

        Ok(Self {
            id,
            order,
            filled: 0,
            status: OrderStatus::PendingSubmit,
        })
    }
}

// -----------------------------------------------------------------------------
// Queries
// -----------------------------------------------------------------------------

impl WorkingOrder {
    pub fn id(&self) -> OrderId {
        self.id
    }

    pub fn order(&self) -> Order {
        self.order
    }

    pub fn status(&self) -> OrderStatus {
        self.status
    }

    pub fn filled(&self) -> Quantity {
        self.filled
    }

    pub fn remaining(&self) -> Quantity {
        self.order.quantity - self.filled
    }

    pub fn is_terminal(&self) -> bool {
        self.status.is_terminal()
    }
}

// -----------------------------------------------------------------------------
// Lifecycle transitions
// -----------------------------------------------------------------------------

impl WorkingOrder {
    /// Acknowledge submission without resetting existing fill progress.
    pub fn mark_submitted(&mut self) -> Result<(), OrderError> {
        match self.status {
            OrderStatus::PendingSubmit => {
                self.status = OrderStatus::Submitted;
                Ok(())
            }

            OrderStatus::Submitted | OrderStatus::PartiallyFilled | OrderStatus::PendingCancel => {
                Ok(())
            }

            _ => Err(OrderError::InvalidTransition),
        }
    }

    /// Apply a cumulative fill and return the newly filled quantity.
    ///
    /// Duplicate notifications return zero.
    pub fn apply_fill(&mut self, cumulative_filled: Quantity) -> Result<Quantity, OrderError> {
        if cumulative_filled < self.filled {
            return Err(OrderError::FillRegression);
        }

        if cumulative_filled > self.order.quantity {
            return Err(OrderError::Overfill);
        }

        let delta = cumulative_filled - self.filled;

        if delta == 0 {
            return Ok(0);
        }

        if self.is_terminal() {
            return Err(OrderError::InvalidTransition);
        }

        self.filled = cumulative_filled;

        // Fills can arrive while cancellation is pending.
        if self.remaining() == 0 {
            self.status = OrderStatus::Filled;
        } else if self.status != OrderStatus::PendingCancel {
            self.status = OrderStatus::PartiallyFilled;
        }

        Ok(delta)
    }

    /// Request cancellation while continuing to accept fills.
    pub fn request_cancel(&mut self) -> Result<(), OrderError> {
        match self.status {
            OrderStatus::Submitted | OrderStatus::PartiallyFilled => {
                self.status = OrderStatus::PendingCancel;
                Ok(())
            }

            OrderStatus::PendingCancel => Ok(()),

            _ => Err(OrderError::InvalidTransition),
        }
    }

    /// Confirm cancellation and preserve previously filled quantity.
    pub fn mark_cancelled(&mut self) -> Result<(), OrderError> {
        match self.status {
            OrderStatus::PendingSubmit
            | OrderStatus::Submitted
            | OrderStatus::PartiallyFilled
            | OrderStatus::PendingCancel => {
                self.status = OrderStatus::Cancelled;
                Ok(())
            }

            OrderStatus::Cancelled => Ok(()),

            _ => Err(OrderError::InvalidTransition),
        }
    }

    /// Record a submission rejection.
    pub fn mark_rejected(&mut self) -> Result<(), OrderError> {
        match self.status {
            OrderStatus::PendingSubmit | OrderStatus::Submitted => {
                self.status = OrderStatus::Rejected;
                Ok(())
            }

            OrderStatus::Rejected => Ok(()),

            _ => Err(OrderError::InvalidTransition),
        }
    }
}

// -----------------------------------------------------------------------------
// Event handling
// -----------------------------------------------------------------------------

impl WorkingOrder {
    /// Apply a broker update and return the newly filled quantity.
    pub fn on_event(&mut self, event: OrderEvent) -> Result<Quantity, OrderError> {
        if event.id != self.id {
            return Err(OrderError::OrderIdMismatch);
        }

        match event.update {
            OrderUpdate::Submitted => {
                self.mark_submitted()?;
                Ok(0)
            }

            OrderUpdate::Fill { cumulative_filled } => self.apply_fill(cumulative_filled),

            OrderUpdate::Cancelled => {
                self.mark_cancelled()?;
                Ok(0)
            }

            OrderUpdate::Rejected => {
                self.mark_rejected()?;
                Ok(0)
            }
        }
    }
}
