use crate::{
    event::{Event, OrderEvent},
    execution::{self, Action},
    order::{OrderId, OrderStatus, WorkingOrder},
    portfolio::Portfolio,
    risk::RiskLimits,
    strategy::Strategy,
    types::{Bar, Quantity, Side, Target},
};

// -----------------------------------------------------------------------------
// Engine state
// -----------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EngineState {
    Reconciling,
    Ready,
    Halted,
}

// -----------------------------------------------------------------------------
// Engine
// -----------------------------------------------------------------------------

pub struct Engine<S: Strategy> {
    strategy: S,
    portfolio: Portfolio,
    risk: RiskLimits,

    state: EngineState,
    target: Option<Target>,

    working_order: Option<WorkingOrder>,
    next_order_id: OrderId,
}

// -----------------------------------------------------------------------------
// Construction
// -----------------------------------------------------------------------------

impl<S: Strategy> Engine<S> {
    pub fn new(strategy: S, risk: RiskLimits) -> Self {
        Self {
            strategy,
            portfolio: Portfolio::default(),
            risk,

            state: EngineState::Reconciling,
            target: None,

            working_order: None,
            next_order_id: OrderId(1),
        }
    }
}

// -----------------------------------------------------------------------------
// Queries
// -----------------------------------------------------------------------------

impl<S: Strategy> Engine<S> {
    pub fn state(&self) -> EngineState {
        self.state
    }

    pub fn portfolio(&self) -> &Portfolio {
        &self.portfolio
    }

    pub fn working_order(&self) -> Option<&WorkingOrder> {
        self.working_order.as_ref()
    }

    pub fn target(&self) -> Option<Target> {
        self.target
    }
}

// -----------------------------------------------------------------------------
// Event handling
// -----------------------------------------------------------------------------

impl<S: Strategy> Engine<S> {
    pub fn on_event(&mut self, event: Event) -> Vec<Action> {
        match event {
            Event::Reconciled {
                position,
                working_order,
                next_order_id,
            } => {
                self.reconcile(position, working_order, next_order_id);
            }

            Event::Bar(bar) => {
                return self.on_bar(bar);
            }

            Event::Order(event) => {
                self.on_order(event);
            }

            Event::CancelRequested => {
                return self.request_cancel();
            }

            Event::Disconnected => {
                self.disconnect();
            }

            Event::Halt => {
                self.halt();
            }
        }

        vec![]
    }
}

// -----------------------------------------------------------------------------
// Reconciliation
// -----------------------------------------------------------------------------

impl<S: Strategy> Engine<S> {
    fn reconcile(
        &mut self,
        position: Quantity,
        working_order: Option<WorkingOrder>,
        next_order_id: OrderId,
    ) {
        if self.state == EngineState::Halted {
            return;
        }

        // Reconciliation must begin from a suspended state.
        if self.state != EngineState::Reconciling {
            self.halt();
            return;
        }

        if position < 0 || position > self.risk.max_position {
            self.halt();
            return;
        }

        if let Some(order) = working_order {
            if order.is_terminal() || order.id().0 >= next_order_id.0 {
                self.halt();
                return;
            }

            // Validate exposure if the outstanding order fills completely.
            let projected = match order.order().side {
                Side::Buy => position.checked_add(order.remaining()),
                Side::Sell => position.checked_sub(order.remaining()),
            };

            let Some(projected) = projected else {
                self.halt();
                return;
            };

            if projected < 0 || projected > self.risk.max_position {
                self.halt();
                return;
            }
        }

        self.portfolio.set_position(position);
        self.working_order = working_order;

        // Never reuse an identifier allocated during this process.
        self.next_order_id = OrderId(self.next_order_id.0.max(next_order_id.0));

        self.target = None;
        self.state = EngineState::Ready;
    }
}

// -----------------------------------------------------------------------------
// Market data
// -----------------------------------------------------------------------------

impl<S: Strategy> Engine<S> {
    fn on_bar(&mut self, bar: Bar) -> Vec<Action> {
        if self.state != EngineState::Ready {
            return vec![];
        }

        if !bar.close.is_finite() || bar.close <= 0.0 {
            return vec![];
        }

        if let Some(target) = self.strategy.on_bar(&bar, &self.portfolio) {
            if !self.risk.allows(target) {
                self.halt();
                return vec![];
            }

            self.target = Some(target);
        }

        self.plan_actions()
    }
}

// -----------------------------------------------------------------------------
// Order management
// -----------------------------------------------------------------------------

impl<S: Strategy> Engine<S> {
    fn on_order(&mut self, event: OrderEvent) {
        // A fresh reconciliation snapshot will restore broker state.
        if self.state == EngineState::Reconciling {
            return;
        }

        let Some(mut order) = self.working_order else {
            self.disconnect();
            return;
        };

        let delta = match order.on_event(event) {
            Ok(delta) => delta,
            Err(_) => {
                self.disconnect();
                return;
            }
        };

        if delta > 0 {
            let side = order.order().side;

            if self.portfolio.apply_fill(side, delta).is_err() {
                self.halt();
                return;
            }
        }

        let rejected = order.status() == OrderStatus::Rejected;

        if order.is_terminal() {
            self.working_order = None;
        } else {
            self.working_order = Some(order);
        }

        if rejected || self.portfolio.position() > self.risk.max_position {
            self.halt();
        }
    }

    fn request_cancel(&mut self) -> Vec<Action> {
        if self.state == EngineState::Reconciling {
            return vec![];
        }

        let Some(order) = self.working_order.as_mut() else {
            return vec![];
        };

        if order.status() == OrderStatus::PendingCancel {
            return vec![];
        }

        if order.request_cancel().is_err() {
            return vec![];
        }

        vec![Action::Cancel { id: order.id() }]
    }
}

// -----------------------------------------------------------------------------
// Execution planning
// -----------------------------------------------------------------------------

impl<S: Strategy> Engine<S> {
    fn plan_actions(&mut self) -> Vec<Action> {
        if self.state != EngineState::Ready {
            return vec![];
        }

        if self.working_order.is_some() {
            return vec![];
        }

        let Some(target) = self.target else {
            return vec![];
        };

        let Some(order) = execution::plan(self.portfolio.position(), target) else {
            return vec![];
        };

        let id = self.next_order_id;

        let Some(next_id) = id.0.checked_add(1) else {
            self.halt();
            return vec![];
        };

        let Ok(working_order) = WorkingOrder::new(id, order) else {
            self.halt();
            return vec![];
        };

        self.next_order_id = OrderId(next_id);
        self.working_order = Some(working_order);

        vec![Action::Submit { id, order }]
    }
}

// -----------------------------------------------------------------------------
// State management
// -----------------------------------------------------------------------------

impl<S: Strategy> Engine<S> {
    fn disconnect(&mut self) {
        if self.state != EngineState::Halted {
            self.state = EngineState::Reconciling;
        }

        self.target = None;
    }

    fn halt(&mut self) {
        self.state = EngineState::Halted;
        self.target = None;
    }
}
