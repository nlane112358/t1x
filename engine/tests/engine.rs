use t1x_engine::*;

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
        has_working_order: false,
    });
}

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
        vec![Action::Submit(Order {
            side: Side::Buy,
            quantity: 100,
        })]
    );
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

    engine.on_event(Event::OrderCompleted { position: 100 });

    let actions = engine.on_event(bar(190.0));

    assert_eq!(
        actions,
        vec![Action::Submit(Order {
            side: Side::Sell,
            quantity: 100,
        })]
    );
}

#[test]
fn disconnect_blocks_trading() {
    let mut engine = make_engine();
    ready(&mut engine);

    engine.on_event(Event::Disconnected);

    assert!(engine.on_event(bar(210.0)).is_empty());
    assert_eq!(engine.state(), EngineState::Reconciling);
}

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
