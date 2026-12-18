use crate::types::Quantity;

#[derive(Debug, Default)]
pub struct Portfolio {
    position: Quantity,
}

impl Portfolio {
    pub fn position(&self) -> Quantity {
        self.position
    }

    pub(crate) fn set_position(&mut self, quantity: Quantity) {
        self.position = quantity;
    }
}
