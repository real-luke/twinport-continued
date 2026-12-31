// SPDX-License-Identifier: GPL-3.0-or-later

//! Split-screen history for ComputeLuxCompressionInfoSmooth.
//! The title alternates two slots independently of TwinPort's camera.
//! Seed both with the incoming view's last result before any work of that
//! view. Its native dispatch can then keep using either ping-pong order.

use std::sync::{Arc, Mutex, OnceLock};

use windows::Win32::Graphics::Direct3D12::{ID3D12GraphicsCommandList, ID3D12Resource};

use crate::barriers::{self, ACCESS_COMMON, ACCESS_COPY_DEST, ACCESS_COPY_SOURCE, Global, SYNC_ALL, SYNC_COPY};
use crate::descriptor::View;
use crate::host::Host;
use crate::shadow::Shadow;

/// A view a table of the bound pipeline names: the stage, root parameter,
/// entry and the title's record.
#[cfg_attr(not(feature = "diagnostics"), allow(dead_code))]
pub(crate) struct Named {
    pub(crate) stage: &'static str,
    pub(crate) slot: u8,
    pub(crate) entry: u32,
    pub(crate) view: View,
}

const BYTES: u64 = 16;
pub(crate) const SMOOTH: &str = "3fe821a8916a4564";
pub(crate) const RESET: [&str; 2] = ["441d01cd75dc5d5d", "9502f5c0e56974af"];

/// Counters for the log: clears, invalidations, switches to the view's own result, first-visit seeds.
fn count(what: usize) {
    use std::sync::atomic::{AtomicU64, Ordering};
    static N: [AtomicU64; 4] = [const { AtomicU64::new(0) }; 4];
    let n = N[what].fetch_add(1, Ordering::Relaxed) + 1;
    if what == 2 && n % 600 == 0 || what != 2 && n <= 20 {
        let [c, i, o, s] = N.each_ref().map(|a| a.load(Ordering::Relaxed));
        tracing::info!(clears = c, invalidated = i, own = o, seeded = s, frame = crate::queue::presented(), "TwinPort lux: counters");
    }
}

/// Only with `TWINPORT_SPLIT_LUX=1`: no measurable gain in the finished picture yet (22 Dec 2026).
pub(crate) fn enabled() -> bool {
    static ENABLED: OnceLock<bool> = OnceLock::new();
    *ENABLED.get_or_init(|| std::env::var("TWINPORT_SPLIT_LUX").as_deref() == Ok("1"))
}

#[derive(Clone)]
struct Slot {
    copy: Arc<Shadow>,
    address: u64,
    offset: u64,
}

impl Slot {
    fn new(view: &View) -> Option<Self> {
        let (copy, address, BYTES) = crate::descriptor::host::buffer_copy(view)? else { return None };
        if !copy.owned() || copy.readback().is_some() || crate::regions::pool_at(address as usize).is_some() {
            return None;
        }
        let offset = copy.offset_in(address)?;
        (copy.left(address) >= BYTES).then(|| Self { copy: copy.shared(), address, offset })
    }

    fn key(&self) -> (u64, u64) {
        (self.copy.id(), self.address)
    }

    fn live(&self) -> bool {
        crate::shadow::find(self.address, BYTES).is_some_and(|copy| Arc::ptr_eq(&copy, &self.copy))
    }
}

#[derive(Clone)]
pub(crate) struct Pair {
    input: Slot,
    output: Slot,
}

impl Pair {
    pub(crate) fn bound(views: &[Named]) -> Option<Self> {
        let mut input = None;
        let mut output = None;
        for n in views.iter().filter(|n| n.slot == 1) {
            let side = match n.view {
                View::Shader(..) => &mut input,
                View::Unordered(..) => &mut output,
                _ => continue,
            };
            if let Some(slot) = Slot::new(&n.view) {
                if side.replace(slot).is_some() {
                    return None;
                }
            }
        }
        let (input, output) = (input?, output?);
        if input.address.abs_diff(output.address) < BYTES
            || (input.copy.buffer == output.copy.buffer && input.offset.abs_diff(output.offset) < BYTES)
        {
            return None;
        }
        Some(Self { input, output })
    }

    fn key(&self) -> [(u64, u64); 2] {
        let mut slots = [self.input.key(), self.output.key()];
        slots.sort_unstable();
        slots
    }

