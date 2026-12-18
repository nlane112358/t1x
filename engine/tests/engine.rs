use t1x_engine::*;

// -----------------------------------------------------------------------------
// Helpers
// -----------------------------------------------------------------------------

fn make_engine() -> Engine<ThresholdStrategy> {
    let strategy = ThresholdStrategy {
        threshold: 200.0,
        quantity: 100,
    };

    let risk = RiskLimits { max_position: 100 };

    Engine::new(strategy, risk)
}

fn bar(close: f64) -> Event {
    Event::Bar(Bar {
        timestamp: 1,
        open: close,
        high: close,
        low: close,
        close,
        volume: 1000.0,
    })
}

fn ready(engine: &mut Engine<ThresholdStrategy>) {
    engine.on_event(Event::Reconciled {
        position: 0,
        working_order: None,
        next_order_id: OrderId(1),
    });
}

fn update(id: u64, update: OrderUpdate) -> Event {
    Event::Order(OrderEvent {
        id: OrderId(id),
        update,
    })
}

fn fill(id: u64, cumulative_filled: Quantity) -> Event {
    update(id, OrderUpdate::Fill { cumulative_filled })
}

// -----------------------------------------------------------------------------
// Trading
// -----------------------------------------------------------------------------

#[test]
fn cannot_trade_before_reconciliation() {
    let mut engine = make_engine();

    assert!(engine.on_event(bar(210.0)).is_empty());
}

#[test]
fn submits_buy_order() {
    let mut engine = make_engine();
    ready(&mut engine);

    let actions = engine.on_event(bar(210.0));

    assert_eq!(
        actions,
        vec![Action::Submit {
            id: OrderId(1),
            order: Order {
                side: Side::Buy,
                quantity: 100,
            },
        }]
    );

    assert!(engine.working_order().is_some());
}

#[test]
fn prevents_duplicate_orders() {
    let mut engine = make_engine();
    ready(&mut engine);

    engine.on_event(bar(210.0));

    assert!(engine.on_event(bar(211.0)).is_empty());
    assert!(engine.on_event(bar(212.0)).is_empty());
}

#[test]
fn exits_existing_position() {
    let mut engine = make_engine();
    ready(&mut engine);

    engine.on_event(bar(210.0));
    engine.on_event(fill(1, 100));

    assert_eq!(engine.portfolio().position(), 100);
    assert!(engine.working_order().is_none());

    let actions = engine.on_event(bar(190.0));

    assert_eq!(
        actions,
        vec![Action::Submit {
            id: OrderId(2),
            order: Order {
                side: Side::Sell,
                quantity: 100,
            },
        }]
    );
}

// -----------------------------------------------------------------------------
// Connectivity
// -----------------------------------------------------------------------------

#[test]
fn disconnect_blocks_trading() {
    let mut engine = make_engine();
    ready(&mut engine);

    engine.on_event(Event::Disconnected);

    assert!(engine.on_event(bar(210.0)).is_empty());
    assert_eq!(engine.state(), EngineState::Reconciling);
}

// -----------------------------------------------------------------------------
// Risk
// -----------------------------------------------------------------------------

#[test]
fn rejects_excessive_exposure() {
    let mut engine = Engine::new(
        ThresholdStrategy {
            threshold: 200.0,
            quantity: 101,
        },
        RiskLimits { max_position: 100 },
    );

    ready(&mut engine);

    assert!(engine.on_event(bar(210.0)).is_empty());
    assert_eq!(engine.state(), EngineState::Halted);
}

// -----------------------------------------------------------------------------
// Order integration
// -----------------------------------------------------------------------------

#[test]
fn partial_fill_updates_portfolio() {
    let mut engine = make_engine();
    ready(&mut engine);

    engine.on_event(bar(210.0));
    engine.on_event(fill(1, 30));

    assert_eq!(engine.portfolio().position(), 30);

    let order = engine.working_order().unwrap();

    assert_eq!(order.remaining(), 70);
    assert_eq!(order.status(), OrderStatus::PartiallyFilled);
}

#[test]
fn duplicate_fill_does_not_change_position() {
    let mut engine = make_engine();
    ready(&mut engine);

    engine.on_event(bar(210.0));
    engine.on_event(fill(1, 30));
    engine.on_event(fill(1, 30));

    assert_eq!(engine.portfolio().position(), 30);
}

#[test]
fn completed_order_is_cleared() {
    let mut engine = make_engine();
    ready(&mut engine);

    engine.on_event(bar(210.0));
    engine.on_event(fill(1, 100));

    assert_eq!(engine.portfolio().position(), 100);
    assert!(engine.working_order().is_none());
    assert_eq!(engine.state(), EngineState::Ready);
}

#[test]
fn rejection_halts_engine() {
    let mut engine = make_engine();
    ready(&mut engine);

    engine.on_event(bar(210.0));
    engine.on_event(update(1, OrderUpdate::Rejected));

    assert_eq!(engine.state(), EngineState::Halted);
    assert!(engine.working_order().is_none());
    assert!(engine.on_event(bar(210.0)).is_empty());
}

#[test]
fn cancellation_preserves_partial_position() {
    let mut engine = make_engine();
    ready(&mut engine);

    engine.on_event(bar(210.0));
    engine.on_event(fill(1, 40));

    let actions = engine.on_event(Event::CancelRequested);

    assert_eq!(actions, vec![Action::Cancel { id: OrderId(1) }]);

    engine.on_event(update(1, OrderUpdate::Cancelled));

    assert_eq!(engine.portfolio().position(), 40);
    assert!(engine.working_order().is_none());
}

#[test]
fn unexpected_order_id_requires_reconciliation() {
    let mut engine = make_engine();
    ready(&mut engine);

    engine.on_event(bar(210.0));
    engine.on_event(fill(999, 50));

    assert_eq!(engine.portfolio().position(), 0);
    assert_eq!(engine.state(), EngineState::Reconciling);
}
