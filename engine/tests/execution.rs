use t1x_engine::{Order, Side, Target, plan};

#[test]
fn opens_position() {
    let order = plan(0, Target { quantity: 100 });

    assert_eq!(
        order,
        Some(Order {
            side: Side::Buy,
            quantity: 100,
        })
    );
}

#[test]
fn increases_position() {
    let order = plan(30, Target { quantity: 100 });

    assert_eq!(
        order,
        Some(Order {
            side: Side::Buy,
            quantity: 70,
        })
    );
}

#[test]
fn reduces_position() {
    let order = plan(100, Target { quantity: 40 });

    assert_eq!(
        order,
        Some(Order {
            side: Side::Sell,
            quantity: 60,
        })
    );
}

#[test]
fn closes_position() {
    let order = plan(100, Target { quantity: 0 });

    assert_eq!(
        order,
        Some(Order {
            side: Side::Sell,
            quantity: 100,
        })
    );
}

#[test]
fn skips_matching_position() {
    assert_eq!(plan(100, Target { quantity: 100 }), None);
}

#[test]
fn rejects_negative_target() {
    assert_eq!(plan(0, Target { quantity: -100 }), None);
}

#[test]
fn rejects_negative_position() {
    assert_eq!(plan(-50, Target { quantity: 100 }), None);
}
