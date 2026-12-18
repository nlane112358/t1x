use crate::{
    event::Event,
    execution::{self, Action},
    portfolio::Portfolio,
    risk::RiskLimits,
    strategy::Strategy,
    types::Target,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EngineState {
    Reconciling,
    Ready,
    Halted,
}

pub struct Engine<S: Strategy> {
    strategy: S,
    portfolio: Portfolio,
    risk: RiskLimits,
    state: EngineState,
    target: Option<Target>,
    order_pending: bool,
}

impl<S: Strategy> Engine<S> {
    pub fn new(strategy: S, risk: RiskLimits) -> Self {
        Self {
            strategy,
            portfolio: Portfolio::default(),
            risk,
            state: EngineState::Reconciling,
            target: None,
            order_pending: false,
        }
    }

    pub fn state(&self) -> EngineState {
        self.state
    }

    pub fn portfolio(&self) -> &Portfolio {
        &self.portfolio
    }

    pub fn on_event(&mut self, event: Event) -> Vec<Action> {
        match event {
            Event::Reconciled {
                position,
                has_working_order,
            } => {
                if self.state == EngineState::Halted {
                    return vec![];
                }

                if position < 0 {
                    self.state = EngineState::Halted;
                    return vec![];
                }

                self.portfolio.set_position(position);
                self.order_pending = has_working_order;
                self.target = None;
                self.state = EngineState::Ready;
            }

            Event::Bar(bar) => {
                if self.state != EngineState::Ready {
                    return vec![];
                }

                if !bar.close.is_finite() || bar.close <= 0.0 {
                    return vec![];
                }

                if let Some(target) = self.strategy.on_bar(&bar, &self.portfolio) {
                    if !self.risk.allows(target) {
                        self.target = None;
                        self.state = EngineState::Halted;
                        return vec![];
                    }

                    self.target = Some(target);
                }
            }

            Event::OrderCompleted { position } => {
                if position < 0 {
                    self.state = EngineState::Halted;
                    return vec![];
                }

                self.portfolio.set_position(position);
                self.order_pending = false;

                // Wait for the next bar before replanning.
                return vec![];
            }

            Event::OrderRejected => {
                self.order_pending = false;
                self.state = EngineState::Halted;
                return vec![];
            }

            Event::Disconnected => {
                if self.state != EngineState::Halted {
                    self.state = EngineState::Reconciling;
                }

                self.target = None;
                return vec![];
            }

            Event::Halt => {
                self.state = EngineState::Halted;
                return vec![];
            }
        }

        self.plan_actions()
    }

    fn plan_actions(&mut self) -> Vec<Action> {
        if self.state != EngineState::Ready || self.order_pending {
            return vec![];
        }

        let Some(target) = self.target else {
            return vec![];
        };

        let Some(order) = execution::plan(self.portfolio.position(), target) else {
            return vec![];
        };

        self.order_pending = true;

        vec![Action::Submit(order)]
    }
}
