//! In-process input page shared with the co-op plugin. The host owns the
//! hardware snapshot and the plugin chooses which source the title sees.

use super::{PADS, PadState};
use std::sync::LazyLock;
use std::sync::atomic::{AtomicU32, AtomicU64, Ordering};

#[cfg(windows)]
const ADDRESS: usize = 0x5A52_434F_0000;
#[cfg(windows)]
const MAGIC: u32 = 0x504F_4F43;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum Route {
    Keyboard,
    Muted,
    Controller(usize),
}

impl Route {
    pub(super) fn accepts_keyboard(route: Option<Self>) -> bool {
        matches!(route, None | Some(Self::Keyboard))
    }

    fn decode(value: u32) -> Option<Self> {
        match value {
            1 => Some(Self::Keyboard),
            2 => Some(Self::Muted),
            3..=6 => Some(Self::Controller((value - 3) as usize)),
            _ => None,
        }
    }

    pub(super) fn apply(self, pads: &mut [Option<PadState>; PADS]) {
        let reading = match self {
            Self::Controller(slot) => pads[slot],
            Self::Keyboard | Self::Muted => None,
        };
        // Preserve the title's device even during a reassignment or disconnect.
        *pads = [Some(reading.unwrap_or_default()), None, None, None];
    }
}

#[repr(C)]
struct PadReading {
    buttons_and_sticks: AtomicU64,
    look: AtomicU32,
}

#[repr(C)]
struct Page {
    magic: AtomicU32,
    version: AtomicU32,
    route: AtomicU32,
    sequence: AtomicU32,
    connected: AtomicU32,
    pads: [PadReading; PADS],
    rumble_capability: AtomicU32,
    motor_generation: [AtomicU32; PADS],
    driver_rumble: AtomicU64,
    title_rumble: AtomicU64,
}

const _: () = {
    assert!(std::mem::offset_of!(Page, pads) == 24);
    assert!(std::mem::offset_of!(Page, rumble_capability) == 88);
    assert!(std::mem::offset_of!(Page, motor_generation) == 92);
    assert!(std::mem::offset_of!(Page, driver_rumble) == 112);
    assert!(std::mem::offset_of!(Page, title_rumble) == 120);
    assert!(std::mem::size_of::<Page>() == 128);
};

static PAGE: LazyLock<Option<&'static Page>> = LazyLock::new(map);

#[cfg(windows)]
fn map() -> Option<&'static Page> {
    use windows_sys::Win32::System::Memory::{MEM_COMMIT, MEM_RESERVE, PAGE_READWRITE, VirtualAlloc};

    if std::env::var_os("VICTORY_SCRIPTHOOK").as_deref() != Some("1".as_ref()) {
        return None;
    }
    // SAFETY: the address is a reserved convention shared with the plugin.
    // VirtualAlloc fails if the address is occupied. The page is kept for
    // the life of the process and contains only aligned atomic integers.
    let page = unsafe { VirtualAlloc(ADDRESS as *const _, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) };
    if page as usize != ADDRESS {
        eprintln!("Vodka co-op: controller exchange unavailable");
        return None;
    }
    // SAFETY: the newly committed page is writable and zero-initialized.
    let page = unsafe { &*page.cast::<Page>() };
    page.version.store(1, Ordering::Relaxed);
    page.rumble_capability.store(0x3152_4256, Ordering::Release); // VBR1, optional V1 sidecar
    page.magic.store(MAGIC, Ordering::Release);
    eprintln!("Vodka co-op: controller exchange ready");
    Some(page)
}

pub(super) fn active() -> bool {
    PAGE.is_some()
}

// 4PlayersCoop v2.0.0 (vyksav), adapted for TwinPort on 2026-12-18.
#[derive(Default)]
struct BoardingButton {
    held: bool,
    consumed: bool,
}

impl BoardingButton {
    fn filter(&mut self, pad: &mut PadState, redirect: bool) -> bool {
        let down = pad.buttons & super::Y != 0;
        let request = down && !self.held && redirect;
        self.held = down;
        self.consumed = down && (self.consumed || redirect);
        if self.consumed {
            pad.buttons &= !super::Y;
        }
        request
    }
}

pub(super) fn passenger(pad: &mut PadState) {
    if !active() {
        return;
    }
    thread_local! {
        static BUTTON: std::cell::RefCell<BoardingButton> = Default::default();
    }
    let redirect = std::env::var_os("LARP_COOP_PASSENGER_REDIRECT").as_deref() == Some("1".as_ref());
    if BUTTON.with(|button| button.borrow_mut().filter(pad, redirect)) {
        // SAFETY: Windows supports concurrent environment updates.
        unsafe { std::env::set_var("LARP_COOP_PASSENGER_REQUEST", "1") };
    }
}

