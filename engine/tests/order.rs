use t1x_engine::*;

fn buy_order() -> Order {
    Order {
        side: Side::Buy,
        quantity: 100,
    }
}

#[test]
fn new_order_is_pending_submission() {
    let order = working_order();

    assert_eq!(order.status(), OrderStatus::PendingSubmit);
}

#[test]
fn new_order_has_no_fills() {
    let order = working_order();

    assert_eq!(order.filled(), 0);
    assert_eq!(order.remaining(), 100);
}

#[test]
fn new_order_is_not_terminal() {
    let order = working_order();

    assert!(!order.is_terminal());
}

#[test]
fn preserves_order_identity() {
    let order = WorkingOrder::new(OrderId(42), buy_order()).unwrap();

    assert_eq!(order.id(), OrderId(42));
    assert_eq!(order.order(), buy_order());
}

fn working_order() -> WorkingOrder {
    WorkingOrder::new(OrderId(1), buy_order()).unwrap()
}

#[test]
fn rejects_invalid_quantity() {
    for quantity in [0, -1] {
        let order = Order {
            side: Side::Buy,
            quantity,
        };

        assert_eq!(
            WorkingOrder::new(OrderId(1), order),
            Err(OrderError::InvalidQuantity)
        );
    }
}

#[test]
fn acknowledges_submission() {
    let mut order = working_order();

    order.mark_submitted().unwrap();

    assert_eq!(order.status(), OrderStatus::Submitted);
}

#[test]
fn handles_partial_fill() {
    let mut order = working_order();

    order.mark_submitted().unwrap();

    assert_eq!(order.apply_fill(30), Ok(30));
    assert_eq!(order.filled(), 30);
    assert_eq!(order.remaining(), 70);
    assert_eq!(order.status(), OrderStatus::PartiallyFilled);
    assert!(!order.is_terminal());
}

#[test]
fn handles_multiple_fills() {
    let mut order = working_order();

    order.mark_submitted().unwrap();

    assert_eq!(order.apply_fill(30), Ok(30));
    assert_eq!(order.apply_fill(75), Ok(45));
    assert_eq!(order.apply_fill(100), Ok(25));

    assert_eq!(order.filled(), 100);
    assert_eq!(order.remaining(), 0);
    assert_eq!(order.status(), OrderStatus::Filled);
    assert!(order.is_terminal());
}

#[test]
fn duplicate_fills_are_idempotent() {
    let mut order = working_order();

    order.mark_submitted().unwrap();

    assert_eq!(order.apply_fill(30), Ok(30));
    assert_eq!(order.apply_fill(30), Ok(0));
    assert_eq!(order.apply_fill(30), Ok(0));

    assert_eq!(order.filled(), 30);
}

#[test]
fn rejects_overfill() {
    let mut order = working_order();

    assert_eq!(order.apply_fill(101), Err(OrderError::Overfill));

    assert_eq!(order.filled(), 0);
}

#[test]
fn rejects_fill_regression() {
    let mut order = working_order();

    order.apply_fill(50).unwrap();

    assert_eq!(order.apply_fill(30), Err(OrderError::FillRegression));

    assert_eq!(order.filled(), 50);
}

#[test]
fn cancels_partially_filled_order() {
    let mut order = working_order();

    order.mark_submitted().unwrap();
    order.apply_fill(40).unwrap();
    order.request_cancel().unwrap();

    assert_eq!(order.status(), OrderStatus::PendingCancel);

    order.mark_cancelled().unwrap();

    assert_eq!(order.status(), OrderStatus::Cancelled);
    assert_eq!(order.filled(), 40);
    assert_eq!(order.remaining(), 60);
    assert!(order.is_terminal());
}

#[test]
fn accepts_partial_fill_during_cancellation() {
    let mut order = working_order();

    order.mark_submitted().unwrap();
    order.request_cancel().unwrap();

    assert_eq!(order.apply_fill(40), Ok(40));
    assert_eq!(order.status(), OrderStatus::PendingCancel);
}

#[test]
fn accepts_full_fill_during_cancellation() {
    let mut order = working_order();

    order.mark_submitted().unwrap();
    order.request_cancel().unwrap();

    assert_eq!(order.apply_fill(100), Ok(100));
    assert_eq!(order.status(), OrderStatus::Filled);
    assert!(order.is_terminal());
}

#[test]
fn handles_rejection() {
    let mut order = working_order();

    order.mark_rejected().unwrap();

    assert_eq!(order.status(), OrderStatus::Rejected);
    assert!(order.is_terminal());
}

#[test]
fn cannot_reopen_filled_order() {
    let mut order = working_order();

    order.apply_fill(100).unwrap();

    assert_eq!(order.mark_submitted(), Err(OrderError::InvalidTransition));

    assert_eq!(order.request_cancel(), Err(OrderError::InvalidTransition));
}

#[test]
fn duplicate_final_fill_is_harmless() {
    let mut order = working_order();

    assert_eq!(order.apply_fill(100), Ok(100));
    assert_eq!(order.apply_fill(100), Ok(0));
}

#[test]
fn late_submission_does_not_reset_partial_fill() {
    let mut order = working_order();

    order.apply_fill(40).unwrap();
    order.mark_submitted().unwrap();

    assert_eq!(order.status(), OrderStatus::PartiallyFilled);
    assert_eq!(order.filled(), 40);
}

// -----------------------------------------------------------------------------
// Event handling
// -----------------------------------------------------------------------------

#[test]
fn processes_submission_event() {
    let mut order = working_order();

    let event = OrderEvent {
        id: OrderId(1),
        update: OrderUpdate::Submitted,
    };

    assert_eq!(order.on_event(event), Ok(0));
    assert_eq!(order.status(), OrderStatus::Submitted);
}

#[test]
fn processes_fill_event() {
    let mut order = working_order();

    let event = OrderEvent {
        id: OrderId(1),
        update: OrderUpdate::Fill {
            cumulative_filled: 40,
        },
    };

    assert_eq!(order.on_event(event), Ok(40));
    assert_eq!(order.filled(), 40);
    assert_eq!(order.remaining(), 60);
}

#[test]
fn ignores_duplicate_fill_event() {
    let mut order = working_order();

    let event = OrderEvent {
        id: OrderId(1),
        update: OrderUpdate::Fill {
            cumulative_filled: 40,
        },
    };

    assert_eq!(order.on_event(event), Ok(40));
    assert_eq!(order.on_event(event), Ok(0));
    assert_eq!(order.filled(), 40);
}

#[test]
fn rejects_event_for_different_order() {
    let mut order = working_order();

    let before = order;

    let event = OrderEvent {
        id: OrderId(999),
        update: OrderUpdate::Fill {
            cumulative_filled: 50,
        },
    };

    assert_eq!(order.on_event(event), Err(OrderError::OrderIdMismatch));

    assert_eq!(order, before);
}

#[test]
fn processes_cancellation_event() {
    let mut order = working_order();

    order.mark_submitted().unwrap();

    let event = OrderEvent {
        id: OrderId(1),
        update: OrderUpdate::Cancelled,
    };

    assert_eq!(order.on_event(event), Ok(0));
    assert_eq!(order.status(), OrderStatus::Cancelled);
    assert!(order.is_terminal());
}

#[test]
fn processes_rejection_event() {
    let mut order = working_order();

    let event = OrderEvent {
        id: OrderId(1),
        update: OrderUpdate::Rejected,
    };

    assert_eq!(order.on_event(event), Ok(0));
    assert_eq!(order.status(), OrderStatus::Rejected);
    assert!(order.is_terminal());
}
