use crate::types::{Quantity, Side};

// -----------------------------------------------------------------------------
// Portfolio
// -----------------------------------------------------------------------------

#[derive(Debug, Default)]
pub struct Portfolio {
    position: Quantity,
}

// -----------------------------------------------------------------------------
// Queries
// -----------------------------------------------------------------------------

impl Portfolio {
    pub fn position(&self) -> Quantity {
        self.position
    }
}

// -----------------------------------------------------------------------------
// Position management
// -----------------------------------------------------------------------------

impl Portfolio {
    pub(crate) fn set_position(&mut self, quantity: Quantity) {
        self.position = quantity;
    }

    pub(crate) fn apply_fill(
        &mut self,
        side: Side,
        quantity: Quantity,
    ) -> Result<(), PortfolioError> {
        if quantity < 0 {
            return Err(PortfolioError::InvalidQuantity);
        }

        let position = match side {
            Side::Buy => self.position.checked_add(quantity),
            Side::Sell => self.position.checked_sub(quantity),
        }
        .ok_or(PortfolioError::Overflow)?;

        if position < 0 {
            return Err(PortfolioError::NegativePosition);
        }

        self.position = position;

        Ok(())
    }
}

// -----------------------------------------------------------------------------
// Errors
// -----------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PortfolioError {
    InvalidQuantity,
    NegativePosition,
    Overflow,
}
