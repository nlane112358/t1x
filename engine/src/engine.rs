use std::collections::VecDeque;

use crate::{
    event::{Event, OrderEvent, OrderUpdate},
    execution::{self, Action},
    order::{OrderError, OrderId, OrderStatus, WorkingOrder},
    portfolio::Portfolio,
    risk::RiskLimits,
    strategy::Strategy,
    types::{Bar, Quantity, Side, Target},
};

const HISTORY_LIMIT: usize = 64;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EngineState {
    Reconciling,
    Ready,
    Halted,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum HaltReason {
    Manual,
    RiskLimitExceeded,
    OrderRejected(OrderId),
    InvalidPosition,
    InvalidReconciliation,
    OrderIdExhausted,
    PortfolioError,
    InvalidOrder(OrderError),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ReconcileReason {
    Startup,
    Disconnected,
    UnexpectedOrder(OrderId),
    ConflictingHistory(OrderId),
    InvalidUpdate(OrderId, OrderError),
    InvalidSnapshot,
    PortfolioError,
}

pub struct Engine<S: Strategy> {
    strategy: S,
    portfolio: Portfolio,
    risk: RiskLimits,
    // A new snapshot can restore accounting without lifting a halt.
    halt: Option<HaltReason>,
    recovery: Option<ReconcileReason>,
    target: Option<Target>,
    working_order: Option<WorkingOrder>,
    next_order_id: OrderId,
    cancel_intent: Option<OrderId>,
    recent: VecDeque<WorkingOrder>,
}

impl<S: Strategy> Engine<S> {
    pub fn new(strategy: S, risk: RiskLimits) -> Self {
        Self {
            strategy,
            risk,
            portfolio: Portfolio::default(),
            halt: None,
            recovery: Some(ReconcileReason::Startup),
            target: None,
            working_order: None,
            next_order_id: OrderId(1),
            cancel_intent: None,
            recent: VecDeque::new(),
        }
    }

    pub fn state(&self) -> EngineState {
        if self.halt.is_some() {
            EngineState::Halted
        } else if self.recovery.is_some() {
            EngineState::Reconciling
        } else {
            EngineState::Ready
        }
    }
    pub fn halt_reason(&self) -> Option<HaltReason> {
        self.halt
    }
    pub fn reconcile_reason(&self) -> Option<ReconcileReason> {
        self.recovery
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

    pub fn on_event(&mut self, event: Event) -> Vec<Action> {
        match event {
            Event::Reconciled {
                position,
                working_order,
                next_order_id,
            } => self.reconcile(position, working_order, next_order_id),
            Event::Bar(bar) => return self.on_bar(bar),
            Event::Order(event) => self.on_order(event),
            Event::CancelRequested => self.cancel_intent = self.working_order.map(|o| o.id()),
            Event::Disconnected => self.suspend(ReconcileReason::Disconnected),
            Event::Halt => self.stop(HaltReason::Manual),
        }
        self.cancel_if_needed()
    }

    fn suspend(&mut self, reason: ReconcileReason) {
        self.recovery = Some(reason);
        self.target = None;
    }

    fn stop(&mut self, reason: HaltReason) {
        self.halt.get_or_insert(reason);
        self.target = None;
    }
}

fn projected(position: Quantity, order: WorkingOrder) -> Option<Quantity> {
    match order.order().side {
        Side::Buy => position.checked_add(order.remaining()),
        Side::Sell => position.checked_sub(order.remaining()),
    }
}

impl<S: Strategy> Engine<S> {
    // The snapshot position must already include all reported fills.
    fn reconcile(&mut self, position: Quantity, working: Option<WorkingOrder>, next: OrderId) {
        if self.recovery.is_none() {
            self.stop(HaltReason::InvalidReconciliation);
            return;
        }
        if let Err(reason) = self.validate_snapshot(position, working, next) {
            self.suspend(ReconcileReason::InvalidSnapshot);
            self.stop(reason);
            return;
        }
        self.portfolio.set_position(position);
        self.working_order = working;
        self.next_order_id = OrderId(next.0.max(self.next_order_id.0));
        self.target = None;
        self.recovery = None;
        if working.map(|o| o.id()) != self.cancel_intent {
            self.cancel_intent = None;
        }
    }

    fn validate_snapshot(
        &self,
        position: Quantity,
        working: Option<WorkingOrder>,
        next: OrderId,
    ) -> Result<(), HaltReason> {
        if position < 0 {
            return Err(HaltReason::InvalidPosition);
        }
        if position > self.risk.max_position {
            return Err(HaltReason::RiskLimitExceeded);
        }
        let Some(order) = working else { return Ok(()) };
        if order.is_terminal()
            || order.id().0 >= next.0
            || self.recent.iter().any(|old| old.id() == order.id())
        {
            return Err(HaltReason::InvalidReconciliation);
        }
        if self.working_order.is_some_and(|old| {
            old.id() == order.id()
                && (old.order() != order.order() || old.filled() > order.filled())
        }) {
            return Err(HaltReason::InvalidReconciliation);
        }
        if !matches!(projected(position,order), Some(q) if q>=0 && q<=self.risk.max_position) {
            return Err(HaltReason::RiskLimitExceeded);
        }
        Ok(())
    }

    fn on_bar(&mut self, bar: Bar) -> Vec<Action> {
        if self.state() != EngineState::Ready || !bar.close.is_finite() || bar.close <= 0.0 {
            return vec![];
        }
        if let Some(target) = self.strategy.on_bar(&bar, &self.portfolio) {
            if !self.risk.allows(target) {
                self.stop(HaltReason::RiskLimitExceeded);
                return self.cancel_if_needed();
            }
            self.target = Some(target);
        }
        let Some(target) = self.target else {
            return vec![];
        };
        if let Some(order) = self.working_order {
            if projected(self.portfolio.position(), order) != Some(target.quantity) {
                self.cancel_intent = Some(order.id());
            }
            return self.cancel_if_needed();
        }
        let Some(order) = execution::plan(self.portfolio.position(), target) else {
            return vec![];
        };
        let id = self.next_order_id;
        let Some(next) = id.0.checked_add(1) else {
            self.stop(HaltReason::OrderIdExhausted);
            return vec![];
        };
        match WorkingOrder::new(id, order) {
            Ok(working) => {
                self.working_order = Some(working);
                self.next_order_id = OrderId(next);
                vec![Action::Submit { id, order }]
            }
            Err(err) => {
                self.stop(HaltReason::InvalidOrder(err));
                vec![]
            }
        }
    }

    // Defer cancellation until acknowledgement or first fill. Never submit
    // a replacement until the old order is terminal and a fresh bar arrives.
    fn cancel_if_needed(&mut self) -> Vec<Action> {
        if self.recovery.is_some() {
            return vec![];
        }
        let Some(order) = self.working_order.as_mut() else {
            return vec![];
        };
        if self.halt.is_none() && self.cancel_intent != Some(order.id()) {
            return vec![];
        }
        if matches!(
            order.status(),
            OrderStatus::Submitted | OrderStatus::PartiallyFilled
        ) && order.request_cancel().is_ok()
        {
            return vec![Action::Cancel { id: order.id() }];
        }
        vec![]
    }

    fn on_order(&mut self, event: OrderEvent) {
        if self.recovery.is_some() {
            return;
        }
        if let Some(old) = self.recent.iter().find(|o| o.id() == event.id) {
            if !known_replay(*old, event.update) {
                self.suspend(ReconcileReason::ConflictingHistory(event.id));
            }
            return;
        }
        let Some(mut order) = self.working_order.filter(|o| o.id() == event.id) else {
            self.suspend(ReconcileReason::UnexpectedOrder(event.id));
            return;
        };
        let delta = match order.on_event(event) {
            Ok(delta) => delta,
            Err(err) => {
                self.suspend(ReconcileReason::InvalidUpdate(event.id, err));
                return;
            }
        };
        if delta > 0
            && self
                .portfolio
                .apply_fill(order.order().side, delta)
                .is_err()
        {
            self.suspend(ReconcileReason::PortfolioError);
            self.stop(HaltReason::PortfolioError);
            return;
        }
        if order.is_terminal() {
            self.working_order = None;
            self.cancel_intent = None;
            if self.recent.len() == HISTORY_LIMIT {
                self.recent.pop_front();
            }
            self.recent.push_back(order);
        } else {
            self.working_order = Some(order);
        }
        if order.status() == OrderStatus::Rejected {
            self.stop(HaltReason::OrderRejected(event.id));
        }
        if self.portfolio.position() > self.risk.max_position {
            self.stop(HaltReason::RiskLimitExceeded);
        }
    }
}

// Conservative replay policy. A changed cumulative total or conflicting
// terminal status needs a broker snapshot, even for a previously closed ID.
fn known_replay(old: WorkingOrder, update: OrderUpdate) -> bool {
    match update {
        OrderUpdate::Submitted => old.status() != OrderStatus::Rejected,
        OrderUpdate::Fill { cumulative_filled } => cumulative_filled == old.filled(),
        OrderUpdate::Cancelled => old.status() == OrderStatus::Cancelled,
        OrderUpdate::Rejected => old.status() == OrderStatus::Rejected,
    }
}
