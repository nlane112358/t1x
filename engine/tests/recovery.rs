use t1x_engine::*;

type TestEngine = Engine<ThresholdStrategy>;

fn snapshot(position: Quantity, working_order: Option<WorkingOrder>, next: u64) -> Event {
    Event::Reconciled {
        position,
        working_order,
        next_order_id: OrderId(next),
    }
}

fn ready() -> TestEngine {
    let mut e = Engine::new(
        ThresholdStrategy {
            threshold: 200.,
            quantity: 100,
        },
        RiskLimits { max_position: 100 },
    );
    assert_eq!(e.reconcile_reason(), Some(ReconcileReason::Startup));
    e.on_event(snapshot(0, None, 1));
    e
}

fn bar(close: f64) -> Event {
    Event::Bar(Bar {
        timestamp: 1,
        open: close,
        high: close,
        low: close,
        close,
        volume: 1000.,
    })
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
fn cancel() -> Vec<Action> {
    vec![Action::Cancel { id: OrderId(1) }]
}
fn buying() -> TestEngine {
    let mut e = ready();
    assert_eq!(
        e.on_event(bar(210.)),
        vec![Action::Submit {
            id: OrderId(1),
            order: Order {
                side: Side::Buy,
                quantity: 100
            }
        }]
    );
    e
}

#[test]
fn duplicate_final_fill_keeps_engine_ready() {
    let mut e = buying();
    e.on_event(fill(1, 100));
    assert!(e.on_event(fill(1, 100)).is_empty());
    assert_eq!(e.state(), EngineState::Ready);
    assert_eq!(e.portfolio().position(), 100);
}

#[test]
fn late_events_leave_new_order_untouched() {
    let mut e = buying();
    e.on_event(fill(1, 100));
    e.on_event(bar(190.));
    let before = *e.working_order().unwrap();
    assert_eq!(before.id(), OrderId(2));
    e.on_event(update(1, OrderUpdate::Submitted));
    e.on_event(fill(1, 100));
    assert_eq!(e.working_order(), Some(&before));
    assert_eq!(e.state(), EngineState::Ready);
}

#[test]
fn changed_total_after_cancel_requires_snapshot() {
    let mut e = buying();
    e.on_event(fill(1, 30));
    e.on_event(update(1, OrderUpdate::Cancelled));
    e.on_event(update(1, OrderUpdate::Cancelled));
    assert_eq!(e.state(), EngineState::Ready);
    e.on_event(fill(1, 35));
    assert_eq!(
        e.reconcile_reason(),
        Some(ReconcileReason::ConflictingHistory(OrderId(1)))
    );
    assert_eq!(e.portfolio().position(), 30);
    assert!(e.on_event(bar(210.)).is_empty());
}

#[test]
fn partial_fill_snapshot_includes_fills_during_disconnect() {
    let mut e = buying();
    e.on_event(fill(1, 30));
    let mut restored = *e.working_order().unwrap();
    e.on_event(Event::Disconnected);
    assert_eq!(e.reconcile_reason(), Some(ReconcileReason::Disconnected));
    restored.apply_fill(50).unwrap();
    e.on_event(snapshot(50, Some(restored), 2));
    assert!(e.on_event(bar(210.)).is_empty());
    e.on_event(fill(1, 50));
    e.on_event(fill(1, 75));
    assert_eq!(e.portfolio().position(), 75);
    assert_eq!(e.working_order().unwrap().remaining(), 25);
    assert_eq!(e.state(), EngineState::Ready);
}

#[test]
fn restored_order_cannot_exceed_limit() {
    let mut e = buying();
    let order = e.working_order().copied();
    e.on_event(Event::Disconnected);
    e.on_event(snapshot(5, order, 2));
    assert_eq!(e.halt_reason(), Some(HaltReason::RiskLimitExceeded));
    assert_eq!(e.portfolio().position(), 0);
}

#[test]
fn snapshot_cannot_roll_back_an_order() {
    let mut e = buying();
    let stale = e.working_order().copied();
    e.on_event(fill(1, 25));
    e.on_event(Event::Disconnected);
    e.on_event(snapshot(0, stale, 2));
    assert_eq!(e.halt_reason(), Some(HaltReason::InvalidReconciliation));
    assert_eq!(e.portfolio().position(), 25);
}

#[test]
fn target_reversal_cancels_once_then_sells_actual_position() {
    let mut e = buying();
    e.on_event(fill(1, 30));
    assert_eq!(e.on_event(bar(190.)), cancel());
    assert!(e.on_event(bar(190.)).is_empty());
    assert!(e.on_event(fill(1, 45)).is_empty());
    assert!(e.on_event(update(1, OrderUpdate::Cancelled)).is_empty());
    assert_eq!(
        e.on_event(bar(190.)),
        vec![Action::Submit {
            id: OrderId(2),
            order: Order {
                side: Side::Sell,
                quantity: 45
            }
        }]
    );
}

#[test]
fn halt_before_ack_defers_cancel_and_tracks_fills() {
    let mut e = buying();
    assert!(e.on_event(Event::Halt).is_empty());
    assert_eq!(e.on_event(update(1, OrderUpdate::Submitted)), cancel());
    assert!(e.on_event(Event::Halt).is_empty());
    e.on_event(fill(1, 100));
    assert_eq!(e.portfolio().position(), 100);
    assert_eq!(e.halt_reason(), Some(HaltReason::Manual));
    assert!(e.on_event(bar(190.)).is_empty());
}

#[test]
fn halt_survives_reconnect_and_cancels_restored_order() {
    let mut e = buying();
    e.on_event(fill(1, 40));
    let order = e.working_order().copied();
    e.on_event(Event::Disconnected);
    assert!(e.on_event(Event::Halt).is_empty());
    assert_eq!(e.on_event(snapshot(40, order, 2)), cancel());
    assert_eq!(e.state(), EngineState::Halted);
    assert_eq!(e.reconcile_reason(), None);
    assert!(e.on_event(bar(210.)).is_empty());
}

#[test]
fn overfill_cannot_corrupt_state() {
    let mut e = buying();
    e.on_event(fill(1, 101));
    assert_eq!(
        e.reconcile_reason(),
        Some(ReconcileReason::InvalidUpdate(
            OrderId(1),
            OrderError::Overfill
        ))
    );
    assert_eq!(e.portfolio().position(), 0);
    assert_eq!(e.working_order().unwrap().filled(), 0);
}

#[test]
fn ids_never_go_backwards_on_reconnect() {
    let mut e = buying();
    e.on_event(fill(1, 100));
    e.on_event(Event::Disconnected);
    e.on_event(snapshot(100, None, 1));
    e.on_event(bar(190.));
    assert_eq!(e.working_order().unwrap().id(), OrderId(2));
}

#[test]
fn exhausted_id_does_not_wrap() {
    let mut e = ready();
    e.on_event(Event::Disconnected);
    e.on_event(snapshot(0, None, u64::MAX));
    assert!(e.on_event(bar(210.)).is_empty());
    assert_eq!(e.halt_reason(), Some(HaltReason::OrderIdExhausted));
}

#[test]
fn evicted_id_is_unknown_and_blocks_trading() {
    let mut e = ready();
    for id in 1..=65 {
        e.on_event(bar(if id % 2 == 1 { 210. } else { 190. }));
        e.on_event(fill(id, 100));
    }
    assert_eq!(e.state(), EngineState::Ready);
    e.on_event(fill(1, 100));
    assert_eq!(
        e.reconcile_reason(),
        Some(ReconcileReason::UnexpectedOrder(OrderId(1)))
    );
}