#[cfg(not(windows))]
fn map() -> Option<&'static Page> {
    None
}

pub(super) fn route() -> Option<Route> {
    Route::decode((*PAGE)?.route.load(Ordering::Acquire))
}

fn pack(pad: PadState) -> (u64, u32) {
    let stick = |v: f32| (v.clamp(-1.0, 1.0) * 32767.0).round() as i16 as u16;
    let trigger = |v: f32| (v.clamp(0.0, 1.0) * 255.0).round() as u8;
    let combined = u64::from(pad.buttons & 0xFFFF)
        | (u64::from(trigger(pad.left_trigger)) << 16)
        | (u64::from(trigger(pad.right_trigger)) << 24)
        | (u64::from(stick(pad.left_x)) << 32)
        | (u64::from(stick(pad.left_y)) << 48);
    let look = u32::from(stick(pad.right_x)) | (u32::from(stick(pad.right_y)) << 16);
    (combined, look)
}

pub(super) fn driver_rumble_request() -> u64 {
    (*PAGE).map_or(0, |page| page.driver_rumble.load(Ordering::Acquire))
}

pub(super) fn rumble_tick() -> u64 {
    #[cfg(windows)]
    {
        use windows_sys::Win32::System::SystemInformation::GetTickCount64;
        // SAFETY: this reads the same monotonic system clock used by the plugin.
        unsafe { GetTickCount64() }
    }
    #[cfg(not(windows))]
    { 0 }
}

pub(super) fn publish_title_rumble(low: u16, high: u16) {
    #[cfg(windows)]
    if let Some(page) = *PAGE {
        let now = rumble_tick();
        let levels = u64::from(low >> 8) | (u64::from(high >> 8) << 8);
        page.title_rumble.store((now << 16) | levels, Ordering::Release);
    }
    #[cfg(not(windows))]
    let _ = (low, high);
}

pub(super) fn exchange(pads: &[Option<PadState>; PADS], generations: &[u32; PADS]) -> Option<Route> {
    let page = (*PAGE)?;
    page.sequence.fetch_add(1, Ordering::SeqCst);
    let mut connected = 0;
    for (index, pad) in pads.iter().enumerate() {
        page.motor_generation[index].store(generations[index], Ordering::SeqCst);
        if let Some(pad) = pad {
            connected |= 1 << index;
            let (combined, look) = pack(*pad);
            page.pads[index].buttons_and_sticks.store(combined, Ordering::SeqCst);
            page.pads[index].look.store(look, Ordering::SeqCst);
        }
    }
    page.connected.store(connected, Ordering::SeqCst);
    page.sequence.fetch_add(1, Ordering::SeqCst);
    Route::decode(page.route.load(Ordering::Acquire))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn redirected_press_never_reenters_native_path_before_release() {
        let mut button = BoardingButton::default();
        for (redirect, down, request, native) in [
            (true, true, true, false), (true, true, false, false),
            (false, true, false, false), (false, false, false, false),
            (false, true, false, true),
        ] {
            let mut pad = PadState { buttons: if down { super::super::Y } else { 0 }, ..Default::default() };
            assert_eq!(button.filter(&mut pad, redirect), request);
            assert_eq!(pad.buttons & super::super::Y != 0, native);
        }
    }

    #[test]
    fn exposes_only_the_selected_source_on_the_title_slot() {
        let main = PadState { buttons: 4, ..Default::default() };
        let other = PadState { buttons: 32, ..Default::default() };
        let host = [Some(main), None, Some(other), None];
        let mut pads = host;
        Route::Controller(2).apply(&mut pads);
        assert_eq!(pads, [Some(other), None, None, None]);
        for route in [Route::Keyboard, Route::Muted, Route::Controller(3)] {
            let mut pads = host;
            route.apply(&mut pads);
            assert_eq!(pads, [Some(PadState::default()), None, None, None]);
        }
    }

    #[test]
    fn exclusive_routes_never_accept_keyboard_gameplay() {
        assert!(Route::accepts_keyboard(None));
        assert!(Route::accepts_keyboard(Some(Route::Keyboard)));
        assert!(!Route::accepts_keyboard(Some(Route::Muted)));
        assert!(!Route::accepts_keyboard(Some(Route::Controller(0))));
    }

    #[test]
    fn serializes_the_gamepad_protocol() {
        let reading = PadState {
            buttons: 0x1020, left_trigger: 1.0, left_x: -1.0, right_y: 1.0,
            ..Default::default()
        };
        assert_eq!(pack(reading), (0x0000_8001_00ff_1020, 0x7fff_0000));
        assert_eq!(Route::decode(0), None);
        assert_eq!(Route::decode(6), Some(Route::Controller(3)));
        assert_eq!(Route::decode(7), None);
    }
}
