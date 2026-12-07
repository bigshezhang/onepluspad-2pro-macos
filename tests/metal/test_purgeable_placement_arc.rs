// SPDX-License-Identifier: MIT
// Host ownership model for metal-purgeable-placement-arc.patch.

use std::ops::Deref;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};

struct NonCloneResource {
    id: u32,
    state_calls: AtomicUsize,
    drops: Arc<AtomicUsize>,
}

impl Drop for NonCloneResource {
    fn drop(&mut self) {
        self.drops.fetch_add(1, Ordering::SeqCst);
    }
}

struct Slot<T> {
    object: Option<Arc<T>>,
}

enum Live<'a, T> {
    Fixed(&'a T),
    Placed(Arc<T>),
}

impl<T> Deref for Live<'_, T> {
    type Target = T;
    fn deref(&self) -> &T {
        match self {
            Live::Fixed(o) => o,
            Live::Placed(o) => o,
        }
    }
}

struct FakeCell<T> {
    slot: Mutex<Slot<T>>,
}

impl<T> FakeCell<T> {
    fn new(object: T) -> Self {
        Self {
            slot: Mutex::new(Slot {
                object: Some(Arc::new(object)),
            }),
        }
    }

    fn live(&self) -> Option<Live<'_, T>> {
        self.slot
            .lock()
            .unwrap()
            .object
            .as_ref()
            .map(|o| Live::Placed(Arc::clone(o)))
    }

    fn set_state_borrows_in_place(&self, f: impl FnOnce(&T) -> usize) -> usize {
        let slot = self.slot.lock().unwrap();
        let object = slot.object.as_ref().expect("present");
        assert_eq!(Arc::strong_count(object), 1, "set_state must borrow without cloning Arc");
        f(object)
    }

    fn discard(&self) -> Option<Arc<T>> {
        self.slot.lock().unwrap().object.take()
    }
}

#[test]
fn placement_retained_by_single_arc_without_clone() {
    let fixed_drops = Arc::new(AtomicUsize::new(0));
    let fixed_obj = NonCloneResource {
        id: 7,
        state_calls: AtomicUsize::new(0),
        drops: Arc::clone(&fixed_drops),
    };
    let fixed_live = Live::Fixed(&fixed_obj);
    assert_eq!(fixed_live.id, 7);
    drop(fixed_live);
    drop(fixed_obj);
    assert_eq!(fixed_drops.load(Ordering::SeqCst), 1);

    let drops = Arc::new(AtomicUsize::new(0));
    let cell = FakeCell::new(NonCloneResource {
        id: 42,
        state_calls: AtomicUsize::new(0),
        drops: Arc::clone(&drops),
    });

    // set_state borrows in place with strong_count == 1.
    let calls = cell.set_state_borrows_in_place(|r| r.state_calls.fetch_add(1, Ordering::SeqCst) + 1);
    assert_eq!(calls, 1);

    // Caller retains placement via Arc; discarding slot while held must not drop T.
    let held = cell.live().expect("live placement");
    assert_eq!(held.id, 42);
    let dropped_slot = cell.discard();
    drop(dropped_slot);
    assert_eq!(drops.load(Ordering::SeqCst), 0);
    assert_eq!(held.id, 42);

    // Once the caller releases its Live::Placed(Arc<T>), the placement drops exactly once.
    drop(held);
    assert_eq!(drops.load(Ordering::SeqCst), 1);
}