    fn live(&self) -> bool {
        self.input.live() && self.output.live()
    }
}

#[derive(Clone)]
pub(crate) enum Write {
    Smooth(Pair),
    Unknown,
}

pub(crate) fn include(last: &mut Option<Write>, write: Write) {
    let compatible = match (&*last, &write) {
        (None, _) => true,
        (Some(Write::Smooth(a)), Write::Smooth(b)) => a.key() == b.key(),
        _ => false,
    };
    *last = Some(if compatible { write } else { Write::Unknown });
}

#[derive(Default)]
pub(crate) struct History {
    view: Option<usize>,
    pair: Option<Pair>,
    output: Option<Slot>,
    kept: [Option<ID3D12Resource>; 2],
}

pub(crate) static HISTORY: Mutex<History> = Mutex::new(History { view: None, pair: None, output: None, kept: [None, None] });

pub(crate) struct Switch {
    pair: Pair,
    save: Option<(Slot, ID3D12Resource)>,
    restore: ID3D12Resource,
}

impl History {
    pub(crate) fn clear(&mut self) {
        if self.view.is_some() {
            count(0);
        }
        *self = Self::default();
    }

    pub(crate) fn prepare(&mut self, host: &Host, to: usize, wrote: Option<&Write>) -> Option<Switch> {
        if matches!(wrote, Some(Write::Unknown))
            || self.pair.as_ref().is_some_and(|old| !old.live() || matches!(wrote, Some(Write::Smooth(new)) if old.key() != new.key()))
        {
            tracing::debug!("TwinPort lux: history invalidated by writer or resource generation");
            count(1);
            self.clear();
        }
        let from = self.view.replace(to)?;
        if from == to {
            return None;
        }

        let pair = self.pair.clone()?;
        let save = if let Some(source) = self.output.take() {
            if self.kept[from].is_none() {
                self.kept[from] = host.uav_buffer(crate::hostmem::Pool::Bind, BYTES);
            }
            let Some(buffer) = self.kept[from].clone() else {
                self.clear();
                return None;
            };
            Some((source, buffer))
        } else {
            None
        };
        // First visit inherits one complete native result as the seed.
        // Subsequent visits always restore the view's own result.
        let own = self.kept[to].is_some();
        let restore = self.kept[to].clone().or_else(|| self.kept[from].clone())?;
        tracing::debug!(from, to, own, saved = save.is_some(), pair = ?pair.key(), "TwinPort lux: switch");
        count(if own { 2 } else { 3 });
        Some(Switch { pair, save, restore })
    }

    pub(crate) fn submitted(&mut self, wrote: Write) {
        if let Write::Smooth(pair) = wrote {
            self.output = Some(pair.output.clone());
            self.pair = Some(pair);
        } else {
            self.clear();
        }
    }
}

impl Switch {
    pub(crate) fn record(self, list: &ID3D12GraphicsCommandList) -> (Vec<Arc<Shadow>>, Vec<ID3D12Resource>) {
        let barrier = |sync, access| barriers::record_global(list, Global { sync, access });
        barrier([SYNC_ALL, SYNC_COPY], [ACCESS_COMMON, ACCESS_COMMON]);
        let mut buffers = vec![self.restore.clone()];
        if let Some((source, target)) = self.save {
            // SAFETY: the pair and the private buffer cover the complete slot.
            unsafe { list.CopyBufferRegion(&target, 0, &source.copy.buffer, source.offset, BYTES) };
            buffers.push(target);
            barrier([SYNC_COPY, SYNC_COPY], [ACCESS_COPY_SOURCE | ACCESS_COPY_DEST, ACCESS_COPY_SOURCE | ACCESS_COPY_DEST]);
        }
        for slot in [&self.pair.input, &self.pair.output] {
            // SAFETY: distinct backing ranges checked at bind, kept through this submission.
            unsafe { list.CopyBufferRegion(&slot.copy.buffer, slot.offset, &self.restore, 0, BYTES) };
        }
        barrier([SYNC_COPY, SYNC_ALL], [ACCESS_COPY_SOURCE | ACCESS_COPY_DEST, ACCESS_COMMON]);
        (vec![self.pair.input.copy, self.pair.output.copy], buffers)
    }
}
