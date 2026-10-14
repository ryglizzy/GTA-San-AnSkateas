//! SanAnskateas addition: short diagnostic notes from deep inside the engine
//! for the host's log (skate-ffi `sk_take_note`), e.g. which input made a
//! skeleton frame NaN when a guard caught it. Bounded: the oldest are
//! dropped once 32 are waiting.

use std::collections::VecDeque;
use std::sync::Mutex;

static NOTES: Mutex<VecDeque<String>> = Mutex::new(VecDeque::new());

pub fn note(text: String) {
    if let Ok(mut notes) = NOTES.lock() {
        if notes.len() >= 32 {
            notes.pop_front();
        }
        notes.push_back(text);
    }
}

pub fn take() -> Option<String> {
    NOTES.lock().ok()?.pop_front()
}
